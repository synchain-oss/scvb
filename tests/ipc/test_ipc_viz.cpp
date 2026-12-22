// SPDX-License-Identifier: GPL-3.0-or-later
// test_ipc_viz —— viz 段([T44/J75])的 L1 双进程契约测试。
//
// **独立文件、不碰 test_ipc_contract.cpp 本体** —— 那个文件正被另一路(IPC-16 flake 修复)
// 系统性改动,合并冲突面必须归零。进程 spawn / CSV 回收 helper 走新头 tests/support/peer_spawn.h。
//
// 对端 = tests/tools/scvb_ipc_peer 的 viz-writer / viz-publisher / viz-reader 三个角色。
// 真跨进程:真共享内存、真进程退出(段随最后一个持有者离开而消失)、真强杀,
// 绝不用 InProcess 后端模拟(J19 口径)。[B 线 M12a] 段后端走 PlatformSegmentBackend(Windows 上与
// 之前同一个类型;macOS 上 viz 段 = POSIX shm,最后一个离开者 shm_unlink)。VizPlane 释放即 unmap、
// 不走宽限期,所以下面 VIZ-3 的「读方先松手」在两个平台上是同一个意思。
//
// 覆盖:
//   VIZ-1  只读 attach + 几何自检 + 帧头逐项一致 + 车道/位图/断线逐点校验
//   VIZ-2  段不存在时只读方拿 kFailed(**绝不建段**)
//   VIZ-3  写方进程退出 → 段消失 → 读方回空态;写方再上线 → 读方重连拿到新数据
//   VIZ-4  真 VizPublisher(而非手搓快照)发布 → 读侧看到降采样数据与断线口径

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

#include "ipc/PlatformSegmentBackend.h"
#include "ipc/VizPlane.h"
#include "support/peer_spawn.h"
#include "support/test_groups.h"

using scvb::ipctest::peer::csvLL;
using scvb::ipctest::peer::deleteFile;
using scvb::ipctest::peer::parseCsv;
using scvb::ipctest::peer::PeerGuard;
using scvb::ipctest::peer::readFile;
using scvb::ipctest::peer::spawnPeer;
using scvb::ipctest::peer::tempCsvPath;
using scvb::ipctest::peer::waitPeer;
using scvb::testsupport::groupArg;
using scvb::testsupport::TestSegmentBackend;

namespace
{
const std::string kPeer = scvb::ipctest::peer::kIpcPeerName;

// [#31] 不用 g1 / g2(见 support/test_groups.h);与本文件的 g3(VIZ-3)、g7(VIZ-2)错开。
constexpr scvb::u32 kWriterGroup = 4;
constexpr scvb::u32 kPublisherGroup = 6;

// 轮询到条件成立或超时;返回是否成立(不自旋死等,超时即判失败并给出可读信息)。
template<typename Fn>
bool waitUntil(Fn&& fn, std::uint32_t timeoutMs)
{
    const std::uint64_t deadline = scvb::steadyNowMs() + timeoutMs;
    for (;;)
    {
        if (fn())
        {
            return true;
        }
        if (scvb::steadyNowMs() >= deadline)
        {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}
} // namespace

TEST_CASE("VIZ-1 viz 段跨进程只读 attach 与一致性读", "[ipc][viz]")
{
    PeerGuard pw;
    PeerGuard pr;
    int err = 0;
    pw.pi = spawnPeer(kPeer, {"--role=viz-writer", groupArg(kWriterGroup), "--sr=48000", "--linger-ms=2000"}, &err);
    REQUIRE(err == 0);
    const std::string csv = tempCsvPath();
    pr.pi = spawnPeer(kPeer, {"--role=viz-reader", groupArg(kWriterGroup), "--out=" + csv}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(pw.pi, 20000) == 0);
    REQUIRE(waitPeer(pr.pi, 20000) == 0);
    const auto m = parseCsv(readFile(csv));
    deleteFile(csv);

    // 只读 attach 成功 + 几何自检通过(段内 column_count/track_count/pan_scale 与编译期常量一致)。
    REQUIRE(csvLL(m, "attach") == static_cast<long long>(scvb::InitResult::kOk));
    REQUIRE(csvLL(m, "read_ok") == 1);
    REQUIRE(csvLL(m, "read_only") == 1);
    REQUIRE(csvLL(m, "geometry_ok") == 1);
    REQUIRE(csvLL(m, "columns") == static_cast<long long>(scvb::kVizColumns));

    // 帧头标量逐项一致。
    REQUIRE(csvLL(m, "window_span") == 48000LL * 120);
    REQUIRE(csvLL(m, "playhead") == 48000);
    REQUIRE(csvLL(m, "loop_start") == 96000);
    REQUIRE(csvLL(m, "loop_end") == 192000);
    REQUIRE(csvLL(m, "playhead_flags") ==
            static_cast<long long>(scvb::kVizPlaying | scvb::kVizLooping | scvb::kVizLoopValid));
    REQUIRE(csvLL(m, "playhead_epoch") == 7);
    REQUIRE(csvLL(m, "version_active") == 2);
    REQUIRE(csvLL(m, "online_mask") == 0x7FFF);
    REQUIRE(csvLL(m, "covered_mask") == 0x0003);
    REQUIRE(csvLL(m, "stereo_mask") == 0x0002);
    REQUIRE(csvLL(m, "lead_mask") == 0x0004); // 轨3 主唱锁定(分布图柱顶绿帽)
    // 帧身份:一致性读拿到的 seq 必是**偶数**(奇数 = 写方在临界区,那种帧根本不该被返回);
    // generation ≥ 1(段已初始化)。注释说「读方可据此去重」,那就得有人验它真的能用。
    REQUIRE(csvLL(m, "seq") % 2 == 0);
    REQUIRE(csvLL(m, "seq") > 0);
    REQUIRE(csvLL(m, "generation") >= 1);
    REQUIRE(csvLL(m, "lane_revision") == 42);

    // 轨色索引 = 轨号(v1 恒等映射)。
    REQUIRE(csvLL(m, "color1") == 1);
    REQUIRE(csvLL(m, "color15") == 15);

    // 每轨当前值三件套(分布图数据面)。
    REQUIRE(csvLL(m, "now_pan1") == scvb::vizPackPan(-12.5));
    REQUIRE(csvLL(m, "now_vol1") == scvb::vizPackFixed(-6.25, scvb::kVizVolDbMin, scvb::kVizVolDbMax));
    REQUIRE(csvLL(m, "now_width1") == scvb::vizPackFixed(80.0, scvb::kVizWidthMin, scvb::kVizWidthMax));
    REQUIRE(csvLL(m, "now_pan3") == static_cast<long long>(scvb::kVizPanNone)); // 无数据轨:哨兵

    // 轨名(UTF-8,含多字节 —— 截断必须落在字符边界)。
    REQUIRE(scvb::ipctest::peer::csvStr(m, "label1") == "Lead");
    REQUIRE(scvb::ipctest::peer::csvStr(m, "label2") == "\xE4\xB8\xBB\xE5\x94\xB1"); // 主唱

    // 降采样车道:轨1 沿列线性上升(-100 → +100,定点 ×100)。
    REQUIRE(csvLL(m, "pan_t1_first") == -10000);
    REQUIRE(csvLL(m, "pan_t1_last") == 10000);
    // 轨2 前半有值、后半是哨兵(断线场景)。
    REQUIRE(csvLL(m, "pan_t2_mid") == 2500);
    REQUIRE(csvLL(m, "pan_t2_tail") == static_cast<long long>(scvb::kVizPanNone));
    // 轨3 无数据:整条哨兵。
    REQUIRE(csvLL(m, "pan_t3_any") == static_cast<long long>(scvb::kVizPanNone));

    // 覆盖位图与断线口径一致(位序 = LSB 起、每字 32 格;web 侧 word=i>>>5 / bit=i&31 同源)。
    REQUIRE(csvLL(m, "cov_t1_0") == 1);
    REQUIRE(csvLL(m, "cov_t1_last") == 1);
    REQUIRE(csvLL(m, "cov_t2_0") == 1);
    REQUIRE(csvLL(m, "cov_t2_last") == 0);
    REQUIRE(csvLL(m, "cov_t3_0") == 0);
    // 字边界逐位钉死(位序写反时图照画,只是断线整体错开 32 的倍数,肉眼查不出来)。
    REQUIRE(csvLL(m, "cov_bit31") == 1);
    REQUIRE(csvLL(m, "cov_bit32") == 1);
    REQUIRE(csvLL(m, "cov_word0") == static_cast<long long>(0xFFFFFFFFu));
}

TEST_CASE("VIZ-2 viz 段不存在时只读方拿到 kFailed(空态,绝不建段)", "[ipc][viz]")
{
    // 用一个没有任何写方的组(g7):attach 必须失败而非创建段。
    TestSegmentBackend backend;
    scvb::VizPlane reader(backend, 7);
    REQUIRE(reader.attachReadOnly() == scvb::InitResult::kFailed);
    REQUIRE_FALSE(reader.isOpen());

    // 再次确认没有被误建:写方此刻 open 应当是「创建者」路径(generation == 1)。
    scvb::VizPlane writer(backend, 7);
    REQUIRE(writer.open() == scvb::InitResult::kOk);
    REQUIRE(writer.generation() == 1);
}

TEST_CASE("VIZ-3 写方进程退出 → 读方空态;再上线 → 读方重连", "[ipc][viz]")
{
    constexpr scvb::u32 kGroup = 3;
    TestSegmentBackend backend;

    // 起点:段不存在。
    {
        scvb::VizPlane probe(backend, kGroup);
        REQUIRE(probe.attachReadOnly() == scvb::InitResult::kFailed);
    }

    // ---- 写方上线(持段 linger-ms)----
    PeerGuard w1;
    int err = 0;
    w1.pi = spawnPeer(kPeer, {"--role=viz-writer", "--group=3", "--sr=48000", "--linger-ms=4000"}, &err);
    REQUIRE(err == 0);

    scvb::VizPlane reader(backend, kGroup);
    REQUIRE(waitUntil([&] { return reader.attachReadOnly() == scvb::InitResult::kOk; }, 10000));
    auto snap = std::make_unique<scvb::VizSnapshot>();
    REQUIRE(waitUntil([&] { return reader.read(*snap) && snap->laneRevision == 42; }, 10000));
    REQUIRE(snap->windowSpanSamples == 48000ull * 120);

    // ---- 写方退出:段随最后一个句柄消失 ----
    reader.release(); // 读方先松手,否则我们自己的句柄会把段吊住
    REQUIRE(waitPeer(w1.pi, 20000) == 0);

    // 空态:重新 attach 必须失败(而不是读到一份僵尸数据)。
    REQUIRE(waitUntil([&] { return reader.attachReadOnly() == scvb::InitResult::kFailed; }, 10000));
    REQUIRE_FALSE(reader.isOpen());

    // ---- 写方再上线:读方重连,且拿到的是**新一代**段 ----
    PeerGuard w2;
    w2.pi = spawnPeer(kPeer, {"--role=viz-writer", "--group=3", "--sr=44100", "--linger-ms=3000"}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitUntil([&] { return reader.attachReadOnly() == scvb::InitResult::kOk; }, 10000));
    REQUIRE(waitUntil([&] { return reader.read(*snap) && snap->sampleRate == 44100; }, 10000));
    REQUIRE(snap->windowSpanSamples == 44100ull * 120); // 新写方的几何,不是上一代的残留
    reader.release();
    REQUIRE(waitPeer(w2.pi, 20000) == 0);
}

TEST_CASE("VIZ-4 真 VizPublisher 发布 → 读侧看到降采样数据与断线", "[ipc][viz]")
{
    PeerGuard pw;
    PeerGuard pr;
    int err = 0;
    // viz-publisher 走真 VizPublisher(CRVS 分段 + CurveEvaluator 求值),不是手搓快照。
    pw.pi =
        spawnPeer(kPeer, {"--role=viz-publisher", groupArg(kPublisherGroup), "--sr=48000", "--linger-ms=2500"}, &err);
    REQUIRE(err == 0);
    const std::string csv = tempCsvPath();
    pr.pi = spawnPeer(kPeer, {"--role=viz-reader", groupArg(kPublisherGroup), "--out=" + csv}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(pw.pi, 20000) == 0);
    REQUIRE(waitPeer(pr.pi, 20000) == 0);
    const auto m = parseCsv(readFile(csv));
    deleteFile(csv);

    REQUIRE(csvLL(m, "attach") == static_cast<long long>(scvb::InitResult::kOk));
    REQUIRE(csvLL(m, "read_ok") == 1);
    REQUIRE(csvLL(m, "geometry_ok") == 1);

    // 发布器造的场景(见 peer 的 runVizPublisher):
    //   轨1 [0,30s) pan=-50;轨2 [60,90s) pan=+40;其余轨无分段。窗口跨度量化到 90s。
    REQUIRE(csvLL(m, "window_span") == 48000LL * 90);
    REQUIRE(csvLL(m, "covered_mask") == 0x0003);
    REQUIRE(csvLL(m, "pan_t1_first") == scvb::vizPackPan(-50.0));
    REQUIRE(csvLL(m, "cov_t1_0") == 1);
    // 轨2 前 60s 无覆盖 → 断线(位图 0);末列在 [60,90) 内 → 有覆盖。
    REQUIRE(csvLL(m, "cov_t2_0") == 0);
    REQUIRE(csvLL(m, "cov_t2_last") == 1);
    REQUIRE(csvLL(m, "pan_t2_tail") == scvb::vizPackPan(40.0));
    // 无分段轨:整条哨兵 + 零覆盖。
    REQUIRE(csvLL(m, "pan_t3_any") == static_cast<long long>(scvb::kVizPanNone));
    REQUIRE(csvLL(m, "cov_t3_0") == 0);
    // 发布器至少发过一帧车道。
    REQUIRE(csvLL(m, "lane_revision") >= 1);

    // [N2] **每轨当前值走真发布器的覆盖** —— 这几条是 R2 两轮全绿没被拦住的原因:
    // 之前只有 VIZ-1(手搓快照)断言当前值,而 R2 的 bug 在发布器的语句顺序里。
    // viz-reader 卡在 laneRevision != 0 才收帧,必然读到 needLanes==true 的那一帧;
    // R2 未修时这三条会直接读到哨兵 −32768。
    REQUIRE(csvLL(m, "now_pan1") == scvb::vizPackPan(-50.0)); // 播放头 0s,轨1 段内 pan=-50
    REQUIRE(csvLL(m, "now_vol1") == scvb::vizPackFixed(0.0, scvb::kVizVolDbMin, scvb::kVizVolDbMax));
    REQUIRE(csvLL(m, "now_width1") == scvb::vizPackFixed(80.0, scvb::kVizWidthMin, scvb::kVizWidthMax));
    REQUIRE(csvLL(m, "now_pan1") != static_cast<long long>(scvb::kVizPanNone));
    // [SL-361] **口径翻面**:这一格原来钉的是「无分段轨的当前值**仍是哨兵**」——那是
    // 发布器只在「有分段 ∧ 有曲线」时才写 panNow/volDb 的旧行为,而它正是用户 v5.6.7 实测
    // 「同工程 Output 10 根 / Monitor 只有 7 根」的真因:Monitor 见哨兵就整根不画,而 Output
    // 那侧走「段回读 → 没段就退参数当前值」(tab-master.js 的 renderDist),两侧口径分叉。
    // 新口径:**有参数值就回落到参数值**,没有(NaN)才留哨兵。
    //
    // 原注释那半「(不是 0 —— 0 是合法 pan)」的意思**没有丢**,搬到下面轨4 那两条上了:
    // 0 对 pan 是正中、对 vol 是 0 dB,都是合法值,所以「不知道」不能长得像「填了 0」。
    REQUIRE(csvLL(m, "now_pan3") == scvb::vizPackPan(-25.0));
    REQUIRE(csvLL(m, "now_vol3") == scvb::vizPackFixed(-6.0, scvb::kVizVolDbMin, scvb::kVizVolDbMax));
    // 两样都没有的轨(对端不给参数值 ⇒ 默认 NaN):仍是哨兵,**不是 0**。
    REQUIRE(csvLL(m, "now_pan4") == static_cast<long long>(scvb::kVizPanNone));
    REQUIRE(csvLL(m, "now_vol4") == static_cast<long long>(scvb::kVizPanNone));
    // [SL-361 复审第 1 轮] 未连接轨(轨5:有参数值、不在 connectedMask 里)**仍是哨兵** ——
    // 回落只对已连接轨生效,否则 Monitor 会把 15 条 enabled 轨全画出来(见发布器那处注释)。
    REQUIRE(csvLL(m, "now_pan5") == static_cast<long long>(scvb::kVizPanNone));
    REQUIRE(csvLL(m, "now_vol5") == static_cast<long long>(scvb::kVizPanNone));
    // lead_mask 经**发布器**落段(VIZ-1 验的是手搓快照那条路)。
    REQUIRE(csvLL(m, "lead_mask") == 0x0001);
    // 轨名同理走发布器。
    REQUIRE(scvb::ipctest::peer::csvStr(m, "label1") == "Lead");
    REQUIRE(csvLL(m, "seq") % 2 == 0);
}
