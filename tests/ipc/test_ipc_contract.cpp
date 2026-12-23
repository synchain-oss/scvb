// SPDX-License-Identifier: GPL-3.0-or-later
// test_ipc_contract.cpp —— L1 双进程 IPC 契约测试(T07b / J19,10-validation §2.3 的 IPC-1..20 共 26 条)。
// 父进程(Catch2)经 tests/support/peer_spawn.h 拉起 tests/tools/scvb_ipc_peer 作对端;跨进程用例用真实
// 共享内存 + 真实 pid 探活 + 强杀(Windows TerminateProcess / POSIX SIGKILL),绝不用 InProcess 模拟
// (J19 的价值所在)。纯逻辑用例(布局/覆盖判定/fp_report 打包/内存序/J33 交错/双线程 flags)在本进程内
// 直接驱动生产代码。
//
// [B 线 M12a] 两平台同一份用例:段后端走 ipc/PlatformSegmentBackend.h(Windows = SegmentBackendWin32,
// 与之前同一个类型;macOS = SegmentBackendPosix)。两种后端的段寿命口径不同,用例因此显式写出
// 「谁在吊住段」:
//   · Windows:段随最后一个句柄消失;而 Registry / CtrlPlane 析构时 SegmentHandle 还在 500ms 宽限期里,
//     不 unmap —— 视图泄漏到进程退出,于是**本测试进程摸过的段都被它自己吊到整轮结束**。
//   · POSIX:视图照样留到进程退出,但「离开」(放 flock、最后离开者 shm_unlink)在**后端析构**时补做
//     (SegmentBackendPosix.h「视图没经 unmap 就被丢掉」)。段只活到最后一个后端实例析构。
//   所以凡是「对端崩溃 / 退出之后,段里的状态还要被下一个读到」的用例(崩溃残段、强杀接管、优雅退出
//   后接管、改组重连),都由一个**活到用例结束**的观察方 Registry 吊住段;Windows 上这只是把原来
//   隐式的泄漏写成显式,断言一条不改。没人吊住时 POSIX 下一个创建者会把无主残段清掉重建 —— 那正是
//   产品口径(崩溃之后没人在用的段不该复活),但会让「读到残段」类断言测到一份全新的段。
//
// 真源:masterPlan 10-validation §2.3(IPC-1..20 逐行实数)、ipc-contract v1.5、01-architecture §5、04 §3.2。

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <catch2/catch_test_macros.hpp>

#include "support/exclusive_guard.h"
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "ipc/CtrlPlane.h"
#include "ipc/FeatRing.h"
#include "ipc/PlatformSegmentBackend.h"
#include "ipc/Registry.h"
#include "ipc/SegmentBackendInProcess.h"
#include "ipc_contract_harness.h"
#include "support/peer_spawn.h"
#include "support/test_groups.h"

using scvb::kMaxChannels;
using scvb::kScvbAbi;
using scvb::kScvbMagic;
using scvb::kSlotActive;
using scvb::kSlotFree;
using scvb::u32;
using scvb::u64;
using scvb::ipctest::AudioGeometry;
using scvb::ipctest::fillBlockSamples;
using scvb::ipctest::initAudioHeader;
using scvb::ipctest::ringReadBlock;
using scvb::ipctest::RingReaderState;
using scvb::ipctest::ringWriteBlock;
using scvb::ipctest::RingWriterState;
using scvb::ipctest::TimelineModel;
using scvb::ipctest::peer::csvLL;
using scvb::ipctest::peer::deleteFile;
using scvb::ipctest::peer::killPeer;
using scvb::ipctest::peer::parseCsv;
using scvb::ipctest::peer::PeerGuard;
using scvb::ipctest::peer::peerPid;
using scvb::ipctest::peer::PeerProcess;
using scvb::ipctest::peer::peerRunning;
using scvb::ipctest::peer::pollPeer;
using scvb::ipctest::peer::readFile;
using scvb::ipctest::peer::tempCsvPath;
using scvb::ipctest::peer::waitPeer;
using scvb::testsupport::groupArg;
using scvb::testsupport::TestSegmentBackend;

using namespace scvb;

// [SL-324] 同机独占守卫已抽成四套共用的 `tests/support/exclusive_guard.h`
//(原 [SL-323] 的 ipc 专用版在那里,锁名由 `Local\SCVB-ipc-tests-proc` 改为
// `Local\SCVB-tests-proc`)。本套用到的固定组号(g3/g4/g6/g7/g8)与其余三套的
// 重叠表也搬进了那个头注 —— 一张表只存一份。

namespace
{

// [#31] 本文件的主组 / 第二组。不用 g1 / g2(宿主会话在用,见 support/test_groups.h),也避开本套已有
// 他用的组:g3(IPC-9 的 abi 异常段、VIZ-3)、g5(REGISTRY-PROBE 的「从不创建」组)、g6(REGISTRY-PROBE)、
// g8(IPC-1 / IPC-P)。g7 在本套里只有 VIZ-2 用它的 viz 段,这里用的是 registry / audio 段,互不相干。
constexpr u32 kMainGroup = 4;
constexpr u32 kSecondGroup = 7;

// ---------------------------------------------------------------------------
// 进程 spawn / 等待 / 杀进程 helper
// ---------------------------------------------------------------------------
// [B 线 M12a] 原先这里有一份与 tests/support/peer_spawn.h 等价的本地副本(当时为了不和 IPC-16
// flake 修复那一路抢同一个文件);那一路早已合入,M12a 删掉副本、改用公共头,两平台各一份实现。
// 本文件的对端固定是 scvb_ipc_peer,包一层省掉每个调用点的 exe 名。

PeerProcess spawnPeer(const std::vector<std::string>& args, int* spawnErr)
{
    return scvb::ipctest::peer::spawnPeer(scvb::ipctest::peer::kIpcPeerName, args, spawnErr);
}

u64 csvU64Hex(const std::map<std::string, std::string>& m, const std::string& k)
{
    const auto it = m.find(k);
    return (it == m.end()) ? 0 : std::strtoull(it->second.c_str(), nullptr, 16);
}

struct RingRun
{
    int writerExit = -1;
    int readerExit = -1;
    std::string csv;
};

RingRun runWriterThenReader(const std::vector<std::string>& writerArgs, const std::vector<std::string>& readerArgs)
{
    RingRun out;
    const std::string csv = tempCsvPath();

    PeerGuard writer;
    PeerGuard reader;
    int err = 0;

    // 生产方写完保活(保持段句柄打开),消费方随后 attach(命名段在最后句柄关闭时销毁)。
    std::vector<std::string> wa = writerArgs;
    wa.push_back("--linger-ms=1000");
    writer.pi = spawnPeer(wa, &err);
    REQUIRE(err == 0);

    std::vector<std::string> ra = readerArgs;
    ra.push_back("--out=" + csv);
    reader.pi = spawnPeer(ra, &err);
    REQUIRE(err == 0);

    out.writerExit = waitPeer(writer.pi, 30000);
    out.readerExit = waitPeer(reader.pi, 30000);
    out.csv = readFile(csv);
    deleteFile(csv);
    return out;
}

// 失败信息:两侧退出码 + reader 的整份 CSV(gap_timeout = 等写方超时,gap_readblock = 覆盖判定或读中换代弃块)。
std::string describeRun(const RingRun& run)
{
    return "writerExit=" + std::to_string(run.writerExit) + " readerExit=" + std::to_string(run.readerExit) +
           "\nreader csv:\n" + run.csv;
}

// ---------------------------------------------------------------------------
// 期望哈希(镜像 reader 的读序;seek/负 t0 由 TimelineModel 表达)
// ---------------------------------------------------------------------------
u64 expectedRampHash(const AudioGeometry& g, long long totalFrames, int blocksize, const TimelineModel& model)
{
    u64 hash = 0xcbf29ce484222325ull;
    std::vector<float> block(static_cast<std::size_t>(blocksize) * g.channels);
    long long framesRead = 0;
    long long bi = 0;
    while (framesRead < totalFrames)
    {
        const long long t0 = model.t0Of(bi, blocksize);
        if (t0 < 0)
        {
            ++bi;
            continue;
        }
        const long long remaining = totalFrames - framesRead;
        const int n = static_cast<int>(remaining < blocksize ? remaining : blocksize);
        fillBlockSamples(block.data(), t0, n, g, model.genOf(bi));
        hash = scvb::ipctest::fnv1a64(block.data(), static_cast<std::size_t>(n) * g.channels, hash);
        framesRead += n;
        ++bi;
    }
    return hash;
}

void writeRampInProcess(AudioRingHeader* hdr, const AudioGeometry& g, long long totalFrames, int blocksize,
                        TimelineModel model = {})
{
    RingWriterState st;
    std::vector<float> buf(static_cast<std::size_t>(blocksize) * g.channels);
    long long framesWritten = 0;
    long long bi = 0;
    while (framesWritten < totalFrames)
    {
        const long long t0 = model.t0Of(bi, blocksize);
        if (t0 < 0)
        {
            ++bi;
            continue;
        }
        const long long remaining = totalFrames - framesWritten;
        const int n = static_cast<int>(remaining < blocksize ? remaining : blocksize);
        fillBlockSamples(buf.data(), t0, n, g, model.genOf(bi));
        ringWriteBlock(hdr, g, t0, n, buf.data(), st);
        framesWritten += n;
        ++bi;
    }
}

u64 readRampInProcess(const AudioRingHeader* hdr, const AudioGeometry& g, long long totalFrames, int blocksize,
                      u64& gapCount)
{
    RingReaderState st;
    std::vector<float> buf(static_cast<std::size_t>(blocksize) * g.channels);
    u64 hash = 0xcbf29ce484222325ull;
    long long framesRead = 0;
    long long t0 = 0;
    while (framesRead < totalFrames)
    {
        const long long remaining = totalFrames - framesRead;
        const int n = static_cast<int>(remaining < blocksize ? remaining : blocksize);
        ringReadBlock(hdr, g, t0, n, buf.data(), st);
        hash = scvb::ipctest::fnv1a64(buf.data(), static_cast<std::size_t>(n) * g.channels, hash);
        framesRead += n;
        t0 += n;
    }
    gapCount = st.gapCount;
    return hash;
}

// 在栈上零初始化一个 FeatHeader(与共享内存内核零初始化同法;原子零值合法)。
struct FeatHeaderBox
{
    alignas(scvb::FeatHeader) unsigned char buf[sizeof(scvb::FeatHeader)]{};
    scvb::FeatHeader* hdr;
    FeatHeaderBox() : hdr(reinterpret_cast<scvb::FeatHeader*>(buf)) {}
};

void initFeatHeader(scvb::FeatHeader* h)
{
    // PR#42 起 FeatRing::bind / FeatPuller::bind 校验 magic/abi(不符拒绑);in-process 构造须显式置位。
    h->magic.store(kScvbMagic, std::memory_order_relaxed);
    h->abi.store(kScvbAbi, std::memory_order_relaxed);
    h->hop_ms = scvb::kFeatHopMs;
    h->capacity_hops = scvb::kFeatCapacityHops;
    h->base_hop.store(0, std::memory_order_relaxed);
    h->write_hop.store(0, std::memory_order_relaxed);
}

// 强制把某组 registry 段清零到「magic=SCVB / abi=1 / generation=1 / 全槽空闲」。
// 段可能被此前测试的 SegmentHandle 宽限期保活(状态累积),本 helper 让每个 registry 用例互不串扰。
void resetRegistry(TestSegmentBackend& backend, u32 group)
{
    scvb::SegmentView v;
    if (backend.createOrOpen(scvb::segmentRegistryName(group), scvb::kRegistrySegmentSize, v) != scvb::InitResult::kOk)
    {
        return;
    }
    std::memset(v.base, 0, v.size);
    auto* h = static_cast<scvb::RegistryHeader*>(v.base);
    h->magic.store(kScvbMagic, std::memory_order_release);
    h->abi.store(kScvbAbi, std::memory_order_release);
    h->generation.store(1, std::memory_order_release);
    backend.unmap(v);
}

} // namespace

// ===========================================================================
// IPC-1 布局冻结 + 段名参数化
// ===========================================================================
TEST_CASE("IPC-1 布局冻结 + 段名参数化", "[ipc][contract]")
{
    static_assert(std::atomic<u32>::is_always_lock_free);
    static_assert(std::atomic<u64>::is_always_lock_free);
    static_assert(decltype(scvb::CtrlRecord::value)::is_always_lock_free);
    static_assert(decltype(scvb::InputSlot::flags)::is_always_lock_free);
    static_assert(sizeof(scvb::CtrlRecord) == 24);
    static_assert(offsetof(scvb::CtrlRecord, value) == 16);
    static_assert(sizeof(scvb::AudioRingHeader) == 40);
    static_assert(offsetof(scvb::AudioRingHeader, channels) == 16);

    REQUIRE(scvb::ipctest::segmentNamesAreParametric());
    REQUIRE(scvb::segmentLogicalName(1, scvb::SegmentKind::kRegistry) == L"SynchainSCVB.v1.g1.registry");
    REQUIRE(scvb::segmentLogicalName(8, scvb::SegmentKind::kAudio, 15) == L"SynchainSCVB.v1.g8.audio.ch15");
    REQUIRE(scvb::segmentLogicalName(8, scvb::SegmentKind::kFeat, 15) == L"SynchainSCVB.v1.g8.feat.ch15");
    REQUIRE(scvb::segmentLogicalName(8, scvb::SegmentKind::kCtrl) == L"SynchainSCVB.v1.g8.ctrl");

    // 跨进程:主组与 g8 的 registry 是两段独立共享内存(各自 claim 成功,段名跨进程同构解析)。
    PeerGuard pa;
    PeerGuard pb;
    int err = 0;
    pa.pi = spawnPeer({"--role=claimer", groupArg(kMainGroup), "--ch=1"}, &err);
    REQUIRE(err == 0);
    pb.pi = spawnPeer({"--role=claimer", "--group=8", "--ch=15"}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(pa.pi, 15000) == 0);
    REQUIRE(waitPeer(pb.pi, 15000) == 0);
}

// ===========================================================================
// [#31] 测试不碰宿主会话在用的 g1 / g2
// ===========================================================================
TEST_CASE("Tests refuse to open g1/g2 segments for writing", "[ipc][test-groups]")
{
    // 两侧都必须在碰到段**之前**拒绝:本用例自己跑的时候,机器上可能正开着用 g1 的宿主。
    TestSegmentBackend backend;
    for (u32 g = 1; g < scvb::testsupport::kFirstTestGroup; ++g)
    {
        scvb::SegmentView view;
        // 用 REQUIRE 且先验不建段的 openExisting:守卫若失效,必须在走到 resetRegistry(整段清零)之前中止。
        REQUIRE_THROWS_AS(backend.openExisting(scvb::segmentRegistryName(g), view), std::logic_error);
        REQUIRE_THROWS_AS(backend.createOrOpen(scvb::segmentRegistryName(g), scvb::kRegistrySegmentSize, view),
                          std::logic_error);
        REQUIRE_THROWS_AS(resetRegistry(backend, g), std::logic_error);
        CHECK(view.base == nullptr);

        // 角色名是假的:守卫若失效,对端走到「未知角色」退出,仍然不碰段,只是退出码不同。
        PeerGuard p;
        int err = 0;
        p.pi = spawnPeer({"--role=none", groupArg(g)}, &err);
        REQUIRE(err == 0);
        CHECK(waitPeer(p.pi, 15000) == scvb::testsupport::kPeerReservedGroupExit);
    }

    // 漏传 --group 不许静默落到默认组。
    PeerGuard p;
    int err = 0;
    p.pi = spawnPeer({"--role=none"}, &err);
    REQUIRE(err == 0);
    CHECK(waitPeer(p.pi, 15000) == scvb::testsupport::kPeerReservedGroupExit);
}

// ===========================================================================
// IPC-2 单进程 SPSC 时间线寻址(不同块长逐样本一致)
// ===========================================================================
TEST_CASE("IPC-2 单进程 SPSC 时间线寻址(多块长逐样本一致)", "[ipc][contract]")
{
    AudioGeometry g;
    g.sampleRate = 48000;
    g.ringFrames = scvb::kDefaultRingFrames;
    g.channels = 1;

    TestSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.createOrOpen(scvb::segmentAudioName(kMainGroup, 1), scvb::ipctest::audioSegmentBytes(g.ringFrames),
                                 view) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::AudioRingHeader*>(view.base);
    REQUIRE(backend.initHeader(
                view, &hdr->magic, &hdr->abi, nullptr, sizeof(scvb::AudioRingHeader), [&] { initAudioHeader(hdr, g); },
                true) == scvb::InitResult::kOk);

    const long long totalFrames = 100000;
    writeRampInProcess(hdr, g, totalFrames, 480);

    const int blocksizes[] = {61, 127, 480, 513};
    const u64 expect = expectedRampHash(g, totalFrames, 480, TimelineModel{});
    for (const int bs : blocksizes)
    {
        u64 gap = 0;
        const u64 got = readRampInProcess(hdr, g, totalFrames, bs, gap);
        INFO("blocksize=" << bs);
        REQUIRE(gap == 0);
        REQUIRE(got == expect);
    }

    // 显式解映射:裸 SegmentView 析构不 unmap(退回「进程退出统一回收」),会把主组的 audio.ch1
    // 保活到整个测试进程结束。若不 unmap,后续 IPC-19 stereo / IPC-20a(主组)的 peer writer
    // 会 attach 到这段带陈旧 geometry(channels/write_head)的残留段,而并发 reader 可能在覆盖式
    // 重置完成前读到陈旧 channels → 哈希断言偶发漂移(CI flaky:1489/1515)。
    backend.unmap(view);
}

// ===========================================================================
// IPC-3 双进程音频环 10 万块(跨进程,逐样本一致,gapCount==0)
// ===========================================================================
TEST_CASE("IPC-3 双进程音频环 10 万块逐样本一致且 gapCount==0", "[ipc][contract]")
{
    // 10 万块 × 4 帧 = 40 万帧 < 默认环 524288 帧 → 不套圈,读方确定性追平。
    const long long blocks = 100000;
    const int bs = 4;
    std::vector<std::string> w{"--role=writer", groupArg(kMainGroup), "--ch=2", "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> r{"--role=reader", groupArg(kMainGroup), "--ch=2", "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs)};

    const RingRun run = runWriterThenReader(w, r);
    INFO(describeRun(run));
    REQUIRE(run.readerExit == 0);
    const auto m = parseCsv(run.csv);
    REQUIRE(csvLL(m, "gap_count") == 0);
    REQUIRE(csvLL(m, "blocks") == blocks);

    AudioGeometry g;
    g.channels = 1;
    g.ringFrames = scvb::kDefaultRingFrames;
    REQUIRE(csvU64Hex(m, "hash") == expectedRampHash(g, blocks * bs, bs, TimelineModel{}));
}

// ===========================================================================
// IPC-4 epoch 跳变:绝不读跨代样本
// ===========================================================================
TEST_CASE("IPC-4 epoch 跳变绝不读跨代样本", "[ipc][contract]")
{
    TimelineModel model;
    model.startT0 = 0;
    model.seekAt = 100;
    model.seekTo = 400000; // 新 t0(跳跃后最终 write_head = 400000 + 100*64 < 524288,不套圈)

    const long long blocks = 200;
    const int bs = 64;
    AudioGeometry g;
    g.channels = 1;
    g.ringFrames = scvb::kDefaultRingFrames;

    // 换代由握手放行:写方停在第 seekAt 块之前,读方读完第 1 代的全部块才放它走。两边放任并跑时,
    // 换代可能落在读方拷贝某一块的中途,那一块按设计弃掉并计 gap(读中换代,由 IPC-5 钉住),本用例就偶发红。
    // 读方仍须亲眼看到换代:epoch_changes 必须是 1(若改成等写方全部写完再读,它会是 0)。
    const std::string seekGate = tempCsvPath() + ".seek";
    deleteFile(seekGate);

    std::vector<std::string> w{"--role=writer",
                               groupArg(kMainGroup),
                               "--ch=3",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs),
                               "--seek-at=" + std::to_string(model.seekAt),
                               "--seek-to=" + std::to_string(model.seekTo),
                               "--seek-gate=" + seekGate};
    std::vector<std::string> r{"--role=reader",
                               groupArg(kMainGroup),
                               "--ch=3",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs),
                               "--seek-at=" + std::to_string(model.seekAt),
                               "--seek-to=" + std::to_string(model.seekTo),
                               "--seek-gate=" + seekGate};

    const RingRun run = runWriterThenReader(w, r);
    deleteFile(seekGate);
    INFO(describeRun(run));
    REQUIRE(run.writerExit == 0); // 6 = 没等到读方的放行
    REQUIRE(run.readerExit == 0);
    const auto m = parseCsv(run.csv);
    REQUIRE(csvLL(m, "gap_count") == 0);
    REQUIRE(csvLL(m, "epoch_changes") == 1);
    REQUIRE(csvU64Hex(m, "hash") == expectedRampHash(g, blocks * bs, bs, model));
}

// ===========================================================================
// IPC-5 覆盖判定三边界(落后 / 超环距 / 读中换代)→ gapCount+1 且静音
// ===========================================================================
TEST_CASE("IPC-5 覆盖判定三边界各自 gapCount+1 且静音", "[ipc][contract]")
{
    AudioGeometry g;
    g.sampleRate = 48000;
    g.ringFrames = 64;
    g.channels = 1;

    TestSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.createOrOpen(scvb::segmentAudioName(kMainGroup, 4), scvb::ipctest::audioSegmentBytes(g.ringFrames),
                                 view) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::AudioRingHeader*>(view.base);
    REQUIRE(backend.initHeader(
                view, &hdr->magic, &hdr->abi, nullptr, sizeof(scvb::AudioRingHeader), [&] { initAudioHeader(hdr, g); },
                true) == scvb::InitResult::kOk);

    // 环里放非零数据、输出缓冲先填哨兵:两者都是 0 时,「该块静音」不靠清零也会成立。
    for (u32 i = 0; i < g.ringFrames; ++i)
    {
        scvb::ipctest::ringData(hdr)[i] = 0.5f;
    }

    SECTION("write_head 落后")
    {
        hdr->write_head_samples.store(4, std::memory_order_release); // w=4 < t0+n=8 → 未覆盖
        hdr->epoch.store(0, std::memory_order_release);
        RingReaderState st;
        std::vector<float> out(8, 0.25f);
        REQUIRE(ringReadBlock(hdr, g, 0, 8, out.data(), st) == 1);
        REQUIRE(st.gapCount == 1);
        for (const float v : out)
        {
            REQUIRE(v == 0.0f);
        }
    }

    SECTION("超环距(w - t0 > ring_frames)")
    {
        hdr->write_head_samples.store(128, std::memory_order_release);
        hdr->epoch.store(0, std::memory_order_release);
        RingReaderState st;
        std::vector<float> out(8, 0.25f);
        REQUIRE(ringReadBlock(hdr, g, 0, 8, out.data(), st) == 1);
        REQUIRE(st.gapCount == 1);
        for (const float v : out)
        {
            REQUIRE(v == 0.0f);
        }
    }

    SECTION("读中换代(e2 != e1)")
    {
        hdr->write_head_samples.store(8, std::memory_order_release);
        hdr->epoch.store(1, std::memory_order_release);
        RingReaderState st;
        std::vector<float> out(8, 0.25f);
        const u32 gap =
            ringReadBlock(hdr, g, 0, 8, out.data(), st, [&] { hdr->epoch.store(2, std::memory_order_release); });
        REQUIRE(gap == 1);
        REQUIRE(st.gapCount == 1);
        for (const float v : out)
        {
            REQUIRE(v == 0.0f);
        }
    }

    backend.unmap(view); // in-process 裸 SegmentView 不自动 unmap,显式释放避免段陈旧保活
}

// ===========================================================================
// IPC-5b 读后 write_head 复查(套圈弃块,无撕裂样本)
// ===========================================================================
TEST_CASE("IPC-5b 读后 write_head 复查套圈弃块", "[ipc][contract]")
{
    AudioGeometry g;
    g.ringFrames = 64;
    g.channels = 1;

    TestSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.createOrOpen(scvb::segmentAudioName(kMainGroup, 5), scvb::ipctest::audioSegmentBytes(g.ringFrames),
                                 view) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::AudioRingHeader*>(view.base);
    REQUIRE(backend.initHeader(
                view, &hdr->magic, &hdr->abi, nullptr, sizeof(scvb::AudioRingHeader), [&] { initAudioHeader(hdr, g); },
                true) == scvb::InitResult::kOk);

    // 环里放非零数据、输出缓冲先填哨兵:两者都是 0 时,「该块静音」不靠清零也会成立。
    for (u32 i = 0; i < g.ringFrames; ++i)
    {
        scvb::ipctest::ringData(hdr)[i] = 0.5f;
    }

    hdr->write_head_samples.store(8, std::memory_order_release);
    hdr->epoch.store(0, std::memory_order_release);
    RingReaderState st;
    std::vector<float> out(8, 0.25f);
    const u32 gap = ringReadBlock(hdr, g, 0, 8, out.data(), st,
                                  [&] { hdr->write_head_samples.store(80, std::memory_order_release); });
    REQUIRE(gap == 1);
    REQUIRE(st.gapCount == 1);
    for (const float v : out)
    {
        REQUIRE(v == 0.0f);
    }

    backend.unmap(view); // in-process 裸 SegmentView 不自动 unmap,显式释放避免段陈旧保活
}

// ===========================================================================
// IPC-5c 负 playhead 不越界不写环,gapCount 不增
// ===========================================================================
TEST_CASE("IPC-5c 负 playhead 跨零点尾段写入且 gapCount 不增", "[ipc][contract]")
{
    // 负 playhead 语义(01 §5.1 步骤 2):t0<0 时不整块写环、不越界;跨零点块只写 [0, t0+n) 尾段。
    // in-process 直接驱动 harness 环写读;环 256 帧,容纳尾段 [0,32) + 正常块 [32,96) 不套圈。
    AudioGeometry g;
    g.sampleRate = 48000;
    g.ringFrames = 256;
    g.channels = 1;

    TestSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.createOrOpen(scvb::segmentAudioName(kMainGroup, 6), scvb::ipctest::audioSegmentBytes(g.ringFrames),
                                 view) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::AudioRingHeader*>(view.base);
    REQUIRE(backend.initHeader(
                view, &hdr->magic, &hdr->abi, nullptr, sizeof(scvb::AudioRingHeader), [&] { initAudioHeader(hdr, g); },
                true) == scvb::InitResult::kOk);

    // 跨零点块:t0=-32,n=64 → 只写 [0,32) 尾段,write_head=32,不越界。
    RingWriterState wst;
    std::vector<float> tail(32);
    fillBlockSamples(tail.data(), 0, 32, g, 1);
    ringWriteBlock(hdr, g, 0, 32, tail.data(), wst);
    REQUIRE(hdr->write_head_samples.load() == 32); // 只写尾段

    // 后续正常块 [32,96)。
    std::vector<float> nxt(64);
    fillBlockSamples(nxt.data(), 32, 64, g, 1);
    ringWriteBlock(hdr, g, 32, 64, nxt.data(), wst);

    // 读方:负区间不读(Output 直通,§5.2),从 t0=0 起读,gapCount==0。
    RingReaderState rst;
    std::vector<float> out(96);
    REQUIRE(ringReadBlock(hdr, g, 0, 32, out.data(), rst) == 0);
    REQUIRE(ringReadBlock(hdr, g, 32, 64, out.data() + 32, rst) == 0);
    REQUIRE(rst.gapCount == 0);

    backend.unmap(view); // in-process 裸 SegmentView 不自动 unmap,显式释放避免段陈旧保活
}

// ===========================================================================
// IPC-6 崩溃残段:reader 判陈旧 + 新 writer 双阈值接管
// ===========================================================================
TEST_CASE("IPC-6 崩溃残段 reader 判陈旧 + 新 writer 双阈值接管", "[ipc][contract]")
{
    PeerGuard holder;
    int err = 0;
    holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=7"}, &err);
    REQUIRE(err == 0);

    // [B 线 M12a] 观察方活到用例结束、吊住 registry 段 —— 「崩溃残段」的前提是崩溃那一刻**还有别人**
    // 持着段(真实场景:Input 崩溃时 Output 仍在)。Windows 上原先这一块在作用域末尾析构,靠宽限期泄漏的
    // 视图隐式吊住;POSIX 上后端析构即离开,holder 被杀后段无主,下一个 open() 会清掉重建 ——
    // 下面那几条读到的就成了一份全新的段(hb=0、槽空闲),断言测不到残段。
    TestSegmentBackend keepBackend;
    scvb::Registry keepReg(keepBackend, kMainGroup);
    REQUIRE(keepReg.open() == scvb::Registry::ClaimResult::kClaimed);
    {
        auto* slot = keepReg.inputSlot(7);
        REQUIRE(slot != nullptr);
        for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(slot->state.load() == kSlotActive);
    }

    const u32 holderPid = peerPid(holder.pi);
    killPeer(holder.pi); // 强杀并收走(POSIX:收走之前对端是僵尸,isProcessAlive 仍会判活)

    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* slot = reg.inputSlot(7);
    REQUIRE(slot != nullptr);
    const u64 hb = slot->heartbeat_ms.load();

    REQUIRE_FALSE(scvb::isProcessAlive(holderPid));
    REQUIRE(scvb::isStaleDisplay(hb, hb + 2100));
    REQUIRE(reg.claimInput(7, 9001, 48000, 512, hb + 4900) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(reg.claimInput(7, 9001, 48000, 512, hb + 5100) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(slot->pid == 9001);
    REQUIRE(slot->state.load() == kSlotActive);
}

// ===========================================================================
// IPC-7 段初始化竞态(15 claimer)
// ===========================================================================
TEST_CASE("IPC-7 段初始化竞态 15 claimer", "[ipc][contract]")
{
    SECTION("15 个 claimer 抢 15 个 distinct channel(取满 slot,段自洽)")
    {
        std::vector<PeerGuard> guards(15);
        int err = 0;
        for (int ch = 1; ch <= 15; ++ch)
        {
            guards[static_cast<std::size_t>(ch - 1)].pi =
                spawnPeer({"--role=claimer", groupArg(kMainGroup), "--ch=" + std::to_string(ch)}, &err);
            REQUIRE(err == 0);
        }
        int claimed = 0;
        for (int ch = 1; ch <= 15; ++ch)
        {
            const int c = waitPeer(guards[static_cast<std::size_t>(ch - 1)].pi, 15000);
            if (c == 0)
            {
                ++claimed;
            }
        }
        REQUIRE(claimed == 15);

        TestSegmentBackend backend;
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.header()->magic.load() == kScvbMagic);
        REQUIRE(reg.header()->abi.load() == kScvbAbi);
        for (int ch = 1; ch <= 15; ++ch)
        {
            REQUIRE(reg.inputSlot(static_cast<u32>(ch))->state.load() == kSlotFree);
        }
    }

    SECTION("15 个 claimer 抢同一 channel → 恰好 1 个成功")
    {
        // 用 holder 持住 slot(claim 后不立即释放),15 个同时抢同号 → CAS 恰好 1 个胜者。
        //
        // [B 线 M12a] 胜者持槽到**其余 14 个都已报告结果**才释放:释放时机由本用例显式给(--release-file,
        // 下面创建这个文件即「放」),不再由墙钟给。旧写法是 --hold-ms=1500 —— 胜者持槽 1.5–1.75s 后自己
        // 退出、~Registry 把槽放回 Free;负载下只要有一个竞争者比胜者晚起 1.5s 以上,它就**合法地**认领到
        // 已经放回的槽,claimed == 2(M04 #366 在本机重负载下撞到过,手工把起进程拖慢复刻 1/8)。那是用例的
        // 时间窗被拉穿,不是 CAS 排他失效;握手之后,竞争者晚到多久都只会撞上一个仍被持着的槽。
        // 断言一条没改:恰好 1 个 0(胜者)、14 个 2(冲突)。
        const std::string releaseFile = tempCsvPath() + ".release";
        deleteFile(releaseFile);
        std::vector<PeerGuard> guards(15);
        int err = 0;
        for (int i = 0; i < 15; ++i)
        {
            guards[static_cast<std::size_t>(i)].pi = spawnPeer(
                {"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=1", "--release-file=" + releaseFile},
                &err);
            REQUIRE(err == 0);
        }

        // 收齐 14 份结果再放。胜者收到释放信号之前不会退出,所以这里最多收到 14 份;30s 只防挂死 ——
        // 到点没收齐也照样放、照样往下数,由计数断言判红(比如出现两个胜者:两个都在等信号,永远只收到 13 份)。
        constexpr int kPending = -1000;
        std::vector<int> codes(15, kPending);
        int reported = 0;
        const auto collectDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (reported < 14 && std::chrono::steady_clock::now() < collectDeadline)
        {
            for (std::size_t i = 0; i < guards.size(); ++i)
            {
                if (codes[i] == kPending && pollPeer(guards[i].pi, &codes[i]))
                {
                    ++reported;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const int reportedBeforeRelease = reported;
        {
            std::ofstream releaseSignal(releaseFile, std::ios::binary);
            releaseSignal << "release\n";
        }
        for (std::size_t i = 0; i < guards.size(); ++i)
        {
            if (codes[i] == kPending)
            {
                codes[i] = waitPeer(guards[i].pi, 15000);
            }
        }
        deleteFile(releaseFile);

        int claimed = 0;
        int conflict = 0;
        for (const int c : codes)
        {
            if (c == 0)
            {
                ++claimed;
            }
            else if (c == 2)
            {
                ++conflict;
            }
        }
        INFO("results reported before the release signal: " << reportedBeforeRelease);
        REQUIRE(claimed == 1);
        REQUIRE(conflict == 14);
    }
}

// ===========================================================================
// IPC-8 半初始化残段覆盖式重初始化(跨进程)
// ===========================================================================
TEST_CASE("IPC-8 半初始化残段覆盖式重初始化", "[ipc][contract]")
{
    TestSegmentBackend backend;
    // 先正常打开(创建者路径 generation=1 或既有段),再把 magic 清零模拟「创建者死于 re-init」,
    // 但段仍被 reg1 保活(不 unmaps → 段不销毁)。新 owner 覆盖式重初始化 generation +1。
    scvb::Registry reg1(backend, kMainGroup);
    REQUIRE(reg1.open() == scvb::Registry::ClaimResult::kClaimed);
    const u32 genBefore = reg1.generation();
    reg1.header()->magic.store(0, std::memory_order_release); // 半初始化残段

    scvb::Registry reg2(backend, kMainGroup);
    REQUIRE(reg2.open() == scvb::Registry::ClaimResult::kClaimed); // owner 自旋 500ms 后覆盖式重初始化
    REQUIRE(reg2.header()->magic.load() == kScvbMagic);
    REQUIRE(reg2.header()->abi.load() == kScvbAbi);
    REQUIRE(reg2.generation() == genBefore + 1); // generation +1
}

// ===========================================================================
// IPC-9 ABI 不符(跨进程)
// ===========================================================================
TEST_CASE("IPC-9 ABI 不符拒连不崩溃", "[ipc][contract]")
{
    // 用独立 group=3 承载 abi 异常段,避免污染主组(其余测试共享)。
    TestSegmentBackend backend;
    scvb::SegmentView view;
    const std::wstring name = scvb::segmentRegistryName(3);
    REQUIRE(backend.createOrOpen(name, scvb::kRegistrySegmentSize, view) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::RegistryHeader*>(view.base);
    hdr->magic.store(kScvbMagic, std::memory_order_release);
    hdr->abi.store(2, std::memory_order_release);
    // 保持 view 打开(段在 claimer 打开期间必须存活),claim 结束后再解映射。
    PeerGuard p;
    int err = 0;
    p.pi = spawnPeer({"--role=claimer", "--group=3", "--ch=1"}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(p.pi, 15000) == 4);
    backend.unmap(view); // 释放本进程持有的 abi=2 段视图
}

// ===========================================================================
// IPC-10 采样率不符
// ===========================================================================
TEST_CASE("IPC-10 采样率不符该轨禁用不重采样", "[ipc][contract]")
{
    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.claimInput(8, 1001, 44100, 512, scvb::steadyNowMs()) == scvb::Registry::ClaimResult::kClaimed);
    const u32 outputSr = 48000;
    REQUIRE(reg.inputSlot(8)->sample_rate == 44100);
    REQUIRE(reg.inputSlot(8)->sample_rate != outputSr);
    reg.releaseInput(8, 1001);
}

// ===========================================================================
// IPC-11a 第二 Output 优雅退出后 ≤3s 接管
// ===========================================================================
TEST_CASE("IPC-11a 第二 Output 优雅退出后接管", "[ipc][contract]")
{
    PeerGuard first;
    int err = 0;
    first.pi = spawnPeer({"--role=holder", "--kind=output", groupArg(kMainGroup), "--hold-ms=300"}, &err);
    REQUIRE(err == 0);
    // [B 线 M12a] 观察方活到用例结束、吊住段(理由见文件头注):接管断言要测的是「第一个 Output 优雅退出时
    // 把槽放回了」,而不是「段没了、重建出一份空的」。Windows 上原先靠作用域内 Registry 的宽限期泄漏隐式吊住。
    TestSegmentBackend keepBackend;
    scvb::Registry keepReg(keepBackend, kMainGroup);
    REQUIRE(keepReg.open() == scvb::Registry::ClaimResult::kClaimed);
    for (int i = 0; i < 200 && keepReg.outputSlot()->state.load() != kSlotActive; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(keepReg.outputSlot()->state.load() == kSlotActive);
    REQUIRE(waitPeer(first.pi, 15000) == 0);

    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.claimOutput(2002, scvb::steadyNowMs()) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.outputSlot()->pid == 2002);
}

// ===========================================================================
// IPC-11b 第二 Output 强杀后 ≥5s 才可接管
// ===========================================================================
TEST_CASE("IPC-11b 第二 Output 强杀路径 ≥5s 才可接管", "[ipc][contract]")
{
    PeerGuard first;
    int err = 0;
    first.pi = spawnPeer({"--role=holder", "--kind=output", groupArg(kMainGroup)}, &err);
    REQUIRE(err == 0);
    // [B 线 M12a] 观察方活到用例结束、吊住段(理由同 IPC-6):强杀之后槽里那份「活跃 + 死 pid + 旧心跳」
    // 就是要测的残段。没人吊住时 POSIX 上它随 holder 一起变成无主段,下一个 open() 清掉重建,
    // hb 读到 0、hb+4900 的认领直接成功,`kConflict` 那条就红了(测到的是一份新段,不是残段)。
    TestSegmentBackend keepBackend;
    scvb::Registry keepReg(keepBackend, kMainGroup);
    REQUIRE(keepReg.open() == scvb::Registry::ClaimResult::kClaimed);
    for (int i = 0; i < 200 && keepReg.outputSlot()->state.load() != kSlotActive; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(keepReg.outputSlot()->state.load() == kSlotActive);
    const u32 pid = peerPid(first.pi);
    killPeer(first.pi); // 强杀并收走(POSIX:收走之前对端是僵尸,isProcessAlive 仍会判活)

    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    const u64 hb = reg.outputSlot()->heartbeat_ms.load();
    REQUIRE_FALSE(scvb::isProcessAlive(pid));
    REQUIRE(reg.claimOutput(2002, hb + 4900) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(reg.claimOutput(2002, hb + 5100) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.outputSlot()->pid == 2002);
}

// ===========================================================================
// IPC-12a 心跳显示陈旧边界(1900 新鲜 / 2100 陈旧,不授权接管)
// ===========================================================================
TEST_CASE("IPC-12a 心跳显示陈旧边界不授权接管", "[ipc][contract]")
{
    PeerGuard holder;
    int err = 0;
    holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=9"}, &err);
    REQUIRE(err == 0);
    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* slot = reg.inputSlot(9);
    for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const u64 hb = slot->heartbeat_ms.load();

    REQUIRE_FALSE(scvb::isStaleDisplay(hb, hb + 1900));
    REQUIRE(scvb::isStaleDisplay(hb, hb + 2100));
    REQUIRE(reg.claimInput(9, 9002, 48000, 512, hb + 2100) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(slot->pid != 9002);
    killPeer(holder.pi);
}

// ===========================================================================
// IPC-12b 心跳接管四格
// ===========================================================================
TEST_CASE("IPC-12b 心跳接管四格(J10 双条件)", "[ipc][contract]")
{
    SECTION("4900ms × pid 存活 → 不接管")
    {
        TestSegmentBackend backend;
        resetRegistry(backend, kMainGroup);
        PeerGuard holder;
        int err = 0;
        holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=10"}, &err);
        REQUIRE(err == 0);
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        auto* slot = reg.inputSlot(10);
        for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const u64 hb = slot->heartbeat_ms.load();
        REQUIRE(reg.claimInput(10, 9003, 48000, 512, hb + 4900) == scvb::Registry::ClaimResult::kConflict);
        killPeer(holder.pi);
    }
    SECTION("4900ms × pid 已死 → 不接管(未过时限)")
    {
        TestSegmentBackend backend;
        resetRegistry(backend, kMainGroup);
        PeerGuard holder;
        int err = 0;
        holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=10"}, &err);
        REQUIRE(err == 0);
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        auto* slot = reg.inputSlot(10);
        for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const u64 hb = slot->heartbeat_ms.load();
        killPeer(holder.pi);
        REQUIRE(reg.claimInput(10, 9004, 48000, 512, hb + 4900) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(slot->pid != 9004);
    }
    SECTION("5100ms × pid 存活 → 不接管(假死保护)")
    {
        TestSegmentBackend backend;
        resetRegistry(backend, kMainGroup);
        PeerGuard holder;
        int err = 0;
        holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=10"}, &err);
        REQUIRE(err == 0);
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        auto* slot = reg.inputSlot(10);
        for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const u64 hb = slot->heartbeat_ms.load();
        REQUIRE(reg.claimInput(10, 9005, 48000, 512, hb + 5100) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(slot->pid != 9005);
        killPeer(holder.pi);
    }
    SECTION("5100ms × pid 已死 → CAS 接管唯一胜者")
    {
        TestSegmentBackend backend;
        resetRegistry(backend, kMainGroup);
        PeerGuard holder;
        int err = 0;
        holder.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=10"}, &err);
        REQUIRE(err == 0);
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        auto* slot = reg.inputSlot(10);
        for (int i = 0; i < 200 && slot->state.load() != kSlotActive; ++i)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        const u64 hb = slot->heartbeat_ms.load();
        killPeer(holder.pi);
        REQUIRE(reg.claimInput(10, 9006, 48000, 512, hb + 5100) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(slot->pid == 9006);
        REQUIRE(slot->state.load() == kSlotActive);
    }
}

// ===========================================================================
// IPC-13 ctrl 命令环满环丢最旧(跨进程)
// ===========================================================================
TEST_CASE("IPC-13 ctrl 命令环满环丢最旧", "[ipc][contract]")
{
    PeerGuard pw;
    PeerGuard pr;
    int err = 0;
    pw.pi = spawnPeer({"--role=ctrl-writer", groupArg(kMainGroup), "--ch=3", "--enqueue-count=17", "--value-base=0",
                       "--linger-ms=1000"},
                      &err);
    REQUIRE(err == 0);
    const std::string csv = tempCsvPath();
    pr.pi = spawnPeer({"--role=ctrl-reader", groupArg(kMainGroup), "--ch=3", "--out=" + csv}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(pw.pi, 15000) == 0);
    REQUIRE(waitPeer(pr.pi, 15000) == 0);
    const auto m = parseCsv(readFile(csv));
    deleteFile(csv);

    REQUIRE(csvLL(m, "count") == scvb::kCtrlRingCapacity); // 容量 16
    REQUIRE(csvLL(m, "last_value") == 16); // 最旧(value 0)被丢,读到 1..16
    REQUIRE(csvLL(m, "overflow") == 1); // 17 条 → 溢出 1 次
}

// ===========================================================================
// IPC-13b fp_report 打包往返 + value 宽度
// ===========================================================================
TEST_CASE("IPC-13b fp_report 打包往返 + value 宽度 u64", "[ipc][contract]")
{
    static_assert(sizeof(scvb::CtrlRecord::value) == 8);
    static_assert(std::is_same_v<decltype(scvb::CtrlRecord::value), std::atomic<u64>>);

    const u32 tiles[] = {0, 1, 0xFFFE, 0xFFFF};
    const u64 hashes[] = {0, 1, 0xFFFFFFFFFFFFull, 0x123456789ABCull, 0xFFFFFFFFFFFFFFFFull};
    for (const u32 tile : tiles)
    {
        for (const u64 hash : hashes)
        {
            const u64 v = scvb::packFpReport(tile, hash);
            REQUIRE(scvb::unpackFpReportTileIdx(v) == tile);
            REQUIRE(scvb::unpackFpReportHash(v) == (hash & 0xFFFFFFFFFFFFull));
        }
    }
    REQUIRE(scvb::unpackFpReportTileIdx(scvb::packFpReport(0x12, 0x0001FFFFFFFFFFFFull)) == 0x12);
    REQUIRE(scvb::unpackFpReportTileIdx(scvb::packFpReport(0x10000, 0xAB)) == 0xFFFF);
}

// ===========================================================================
// IPC-14 特征环 run 协议(J33 base 先 / write 后 + 读方 w 单调性 + 受限追赶 + 停顿中切 run)
// ===========================================================================
TEST_CASE("IPC-14 特征环 run 协议", "[ipc][contract]")
{
    SECTION("J33 base_hop 先 store 后 write_hop(交错注入)")
    {
        FeatHeaderBox box;
        initFeatHeader(box.hdr);
        std::vector<scvb::FeatFrame> ring(scvb::kFeatCapacityHops);

        scvb::FeatRing feat;
        feat.bind(box.hdr, ring.data(), static_cast<u32>(ring.size()));
        feat.prepare(48000.0, 1, 512);
        feat.setCapturing(true);

        feat.startRun(0);
        std::vector<float> plane(512, 0.0f);
        const float* ptr = plane.data();
        for (int i = 0; i < 10; ++i)
        {
            feat.processBlock(&ptr, 512);
        }
        const u64 oldWrite = box.hdr->write_hop.load();

        bool sawNewBase = false;
        bool sawOldWrite = false;
        feat.startRun(10000LL * feat.hopSize(), [&] {
            sawNewBase = (box.hdr->base_hop.load() == 10000);
            sawOldWrite = (box.hdr->write_hop.load() == oldWrite);
        });
        REQUIRE(sawNewBase);
        REQUIRE(sawOldWrite);
    }

    SECTION("读方 w 单调性防御(w < lastPulled 丢弃重读)")
    {
        FeatHeaderBox box;
        initFeatHeader(box.hdr);
        box.hdr->base_hop.store(0, std::memory_order_relaxed);
        box.hdr->write_hop.store(10, std::memory_order_relaxed);
        std::vector<scvb::FeatFrame> ring(scvb::kFeatCapacityHops);

        analysis::ChannelFrames store;
        store.setReadOnly(false);
        scvb::FeatPullState state;
        state.initialized = true;
        state.lastBase = 0;
        state.lastPulled = 10;
        box.hdr->write_hop.store(5, std::memory_order_release);
        const u32 pulled = scvb::pullIncremental(*box.hdr, ring.data(), static_cast<u32>(ring.size()), state, store,
                                                 analysis::HopRange{0, UINT64_MAX});
        REQUIRE(pulled == 0);
    }

    SECTION("受限追赶分拍追平 coverage 无洞")
    {
        FeatHeaderBox box;
        initFeatHeader(box.hdr);
        box.hdr->base_hop.store(0, std::memory_order_relaxed);
        box.hdr->write_hop.store(3000, std::memory_order_relaxed);
        std::vector<scvb::FeatFrame> ring(scvb::kFeatCapacityHops);

        analysis::ChannelFrames store;
        store.setReadOnly(false);
        scvb::FeatPullState state;
        // 首次调用是「确认拍」(init/run 切换 return 0,不拉取,下拍才拉);循环到追平 write_hop,
        // 不要把确认拍的 0 当作「拉完」。
        for (int tick = 0; tick < 1000 && !(state.initialized && state.lastPulled >= 3000); ++tick)
        {
            const u32 pulled = scvb::pullIncremental(*box.hdr, ring.data(), static_cast<u32>(ring.size()), state, store,
                                                     analysis::HopRange{0, UINT64_MAX});
            REQUIRE(pulled <= scvb::kMaxBurstHops); // 每拍 ≤256 hop
        }
        REQUIRE(store.coverage().coversFully(analysis::HopRange{0, 3000}));
    }

    SECTION("停顿中切 run 负向:旧积压跳过不进 coverage")
    {
        FeatHeaderBox box;
        initFeatHeader(box.hdr);
        box.hdr->base_hop.store(0, std::memory_order_relaxed);
        box.hdr->write_hop.store(3000, std::memory_order_relaxed);
        std::vector<scvb::FeatFrame> ring(scvb::kFeatCapacityHops);

        analysis::ChannelFrames store;
        store.setReadOnly(false);
        scvb::FeatPullState state;
        box.hdr->write_hop.store(2000, std::memory_order_release);
        // 受限追赶:每拍 ≤ kMaxBurstHops;首次调用是确认拍(return 0),循环到追平 write_hop。
        for (int tick = 0; tick < 1000 && !(state.initialized && state.lastPulled >= 2000); ++tick)
        {
            scvb::pullIncremental(*box.hdr, ring.data(), static_cast<u32>(ring.size()), state, store,
                                  analysis::HopRange{0, UINT64_MAX});
        }
        REQUIRE(store.coverage().coversFully(analysis::HopRange{0, 2000}));

        // 停顿中途切 run:旧 run 未拉积压 [2000,3000) 整段跳过。
        box.hdr->base_hop.store(10000, std::memory_order_release);
        box.hdr->write_hop.store(10500, std::memory_order_release);

        // run 切换到 base=10000 后第一拍也是确认拍(return 0,重设 lastPulled=10000),重试后才拉到
        // [10000,10500);旧 run 未拉积压 [2000,3000) 仍整段跳过(不进 coverage)。
        for (int tick = 0; tick < 1000 && !(state.initialized && state.lastPulled >= 10500); ++tick)
        {
            scvb::pullIncremental(*box.hdr, ring.data(), static_cast<u32>(ring.size()), state, store,
                                  analysis::HopRange{0, UINT64_MAX});
        }

        REQUIRE_FALSE(store.coverage().coversFully(analysis::HopRange{2000, 3000}));
        REQUIRE(store.coverage().coversFully(analysis::HopRange{10000, 10500}));
    }

    SECTION("跨进程特征环 writer→reader coverage 一致")
    {
        PeerGuard pw;
        PeerGuard pr;
        int err = 0;
        pw.pi = spawnPeer({"--role=feat-writer", groupArg(kMainGroup), "--ch=2", "--feat-hops=2000",
                           "--feat-start-sample=0", "--linger-ms=1000"},
                          &err);
        REQUIRE(err == 0);
        const std::string csv = tempCsvPath();
        pr.pi = spawnPeer({"--role=feat-reader", groupArg(kMainGroup), "--ch=2", "--out=" + csv}, &err);
        REQUIRE(err == 0);
        REQUIRE(waitPeer(pw.pi, 30000) == 0);
        REQUIRE(waitPeer(pr.pi, 30000) == 0);
        const auto m = parseCsv(readFile(csv));
        deleteFile(csv);

        const u64 base = csvLL(m, "base_hop");
        const u64 write = csvLL(m, "write_hop");
        const u64 covered = csvLL(m, "covered_hops");
        REQUIRE(write > base);
        REQUIRE(covered == write - base);
    }
}

// ===========================================================================
// IPC-15 内存序(release/acquire SPSC 压力)
// ===========================================================================
TEST_CASE("IPC-15 内存序 release/acquire 压力", "[ipc][contract]")
{
    constexpr u64 kN = 10000000;
    std::atomic<u64> w{0};
    std::atomic<bool> done{false};
    std::thread producer([&] {
        for (u64 i = 1; i <= kN; ++i)
        {
            w.store(i, std::memory_order_release);
        }
        done.store(true, std::memory_order_release);
    });
    u64 last = 0;
    while (true)
    {
        const u64 v = w.load(std::memory_order_acquire);
        REQUIRE(v >= last);
        last = v;
        if (done.load(std::memory_order_acquire) && v == kN)
        {
            break;
        }
        std::this_thread::yield();
    }
    producer.join();
    REQUIRE(last == kN);
}

// ===========================================================================
// IPC-16 ctrl 段 Output 全局小节(跨进程)
// ===========================================================================
TEST_CASE("IPC-16 ctrl 全局小节跨进程逐项一致", "[ipc][contract]")
{
    PeerGuard pw;
    PeerGuard pr;
    int err = 0;
    pw.pi = spawnPeer(
        {"--role=globalinfo-writer", groupArg(kMainGroup), "--sr=48000", "--epoch-base=300", "--linger-ms=1000"}, &err);
    REQUIRE(err == 0);
    const std::string csv = tempCsvPath();
    pr.pi = spawnPeer({"--role=globalinfo-reader", groupArg(kMainGroup), "--out=" + csv}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(pw.pi, 15000) == 0);
    REQUIRE(waitPeer(pr.pi, 15000) == 0);
    const auto m = parseCsv(readFile(csv));
    deleteFile(csv);

    REQUIRE(csvLL(m, "capture_enabled") == 1);
    REQUIRE(csvLL(m, "output_sample_rate") == 48000);
    REQUIRE(csvLL(m, "flags") == static_cast<long long>(scvb::kOutputEnabled));
    REQUIRE(csvLL(m, "gap_count0") == 100);
    REQUIRE(csvLL(m, "gap_count14") == 114);
    REQUIRE(csvLL(m, "overlap_count14") == 214);
    REQUIRE(csvLL(m, "epoch_summary14") == 314);
}

// ===========================================================================
// IPC-17 直通/静音协议(健康仲裁信号,跨进程)
// ===========================================================================
TEST_CASE("IPC-17 直通/静音健康仲裁信号", "[ipc][contract]")
{
    TestSegmentBackend backend;
    resetRegistry(backend, kMainGroup); // 清掉 IPC-11b 等可能残留的 OutputSlot 状态,消除残留态耦合

    PeerGuard holder;
    int err = 0;
    holder.pi = spawnPeer({"--role=holder", "--kind=output", groupArg(kMainGroup), "--ch=1"}, &err);
    REQUIRE(err == 0);
    const u32 holderPid = peerPid(holder.pi);

    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    // 轮询到「mask 非零 且 属主 pid == 本 holder」再断言:claimOutput 先 store mask=0 再 setMaskBit,
    // 只轮询 state==active 会与 mask 置位竞态;pid 校验确保是本次 holder 真正 claim 成功(非残留态)。
    for (int i = 0; i < 200 && (reg.outputSlot()->pid != holderPid || reg.connectedMask() == 0); ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(reg.outputSlot()->pid == holderPid);
    REQUIRE(reg.outputSlot()->state.load() == kSlotActive);
    REQUIRE(reg.connectedMask() == (1u << 0));
    // 校验 holder 未早退(claim 失败会 exit 2;成功则持住不退出)。
    REQUIRE(peerRunning(holder.pi));

    const u64 hbFresh = reg.outputSlot()->heartbeat_ms.load();
    REQUIRE_FALSE(scvb::isStaleDisplay(hbFresh, hbFresh));

    REQUIRE(scvb::isStaleDisplay(hbFresh, hbFresh + 2100));

    reg.clearConnectedMask();
    REQUIRE(reg.connectedMask() == 0);

    reg.setConnectedMaskBit(1);
    REQUIRE((reg.connectedMask() & 1u) != 0);
    killPeer(holder.pi);
}

// ===========================================================================
// IPC-18 InputSlot.flags 双线程混写([J48])
// ===========================================================================
TEST_CASE("IPC-18 flags 双线程混写无吞位", "[ipc][contract]")
{
    static_assert(std::is_same_v<decltype(scvb::InputSlot::flags), std::atomic<u32>>);
    static_assert(std::atomic<u32>::is_always_lock_free);

    TestSegmentBackend backend;
    scvb::Registry reg(backend, kMainGroup);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.claimInput(11, 1001, 48000, 512, scvb::steadyNowMs()) == scvb::Registry::ClaimResult::kClaimed);
    scvb::InputSlot* slot = reg.inputSlot(11);

    constexpr u32 kBit0 = scvb::kFlagCapturing;
    constexpr u32 kBit1 = scvb::kFlagMuted;

    std::atomic<bool> start{false};
    std::atomic<bool> ok{true};
    std::thread a([&] {
        while (!start.load(std::memory_order_acquire))
        {
        }
        for (int i = 0; i < 1000000; ++i)
        {
            slot->flags.fetch_or(kBit0, std::memory_order_release);
            if ((slot->flags.load(std::memory_order_acquire) & kBit0) == 0)
            {
                ok.store(false, std::memory_order_relaxed);
            }
            slot->flags.fetch_and(~kBit0, std::memory_order_release);
        }
    });
    std::thread m([&] {
        while (!start.load(std::memory_order_acquire))
        {
        }
        for (int i = 0; i < 1000000; ++i)
        {
            slot->flags.fetch_or(kBit1, std::memory_order_release);
            if ((slot->flags.load(std::memory_order_acquire) & kBit1) == 0)
            {
                ok.store(false, std::memory_order_relaxed);
            }
            slot->flags.fetch_and(~kBit1, std::memory_order_release);
        }
    });
    start.store(true, std::memory_order_release);
    a.join();
    m.join();

    REQUIRE(ok.load());
    REQUIRE((slot->flags.load(std::memory_order_acquire) & (kBit0 | kBit1)) == 0);
}

// ===========================================================================
// IPC-19 stereo interleaved 环
// ===========================================================================
TEST_CASE("IPC-19 stereo interleaved 环 L/R 各自逐样本一致不互换", "[ipc][contract]")
{
    const long long blocks = 4000;
    const int bs = 64;
    AudioGeometry g;
    g.channels = 2;
    g.ringFrames = scvb::kDefaultRingFrames;

    const u64 expect = expectedRampHash(g, blocks * bs, bs, TimelineModel{});

    for (const int rbs : {61, 127, 480, 513})
    {
        std::vector<std::string> w{"--role=writer",
                                   groupArg(kMainGroup),
                                   "--ch=12",
                                   "--channels=2",
                                   "--blocks=" + std::to_string(blocks),
                                   "--blocksize=" + std::to_string(bs)};
        std::vector<std::string> r{"--role=reader",
                                   groupArg(kMainGroup),
                                   "--ch=12",
                                   "--channels=2",
                                   "--blocks=" + std::to_string(blocks),
                                   "--blocksize=" + std::to_string(rbs),
                                   "--total-frames=" + std::to_string(blocks * bs)};
        const RingRun run = runWriterThenReader(w, r);
        INFO(describeRun(run));
        REQUIRE(run.readerExit == 0);
        const auto m = parseCsv(run.csv);
        INFO("reader blocksize=" << rbs);
        REQUIRE(csvLL(m, "gap_count") == 0);
        REQUIRE(csvLL(m, "samples") == blocks * bs * 2);
        REQUIRE(csvU64Hex(m, "hash") == expect);
    }
}

TEST_CASE("IPC-19 channels 不匹配判配置错误拒读", "[ipc][contract]")
{
    const long long blocks = 100;
    const int bs = 64;
    std::vector<std::string> w{"--role=writer",
                               groupArg(kMainGroup),
                               "--ch=13",
                               "--channels=2",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> r{"--role=reader",
                               groupArg(kMainGroup),
                               "--ch=13",
                               "--decode-channels=1",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs)};

    const RingRun run = runWriterThenReader(w, r);
    INFO(describeRun(run));
    REQUIRE(run.readerExit == 3);
    const auto m = parseCsv(run.csv);
    REQUIRE(m.count("channels_mismatch") == 1);
}

TEST_CASE("IPC-19 ring_frames 口径错位可检出", "[ipc][contract]")
{
    // 块数足够大(> 半环)使「把 ring_frames 当样本数」的错误口径产生错位/缺口(可检出,非静默半速)。
    const long long blocks = 5000;
    const int bs = 64;
    std::vector<std::string> w{"--role=writer",
                               groupArg(kMainGroup),
                               "--ch=14",
                               "--channels=2",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> r{"--role=reader",
                               groupArg(kMainGroup),
                               "--ch=14",
                               "--channels=2",
                               "--wrong-units",
                               "--blocks=" + std::to_string(blocks),
                               "--blocksize=" + std::to_string(bs),
                               "--wait-write-head=" + std::to_string(blocks * bs)};

    const RingRun run = runWriterThenReader(w, r);
    INFO(describeRun(run));
    REQUIRE(run.readerExit == 0);
    const auto m = parseCsv(run.csv);
    // 断言 gap 而非内容哈希:错误口径(ring_frames/2 = 262144)使覆盖判定「写方超过半环」触发 gap。
    // ramp 周期 1024 恰好整除半环 262144,无 gap 时错位内容哈希与期望相等(内容时序依赖)→ 改用
    // gap 判据 + 读前等写方静止(--wait-write-head)后确定性可检出,不依赖进程调度时序。
    REQUIRE(csvLL(m, "gap_count") > 0);
}

TEST_CASE("IPC-19 mono 与 stereo 环同 registry 并存互不影响", "[ipc][contract]")
{
    const long long blocks = 500;
    const int bs = 64;
    std::vector<std::string> wm{"--role=writer",
                                groupArg(kMainGroup),
                                "--ch=15",
                                "--channels=1",
                                "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> ws{"--role=writer",
                                groupArg(kMainGroup),
                                "--ch=1",
                                "--channels=2",
                                "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> rm{"--role=reader",
                                groupArg(kMainGroup),
                                "--ch=15",
                                "--channels=1",
                                "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> rs{"--role=reader",
                                groupArg(kMainGroup),
                                "--ch=1",
                                "--channels=2",
                                "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};

    const RingRun runM = runWriterThenReader(wm, rm);
    const RingRun runS = runWriterThenReader(ws, rs);
    INFO("mono: " << describeRun(runM) << "stereo: " << describeRun(runS));
    REQUIRE(runM.readerExit == 0);
    REQUIRE(runS.readerExit == 0);
    AudioGeometry gm;
    gm.channels = 1;
    AudioGeometry gs;
    gs.channels = 2;
    REQUIRE(csvU64Hex(parseCsv(runM.csv), "hash") == expectedRampHash(gm, blocks * bs, bs, TimelineModel{}));
    REQUIRE(csvU64Hex(parseCsv(runS.csv), "hash") == expectedRampHash(gs, blocks * bs, bs, TimelineModel{}));
}

// ===========================================================================
// IPC-20a 双组并行隔离(跨进程)
// ===========================================================================
TEST_CASE("IPC-20a 双组并行隔离同号 channel 互不串扰", "[ipc][contract]")
{
    const long long blocks = 100000;
    const int bs = 4;
    std::vector<std::string> w1{"--role=writer", groupArg(kMainGroup), "--ch=1", "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> r1{"--role=reader", groupArg(kMainGroup), "--ch=1", "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> w2{"--role=writer", groupArg(kSecondGroup), "--ch=1", "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};
    std::vector<std::string> r2{"--role=reader", groupArg(kSecondGroup), "--ch=1", "--blocks=" + std::to_string(blocks),
                                "--blocksize=" + std::to_string(bs)};

    const RingRun run1 = runWriterThenReader(w1, r1);
    const RingRun run2 = runWriterThenReader(w2, r2);
    INFO("group 1st: " << describeRun(run1) << "2nd: " << describeRun(run2));
    REQUIRE(run1.readerExit == 0);
    REQUIRE(run2.readerExit == 0);
    AudioGeometry g;
    g.channels = 1;
    const u64 expect = expectedRampHash(g, blocks * bs, bs, TimelineModel{});
    REQUIRE(csvU64Hex(parseCsv(run1.csv), "hash") == expect);
    REQUIRE(csvU64Hex(parseCsv(run2.csv), "hash") == expect);
    REQUIRE(csvLL(parseCsv(run1.csv), "gap_count") == 0);
    REQUIRE(csvLL(parseCsv(run2.csv), "gap_count") == 0);

    PeerGuard c1;
    PeerGuard c2;
    int err = 0;
    c1.pi = spawnPeer({"--role=claimer", groupArg(kMainGroup), "--ch=1"}, &err);
    REQUIRE(err == 0);
    c2.pi = spawnPeer({"--role=claimer", groupArg(kSecondGroup), "--ch=1"}, &err);
    REQUIRE(err == 0);
    REQUIRE(waitPeer(c1.pi, 15000) == 0);
    REQUIRE(waitPeer(c2.pi, 15000) == 0);
}

// ===========================================================================
// IPC-20b 改组释放-重连(跨进程)
// ===========================================================================
TEST_CASE("IPC-20b 改组释放-重连", "[ipc][contract]")
{
    PeerGuard h1;
    int err = 0;
    h1.pi = spawnPeer({"--role=holder", "--kind=input", groupArg(kMainGroup), "--ch=5"}, &err);
    REQUIRE(err == 0);
    // [B 线 M12a] 观察方活到用例结束、吊住主组 registry(理由同 IPC-6):下面 hb+5100 那条认领要走的是
    // 「死 pid + 心跳超时」的接管分支。没人吊住时 POSIX 上 holder 一死段就无主,下一个 open() 重建出空段,
    // 那条认领在空槽上恒成功 —— 绿,但测的不是接管。
    TestSegmentBackend keepBackend;
    scvb::Registry keepReg(keepBackend, kMainGroup);
    REQUIRE(keepReg.open() == scvb::Registry::ClaimResult::kClaimed);
    for (int i = 0; i < 200 && keepReg.inputSlot(5)->state.load() != kSlotActive; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(keepReg.inputSlot(5)->state.load() == kSlotActive);
    u64 hb = 0;
    {
        TestSegmentBackend backend;
        scvb::Registry reg(backend, kMainGroup);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        hb = reg.inputSlot(5)->heartbeat_ms.load();
    }
    killPeer(h1.pi);

    TestSegmentBackend backend;
    scvb::Registry regMain(backend, kMainGroup);
    REQUIRE(regMain.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(scvb::isStaleDisplay(hb, hb + 2100));
    REQUIRE(regMain.claimInput(5, 7001, 48000, 512, hb + 5100) == scvb::Registry::ClaimResult::kClaimed);
    regMain.releaseInput(5, 7001);
    REQUIRE(regMain.inputSlot(5)->state.load() == kSlotFree);

    scvb::Registry regSecond(backend, kSecondGroup);
    REQUIRE(regSecond.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(regSecond.claimInput(5, 7002, 48000, 512, scvb::steadyNowMs()) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(regSecond.inputSlot(5)->pid == 7002);
}
