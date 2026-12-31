// SPDX-License-Identifier: GPL-3.0-or-later
// test_output_session —— OutputSession 生命周期单测(claim/observer/[J32] 200ms 注入延迟/
// [J66] 改组)+ OutputStateCodec 往返。用 SegmentBackendInProcess 模拟多实例(进程内,不碰全局段)。

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "analysis/LoudnessMode.h"
#include "input/InputSession.h"
#include "input/OutputStage.h"
#include "ipc/SegmentBackendInProcess.h"
#include "ipc/Registry.h"
#include "output/OutputSession.h"
#include "state/OutputStateCodec.h"
#include "state/StateCodec.h"
#include "state/StateMigration.h"

using scvb::kSlotActive;
using scvb::kSlotFree;
using scvb::u32;
using scvb::input::InputClaimState;
using scvb::input::InputSession;
using scvb::output::OutputClaimState;
using scvb::output::OutputSession;

TEST_CASE("Output claim → kActive + OutputSlot 活跃", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);
    REQUIRE(out.state() == OutputClaimState::kActive);

    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.outputSlot()->state.load() == kSlotActive);
    REQUIRE(probe.outputSlot()->pid == 2001);
}

TEST_CASE("第二个 Output → O3 observer(只读观察)", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    OutputSession a(backend, 2001);
    REQUIRE(a.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    OutputSession b(backend, 2002);
    REQUIRE(b.prepare(48000, 512, 1100) == OutputClaimState::kObserver);
    b.tick(1200); // 主实例仍活跃 → 保持 observer
    REQUIRE(b.state() == OutputClaimState::kObserver);
}

// [SL-210] 上面那条用的是**两个不同 pid**,而真实 DAW 里同一宿主进程的两个 Output 实例
// pid 是同一个 —— 正是这个盲点让「同 pid 重认领」分支把第二个实例也放成了 kActive。
TEST_CASE("[SL-210] 同进程(同 pid)第二个 Output → observer,不是第二个主实例", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242; // 同一个 DAW 进程

    OutputSession a(backend, kHostPid);
    REQUIRE(a.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    OutputSession b(backend, kHostPid); // 同 bus 插入的第二个 Output:同组、同 pid
    REQUIRE(b.prepare(48000, 512, 1100) == OutputClaimState::kObserver);
    b.tick(1200);
    REQUIRE(b.state() == OutputClaimState::kObserver);

    // 主实例不受影响:仍是 slot 属主(observer 既没抢走 slot,也没把 pid 改写成自己)。
    REQUIRE(a.state() == OutputClaimState::kActive);
    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.outputSlot()->state.load() == kSlotActive);
    REQUIRE(probe.outputSlot()->pid == kHostPid);

    // observer 不得注入:injectMask 恒 0 → processBlock 走直通,不替换总线。
    REQUIRE(b.injectMask() == 0);
}

// 反向验证①:同一个实例重新 prepare(采样率切换 / 宿主重开)必须仍拿到 kActive ——
// ownsOutput_ 这一条不能把正当续期一起挡掉。
TEST_CASE("[SL-210] 反向:同实例重 prepare(采样率切换)仍 kActive", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242;
    OutputSession a(backend, kHostPid);
    REQUIRE(a.prepare(48000, 512, 1000) == OutputClaimState::kActive);
    // 采样率切换 → 宿主再调一次 prepareToPlay。
    REQUIRE(a.prepare(44100, 256, 1100) == OutputClaimState::kActive);
    REQUIRE(a.prepare(96000, 1024, 1200) == OutputClaimState::kActive);
    REQUIRE(a.state() == OutputClaimState::kActive);
}

// 反向验证②:删掉 observer 不能动主实例的 slot(旧 releaseOutput 只比 pid,同 pid 的
// observer 一析构就会把主实例的 slot 释放掉)。
TEST_CASE("[SL-210] 反向:observer 析构不释放主实例 slot", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242;
    OutputSession a(backend, kHostPid);
    REQUIRE(a.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    {
        OutputSession b(backend, kHostPid);
        REQUIRE(b.prepare(48000, 512, 1100) == OutputClaimState::kObserver);
    } // b 析构:releaseSlot + Registry::releaseOwnedSlot 都不该碰 slot

    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.outputSlot()->state.load() == kSlotActive); // 仍活跃,没被释放成 kSlotFree
    REQUIRE(probe.outputSlot()->pid == kHostPid);
    REQUIRE(a.state() == OutputClaimState::kActive);
}

// 反向验证③:主实例走掉后,同 pid 的 observer 必须能在 25Hz tick 上接管(否则这条修复
// 会把「删掉第一个 Output」变成整组失去主实例)。
TEST_CASE("[SL-210] 反向:主实例释放后 observer 接管", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242;
    OutputSession b(backend, kHostPid);
    {
        OutputSession a(backend, kHostPid);
        REQUIRE(a.prepare(48000, 512, 1000) == OutputClaimState::kActive);
        REQUIRE(b.prepare(48000, 512, 1100) == OutputClaimState::kObserver);
    } // a 析构 → slot 归还

    b.tick(1200); // observer 的 25Hz 重试 claim
    REQUIRE(b.state() == OutputClaimState::kActive);
}

TEST_CASE("[J32] 200ms 注入延迟:muted 前不注入、≥200ms 后注入", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    float buf[16] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16); // 推进 write_head

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);

    out.tick(1300); // 首次上线:mask 置位,injectMask 尚未置(0 < 200ms 且无 muted)
    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE((probe.connectedMask() & (1u << 2)) != 0); // channel 3 mask 位
    REQUIRE(out.injectMask() == 0);

    out.tick(1600); // 1600-1300 = 300ms ≥ 200ms → 注入
    REQUIRE((out.injectMask() & (1u << 2)) != 0);
}

TEST_CASE("[J32] muted 确认位先到 → 立即注入", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    in.setMuted(true); // muted 确认位(C19)
    float buf[16] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);

    out.tick(1300);
    REQUIRE((out.injectMask() & (1u << 2)) != 0); // muted 位先到 → 立即注入(不等 200ms)
}

TEST_CASE("[J66] 改组:释放旧组 OutputSlot → 新组 claim 成功", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    scvb::Registry probe1(backend, 1);
    REQUIRE(probe1.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe1.outputSlot()->state.load() == kSlotActive); // 旧组 g1 持有

    REQUIRE(out.changeGroup(2, 48000, 512, 1100) == OutputClaimState::kActive);
    REQUIRE(out.groupId() == 2);
    REQUIRE(probe1.outputSlot()->state.load() == kSlotFree); // 旧组归零

    scvb::Registry probe2(backend, 2);
    REQUIRE(probe2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe2.outputSlot()->state.load() == kSlotActive); // 新组活跃
}

TEST_CASE("OutputStateCodec:默认 group_id=1 且 save/load 往返 + 越界拒载", "[output][state]")
{
    scvb::state::OutputState s;
    REQUIRE(s.groupId == 1); // [J66] 默认 1
    REQUIRE(s.outputEnabled == 1); // 值对象的缺省;新插实例的初值不在这里([J169] 为关,见 OutputProcessor.h)

    s.groupId = 5;
    s.captureEnabled = 1;
    s.outputEnabled = 0;
    s.versionActive = 2;
    s.uiScale = 150;
    s.uiLanguage = "zh-CN";

    std::vector<std::uint8_t> buf;
    REQUIRE(scvb::state::encodeOutputState(s, buf));

    scvb::state::OutputState d;
    REQUIRE(scvb::state::decodeOutputState(buf.data(), buf.size(), d));
    REQUIRE(d.groupId == 5);
    REQUIRE(d.captureEnabled == 1);
    REQUIRE(d.outputEnabled == 0);
    REQUIRE(d.versionActive == 2);
    REQUIRE(d.uiScale == 150);
    REQUIRE(d.uiLanguage == "zh-CN");

    // groupId=9 越界 → 拒载(不可信字节)。
    buf[0] = 9;
    scvb::state::OutputState bad;
    REQUIRE_FALSE(scvb::state::decodeOutputState(buf.data(), buf.size(), bad));
}

TEST_CASE("UiConfig(UICF) roundtrip:默认/两值/未知回退/非法长度拒载", "[output][state]")
{
    // [J75] T43:两值往返(0=distribution | 1=trajectory),payload 定长 4 字节。
    const std::uint32_t tags[2] = {scvb::state::kMasterChartModeDistribution, scvb::state::kMasterChartModeTrajectory};
    for (std::uint32_t tag : tags)
    {
        std::vector<std::uint8_t> buf;
        REQUIRE(scvb::state::encodeUiConfig(tag, buf));
        REQUIRE(buf.size() == scvb::state::kUiConfigBytes);
        std::uint32_t d = 99;
        REQUIRE(scvb::state::decodeUiConfig(buf.data(), buf.size(), d));
        REQUIRE(d == tag);
    }

    // 未知取值(≥2)回落默认 distribution,不拒载。
    {
        std::vector<std::uint8_t> buf;
        REQUIRE(scvb::state::encodeUiConfig(7, buf));
        std::uint32_t d = 99;
        REQUIRE(scvb::state::decodeUiConfig(buf.data(), buf.size(), d));
        REQUIRE(d == scvb::state::kMasterChartModeDistribution);
    }

    // 非法长度(1 / 5 / 8 / 12 字节,均非 4)→ 拒载并回落默认(§7.3 钉死)。
    for (std::size_t badLen : {std::size_t(1), std::size_t(5), std::size_t(8), std::size_t(12)})
    {
        std::vector<std::uint8_t> bad(badLen, 0xFF);
        std::uint32_t d = 99;
        REQUIRE_FALSE(scvb::state::decodeUiConfig(bad.data(), bad.size(), d));
        REQUIRE(d == scvb::state::kMasterChartModeDistribution);
    }
}

TEST_CASE("OutputStateCodec:[J69/U24] loudness_mode/center_slot_policy 默认与两值逐字节往返", "[output][state]")
{
    // 默认档:kw_integrated / priority_queue。
    {
        scvb::state::OutputState s;
        REQUIRE(s.loudnessMode == "kw_integrated");
        REQUIRE(s.centerSlotPolicy == "priority_queue");
        std::vector<std::uint8_t> b1;
        REQUIRE(scvb::state::encodeOutputState(s, b1));
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b1.data(), b1.size(), d, &r));
        REQUIRE(d.loudnessMode == "kw_integrated");
        REQUIRE(d.centerSlotPolicy == "priority_queue");
        REQUIRE(r.loudnessModeFallbacks == 0);
        REQUIRE(r.centerSlotPolicyFallbacks == 0);
        std::vector<std::uint8_t> b2;
        REQUIRE(scvb::state::encodeOutputState(d, b2));
        REQUIRE(b1 == b2); // save→load→save 逐字节一致
    }
    // 两值:loudness=rms/peak_dbfs,center=lead_exclusive/even_spread。
    const std::string lm[2] = {"rms", "peak_dbfs"};
    const std::string cp[2] = {"lead_exclusive", "even_spread"};
    for (int i = 0; i < 2; ++i)
    {
        scvb::state::OutputState s;
        s.loudnessMode = lm[i];
        s.centerSlotPolicy = cp[i];
        std::vector<std::uint8_t> b1;
        REQUIRE(scvb::state::encodeOutputState(s, b1));
        scvb::state::OutputState d;
        REQUIRE(scvb::state::decodeOutputState(b1.data(), b1.size(), d));
        REQUIRE(d.loudnessMode == lm[i]);
        REQUIRE(d.centerSlotPolicy == cp[i]);
        std::vector<std::uint8_t> b2;
        REQUIRE(scvb::state::encodeOutputState(d, b2));
        REQUIRE(b1 == b2);
    }
}
// [SL-367] 「已连接」判据的真值表。这条判据此前在仓里有**三份手抄件**(桥面
// `heartbeatFresh`、web 的 `connectedChannels`、SL-361 给 VizPublisher 加连接闸时抄的第三份),
// **三份之间没有任何门禁对拍** —— 谁改了一份另外两份不会红。抽成函数之后 C++ 两处共用,
// 这一格是那三份手抄件里的**第一道机检**。
//
// ⚠ 本格钉的是**判据本身**,钉不住「调用方真的调了它」。后者在 C++ 里没有便宜的机检手段;
// 已在 PR 描述里写明,不假装钉住了。
TEST_CASE("isConnectedForDisplay:两条都满足才算已连接", "[output][conn][sl367]")
{
    using scvb::output::ChannelConnInfo;
    using scvb::output::isConnectedForDisplay;
    using scvb::output::isHeartbeatFreshForDisplay;

    const auto make = [](scvb::u32 state, scvb::u32 age) {
        ChannelConnInfo i;
        i.slotState = state;
        i.heartbeatAgeMs = age;
        return i;
    };

    // 活跃 + 心跳新鲜 ⇒ 已连接。
    REQUIRE(isConnectedForDisplay(make(scvb::kSlotActive, 0)));
    REQUIRE(isConnectedForDisplay(make(scvb::kSlotActive, static_cast<scvb::u32>(scvb::kStaleDisplayMs))));
    // 边界:恰好超一毫秒即失联(阈值是 ≤,不是 <)。
    REQUIRE_FALSE(isConnectedForDisplay(make(scvb::kSlotActive, static_cast<scvb::u32>(scvb::kStaleDisplayMs) + 1)));
    // 槽位不活跃 ⇒ 不算,哪怕心跳是新的 —— **只钉后半的话这一格会漏**,而 SL-361 的
    // 回落闸正是靠前半挡住「enabled 但未连接」的轨(默认 enabled 全 true)。
    REQUIRE_FALSE(isConnectedForDisplay(make(scvb::kSlotFree, 0)));
    REQUIRE_FALSE(isConnectedForDisplay(make(scvb::kSlotClaimed, 0)));
    // 哨兵年龄(从未心跳)自然为假 —— 不需要额外分支,靠 0xFFFFFFFF > 2000 就成立。
    REQUIRE_FALSE(isConnectedForDisplay(make(scvb::kSlotActive, scvb::output::kHeartbeatAgeUnknown)));

    // 前半单独可用(桥面 §2.3 只发这一半):它**不看槽位**。
    REQUIRE(isHeartbeatFreshForDisplay(make(scvb::kSlotFree, 0)));
    REQUIRE_FALSE(isHeartbeatFreshForDisplay(make(scvb::kSlotActive, scvb::output::kHeartbeatAgeUnknown)));
    // 两者的关系:已连接 ⇒ 心跳新鲜(反之不成立)。
    REQUIRE(isConnectedForDisplay(make(scvb::kSlotActive, 10)) == true);
    REQUIRE(isHeartbeatFreshForDisplay(make(scvb::kSlotActive, 10)) == true);
}

TEST_CASE("heartbeatAgeMsOf:哨兵 / 时钟倒退 / 溢出钳位", "[output][conn][t37]")
{
    using scvb::output::heartbeatAgeMsOf;
    using scvb::output::kHeartbeatAgeUnknown;

    // 契约 §2.3:slotState=0 或从未心跳 → 0xFFFFFFFF 哨兵(UI 据此判 heartbeatFresh=false)。
    REQUIRE(heartbeatAgeMsOf(scvb::kSlotFree, 12345, 20000) == kHeartbeatAgeUnknown);
    REQUIRE(heartbeatAgeMsOf(scvb::kSlotActive, 0, 20000) == kHeartbeatAgeUnknown);
    // 正常年龄。
    REQUIRE(heartbeatAgeMsOf(scvb::kSlotActive, 19800, 20000) == 200);
    // 时钟倒退(steady clock 不该发生,但跨实例读值不做信任假设)→ 0,不出负数回绕。
    REQUIRE(heartbeatAgeMsOf(scvb::kSlotActive, 21000, 20000) == 0);
    // 溢出钳到「哨兵-1」:真实的超长年龄绝不能被误读成「无数据」。
    REQUIRE(heartbeatAgeMsOf(scvb::kSlotActive, 1, 0x1'0000'0000ull) == kHeartbeatAgeUnknown - 1u);
}

TEST_CASE("channelConn:桥面 conn 数据面来自 registry 实况(T37 bug B)", "[output][conn][t37]")
{
    // T37 真机 bug B:Input 侧显示已连接、音频也通(Input 静音、总线出处理后的声音),
    // 但 Output 轨道页永远是「组 X 尚无输入」—— 因为 OutputEditor::buildConnPayload 是 T29 占位:
    // 全轨 slotState 由 claim 态推导、heartbeatFresh 恒 false,而 UI 的连接数口径是
    // 「slotState=2 ∧ heartbeatFresh」(契约 §2.3 / J01),恒为 0。断点在数据面,不在音频环。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);

    // 已认领的 ch3:活跃 + 心跳新鲜(年龄 ≤ 2000 ⇒ UI 的 heartbeatFresh 为真)。
    const auto ch3 = out.channelConn(3, 1300);
    REQUIRE(ch3.slotState == kSlotActive);
    REQUIRE(ch3.heartbeatAgeMs == 200);
    REQUIRE(ch3.heartbeatAgeMs <= static_cast<u32>(scvb::kStaleDisplayMs)); // = UI 侧 heartbeatFresh
    REQUIRE_FALSE(ch3.srMismatch);

    // 未认领的轨:空闲 + 哨兵年龄(UI 显示未连接,而不是「活跃但不新鲜」)。
    const auto ch1 = out.channelConn(1, 1300);
    REQUIRE(ch1.slotState == kSlotFree);
    REQUIRE(ch1.heartbeatAgeMs == scvb::output::kHeartbeatAgeUnknown);

    // 心跳停发 > 2000ms → 年龄越过显示阈值(UI 转「失联」,J10 双阈值的显示半边)。
    const auto stale = out.channelConn(3, 1100 + scvb::kStaleDisplayMs + 500);
    REQUIRE(stale.slotState == kSlotActive);
    REQUIRE(stale.heartbeatAgeMs > static_cast<u32>(scvb::kStaleDisplayMs));

    // 非法 channel 一律回默认(不越界读 registry)。
    REQUIRE(out.channelConn(0, 1300).slotState == kSlotFree);
    REQUIRE(out.channelConn(16, 1300).heartbeatAgeMs == scvb::output::kHeartbeatAgeUnknown);
}

TEST_CASE("channelConn:采样率不一致 → srMismatch(§2.3 该轨禁用)", "[output][conn][t37]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(5);
    REQUIRE(in.prepare(44100, 512, 1, 1000) == InputClaimState::kActive); // Input 44.1k
    in.heartbeat(1100);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive); // Output 48k

    const auto ch5 = out.channelConn(5, 1300);
    REQUIRE(ch5.slotState == kSlotActive);
    REQUIRE(ch5.srMismatch);
    // [rc-misc a] scvb.error{srMismatch} 的 detail.inputSr 取这一位(§5.1)。
    CHECK(ch5.inputSampleRate == 44100u);
    // 空闲槽不报采样率不一致(sample_rate=0 是「未知」,不是「不同」)。
    REQUIRE_FALSE(out.channelConn(6, 1300).srMismatch);
    CHECK(out.channelConn(6, 1300).inputSampleRate == 0u);
}

TEST_CASE("OutputStateCodec:[J69/U24] 未知序号回落默认并计数", "[output][state]")
{
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    REQUIRE(b.size() ==
            78u + 1860u); // 24 头 + "en" 2 + 13×u32(当前 2 + applied 2 + [SL-411] seg 3* + [SL-416] vad/ramp 6*)
    // + [SL-472] channels[15] 一整档 15×124 = 1860
    auto put = [&](std::size_t off, std::uint32_t v) {
        b[off] = static_cast<std::uint8_t>(v & 0xFF);
        b[off + 1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        b[off + 2] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        b[off + 3] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    };
    put(26, 99); // loudness 越界
    put(30, 7); // center 越界
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.loudnessMode == "kw_integrated"); // 回落默认
    REQUIRE(d.centerSlotPolicy == "priority_queue");
    REQUIRE(r.loudnessModeFallbacks == 1);
    REQUIRE(r.centerSlotPolicyFallbacks == 1);
}

TEST_CASE("OutputStateCodec:旧版 payload(无枚举字段)回落默认且不计数", "[output][state]")
{
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    // [SL-279] 砍 16 而不是 8:尾部现在是**多级**(当前 2×u32 + applied 2×u32 + [SL-411] segmentation),
    // 「abi=1 的旧版」= 一档都没有。只砍 8 得到的是 abi=2、只砍 20 得到的是 abi=3,那是下面另两格。
    // [SL-411] 起总尾长 28 字节,[SL-416] 起 52 字节(28 + vad/ramp 那一整档 24),故这里砍 52。
    // [SL-472] 起再 + channels 一整档 1860,故再多砍 1860。
    b.resize(b.size() - 52 - 1860); // 去掉末尾整条尾巴 → 旧版 24+langBytes
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.loudnessMode == "kw_integrated");
    REQUIRE(d.centerSlotPolicy == "priority_queue");
    REQUIRE(r.loudnessModeFallbacks == 0);
    REQUIRE(r.centerSlotPolicyFallbacks == 0);
}

TEST_CASE("OutputStateCodec:kw_integrated roundtrip → parseLoudnessMode 解析成功", "[output][state]")
{
    // 复评重要①:落盘/契约桥面真值是 kw_integrated(SCVB_CONTRACT §1.21/§9.2),analysis 层
    // parseLoudnessMode 必须认它,否则解析不了 state 层写回的默认档(k_integrated 保留兼容)。
    scvb::state::OutputState s; // 默认 loudnessMode = "kw_integrated"
    REQUIRE(s.loudnessMode == "kw_integrated");
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b)); // 落盘
    scvb::state::OutputState d;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d)); // 读回
    REQUIRE(d.loudnessMode == "kw_integrated");
    const auto parsed = scvb::analysis::parseLoudnessMode(d.loudnessMode.c_str()); // 解析
    REQUIRE(!parsed.fellBack);
    REQUIRE(parsed.mode == scvb::analysis::LoudnessMode::KIntegrated);
}

TEST_CASE("OutputStateCodec:枚举字段截断(0<remaining<8)→ 拒载", "[output][state]")
{
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b)); // 54 字节 = 24 头 + "en" 2 + 7×u32(三级尾部)
    // [SL-411] 按 **base+7** 显式截,而不是「砍掉一个固定字节数」——尾部级数还会再长,
    // 而本格要的形态逐字是「第一档只剩 7 字节」,不写清就迟早砍到别的档上去。
    b.resize(24u + 2u + 7u); // remaining = 7,落在 (0,8) → 拒载
    scvb::state::OutputState d;
    REQUIRE_FALSE(scvb::state::decodeOutputState(b.data(), b.size(), d));
}

TEST_CASE("OutputStateCodec:[SL-279] applied.* 往返 + 与当前值互不串", "[output][state][sl279]")
{
    scvb::state::OutputState s;
    s.loudnessMode = "rms";
    s.centerSlotPolicy = "lead_exclusive";
    s.appliedLoudnessMode = "peak_dbfs";
    s.appliedCenterSlotPolicy = "even_spread";
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    // 四个字段各走各的 —— 写反顺序或共用一个槽,这四条里至少一条会红。
    REQUIRE(d.loudnessMode == "rms");
    REQUIRE(d.centerSlotPolicy == "lead_exclusive");
    REQUIRE(d.appliedLoudnessMode == "peak_dbfs");
    REQUIRE(d.appliedCenterSlotPolicy == "even_spread");
    REQUIRE(r.appliedLoudnessModeFallbacks == 0);
    REQUIRE(r.appliedCenterSlotPolicyFallbacks == 0);
    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    REQUIRE(b == b2); // 逐字节往返
}

TEST_CASE("OutputStateCodec:[SL-279] abi=2 旧 payload ⇒ applied := 当前值(不是默认值)", "[output][state][sl279]")
{
    // 这一格钉的是本卡的产品取舍:旧工程视为「已经按它存着的那档分析过」。
    // 回落默认会让一个存了非默认档的工程一打开就报「需重新分析」—— 那正是 SL-279 要修的误报。
    scvb::state::OutputState s;
    s.loudnessMode = "rms";
    s.centerSlotPolicy = "even_spread";
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    // [SL-411] 砍 20 = applied 那两个 u32(8)+ segmentation 那一整档(12);「abi=2 的形态」=
    // 尾部到「当前」那两个 u32 为止。[SL-416] 起还要再砍 vad/ramp 那一整档(24)⇒ 共 44。
    b.resize(b.size() - 44 - 1860); // → abi=2 形态([SL-472] 起再多砍 channels 一整档 1860)
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.loudnessMode == "rms");
    REQUIRE(d.centerSlotPolicy == "even_spread");
    REQUIRE(d.appliedLoudnessMode == "rms"); // ← 取当前值;回落默认时这条红
    REQUIRE(d.appliedCenterSlotPolicy == "even_spread"); // ← 同上
    REQUIRE(r.appliedLoudnessModeFallbacks == 0); // 缺席不算回落
    REQUIRE(r.appliedCenterSlotPolicyFallbacks == 0);
}

TEST_CASE("OutputStateCodec:[SL-279] applied 字段截断(8<remaining<16)→ 拒载", "[output][state][sl279]")
{
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    b.resize(24u + 2u + 15u); // remaining = 15,落在 (8,16) → 半截 applied,拒载
    scvb::state::OutputState d;
    REQUIRE_FALSE(scvb::state::decodeOutputState(b.data(), b.size(), d));
}

TEST_CASE("OutputStateCodec:[SL-279] applied 越界序号回落默认并**单独**计数", "[output][state][sl279]")
{
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    // applied 两个 u32 在 base+8 / base+12([SL-411] 起它们后面还跟着 segmentation 一整档,
    // 所以**不能再从尾巴倒着数** —— 那是这份测试在这次升格前最脆的一处)。
    const std::size_t appliedAt = 24u + 2u + 8u;
    b[appliedAt] = 9;
    b[appliedAt + 4] = 9;
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.appliedLoudnessMode == "kw_integrated");
    REQUIRE(d.appliedCenterSlotPolicy == "priority_queue");
    REQUIRE(r.appliedLoudnessModeFallbacks == 1);
    REQUIRE(r.appliedCenterSlotPolicyFallbacks == 1);
    // **不与「当前」那两个计数器合并** —— 合并之后诊断行会把人指到错的字段上。
    REQUIRE(r.loudnessModeFallbacks == 0);
    REQUIRE(r.centerSlotPolicyFallbacks == 0);
}

// ============================================================================
// [SL-411] analysis.segmentation 三项随工程落盘(CFGS 尾扩 12 字节,abi 3→4)
//
// 契约面:docs/STATE_SCHEMA.md §一/§三、docs/contract-changes/20260914-sl411-segmentation-persist.md。
// 本组四格把**搬运层**钉死(值往返 / 旧档缺席 / 越界回落 / 半截拒载);「保存路径真的把 runtime_
// 写进去了」与「加载路径真的恢复了」这两跳在 tests/host 的 `HOST SL411`(编辑器那一跳离线不可达,
// 缺口登记在那条用例的头注里)。
// ============================================================================

TEST_CASE("OutputStateCodec:[SL-411] segmentation 三项往返 + 与前面几档互不串", "[output][state][sl411]")
{
    scvb::state::OutputState s;
    s.segmentationMode = "vad_only";
    s.segmentationSensitivity = 37.5f;
    s.segmentationMinSegmentMs = 1000u;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    REQUIRE(b.size() == 24u + 2u + 52u + 1860u); // [SL-472] + channels 1860
    // 24 头 + "en" 2 + 13×u32(当前 2 + applied 2 + seg 3* + vad/ramp 6*)

    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.segmentationMode == "vad_only");
    REQUIRE(d.segmentationSensitivity == 37.5f);
    REQUIRE(d.segmentationMinSegmentMs == 1000u);
    // 三项之外的字段一个都不许被这一档搅动(写反顺序 / 共用一个槽,这几条里至少一条会红)。
    REQUIRE(d.loudnessMode == "kw_integrated");
    REQUIRE(d.centerSlotPolicy == "priority_queue");
    REQUIRE(d.appliedLoudnessMode == "kw_integrated");
    REQUIRE(d.appliedCenterSlotPolicy == "priority_queue");
    REQUIRE(r.segmentationModeFallbacks == 0);
    REQUIRE(r.segmentationSensitivityFallbacks == 0);
    REQUIRE(r.segmentationMinSegmentMsFallbacks == 0);

    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    REQUIRE(b == b2); // 逐字节往返(f32 走位模式落盘,所以 37.5 必须一位不差地回来)
}

TEST_CASE("OutputStateCodec:[SL-411] abi=3 旧 payload(无 seg 档)⇒ 三默认且不计回落", "[output][state][sl411]")
{
    // 这一格钉的是与 [SL-279] `applied := 当前值` **相反**的那个取舍:segmentation 的语义是
    // 「当前设置」本身,旧工程确实没存过 → 取规格默认(valley/50/120,也正是旧构建 runtime_ 的初值),
    // 且**不计回落** —— 缺席不是「值不可信」,把它记成回落会让诊断行凭空多出三行噪声。
    scvb::state::OutputState s;
    s.segmentationMode = "vad_only"; // 先写成非默认,好证明下面读到的默认不是「本来就没写」
    s.segmentationSensitivity = 12.5f;
    s.segmentationMinSegmentMs = 900u;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    b.resize(b.size() - 36 -
             1860); // 砍掉 segmentation(12)+ vad/ramp(24)+ [SL-472] channels(1860)三整档 → abi=3 形态(尾长 16)
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.segmentationMode == "valley");
    REQUIRE(d.segmentationSensitivity == 50.0f);
    REQUIRE(d.segmentationMinSegmentMs == 120u);
    REQUIRE(r.segmentationModeFallbacks == 0); // 缺席不算回落
    REQUIRE(r.segmentationSensitivityFallbacks == 0);
    REQUIRE(r.segmentationMinSegmentMsFallbacks == 0);
}

TEST_CASE("OutputStateCodec:[SL-411] segmentation 越界 ⇒ 各字段**单独**回落默认并计数", "[output][state][sl411]")
{
    // 三个字段各自越界一次,计数器必须**分别**加一(合并计数会让诊断行说「segmentation 回落了 1 次」
    // 而实际三个字段全回落了 —— 与 [SL-279] applied 那两个不合并是同一条理由)。
    const auto putU32At = [](std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x) {
        v[off] = static_cast<std::uint8_t>(x & 0xFF);
        v[off + 1] = static_cast<std::uint8_t>((x >> 8) & 0xFF);
        v[off + 2] = static_cast<std::uint8_t>((x >> 16) & 0xFF);
        v[off + 3] = static_cast<std::uint8_t>((x >> 24) & 0xFF);
    };
    // 先钉「在场且合法」的那一版,避免下面几条实际上打在缺席档上(那样它们会因别的原因变绿)。
    {
        scvb::state::OutputState s;
        s.segmentationMode = "vad_only";
        s.segmentationSensitivity = 100.0f; // 上界本身合法
        s.segmentationMinSegmentMs = 2000u; // 上界本身合法
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        REQUIRE(d.segmentationMode == "vad_only");
        REQUIRE(d.segmentationSensitivity == 100.0f);
        REQUIRE(d.segmentationMinSegmentMs == 2000u);
        REQUIRE(r.segmentationModeFallbacks == 0);
        REQUIRE(r.segmentationSensitivityFallbacks == 0);
        REQUIRE(r.segmentationMinSegmentMsFallbacks == 0);
    }
    // ① mode 越界(序号 7 不是白名单里的两档)→ valley + 计一次
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 42u, 7u); // base(26) + 16 = segmentationMode
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        REQUIRE(d.segmentationMode == "valley");
        REQUIRE(r.segmentationModeFallbacks == 1);
        REQUIRE(r.segmentationSensitivityFallbacks == 0);
        REQUIRE(r.segmentationMinSegmentMsFallbacks == 0);
    }
    // ② 灵敏度 **NaN** → 50 + 计一次。NaN 是这一档唯一必须单独守的形态:`x < lo || x > hi`
    //    对 NaN 恒假,只写范围比较的实现在这里会**静默放行**,而 NaN 一旦进了 PipelineConfig
    //    的灵敏度,下游所有比较都是假 —— 那种坏法不报错、只是结果不对。
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 46u, 0x7FC00000u); // base(26) + 20 = segmentationSensitivity(quiet NaN)
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        REQUIRE(d.segmentationSensitivity == 50.0f);
        REQUIRE(r.segmentationSensitivityFallbacks == 1);
        REQUIRE(r.segmentationModeFallbacks == 0);
    }
    // ③ 灵敏度 1e9(有限但越界)→ 同样回落默认,**不夹到 100**
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 46u, 0x4E6E6B28u); // 1.0e9f 的 IEEE-754 位模式
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        REQUIRE(d.segmentationSensitivity == 50.0f); // ← 夹到 100 的实现会让这条红(口径见头注)
        REQUIRE(r.segmentationSensitivityFallbacks == 1);
    }
    // ④ min_segment_ms 越界(下限 49 / 上限 2001 / 0 哨兵)三个值都要回落 120
    for (const std::uint32_t bad : {0u, 49u, 2001u, 0xFFFFFFFFu})
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 50u, bad); // base(26) + 24 = segmentationMinSegmentMs
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        INFO("bad min_segment_ms = " << bad);
        REQUIRE(d.segmentationMinSegmentMs == 120u);
        REQUIRE(r.segmentationMinSegmentMsFallbacks == 1);
        REQUIRE(r.segmentationSensitivityFallbacks == 0);
    }
}

TEST_CASE("OutputStateCodec:[SL-411] segmentation 半截(16<remaining<28)→ 拒载", "[output][state][sl411]")
{
    // 一整档 12 字节是同一个 commit 写下去的,「只有前 8 个字节」不可能是任何真实构建的产物。
    scvb::state::OutputState s;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    b.resize(24u + 2u + 16u + 8u); // remaining = 24,落在 (16,28) → 拒载
    scvb::state::OutputState d;
    REQUIRE_FALSE(scvb::state::decodeOutputState(b.data(), b.size(), d));
}

// ============================================================================
// [SL-416] analysis.vad 五字段 + analysis.transition_ramp_ms 随工程落盘(CFGS 尾扩 24 字节,abi 4→5)
//
// 契约面:docs/STATE_SCHEMA.md §一/§三、docs/contract-changes/20260914-sl416-vad-persist.md;
// 值域与默认值的真源 = masterPlan 02 §0.3 常量表(经 U24 收敛),C++ 侧单一真源 =
// `OutputStateCodec.h` 的 `kOutputVad*` / `kOutputTransitionRampMs*`。
// 本组四格把**搬运层**钉死(往返 / abi≤4 旧档六默认不计回落 / 越界回落**逐字段**计数 / 半截拒载);
// 「保存路径真的把 runtime_ 写进去了」与「加载路径真的恢复了、且重开后的 VAD 真按持久值跑」这两跳
// 在 tests/host 的 `HOST SL416`(编辑器那一跳离线不可达,缺口登记在那条用例的头注里)。
// ⚠ 本组**故意用字面量**钉规格值(−38/6/250/120/200/80、3..12、100..600…):断言取自被测常量会变成
// 恒真,字面量才把规格独立钉住一遍(与 SL-411 那一组同一条纪律)。
// ============================================================================

TEST_CASE("OutputStateCodec:[SL-416] vad 五字段 + ramp 往返 + 与前面几档互不串", "[output][state][sl416]")
{
    scvb::state::OutputState s;
    s.vadThresholdDb = -52.5f;
    s.vadHysteresisDb = 9.0f;
    s.vadHangoverMs = 330u;
    s.vadPaddingPreMs = 55u;
    s.vadPaddingPostMs = 260u;
    s.transitionRampMs = 140u;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    REQUIRE(b.size() == 24u + 2u + 52u + 1860u); // [SL-472] + channels 1860
    // 24 头 + "en" 2 + 13×u32(13×4 = 52)

    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.vadThresholdDb == -52.5f); // f32 走位模式落盘,一位不差地回来
    REQUIRE(d.vadHysteresisDb == 9.0f);
    REQUIRE(d.vadHangoverMs == 330u);
    REQUIRE(d.vadPaddingPreMs == 55u);
    REQUIRE(d.vadPaddingPostMs == 260u);
    REQUIRE(d.transitionRampMs == 140u);
    // 六项之外的字段一个都不许被这一档搅动(写反顺序 / 共用一个槽,这几条里至少一条会红)。
    REQUIRE(d.loudnessMode == "kw_integrated");
    REQUIRE(d.centerSlotPolicy == "priority_queue");
    REQUIRE(d.appliedLoudnessMode == "kw_integrated");
    REQUIRE(d.appliedCenterSlotPolicy == "priority_queue");
    REQUIRE(d.segmentationMode == "valley");
    REQUIRE(d.segmentationSensitivity == 50.0f);
    REQUIRE(d.segmentationMinSegmentMs == 120u);
    REQUIRE(r.vadThresholdDbFallbacks == 0);
    REQUIRE(r.vadHysteresisDbFallbacks == 0);
    REQUIRE(r.vadHangoverMsFallbacks == 0);
    REQUIRE(r.vadPaddingPreMsFallbacks == 0);
    REQUIRE(r.vadPaddingPostMsFallbacks == 0);
    REQUIRE(r.transitionRampMsFallbacks == 0);

    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    REQUIRE(b == b2); // 逐字节往返
}

TEST_CASE("OutputStateCodec:[SL-416] abi=4 旧 payload(无 vad/ramp 档)⇒ 六默认且不计回落", "[output][state][sl416]")
{
    // 这一格钉的是与 [SL-411] 同一条取舍(与 [SL-279] `applied := 当前值` **相反**):vad/ramp 六项的
    // 语义就是「当前设置」本身,旧工程确实没存过 → 取规格默认(−38/6/250/120/200/80,真源 02 §0.3),
    // 且**不计回落** —— 缺席不是「值不可信」,记成回落会让诊断行凭空多出六行噪声。
    // 这一格也是 A24 的机检形态:修前用户存盘重开读到的就是这一组默认。
    scvb::state::OutputState s;
    s.vadThresholdDb = -52.0f; // 先写成非默认,好证明下面读到的默认不是「本来就没写」
    s.vadHysteresisDb = 11.0f;
    s.vadHangoverMs = 500u;
    s.vadPaddingPreMs = 300u;
    s.vadPaddingPostMs = 380u;
    s.transitionRampMs = 200u;
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    b.resize(b.size() - 24 - 1860); // 砍掉 vad/ramp 与 [SL-472] channels 两整档 → abi=4 形态(尾长 28)
    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    REQUIRE(d.vadThresholdDb == -38.0f);
    REQUIRE(d.vadHysteresisDb == 6.0f);
    REQUIRE(d.vadHangoverMs == 250u);
    REQUIRE(d.vadPaddingPreMs == 120u);
    REQUIRE(d.vadPaddingPostMs == 200u);
    REQUIRE(d.transitionRampMs == 80u);
    REQUIRE(r.vadThresholdDbFallbacks == 0); // 缺席不算回落
    REQUIRE(r.vadHysteresisDbFallbacks == 0);
    REQUIRE(r.vadHangoverMsFallbacks == 0);
    REQUIRE(r.vadPaddingPreMsFallbacks == 0);
    REQUIRE(r.vadPaddingPostMsFallbacks == 0);
    REQUIRE(r.transitionRampMsFallbacks == 0);
}

TEST_CASE("OutputStateCodec:[SL-416] vad/ramp 越界 ⇒ 各字段**单独**回落默认并计数", "[output][state][sl416]")
{
    // 六个字段各自越界一次,计数器必须**分别**加一(合并计数会让诊断行说「vad 回落了 1 次」而实际六个
    // 字段全回落了 —— 与 [SL-279]/[SL-411] 那两组不合并是同一条理由)。
    const auto putU32At = [](std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x) {
        v[off] = static_cast<std::uint8_t>(x & 0xFF);
        v[off + 1] = static_cast<std::uint8_t>((x >> 8) & 0xFF);
        v[off + 2] = static_cast<std::uint8_t>((x >> 16) & 0xFF);
        v[off + 3] = static_cast<std::uint8_t>((x >> 24) & 0xFF);
    };
    // 先钉「在场且合法」的那一版(含两个边界值本身合法),避免下面几条实际上打在缺席档上。
    {
        scvb::state::OutputState s;
        s.vadThresholdDb = -10.0f; // 上界本身合法(且是「最不保守」的那一端)
        s.vadHysteresisDb = 12.0f; // 上界
        s.vadHangoverMs = 600u; // 上界
        s.vadPaddingPreMs = 20u; // 下界
        s.vadPaddingPostMs = 400u; // 上界
        s.transitionRampMs = 300u; // 上界
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        REQUIRE(d.vadThresholdDb == -10.0f);
        REQUIRE(d.vadHysteresisDb == 12.0f);
        REQUIRE(d.vadHangoverMs == 600u);
        REQUIRE(d.vadPaddingPreMs == 20u);
        REQUIRE(d.vadPaddingPostMs == 400u);
        REQUIRE(d.transitionRampMs == 300u);
        REQUIRE(r.vadThresholdDbFallbacks == 0);
        REQUIRE(r.transitionRampMsFallbacks == 0);
    }
    // ① threshold 两个越界方向 + **NaN**:NaN 是这一档必须单独守的形态(`x < lo || x > hi` 对 NaN
    //    恒假,只写范围比较的实现会**静默放行**,而 NaN 一旦进了 runtime_ → `cfg.vad.thresholdDb`,
    //    下游所有比较都是假 —— 那种坏法是静默的)。NaN 与 ±Inf 都走 `!(x >= lo && x <= hi)` 同一支。
    for (const std::uint32_t bad :
         {0xC2F00000u /* -120.0f */, 0x00000000u /* 0.0f */, 0x7FC00000u /* NaN */, 0x7F800000u /* +Inf */})
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 54u, bad); // base(26) + 28 = vadThresholdDb
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        INFO("bad threshold_db bits = " << bad);
        REQUIRE(d.vadThresholdDb == -38.0f); // ← 夹取到 −60 的实现会让这条红(口径:回落默认,不夹取)
        REQUIRE(r.vadThresholdDbFallbacks == 1);
        REQUIRE(r.vadHysteresisDbFallbacks == 0); // 不合并计数
    }
    // ② hysteresis 越界(下限 2.9 侧:用位模式钉 2.5f)+ 有限但超界的大值
    for (const std::uint32_t bad : {0x40200000u /* 2.5f */, 0x4E6E6B28u /* 1.0e9f */})
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, 58u, bad); // base(26) + 32 = vadHysteresisDb
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        INFO("bad hysteresis_db bits = " << bad);
        REQUIRE(d.vadHysteresisDb == 6.0f);
        REQUIRE(r.vadHysteresisDbFallbacks == 1);
        REQUIRE(r.vadThresholdDbFallbacks == 0);
    }
    // ③ 四个 u32 字段:各自的上/下越界值(含 0 哨兵与 0xFFFFFFFF)
    struct BadU32
    {
        std::size_t off;
        std::uint32_t value;
        std::uint32_t expected;
    };
    const BadU32 badU32[] = {
        {62u, 99u, 250u}, // hangover < 100
        {62u, 601u, 250u}, // hangover > 600
        {66u, 0u, 120u}, // pad_pre < 20
        {70u, 401u, 200u}, // pad_post > 400
        {70u, 0xFFFFFFFFu, 200u}, // pad_post 哨兵
        {74u, 19u, 80u}, // ramp < 20
        {74u, 301u, 80u}, // ramp > 300
    };
    for (const auto& t : badU32)
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        putU32At(b, t.off, t.value);
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        INFO("bad u32 at off " << t.off << " = " << t.value);
        REQUIRE(d.vadHangoverMs == (t.off == 62u ? t.expected : 250u));
        REQUIRE(d.vadPaddingPreMs == (t.off == 66u ? t.expected : 120u));
        REQUIRE(d.vadPaddingPostMs == (t.off == 70u ? t.expected : 200u));
        REQUIRE(d.transitionRampMs == (t.off == 74u ? t.expected : 80u));
        // 计数器**逐字段独立**:被点中的那个 == 1、其余五个 == 0(与 ① ② 两组同款)。
        // 第 1 轮复审②:这段断言此前缺失 —— 标题写了「各字段单独回落默认并计数」,而 `r` 只被
        // `decodeOutputState` 填、一次都没被读,于是「把某个 `++…Fallbacks` 误写成别的字段」这种
        // 改法整套一条都不红(六个计数器的唯一消费方是 `OutputProcessor.cpp` 那条诊断 `DBG`,
        // 没有第二处兜得住)。补上之后,这类误写由本格直接照出来。
        REQUIRE(r.vadHangoverMsFallbacks == (t.off == 62u ? 1u : 0u));
        REQUIRE(r.vadPaddingPreMsFallbacks == (t.off == 66u ? 1u : 0u));
        REQUIRE(r.vadPaddingPostMsFallbacks == (t.off == 70u ? 1u : 0u));
        REQUIRE(r.transitionRampMsFallbacks == (t.off == 74u ? 1u : 0u));
        REQUIRE(r.vadThresholdDbFallbacks == 0u); // 两个 f32 字段不受 u32 越界影响
        REQUIRE(r.vadHysteresisDbFallbacks == 0u);
    }
}

TEST_CASE("OutputStateCodec:[SL-416] vad/ramp 半截(28<remaining<52)→ 拒载", "[output][state][sl416]")
{
    // 一整档 24 字节是同一个 commit 写下去的,「只有前 8 / 20 个字节」不可能是任何真实构建的产物。
    for (const std::size_t extra : {8u, 20u})
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        b.resize(24u + 2u + 28u + extra); // remaining = 36 / 48,都落在 (28,52)
        scvb::state::OutputState d;
        INFO("truncated extra = " << extra);
        REQUIRE_FALSE(scvb::state::decodeOutputState(b.data(), b.size(), d));
    }
    // 边界本身合法:remaining = 28(abi=4 形态)与 52(完整档)都必须能解。
    {
        scvb::state::OutputState s;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        b.resize(24u + 2u + 28u); // 恰好 abi=4 的形态
        scvb::state::OutputState d;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d));
    }
}

// ============================================================================
// [SL-472] channels[15] 七项随工程落盘(CFGS 尾扩 15 × 124 = 1860 字节,abi 5→6)
//
// 契约面:docs/STATE_SCHEMA.md §一/§三、docs/contract-changes/20260927-sl472-channel-config-persist.md。
// 用户实测 J113:「配对、优先级、命名全部没有保存下来,主唱锁定也没有保存下来」。
// 本组把**搬运层**钉死(往返 / 编码侧截断 / abi≤5 旧档七项默认不计回落 / 非法值逐字段回落并计数 /
// 半截拒载);「保存路径真的读 runtime_」「加载路径真的写回 runtime_ 并推到广播区」两跳在 tests/host 的
// `HOST SL472`。
// ⚠ 本组**故意用字面量**钉规格值(5 / 0..10 / 0..7 / 24 码点 / 96 字节 / 记录 124 字节):断言取自被测
// 常量会变成恒真(与 SL-411/SL-416 两组同一条纪律)。
// 偏移口径("en" 语言,base = 26):channels 档起点 = 26 + 52 = 78;第 t 轨记录 = 78 + 124·t;
// 记录内 +0 enabled / +4 participate / +8 priority / +12 lead_lock / +16 lead_vol_exempt / +20 pair_id /
// +24 labelBytes / +28 label[96]。
// ============================================================================
namespace
{
constexpr std::size_t kSl472ChBase = 78u;
constexpr std::size_t kSl472Rec = 124u;

void sl472PutU32(std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x)
{
    v[off] = static_cast<std::uint8_t>(x & 0xFF);
    v[off + 1] = static_cast<std::uint8_t>((x >> 8) & 0xFF);
    v[off + 2] = static_cast<std::uint8_t>((x >> 16) & 0xFF);
    v[off + 3] = static_cast<std::uint8_t>((x >> 24) & 0xFF);
}

std::string sl472Repeat(const char* unit, int n)
{
    std::string s;
    for (int i = 0; i < n; ++i)
    {
        s += unit;
    }
    return s;
}
// 24 个「中」(U+4E2D,3 字节)= 72 字节;24 个 U+1F3A4(4 字节)= 96 字节,恰好顶满槽。
const char* const kZhong = "\xE4\xB8\xAD"; // U+4E2D
const char* const kMic = "\xF0\x9F\x8E\xA4"; // U+1F3A4(4 字节)
const char* const kHarmonyL = "\xE5\x92\x8C\xE5\xA3\xB0 L"; // 「和声 L」
const char* const kHarmonyR = "\xE5\x92\x8C\xE5\xA3\xB0 R"; // 「和声 R」

scvb::state::OutputState sl472NonDefault()
{
    scvb::state::OutputState s;
    // 每一项都至少在一条轨上取非默认值;不同轨取不同值,写串轨 / 共用槽会在逐项比对里现形。
    s.channels[0].label = "Lead Vox";
    s.channels[0].leadLock = true;
    s.channels[0].priority = 10u;
    s.channels[1].label = kHarmonyL;
    s.channels[1].pairId = 3u;
    s.channels[1].participateAutoPan = 0u; // 显式不参与
    s.channels[2].label = kHarmonyR;
    s.channels[2].pairId = 3u;
    s.channels[2].participateAutoPan = 1u; // 显式参与(与「未显式设置」2 分开存)
    s.channels[3].enabled = false;
    s.channels[3].priority = 0u;
    s.channels[4].leadVolExempt = true;
    s.channels[4].pairId = 7u;
    s.channels[13].label = sl472Repeat(kZhong, 24); // 24 码点 / 72 字节
    s.channels[14].label = sl472Repeat(kMic, 24); // 24 码点 / 96 字节(槽上限)
    s.channels[14].priority = 1u;
    return s;
}
} // namespace

TEST_CASE("OutputStateCodec:[SL-472] channels 七项往返 + 与前面几档互不串", "[output][state][sl472]")
{
    const scvb::state::OutputState s = sl472NonDefault();
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    REQUIRE(b.size() == 24u + 2u + 52u + 1860u); // 24 头 + "en" 2 + 前四档 52 + channels 15×124

    scvb::state::OutputState d;
    scvb::state::OutputDecodeReport r;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
    for (std::size_t t = 0; t < 15u; ++t)
    {
        INFO("channel index " << t);
        CHECK(d.channels[t].enabled == s.channels[t].enabled);
        CHECK(d.channels[t].label == s.channels[t].label);
        CHECK(d.channels[t].participateAutoPan == s.channels[t].participateAutoPan);
        CHECK(d.channels[t].priority == s.channels[t].priority);
        CHECK(d.channels[t].leadLock == s.channels[t].leadLock);
        CHECK(d.channels[t].leadVolExempt == s.channels[t].leadVolExempt);
        CHECK(d.channels[t].pairId == s.channels[t].pairId);
    }
    // 字面量再钉一遍几格(上面是「与输入相等」,这里是「与规格值相等」—— 夹具被改成默认值时上面恒真)。
    CHECK(d.channels[0].label == "Lead Vox");
    CHECK(d.channels[0].leadLock);
    CHECK(d.channels[0].priority == 10u);
    CHECK(d.channels[1].label == kHarmonyL);
    CHECK(d.channels[1].pairId == 3u);
    CHECK(d.channels[1].participateAutoPan == 0u);
    CHECK(d.channels[2].participateAutoPan == 1u);
    CHECK(d.channels[5].participateAutoPan == 2u); // 没动过的轨保持「未显式设置」
    CHECK_FALSE(d.channels[3].enabled);
    CHECK(d.channels[3].priority == 0u);
    CHECK(d.channels[4].leadVolExempt);
    CHECK(d.channels[4].pairId == 7u);
    CHECK(d.channels[13].label.size() == 72u);
    CHECK(d.channels[14].label.size() == 96u);
    // 七项之外一个都不许被这一档搅动。
    CHECK(d.loudnessMode == "kw_integrated");
    CHECK(d.appliedCenterSlotPolicy == "priority_queue");
    CHECK(d.segmentationMinSegmentMs == 120u);
    CHECK(d.vadThresholdDb == -38.0f);
    CHECK(d.transitionRampMs == 80u);
    CHECK(d.unknownTail.empty());
    CHECK(r.channelEnabledFallbacks == 0u);
    CHECK(r.channelLabelFallbacks == 0u);
    CHECK(r.channelParticipateFallbacks == 0u);
    CHECK(r.channelPriorityFallbacks == 0u);
    CHECK(r.channelLeadLockFallbacks == 0u);
    CHECK(r.channelLeadVolExemptFallbacks == 0u);
    CHECK(r.channelPairIdFallbacks == 0u);

    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    CHECK(b == b2); // 逐字节往返
}

TEST_CASE("OutputStateCodec:[SL-472] label 编码侧截断:≤24 码点、≤96 字节、不切半个码点", "[output][state][sl472]")
{
    const auto roundTrip = [](const std::string& label) {
        scvb::state::OutputState s;
        s.channels[6].label = label;
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        REQUIRE(b.size() == 24u + 2u + 52u + 1860u); // 定长槽:截不截都不改变档长
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        CHECK(r.channelLabelFallbacks == 0u); // 编码侧截出来的东西一定能被原样收回
        return d.channels[6].label;
    };
    // 25 个「中」→ 24 个(码点上限先到)。
    CHECK(roundTrip(sl472Repeat(kZhong, 25)) == sl472Repeat(kZhong, 24));
    // 30 个 4 字节码点 → 24 个 = 96 字节(两个上限同时到)。
    CHECK(roundTrip(sl472Repeat(kMic, 30)) == sl472Repeat(kMic, 24));
    // 100 个 ASCII → 24 个。
    CHECK(roundTrip(std::string(100, 'a')) == std::string(24, 'a'));
    // 23 个 ASCII + 1 个 4 字节码点 = 24 码点 / 27 字节:恰好在上限内,原样保留。
    CHECK(roundTrip(std::string(23, 'b') + kMic) == std::string(23, 'b') + kMic);
    // 内存里出现坏字节(0xFF)时在那里截止,而不是整条写成一个解码时会被判非法的串。
    std::string withBad = "ab";
    withBad.push_back(static_cast<char>(0xFF));
    withBad += "cd";
    CHECK(roundTrip(withBad) == "ab");
    // 空名原样空。
    CHECK(roundTrip(std::string()).empty());
}

TEST_CASE("OutputStateCodec:[SL-472] abi≤5 旧 payload(无 channels 档)⇒ 七项构造默认且不计回落",
          "[output][state][sl472]")
{
    // 与 [SL-411]/[SL-416] 同一条取舍(与 [SL-279] `applied := 当前值` **相反**):七项就是「当前设置」本身,
    // 旧工程确实没存过 → 取构造默认(= 旧构建重开后 runtime_.channels 的值),且**不计回落**。
    // 这一格也是 J113 的机检形态:修前用户存盘重开读到的就是这一组默认。
    // 每一种更旧的形态(abi=5/4/3/2/1)都走一遍:channels 档的缺席判定不能依赖前面哪一档在不在。
    for (const std::size_t tail : {52u, 28u, 16u, 8u, 0u})
    {
        const scvb::state::OutputState s = sl472NonDefault(); // 先写成非默认,好证明读到的默认不是「本来就没写」
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        b.resize(24u + 2u + tail);
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        INFO("tail bytes = " << tail);
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        for (std::size_t t = 0; t < 15u; ++t)
        {
            INFO("channel index " << t);
            CHECK(d.channels[t].enabled);
            CHECK(d.channels[t].label.empty());
            CHECK(d.channels[t].participateAutoPan == 2u); // 未显式设置 ⇒ [J83] 一律参与
            CHECK(d.channels[t].priority == 5u);
            CHECK_FALSE(d.channels[t].leadLock);
            CHECK_FALSE(d.channels[t].leadVolExempt);
            CHECK(d.channels[t].pairId == 0u);
        }
        CHECK(r.channelEnabledFallbacks == 0u); // 缺席不算回落
        CHECK(r.channelLabelFallbacks == 0u);
        CHECK(r.channelParticipateFallbacks == 0u);
        CHECK(r.channelPriorityFallbacks == 0u);
        CHECK(r.channelLeadLockFallbacks == 0u);
        CHECK(r.channelLeadVolExemptFallbacks == 0u);
        CHECK(r.channelPairIdFallbacks == 0u);
        CHECK(d.unknownTail.empty());
    }
}

TEST_CASE("OutputStateCodec:[SL-472] 非法值 ⇒ 该轨该项单独回落默认并按字段计数", "[output][state][sl472]")
{
    struct BadU32
    {
        std::size_t field; // 记录内偏移
        std::uint32_t value;
    };
    // 每个判据原子各打一格;边界本身(1 / 2 / 10 / 7)的「合法」由往返那一格覆盖。
    const BadU32 bads[] = {
        {0u, 2u}, // enabled 只认 0/1
        {4u, 3u}, // participate 只认 0/1/2
        {8u, 11u}, // priority > 10
        {8u, 0xFFFFFFFFu}, // priority 哨兵(负数 static_cast 过来就是这个形态)
        {12u, 2u}, // lead_lock
        {16u, 7u}, // lead_vol_exempt
        {20u, 8u}, // pair_id > 7
    };
    constexpr std::size_t kT = 4u; // 第 5 轨:它的 lead_vol_exempt / pair_id 在夹具里是非默认值
    for (const auto& bad : bads)
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        sl472PutU32(b, kSl472ChBase + kSl472Rec * kT + bad.field, bad.value);
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        INFO("field offset " << bad.field << " = " << bad.value);
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r)); // 单项坏值不拒载整块
        const auto& c = d.channels[kT];
        // 被点中的那一项回落构造默认,同一轨其余项保持夹具值(不是整轨回落)。
        CHECK(c.enabled == (bad.field == 0u ? true : s.channels[kT].enabled));
        CHECK(c.participateAutoPan == (bad.field == 4u ? 2u : s.channels[kT].participateAutoPan));
        CHECK(c.priority == (bad.field == 8u ? 5u : s.channels[kT].priority));
        CHECK(c.leadLock == (bad.field == 12u ? false : s.channels[kT].leadLock));
        CHECK(c.leadVolExempt == (bad.field == 16u ? false : s.channels[kT].leadVolExempt));
        CHECK(c.pairId == (bad.field == 20u ? 0u : s.channels[kT].pairId));
        // 计数器逐字段独立:被点中的 == 1,其余 == 0。
        CHECK(r.channelEnabledFallbacks == (bad.field == 0u ? 1u : 0u));
        CHECK(r.channelParticipateFallbacks == (bad.field == 4u ? 1u : 0u));
        CHECK(r.channelPriorityFallbacks == (bad.field == 8u ? 1u : 0u));
        CHECK(r.channelLeadLockFallbacks == (bad.field == 12u ? 1u : 0u));
        CHECK(r.channelLeadVolExemptFallbacks == (bad.field == 16u ? 1u : 0u));
        CHECK(r.channelPairIdFallbacks == (bad.field == 20u ? 1u : 0u));
        CHECK(r.channelLabelFallbacks == 0u);
        // 别的轨与前面几档不受牵连。
        CHECK(d.channels[0].label == "Lead Vox");
        CHECK(d.channels[1].pairId == 3u);
        CHECK(d.vadThresholdDb == -38.0f);
    }
    // 计数按字段在 15 轨上累加:三条轨的 pair_id 都坏 ⇒ pair_id 计 3。
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        for (const std::size_t t : {1u, 2u, 14u})
        {
            sl472PutU32(b, kSl472ChBase + kSl472Rec * t + 20u, 99u);
        }
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        CHECK(r.channelPairIdFallbacks == 3u);
        CHECK(d.channels[1].pairId == 0u);
        CHECK(d.channels[4].pairId == 7u);
    }
}

TEST_CASE("OutputStateCodec:[SL-472] label 非法 ⇒ 该轨名回落空串并计数,不牵连同轨其余项", "[output][state][sl472]")
{
    // 每个输入只打中一个判据原子。
    struct BadLabel
    {
        const char* what;
        std::uint32_t labelBytes;
        std::vector<std::uint8_t> bytes;
    };
    const std::vector<BadLabel> bads = {
        {"labelBytes > 96", 97u, {0x61}},
        {"lone continuation byte", 2u, {0x61, 0x80}},
        {"invalid lead byte 0xFF", 1u, {0xFF}},
        {"truncated 3-byte sequence", 2u, {0xE4, 0xB8}},
        {"overlong encoding of slash", 2u, {0xC0, 0xAF}},
        {"UTF-16 surrogate U+D800", 3u, {0xED, 0xA0, 0x80}},
        {"above U+10FFFF", 4u, {0xF4, 0x90, 0x80, 0x80}},
        {"embedded NUL", 3u, {0x61, 0x00, 0x62}},
        {"25 code points", 25u, std::vector<std::uint8_t>(25u, 0x78)},
    };
    for (const auto& bad : bads)
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        const std::size_t rec = kSl472ChBase; // 第 1 轨:名字 "Lead Vox"、lead_lock 开、优先级 10
        sl472PutU32(b, rec + 24u, bad.labelBytes);
        for (std::size_t i = 0; i < bad.bytes.size(); ++i)
        {
            b[rec + 28u + i] = bad.bytes[i];
        }
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        INFO("bad label: " << bad.what);
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        CHECK(d.channels[0].label.empty());
        CHECK(r.channelLabelFallbacks == 1u);
        CHECK(d.channels[0].leadLock); // 同轨其余项照常
        CHECK(d.channels[0].priority == 10u);
        CHECK(d.channels[1].label == kHarmonyL); // 别的轨照常
        CHECK(r.channelPriorityFallbacks == 0u);
    }
    // 边界本身合法:恰好 24 码点 / 96 字节(夹具第 15 轨)与 labelBytes = 0(空名)。
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        scvb::state::OutputState d;
        scvb::state::OutputDecodeReport r;
        REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d, &r));
        CHECK(d.channels[14].label == sl472Repeat(kMic, 24));
        CHECK(d.channels[7].label.empty());
        CHECK(r.channelLabelFallbacks == 0u);
    }
}

TEST_CASE("OutputStateCodec:[SL-472] channels 半截(52<remaining<1912)→ 拒载;边界 52 / 1912 可解",
          "[output][state][sl472]")
{
    // 一整档 1860 字节是同一个构建写下去的,「只有前几条记录」不可能是任何真实构建的产物。
    for (const std::size_t tail : {53u, 52u + 124u, 52u + 1859u})
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        b.resize(24u + 2u + tail);
        scvb::state::OutputState d;
        INFO("tail bytes = " << tail);
        CHECK_FALSE(scvb::state::decodeOutputState(b.data(), b.size(), d));
    }
    for (const std::size_t tail : {52u, 1912u})
    {
        const scvb::state::OutputState s = sl472NonDefault();
        std::vector<std::uint8_t> b;
        REQUIRE(scvb::state::encodeOutputState(s, b));
        b.resize(24u + 2u + tail);
        scvb::state::OutputState d;
        INFO("tail bytes = " << tail);
        CHECK(scvb::state::decodeOutputState(b.data(), b.size(), d));
    }
}

TEST_CASE("OutputStateCodec:unknownTail 解码保留 + 编码原样回写", "[output][state]")
{
    scvb::state::OutputState s;
    s.loudnessMode = "rms";
    s.centerSlotPolicy = "lead_exclusive";
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    // 模拟未来小版本追加:已知字段之后追加 4 字节未知尾部。
    // [SL-411] 起「已知字段」到 segmentation 那一档为止(尾长 28),[SL-416] 起推到 vad/ramp 那一档
    // (尾长 52),[SL-472] 起推到 channels[15] 那一档(尾长 1912),所以这 4 个字节是**第六档**的未知尾部
    // (remaining = 1916)—— 这正是 unknownTail 该生效的形态。
    b.push_back(0xDE);
    b.push_back(0xAD);
    b.push_back(0xBE);
    b.push_back(0xEF);
    scvb::state::OutputState d;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d));
    REQUIRE(d.loudnessMode == "rms");
    REQUIRE(d.centerSlotPolicy == "lead_exclusive");
    REQUIRE(d.unknownTail.size() == 4u); // 未知尾部保留
    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    REQUIRE(b == b2); // 逐字节回写
}

TEST_CASE("OutputStateCodec:非 en 的 uiLanguage 偏移(base=24+langBytes)推导", "[output][state]")
{
    scvb::state::OutputState s;
    s.uiLanguage = "zh-CN"; // 5 字节(非默认 "en" 2 字节),验证 base=24+langBytes 推导
    s.loudnessMode = "rms";
    s.centerSlotPolicy = "lead_exclusive";
    std::vector<std::uint8_t> b;
    REQUIRE(scvb::state::encodeOutputState(s, b));
    REQUIRE(b.size() == 24u + 5u + 52u + 1860u); // [SL-472] + channels 1860
    // 24 头 + 5 语言 + 13×u32(当前 2 + applied 2 + seg 3* + vad/ramp 6*)
    scvb::state::OutputState d;
    REQUIRE(scvb::state::decodeOutputState(b.data(), b.size(), d));
    REQUIRE(d.uiLanguage == "zh-CN");
    REQUIRE(d.loudnessMode == "rms");
    REQUIRE(d.centerSlotPolicy == "lead_exclusive");
    std::vector<std::uint8_t> b2;
    REQUIRE(scvb::state::encodeOutputState(d, b2));
    REQUIRE(b == b2); // 逐字节一致
}

TEST_CASE("Output state 容器:旧版读新 CFGS(高 abi)→ RejectedNewer + 原样回写", "[output][state][abi]")
{
    // 复评重要②:旧版(abi=1)读到含 loudness_mode/center_slot_policy 的新(abi=2)blob → RejectedNewer
    // + preservedOriginal 原样回写,绝不把用户 CFGS 覆盖成默认(CLAUDE.md §7.3 / STATE_SCHEMA)。
    // 模拟「旧版读新」:把容器 abi 抬到 kCurrentAbi+1(相对量)代表未来/更高版本。
    scvb::state::OutputState s;
    s.groupId = 5;
    s.loudnessMode = "peak_dbfs";
    s.centerSlotPolicy = "even_spread";
    std::vector<std::uint8_t> cfg;
    REQUIRE(scvb::state::encodeOutputState(s, cfg));

    scvb::state::StateChunks chunks;
    chunks.abi = scvb::state::kCurrentAbi + 1; // 未来 abi(旧版读新)
    chunks.set(scvb::state::kFourccCfgs, cfg);
    std::vector<std::uint8_t> enc;
    REQUIRE(scvb::state::encodeContainer(chunks, enc));

    scvb::state::StateChunks out;
    scvb::state::StateLoadResult res = scvb::state::loadState(enc.data(), enc.size(), out);
    REQUIRE(res.status == scvb::state::StateLoadStatus::RejectedNewer);
    REQUIRE(res.preservedOriginal == enc); // 原样回写,不毁高版本数据
}

TEST_CASE("Output state 容器:重建 PRMS/CFGS 时 FEAT/CRVS 原样回写", "[output][state]")
{
    // 模拟 getStateInformation:load 一次含 FEAT/CRVS 的容器,原位替换 PRMS/CFGS 后 encode,
    // FEAT/CRVS 必须逐字节保留(T19 未知 fourcc 回写纪律)。
    const std::vector<std::uint8_t> prms0 = {0x50, 0x30}; // "P0"
    const std::vector<std::uint8_t> cfgs0 = {0x43, 0x30}; // "C0"
    scvb::state::StateChunks chunks;
    chunks.abi = scvb::state::kCurrentAbi;
    chunks.set(scvb::state::kFourccPrms, prms0);
    chunks.set(scvb::state::kFourccCfgs, cfgs0);
    const std::vector<std::uint8_t> feat = {0xDE, 0xAD, 0xBE, 0xEF};
    const std::vector<std::uint8_t> crvs = {0x01, 0x00, 0x02, 0x0F, 0xAA, 0xBB};
    chunks.chunks.push_back(scvb::state::Chunk{scvb::state::kFourccFeat, feat});
    chunks.chunks.push_back(scvb::state::Chunk{scvb::state::kFourccCrvs, crvs});
    std::vector<std::uint8_t> enc;
    REQUIRE(scvb::state::encodeContainer(chunks, enc));

    scvb::state::StateChunks loaded;
    REQUIRE(scvb::state::loadState(enc.data(), enc.size(), loaded).status == scvb::state::StateLoadStatus::Ok);

    // 重建:原位替换 PRMS/CFGS(abi 保持当前)。
    loaded.abi = scvb::state::kCurrentAbi;
    loaded.set(scvb::state::kFourccPrms, std::vector<std::uint8_t>{0x50, 0x31}); // "P1"
    loaded.set(scvb::state::kFourccCfgs, std::vector<std::uint8_t>{0x43, 0x31}); // "C1"
    std::vector<std::uint8_t> enc2;
    REQUIRE(scvb::state::encodeContainer(loaded, enc2));

    scvb::state::StateChunks round;
    REQUIRE(scvb::state::loadState(enc2.data(), enc2.size(), round).status == scvb::state::StateLoadStatus::Ok);
    REQUIRE(round.find(scvb::state::kFourccPrms)->payload == std::vector<std::uint8_t>{0x50, 0x31});
    REQUIRE(round.find(scvb::state::kFourccCfgs)->payload == std::vector<std::uint8_t>{0x43, 0x31});
    REQUIRE(round.find(scvb::state::kFourccFeat)->payload == feat); // 原样保留
    REQUIRE(round.find(scvb::state::kFourccCrvs)->payload == crvs); // 原样保留
}

TEST_CASE("[J66] 改组切换后 sources 读新组环 + 旧 slot 释放(缺陷1 语义)", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // group 1:Input ch1 写环,Output claim + attach。
    InputSession in1(backend, 1001);
    in1.setChannelId(1);
    REQUIRE(in1.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in1.heartbeat(1100);
    float b1[16] = {};
    for (int i = 0; i < 16; ++i)
    {
        b1[i] = 1.0f;
    }
    scvb::AudioRing::write(in1.audioRing().acquire(), 0, b1, 16);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    REQUIRE(out.mixSource(1).bound());
    float d0[16] = {};
    REQUIRE(out.mixSource(1).read(0, d0, 16));
    REQUIRE(d0[0] == 1.0f); // 读 group 1 环

    // group 2:Input ch1 写不同数据。
    InputSession in2(backend, 1002);
    in2.setChannelId(1);
    in2.setGroupId(2);
    REQUIRE(in2.prepare(48000, 512, 1, 1300) == InputClaimState::kActive);
    in2.heartbeat(1400);
    float b2[16] = {};
    for (int i = 0; i < 16; ++i)
    {
        b2[i] = 2.0f;
    }
    scvb::AudioRing::write(in2.audioRing().acquire(), 0, b2, 16);

    // 切组:旧 slot 释放、旧绑定解除、新组 claim + attach 新环。
    REQUIRE(out.changeGroup(2, 48000, 512, 1500) == OutputClaimState::kActive);

    scvb::Registry p1(backend, 1);
    REQUIRE(p1.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(p1.outputSlot()->state.load() == kSlotFree); // 旧 group 1 OutputSlot 释放

    REQUIRE(out.mixSource(1).bound());
    float d1[16] = {};
    REQUIRE(out.mixSource(1).read(0, d1, 16));
    REQUIRE(d1[0] == 2.0f); // 读新 group 2 环,不再是旧 group 1 环
}

TEST_CASE("observer 态 tick 会 reap pending 句柄(缺陷2)", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // 统一用真实稳态时钟作时间基准,保证 claim 心跳新鲜度与 500ms 宽限期口径一致。
    const scvb::u64 base = scvb::steadyNowMs();

    // a 占 group 2。
    OutputSession a(backend, 2001);
    REQUIRE(a.prepare(48000, 512, base) == OutputClaimState::kActive);
    REQUIRE(a.changeGroup(2, 48000, 512, base + 100) == OutputClaimState::kActive);

    // group 1 的 Input 写环,使 b 在 group 1 attach audio 环。
    InputSession in(backend, 1001);
    in.setChannelId(1);
    REQUIRE(in.prepare(48000, 512, 1, base) == InputClaimState::kActive);
    in.heartbeat(base + 100);
    float buf[16] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16);

    // b 在 group 1 活跃(attach group 1 audio 环)。
    OutputSession b(backend, 2002);
    REQUIRE(b.prepare(48000, 512, base + 200) == OutputClaimState::kActive);

    // 切到被占 group 2 → observer(a 心跳距 base+300 仅 200ms,仍新鲜,非 stale 接管)。
    REQUIRE(b.changeGroup(2, 48000, 512, base + 300) == OutputClaimState::kObserver);
    REQUIRE(b.pendingReleaseCount() > 0);

    // observer 分支 tick → reap:宽限期 500ms 届满后 pending 清空(缺陷2 修复,否则映射积累)。
    b.tick(base + 1000);
    REQUIRE(b.pendingReleaseCount() == 0);
}

TEST_CASE("[J66] changeGroup 后新组同 idx 轨重新过 200ms 注入延迟(第5轮)", "[output][session]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // group 1:Input ch3 上线,Output 注入满 200ms。
    InputSession in1(backend, 1001);
    in1.setChannelId(3);
    REQUIRE(in1.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in1.heartbeat(1100);
    float buf1[16] = {};
    scvb::AudioRing::write(in1.audioRing().acquire(), 0, buf1, 16);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.tick(1300); // 首次上线(onlineSinceMs=1300)
    out.tick(1600); // ≥200ms → injectMask 置 ch3
    REQUIRE((out.injectMask() & (1u << 2)) != 0);

    // group 2:Input ch3 上线(同 idx)。
    InputSession in2(backend, 1002);
    in2.setChannelId(3);
    in2.setGroupId(2);
    REQUIRE(in2.prepare(48000, 512, 1, 1600) == InputClaimState::kActive);
    in2.heartbeat(1700);
    float buf2[16] = {};
    scvb::AudioRing::write(in2.audioRing().acquire(), 0, buf2, 16);

    // 切到 group 2:per-channel 跟踪被重置 → 同 idx 轨首次上线必须重新过 200ms 注入延迟。
    REQUIRE(out.changeGroup(2, 48000, 512, 1800) == OutputClaimState::kActive);

    out.tick(1900); // 新组 ch3 首次上线:injectMask 不应立即置位(旧 onlinePrev_ 残留会绕过延迟)
    scvb::Registry probe2(backend, 2);
    REQUIRE(probe2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE((probe2.connectedMask() & (1u << 2)) != 0); // ch3 在线(未被陈旧 write_head 误判挂起)
    REQUIRE((out.injectMask() & (1u << 2)) == 0); // 200ms 注入延迟重新计时

    out.tick(2200); // 1900+300ms ≥200ms → 注入
    REQUIRE((out.injectMask() & (1u << 2)) != 0);
}

// ---------------------------------------------------------------------------
// T37 三轮 A 族回归:失准计数必须能自行撤下。
// 真机症状:「误 bypass 一个 Input → Output 正确报失准;重开 Input、音频链路恢复正常,
// 但 Output 的失准警告一直不消失」。根因是上桥的 misalignCount 直接用了进程寿命累计的
// gapCount —— 只增不减,恢复健康也撤不下横幅。
// ---------------------------------------------------------------------------

TEST_CASE("挂起(suspended)与失准分开呈现:bypass 走挂起,不走失准", "[output][session][t37]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);

    float buf[32] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 32); // write_head = 32

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.tick(1300);

    auto& src = out.mixSource(3);
    REQUIRE(src.bound());

    // ① 先成功读一次(primed);冷启动追赶期不计失准,故此前计数必须是 0。
    std::vector<float> dst(32, 0.0f);
    REQUIRE(src.read(0, dst.data(), 16));
    REQUIRE(out.gapCount(3) == 0);

    // 走带在跑:停流判定的前提(走带停住时写头本来就该冻着,那不是故障)。
    out.setTransportPlaying(true);

    // ② 读位置越过写头(等价于 Input 被 bypass、不再推进 write_head)。
    //    这是**写方停滞**,不是失准 —— gapCount 不动,只留饿读痕迹。
    REQUIRE_FALSE(src.read(32, dst.data(), 16));
    REQUIRE(out.gapCount(3) == 0);

    // ③ 短停(<kSuspendStallMs = 500ms)零信号:宿主在 -inf 段挂起 Input 又很快恢复,
    //    不该闪一次「失准」再自愈(v5 实测 P1-7)。
    out.tick(1400);
    CHECK(out.misalignCountRecent(3) == 0);

    // ④ 停滞坐实(写头自 1300 起没动过,已 >500ms)→ **挂起**态亮起,而不是失准
    //    (统筹裁定丙案:写方停着与读方跟丢是两件事,各有各的位)。
    in.heartbeat(1900);
    out.tick(1900);
    CHECK(out.channelConn(3, 9999).suspended);
    CHECK(out.misalignCountRecent(3) == 0); // 全程都不是失准

    // ⑤ **只是心跳还在、不再产生新的缺口/饿读,不算恢复**(v4 实测 P0-2 的假恢复):
    //    Input 被 bypass 后本轨转 suspended 退出注入集,read() 不再被调用,痕迹自然停止增长 ——
    //    此时若判恢复,状态会在实际仍无声时撤下。写头没动,挂起必须保持。
    in.heartbeat(3200);
    out.tick(3200);
    CHECK(out.channelConn(3, 9999).suspended);

    // ⑥ 数据真的恢复推进(写头前移)→ 挂起立刻撤下(它描述的是「此刻在不在出数据」,
    //    没有恢复窗要等 —— 那是失准才需要的迟滞)。
    scvb::AudioRing::write(in.audioRing().acquire(), 32, buf, 32); // write_head = 64
    in.heartbeat(3300);
    out.tick(3300);
    CHECK_FALSE(out.channelConn(3, 9999).suspended);
    CHECK(out.misalignCountRecent(3) == 0);

    // ⑦ 再次停流 → 重新亮起(不是一次性)。
    //    **要两次失败读**:写方是否在推进得比较两次采样才判得出。第一次失败之后写头没再动,
    //    第二次才能定性成「写方停着」(只有一次的话按「写方在推进、读方跑过头」算真失准 ——
    //    那是另一件事,见 ShmRingMixSource 的成因分流)。
    REQUIRE_FALSE(src.read(128, dst.data(), 16));
    REQUIRE_FALSE(src.read(128, dst.data(), 16));
    in.heartbeat(4900);
    out.tick(4900); // 写头自 3300 起没动过,已 >500ms → 第二次挂起
    CHECK(out.channelConn(3, 9999).suspended);
}

TEST_CASE("T37-C 命令环 kSetPriority 派发到 Output(不再静默丢弃)", "[output][session][ctrl][t37]")
{
    // 真机症状:Input 拖优先级滑杆 → remoteSetPriority → 命令环 → Output 排空丢弃 → 值永不生效。
    // consumeCommands 此前的循环体是空的;本例断言记录确实被派发出来。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    // Input 侧生产一条 kSetPriority(与 InputProcessor::bridgeRemoteSetPriority 同款调用)。
    scvb::CtrlPlane input(backend, 1);
    REQUIRE(input.open() == scvb::InitResult::kOk);
    REQUIRE(input.enqueue(4, scvb::CtrlOp::kSetPriority, 7));

    scvb::u32 value = 0;
    CHECK_FALSE(out.takeRemotePriority(4, value)); // tick 之前没有待应用值

    out.tick(1100); // consumeCommands 在 tick 内
    REQUIRE(out.takeRemotePriority(4, value));
    CHECK(value == 7);

    // 取走即消费:不重复应用。
    CHECK_FALSE(out.takeRemotePriority(4, value));

    // 越界值钳到 0..10(Input 侧已 clamp,这里是读方自保)。
    REQUIRE(input.enqueue(4, scvb::CtrlOp::kSetPriority, 999));
    out.tick(1200);
    REQUIRE(out.takeRemotePriority(4, value));
    CHECK(value == 10);

    // 同一拍多条只留最后一条(值语义,不是增量)。
    REQUIRE(input.enqueue(9, scvb::CtrlOp::kSetPriority, 2));
    REQUIRE(input.enqueue(9, scvb::CtrlOp::kSetPriority, 5));
    out.tick(1300);
    REQUIRE(out.takeRemotePriority(9, value));
    CHECK(value == 5);

    // 未知 op 不得中断排空,也不得产生待应用值。
    REQUIRE(input.enqueue(6, static_cast<scvb::CtrlOp>(0xFE), 3));
    out.tick(1400);
    CHECK_FALSE(out.takeRemotePriority(6, value));
}

TEST_CASE("T37-A 特征拉取端到端:Input 写 feat 段 → Output FrameStore 记账覆盖", "[output][session][feat][t37]")
{
    // 真机症状 L-6:采集开着、播放一段后,分析区显示「当前范围内无采集数据」「已分析区域共 0 段」,
    // 分析按钮点不了。根因是 Output 侧完全没接 feat 读侧 —— FeatPuller/FrameStore 只在 tests/ 里
    // 出现过,Input 兢兢业业写了一路特征,对面没人开那个段。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(2);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    REQUIRE(in.featRing().bound());

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.setCaptureEnabled(true); // 采集闸:ChannelFrames 默认 readOnly,不开闸拉了也不记账

    // 让该轨过 [J32] 注入延迟并进 connected_mask —— pullTick 的 activeMask 只拉在线轨。
    float audio[64] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, audio, 64);
    out.tick(1300);
    out.tick(1600);

    // Input 侧产特征:startRun 定位时间线原点,再喂满若干 hop(10ms @48k = 480 样本/hop)。
    in.featRing().setCapturing(true);
    in.featRing().startRun(0);
    std::vector<float> mono(480 * 20, 0.25f); // 20 hop 的非静音信号
    const float* planar[1] = {mono.data()};
    const int wrote = in.featRing().processBlock(planar, static_cast<int>(mono.size()));
    REQUIRE(wrote > 0);

    // Output 拉取(在 tick 内)。
    out.tick(1700);

    const auto& frames = out.frameStore().channel(2);
    const std::uint64_t covered = frames.coveredHops(scvb::analysis::HopRange{0, static_cast<std::uint64_t>(wrote)});
    CHECK(covered == static_cast<std::uint64_t>(wrote)); // ← 修复前恒为 0
    CHECK(frames.coversFully(scvb::analysis::HopRange{0, 1}));

    // 采集关 → 回只读,已记的覆盖不丢(ADR-007)。
    out.setCaptureEnabled(false);
    out.tick(1800);
    CHECK(frames.coveredHops(scvb::analysis::HopRange{0, static_cast<std::uint64_t>(wrote)}) == covered);
}

namespace
{
// 确定性测试信号(48kHz 单声道);gain≠1 = 「用户在 Input 前面插了个改过参数的处理器」。
std::vector<float> fpSignal(int samples, float gain)
{
    std::vector<float> v(static_cast<std::size_t>(samples));
    for (int i = 0; i < samples; ++i)
    {
        const double t = static_cast<double>(i) / 48000.0;
        const double env = 0.3 + 0.25 * std::sin(2.0 * 3.14159265358979 * 0.7 * t);
        v[static_cast<std::size_t>(i)] = static_cast<float>(gain * env * std::sin(2.0 * 3.14159265358979 * 440.0 * t));
    }
    return v;
}

// 模拟 InputProcessor::drainFpReports:[A] 攒的 fp 由 [M] 转投本 slot 的 ctrl 命令环。
std::uint32_t relayFpReports(scvb::FeatRing& ring, scvb::CtrlPlane& ctrl, scvb::u32 channel)
{
    scvb::u64 values[32] = {};
    const auto n = ring.drainFpReports(values, 32);
    for (std::uint32_t i = 0; i < n; ++i)
    {
        REQUIRE(ctrl.enqueue(channel, scvb::CtrlOp::kFpReport, values[i]));
    }
    return n;
}

// 每拍推进一次音频写头再 tick。evaluateChannels 的在线判据含「最近 500ms 内确有新帧写入」,
// 只在开头写一次的话该轨几拍之后就掉出 connected_mask,pullTick 会整轨跳过。
// Output 自己也要「在被宿主调用」(bumpBlockCounter = processBlock 首行,[J52]):只推 Input 写头、
// Output 的块计数一动不动,正是 KI-6 的停调形状 —— 看门狗 0.5 s 后会闩住全部轨。修 H5 之前这里
// 不推也照样绿,只是因为那时看门狗清 mask 只清一拍。
void fpTickOnline(OutputSession& out, InputSession& in, scvb::u64 nowMs, std::int64_t& audioPos)
{
    float chunk[64] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), audioPos, chunk, 64);
    audioPos += 64;
    out.bumpBlockCounter();
    in.heartbeat(nowMs);
    out.tick(nowMs);
}

// 喂满整段信号(512 一块,模拟宿主块流)。
void fpFeed(scvb::FeatRing& ring, const std::vector<float>& mono)
{
    const int total = static_cast<int>(mono.size());
    for (int off = 0; off < total; off += 512)
    {
        const int n = std::min(512, total - off);
        const float* p = mono.data() + off;
        const float* planar[2] = {p, nullptr};
        ring.processBlock(planar, n);
    }
}
} // namespace

TEST_CASE("SL-177 端到端:采集 → 上游改动 → Output 该轨 stale", "[output][session][ctrl][fingerprint]")
{
    // 用户实测:在 Input 前面加了 EQ 并修改,Output 侧没有任何「素材变了,建议重新采集」的提示。
    // 通路 = Input [A] 算 tile 指纹 → [M] 排水投 ctrl 命令环 → Output [M] 消费并与 FrameStore
    // 基线比对(04 §4.5 / J46)。本例正反各走一遍:同一段音频不得报 stale,换过的音频必须报。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(2);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    REQUIRE(in.featRing().bound());

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.setCaptureEnabled(true);

    // 该轨过 [J32] 注入延迟进 connected_mask(pullTick 只拉在线轨)。
    std::int64_t audioPos = 0;
    fpTickOnline(out, in, 1300, audioPos);
    fpTickOnline(out, in, 1600, audioPos);

    // ---- ① 采集:Input 写 4 秒特征,Output 拉进 FrameStore 成为基线 ----
    const std::vector<float> original = fpSignal(48000 * 4, 1.0f);
    in.featRing().setCapturing(true);
    in.featRing().startRun(0);
    fpFeed(in.featRing(), original);
    for (int i = 0; i < 8; ++i) // pullIncremental 每拍最多 256 hop,多拍几次拉满 400 hop
    {
        fpTickOnline(out, in, 1700 + static_cast<scvb::u64>(i) * 40, audioPos);
    }
    REQUIRE(out.frameStore().channel(2).coversFully(scvb::analysis::HopRange{0, 300}));
    // 采集期间不上报 fp(此刻这一秒正在被写成新基线,拿它跟自己比毫无意义)。
    scvb::u64 drained[32] = {};
    CHECK(in.featRing().drainFpReports(drained, 32) == 0);

    scvb::CtrlPlane inputCtrl(backend, 1);
    REQUIRE(inputCtrl.open() == scvb::InitResult::kOk);

    // ---- ② 采集关 + 重播**同一段**音频 → 指纹一致 → 不得 stale(反向验证)----
    out.setCaptureEnabled(false);
    in.featRing().setCapturing(false);
    in.featRing().startRun(0);
    fpFeed(in.featRing(), original);
    const auto sameCount = relayFpReports(in.featRing(), inputCtrl, 2);
    REQUIRE(sameCount >= 3); // 4 秒音频 ⇒ 至少 3 个完整 tile
    out.tick(2100);
    CHECK(out.fpTilesChecked(2) == sameCount);
    CHECK(out.fpTilesMismatched(2) == 0);
    CHECK_FALSE(out.channelStale(2)); // ← 素材没变就绝不能提示

    // ---- ③ 用户在 Input 前面插了 EQ 并改了参数 → 指纹失配 → 该轨 stale ----
    in.featRing().startRun(0);
    fpFeed(in.featRing(), fpSignal(48000 * 4, 0.5f));
    REQUIRE(relayFpReports(in.featRing(), inputCtrl, 2) >= 3);
    out.tick(2200);
    CHECK(out.fpTilesMismatched(2) >= 3); // 连续 3 秒失配才定谳(滞回)
    CHECK(out.channelStale(2)); // ← 修复前这里恒 false(命令环只排空不消费)

    // 只影响该轨,不牵连别的轨。
    CHECK_FALSE(out.channelStale(1));
    CHECK_FALSE(out.channelStale(3));

    // ---- ④ 改回原样重播 → 提示自行撤下(只提示、可自愈,不阻断任何操作)----
    in.featRing().startRun(0);
    fpFeed(in.featRing(), original);
    REQUIRE(relayFpReports(in.featRing(), inputCtrl, 2) >= 3);
    out.tick(2300);
    CHECK(out.fpTilesMismatched(2) == 0);
    CHECK_FALSE(out.channelStale(2));
}

TEST_CASE("SL-177 闭环:照着 ⚠ 重新采集 → 提示撤下", "[output][session][ctrl][fingerprint]")
{
    // ⚠ 的行动号召是「建议重新采集」。重采集期间采集是 ON 的,而采集 ON 期间 Input 一条
    // fp_report 都不发 —— 自愈路径此刻是断的。若不在「拉到新特征」这一跳上清账,用户照做之后
    // ⚠ 原样挂着,只能靠再关一次采集重播一遍才撤下。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(2);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.setCaptureEnabled(true);
    std::int64_t audioPos = 0;
    fpTickOnline(out, in, 1300, audioPos);
    fpTickOnline(out, in, 1600, audioPos);

    // 采集 4 秒建立基线。
    const std::vector<float> original = fpSignal(48000 * 4, 1.0f);
    in.featRing().setCapturing(true);
    in.featRing().startRun(0);
    fpFeed(in.featRing(), original);
    for (int i = 0; i < 8; ++i)
    {
        fpTickOnline(out, in, 1700 + static_cast<scvb::u64>(i) * 40, audioPos);
    }
    REQUIRE(out.frameStore().channel(2).coversFully(scvb::analysis::HopRange{0, 300}));

    scvb::CtrlPlane inputCtrl(backend, 1);
    REQUIRE(inputCtrl.open() == scvb::InitResult::kOk);

    // 关采集 + 上游改了 → stale。
    out.setCaptureEnabled(false);
    in.featRing().setCapturing(false);
    in.featRing().startRun(0);
    fpFeed(in.featRing(), fpSignal(48000 * 4, 0.5f));
    REQUIRE(relayFpReports(in.featRing(), inputCtrl, 2) >= 3);
    out.tick(2100);
    REQUIRE(out.channelStale(2));

    // 用户照做:重新开采集,回到工程开头再播一遍(改过的素材这次被录成新基线)。
    out.setCaptureEnabled(true);
    in.featRing().setCapturing(true);
    in.featRing().startRun(0); // 回卷 seek:读侧下一拍看到 write_hop 回退并重置游标
    fpTickOnline(out, in, 2200, audioPos);
    fpFeed(in.featRing(), fpSignal(48000 * 4, 0.5f));
    for (int i = 0; i < 8; ++i)
    {
        fpTickOnline(out, in, 2240 + static_cast<scvb::u64>(i) * 40, audioPos);
    }
    // Output 一拉到新特征就清账 —— 旧判定所依据的基线正在被改写。
    CHECK(out.fpTilesChecked(2) == 0);
    CHECK_FALSE(out.channelStale(2)); // ← 修复前会一直挂着,只能靠再关一次采集重播才撤下
}

// ===========================================================================
// [SL-254 / J95①] setNonRealtime —— 离线渲染下跳过 [J32] 的 200ms **墙钟** 注入闸。
// 复审 r1【重要】:新增 core 纯逻辑须有 Catch2 用例(CLAUDE.md §7);host harness 是集成级。
// ===========================================================================

TEST_CASE("SL-254:非实时下首次上线即注入(跳过 200ms 墙钟闸)", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    float buf[16] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    out.setNonRealtime(true); // 宿主宣告离线渲染
    REQUIRE(out.nonRealtime());
    out.bumpBlockCounter(); // Output 跑过了,见下一条

    // ★ 与上面那条 [J32] 用例**同一时序**(单次 tick、无 muted 位、0 < 200ms):
    //   实时下 injectMask 必为 0,非实时下必须**当拍**置位 —— 离线不走墙钟闸。
    out.tick(1300);
    REQUIRE((out.injectMask() & (1u << 2)) != 0); // 实时形态在这里红(injectMask == 0)
}

namespace
{
// 离线第一块判定几条用例共用:ch3 的 Input 上线写过数据,Output 按离线 prepare,一拍 [M] 都没跑。
constexpr scvb::u32 kCh3Bit = 1u << 2;
constexpr scvb::u32 kCh5Bit = 1u << 4;

struct OfflineStartRig
{
    scvb::SegmentBackendInProcess backend;
    InputSession in{backend, 1001};
    OutputSession out{backend, 2001};
    scvb::Registry probe{backend, 1};
    float buf[16] = {};

    OfflineStartRig()
    {
        in.setChannelId(3);
        REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
        in.heartbeat(1100);
        scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16);
        out.setNonRealtime(true);
        out.setTransportPlaying(true);
        REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
        REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    }
};
} // namespace

// 命令行导出之前一拍 [M] 都不跑:第一块只能靠 [A] 自己判。
TEST_CASE("SL-254:离线第一块 [A] 自己判定,读到才置 connected 位", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;

    REQUIRE(r.out.injectMask() == 0); // [M] 一拍都没跑
    CHECK(r.out.offlineInjectMask() == kCh3Bit);
    CHECK(r.out.mixSource(3).bound());
    CHECK(r.probe.connectedMask() == 0); // 判定不置位:读不到时 Input 得继续直通

    r.out.offlineConfirmInjected(0);
    CHECK(r.probe.connectedMask() == 0);
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == kCh3Bit);
}

// 宿主准备好了 Output 却不调用它:[M] 不能置位,否则 Input 静音到看门狗跳闸。
TEST_CASE("SL-254:离线下 [M] 不置 connected 位", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.out.tick(1240);
    CHECK(r.probe.connectedMask() == 0);
    r.out.bumpBlockCounter();
    r.out.tick(1280);
    CHECK(r.probe.connectedMask() == 0);
    CHECK((r.out.injectMask() & kCh3Bit) != 0); // 诊断用的 injectMask 照旧算
}

// Output 先于 Input 重新 prepare 时,这之间落下的一拍里 Input 的槽还没回来:这一拍不能替第一块下判定。
TEST_CASE("SL-254:Output 还没跑过,[M] 这一拍不算数", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.in.release(1210);
    r.out.tick(1240);
    REQUIRE(r.in.prepare(48000, 512, 1, 1250) == InputClaimState::kActive);
    CHECK(r.out.offlineInjectMask() == kCh3Bit);
}

// 有一条活着的 Input 判不了,整条留在原声:Output 一注入就替换总线,它的声音就没了。[M] 第一拍接上。
TEST_CASE("SL-254:第一块有 Input 读方没绑上,全部不读", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession late(r.backend, 1002);
    late.setChannelId(5);
    REQUIRE(late.prepare(48000, 512, 1, 1220) == InputClaimState::kActive);

    CHECK(r.out.offlineInjectMask() == 0);
    // 这一判只判一次:条件变了也不重算,否则就是导出中途切到混音。
    late.release(1210);
    CHECK(r.out.offlineInjectMask() == 0);
    REQUIRE(late.prepare(48000, 512, 1, 1220) == InputClaimState::kActive);

    r.out.bumpBlockCounter();
    r.in.heartbeat(1250);
    late.heartbeat(1250);
    r.out.tick(1280);
    CHECK(r.out.offlineInjectMask() == (kCh3Bit | kCh5Bit));
}

TEST_CASE("SL-254:第一块的健康前提一条不少", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    InputSession in(backend, 1001);
    OutputSession out(backend, 2001);
    in.setChannelId(3);
    out.setNonRealtime(true);
    out.setTransportPlaying(true);

    SECTION("心跳比 Output 的 prepare 早太多:判不了")
    {
        REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
        REQUIRE(out.prepare(48000, 512, 1000 + scvb::kStaleDisplayMs + 1) == OutputClaimState::kActive);
        CHECK(out.offlineInjectMask() == 0);
    }
    SECTION("心跳在窗内:判得了")
    {
        REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
        REQUIRE(out.prepare(48000, 512, 1000 + scvb::kStaleDisplayMs) == OutputClaimState::kActive);
        CHECK(out.offlineInjectMask() == kCh3Bit);
    }
    SECTION("Input 在 Output 之后重新占槽,心跳比 prepare 还新:判得了")
    {
        REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
        REQUIRE(out.prepare(48000, 512, 1100) == OutputClaimState::kActive);
        in.release(1150);
        REQUIRE(in.prepare(48000, 512, 1, 1200) == InputClaimState::kActive);
        CHECK(out.offlineInjectMask() == kCh3Bit);
    }
    SECTION("采样率不一致:判不了")
    {
        REQUIRE(in.prepare(44100, 512, 1, 1000) == InputClaimState::kActive);
        REQUIRE(out.prepare(48000, 512, 1100) == OutputClaimState::kActive);
        CHECK(out.offlineInjectMask() == 0);
    }
    SECTION("Output 绑定之后 Input 改了布局:判不了,[M] 换绑后接上")
    {
        REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
        REQUIRE(out.prepare(48000, 512, 1100) == OutputClaimState::kActive);
        in.release(1150);
        REQUIRE(in.prepare(48000, 512, 2, 1200) == InputClaimState::kActive);
        CHECK(out.offlineInjectMask() == 0);
        out.bumpBlockCounter();
        out.tick(1240);
        CHECK(out.offlineInjectMask() == kCh3Bit);
    }
}

// 判定之后 Input 走了:不等下一拍。
TEST_CASE("SL-254:离线注入按槽逐块核,不在的 Input 不读", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.in.release(1210);
    CHECK(r.out.offlineInjectMask() == 0);
}

// 跑过之后判定按当拍算:[M] 判它不在,它就不读了,哪怕槽又回来了。
TEST_CASE("SL-254:第一块之后离线判定跟着 [M] 走", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.bumpBlockCounter();
    r.in.release(1230);
    r.out.tick(1240);
    REQUIRE(r.in.prepare(48000, 512, 1, 1250) == InputClaimState::kActive);
    CHECK(r.out.offlineInjectMask() == 0);
}

// [M] 判这一轨不行了,而 [A] 手里还是上一份判定、紧接着又读到了:补上的位要自己撤掉,否则 Input 多静音一拍。
TEST_CASE("SL-254:[A] 拿旧判定补的位,新判定不含就撤", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.bumpBlockCounter();
    r.in.release(1230);
    r.out.tick(1240);
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == 0);
}

// 判定跟着 prepare 走,不带到别的组(改组的两条路都算:prepare 之前 setGroupId,运行中 changeGroup)。
TEST_CASE("SL-254:改组之后判定重来", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession other(r.backend, 1002);
    other.setGroupId(2);
    other.setChannelId(5);
    REQUIRE(other.prepare(48000, 512, 1, 1205) == InputClaimState::kActive);
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);

    SECTION("changeGroup")
    {
        REQUIRE(r.out.changeGroup(2, 48000, 512, 1220) == OutputClaimState::kActive);
    }
    SECTION("release 之后 setGroupId + prepare")
    {
        r.out.release(1210);
        r.out.setGroupId(2);
        REQUIRE(r.out.prepare(48000, 512, 1220) == OutputClaimState::kActive);
    }
    CHECK(r.out.offlineInjectMask() == kCh5Bit);
}

// release 之后 [M] 不再是主实例,音频线程不得写 connected_mask(那时这个槽可能已经是别人的)。
TEST_CASE("SL-254:没有占用 OutputSlot 时离线路径什么都不做", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.out.release(1210);
    r.probe.clearConnectedMask();
    CHECK(r.out.offlineInjectMask() == 0);
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == 0);
}

// 让位给别的 Output 时什么都不读;观察者接手之后才读。
TEST_CASE("SL-254:观察者接手之后离线路径才生效", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    OutputSession second(r.backend, 2002);
    second.setNonRealtime(true);
    second.setTransportPlaying(true);
    REQUIRE(second.prepare(48000, 512, 1210) == OutputClaimState::kObserver);
    CHECK(second.offlineInjectMask() == 0);

    r.out.release(1220);
    r.in.heartbeat(1230);
    second.tick(1240);
    REQUIRE(second.state() == OutputClaimState::kActive);
    CHECK(second.offlineInjectMask() == kCh3Bit);
}

// 判定之后 Input 不健康了:[M] 这一拍把位撤掉,Input 回直通。槽没了读方也不再读;只是心跳陈旧的还读(#473)。
TEST_CASE("SL-254:离线下 [M] 判不健康就撤 connected 位", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.offlineConfirmInjected(kCh3Bit);
    REQUIRE(r.probe.connectedMask() == kCh3Bit);
    r.out.bumpBlockCounter();

    scvb::u32 stillRead = 0;
    SECTION("心跳连续两拍陈旧")
    {
        r.out.tick(1100 + scvb::kStaleDisplayMs + 1);
        r.out.tick(1100 + scvb::kStaleDisplayMs + 41);
        stillRead = kCh3Bit;
    }
    SECTION("Input 走了")
    {
        r.in.release(1300);
        r.out.tick(1310);
    }
    CHECK(r.probe.connectedMask() == 0);
    CHECK(r.out.offlineInjectMask() == stillRead);
}

// 主线程被占住之后 Output 的定时器可能排在 Input 的前面:这一拍的陈旧不是 Input 没了的证据,位也不撤。Input 的定时器
// 跟上之后什么也没发生过。
TEST_CASE("SL-254:离线下心跳只陈旧一拍不撤轨", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession second(r.backend, 1002);
    second.setChannelId(5);
    REQUIRE(second.prepare(48000, 512, 1, 1050) == InputClaimState::kActive);
    r.out.release(1190);
    REQUIRE(r.out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    constexpr scvb::u32 kBoth = kCh3Bit | kCh5Bit;
    REQUIRE(r.out.offlineInjectMask() == kBoth);
    r.out.offlineConfirmInjected(kBoth);
    r.out.bumpBlockCounter();

    const scvb::u64 stall = 1100 + scvb::kStaleDisplayMs + 1;
    second.heartbeat(stall); // 只有 ch3 的定时器还没轮到
    r.out.tick(stall);
    CHECK(r.out.offlineInjectMask() == kBoth);
    CHECK(r.probe.connectedMask() == kBoth);

    r.in.heartbeat(stall + 10);
    second.heartbeat(stall + 10);
    r.out.tick(stall + 40);
    r.out.tick(stall + 80);
    CHECK(r.out.offlineInjectMask() == kBoth);
    CHECK(r.probe.connectedMask() == kBoth);

    // 又陈旧一拍:看的是连续两拍,中间好过就从头算。
    const scvb::u64 again = stall + 10 + scvb::kStaleDisplayMs + 1;
    second.heartbeat(again);
    r.out.tick(again);
    CHECK(r.out.offlineInjectMask() == kBoth);
    CHECK(r.probe.connectedMask() == kBoth);

    // 上一轮最后一拍是陈旧的,不带进下一轮。
    const scvb::u64 next = again + 10;
    r.out.release(next);
    REQUIRE(r.out.prepare(48000, 512, next) == OutputClaimState::kActive);
    r.in.heartbeat(next);
    second.heartbeat(next);
    REQUIRE(r.out.offlineInjectMask() == kBoth);
    r.out.offlineConfirmInjected(kBoth);
    r.out.bumpBlockCounter();
    const scvb::u64 stallNext = next + scvb::kStaleDisplayMs + 1;
    second.heartbeat(stallNext);
    r.out.tick(stallNext);
    CHECK(r.out.offlineInjectMask() == kBoth);
    CHECK(r.probe.connectedMask() == kBoth);
}

// #473 的一种触发:宿主让 Input 先跑出去几块,主线程这时停够 2 秒,缓过来之后 Output 的两拍挨着跑完,Input 的定时器
// 还没轮到。那几块 Input 是静音着写进环里的,只有 Output 读它们才有声音:这一轨退出读取,文件里就先是一段全零,再是
// 一段没处理的原声。位照撤(Input 回直通),读取不停,读到了再把位补回来。
TEST_CASE("#473:离线下心跳连续两拍陈旧,撤位但不停读", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.offlineConfirmInjected(kCh3Bit);
    r.out.bumpBlockCounter();

    // Input 每块开头看这一位:在就静音着写。
    const scvb::u32 mutedAhead = r.probe.connectedMask();
    REQUIRE(mutedAhead == kCh3Bit);
    std::fill(std::begin(r.buf), std::end(r.buf), 0.25f);
    scvb::AudioRing::write(r.in.audioRing().acquire(), 16, r.buf, 16);
    r.out.bumpBlockCounter();
    r.out.tick(1100 + scvb::kStaleDisplayMs + 1);
    scvb::AudioRing::write(r.in.audioRing().acquire(), 32, r.buf, 16);
    r.out.bumpBlockCounter();
    r.out.tick(1100 + scvb::kStaleDisplayMs + 3);
    REQUIRE(r.probe.connectedMask() == 0);

    // 静音着写的那一块就在环里,读得到。
    std::array<float, 16> rd{};
    REQUIRE(r.out.mixSource(3).read(16, rd.data(), 16, 1, 32));
    REQUIRE(rd[0] == 0.25f);
    CHECK((mutedAhead & ~r.out.offlineInjectMask()) == 0);
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == kCh3Bit);

    // Input 的定时器跟上之后照旧。
    r.in.heartbeat(1100 + scvb::kStaleDisplayMs + 10);
    r.out.tick(1100 + scvb::kStaleDisplayMs + 43);
    CHECK(r.out.offlineInjectMask() == kCh3Bit);
}

// 几条轨里只有一条陈旧:别的轨照样替换总线,退出读取的那一条不是变成原声,是从文件里直接没了,比整段静音更难发现。
TEST_CASE("#473:离线下只有一轨心跳陈旧,照样读这一轨", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession second(r.backend, 1002);
    second.setChannelId(5);
    REQUIRE(second.prepare(48000, 512, 1, 1050) == InputClaimState::kActive);
    r.out.release(1190);
    REQUIRE(r.out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    constexpr scvb::u32 kBoth = kCh3Bit | kCh5Bit;
    REQUIRE(r.out.offlineInjectMask() == kBoth);
    r.out.offlineConfirmInjected(kBoth);
    r.out.bumpBlockCounter();

    const scvb::u64 stall = 1100 + scvb::kStaleDisplayMs + 1;
    second.heartbeat(stall);
    r.out.tick(stall);
    r.out.tick(stall + 2);
    REQUIRE(r.probe.connectedMask() == kCh5Bit); // 前置:ch3 的位撤了,ch5 不受影响
    CHECK(r.out.offlineInjectMask() == kBoth);
}

// 上面两条的边界:心跳陈旧时还读着的轨,Input 真的走了(或者采样率对不上了)就不读,位也不留。
TEST_CASE("#473:离线下心跳陈旧的轨,Input 走了就退出读取", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.bumpBlockCounter();
    constexpr scvb::u64 kStale = 1100 + scvb::kStaleDisplayMs + 1;
    r.out.tick(kStale);
    r.out.tick(kStale + 2);
    r.out.offlineConfirmInjected(r.out.offlineInjectMask());

    SECTION("槽释放了")
    {
        r.in.release(kStale + 10);
        r.out.tick(kStale + 42);
        CHECK(r.probe.connectedMask() == 0);
        // 判定里也没有它了:槽又回来,[M] 判过之前不读。
        REQUIRE(r.in.prepare(48000, 512, 1, kStale + 50) == InputClaimState::kActive);
    }
    SECTION("采样率对不上了")
    {
        r.probe.inputSlot(3)->sample_rate = 44100;
        r.out.tick(kStale + 42);
        CHECK(r.probe.connectedMask() == 0);
    }
    CHECK(r.out.offlineInjectMask() == 0);
}

// 另一头的边界:Input 在导出之前就没了、槽又没释放(进程崩了),它环里还留着上次放的声音。这样的轨照旧两拍就退出读取,
// 旧声音不能混进文件。
TEST_CASE("#473:导出之前就没了的 Input,两拍之后不读", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession dead(r.backend, 1002);
    dead.setChannelId(5);
    REQUIRE(dead.prepare(48000, 512, 1, 1050) == InputClaimState::kActive);
    scvb::AudioRing::write(dead.audioRing().acquire(), 0, r.buf, 16);
    r.out.setNonRealtime(false);
    r.out.release(1190);
    REQUIRE(r.out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    scvb::u64 now = 1200;
    const auto run = [&] {
        now += 40;
        r.in.heartbeat(now);
        r.out.bumpBlockCounter();
        r.out.tick(now);
    };
    run();
    REQUIRE(r.out.offlineInjectMask() == (kCh3Bit | kCh5Bit)); // 前置:放着的时候它还在

    SECTION("重新 prepare 再导出,之前很久没有实时的拍子")
    {
        r.out.release(now);
        now = 5000;
        r.in.heartbeat(now);
        r.out.setNonRealtime(true);
        REQUIRE(r.out.prepare(48000, 512, now) == OutputClaimState::kActive);
    }
    SECTION("不重新 prepare 就切离线")
    {
        while (now < 5000)
        {
            run();
        }
        r.out.setNonRealtime(true);
    }
    for (int tick = 0; tick < 5; ++tick)
    {
        run();
    }
    CHECK(r.out.offlineInjectMask() == kCh3Bit);
}

// 又一头的边界:Input 在导出中途没了、槽没释放(进程崩了)。
// 判定里还留着它,靠的是写头不动:写头之后的块读不到。
// 环是循环用的,写头之后那些位置上还躺着上一圈的声音,当成这一块读出来就混进文件了。
TEST_CASE("#473:导出中途没了的 Input,写头之后的块不读", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    constexpr std::int64_t kRing = scvb::kDefaultRingFrames;
    static constexpr int kBlock = 16;
    const auto writeBlock = [&r](std::int64_t t0, float value) {
        std::fill(std::begin(r.buf), std::end(r.buf), value);
        scvb::AudioRing::write(r.in.audioRing().acquire(), t0, r.buf, kBlock);
    };
    std::int64_t pos = 0;
    for (; pos < kRing; pos += kBlock)
    {
        writeBlock(pos, 0.5f); // 上一圈的声音
    }

    // 正常导出几块:Input 写一块,Output 读一块,读到了就置位。
    scvb::u64 now = 1200;
    std::array<float, kBlock> rd{};
    const auto outputRuns = [&] {
        rd.fill(0.0f);
        const bool judged = (r.out.offlineInjectMask() & kCh3Bit) != 0;
        const bool got = judged && r.out.mixSource(3).read(pos, rd.data(), kBlock, 1, pos + kBlock);
        r.out.offlineConfirmInjected(got ? kCh3Bit : 0u);
        r.out.bumpBlockCounter();
        pos += kBlock;
        now += 40;
        r.out.tick(now);
        return got;
    };
    for (int i = 0; i < 4; ++i)
    {
        writeBlock(pos, 0.25f);
        r.in.heartbeat(now);
        REQUIRE(outputRuns());
        REQUIRE(rd[0] == 0.25f);
    }
    REQUIRE(r.probe.connectedMask() == kCh3Bit);

    // Input 从这里起没了:不写,也不刷心跳,槽还占着。先走过心跳还新鲜的那一段,再走过连续陈旧的那一段。
    REQUIRE(r.probe.inputSlot(3)->state.load() != 0); // 前置:槽还占着
    const scvb::u64 gone = now;
    int blocksRead = 0;
    int blocksDroppedFromVerdict = 0;
    float loudest = 0.0f;
    while (now < gone + 2 * scvb::kStaleDisplayMs)
    {
        blocksRead += outputRuns() ? 1 : 0;
        blocksDroppedFromVerdict += r.out.offlineInjectMask() == kCh3Bit ? 0 : 1;
        for (const float v : rd)
        {
            loudest = std::max(loudest, std::abs(v));
        }
    }
    CHECK(blocksRead == 0);
    CHECK(loudest == 0.0f);
    CHECK(blocksDroppedFromVerdict == 0); // 判定一直留着它,上面读不到不是因为没去读
    CHECK(r.probe.connectedMask() == 0);
}

TEST_CASE("SL-254:实时下心跳陈旧当拍就撤", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.out.setNonRealtime(false);
    r.out.bumpBlockCounter();
    r.out.tick(1300);
    REQUIRE(r.probe.connectedMask() == kCh3Bit);
    r.out.tick(1100 + scvb::kStaleDisplayMs + 1);
    CHECK(r.probe.connectedMask() == 0);
}

// 实时的重新 prepare 不动位,离线这一轮的位只由读到数据的块置。没有 release 的 prepare 不走 claim 里的清零。
TEST_CASE("SL-254:没有 release 的离线 prepare 清掉上一轮的位", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.out.setNonRealtime(false);
    r.out.bumpBlockCounter();
    r.out.tick(1300);
    REQUIRE(r.probe.connectedMask() == kCh3Bit);

    SECTION("实时:不动")
    {
        REQUIRE(r.out.prepare(48000, 512, 1310) == OutputClaimState::kActive);
        CHECK(r.probe.connectedMask() == kCh3Bit);
    }
    SECTION("离线:清掉,第一块照常判")
    {
        r.out.setNonRealtime(true);
        REQUIRE(r.out.prepare(48000, 512, 1310) == OutputClaimState::kActive);
        CHECK(r.probe.connectedMask() == 0);
        CHECK(r.out.offlineInjectMask() == kCh3Bit);
    }
}

// 切回实时:位又由 [M] 置,[J32] 的闸回来,读方的下锚规则回来。
TEST_CASE("SL-254:导出之后切回实时", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.mixSource(3).leadUnbounded());
    r.out.setNonRealtime(false);
    CHECK_FALSE(r.out.mixSource(3).leadUnbounded());
    r.out.bumpBlockCounter();
    r.out.tick(1300);
    CHECK(r.probe.connectedMask() == kCh3Bit);
    CHECK(r.out.injectMask() == 0);
    r.out.tick(1510);
    CHECK(r.out.injectMask() == kCh3Bit);
}

// 导出换采样率:Output 先 prepare,绑到的是 Input 还没改的旧采样率。读方不按它寻址,第一块照样判得了,[M] 也不重绑:
// 重绑会丢掉下好的锚,而 Input 已经静音。回到实时才换绑。
TEST_CASE("SL-254:导出换采样率不等 [M]、也不重绑", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(44100, 512, 1, 1000) == InputClaimState::kActive);
    OutputSession out(backend, 2001);
    out.setNonRealtime(true);
    out.setTransportPlaying(true);
    REQUIRE(out.prepare(48000, 512, 1100) == OutputClaimState::kActive);
    REQUIRE(out.mixSource(3).sampleRate() == 44100);
    in.release(1150);
    REQUIRE(in.prepare(48000, 512, 1, 1200) == InputClaimState::kActive);

    CHECK(out.offlineInjectMask() == kCh3Bit);
    out.bumpBlockCounter();
    in.heartbeat(1210);
    out.tick(1240);
    CHECK(out.mixSource(3).sampleRate() == 44100);
    CHECK(out.offlineInjectMask() == kCh3Bit);

    out.setNonRealtime(false);
    out.tick(1280);
    CHECK(out.mixSource(3).sampleRate() == 48000);
}

// 改到一个已经有主实例的组,自己成了观察者:离线路径什么都不做,新组的位不动。
TEST_CASE("SL-254:改到被占用的组,离线路径什么都不做", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    OutputSession owner(r.backend, 2002);
    REQUIRE(owner.changeGroup(2, 48000, 512, 1205) == OutputClaimState::kActive);
    scvb::Registry probe2(r.backend, 2);
    REQUIRE(probe2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);

    REQUIRE(r.out.changeGroup(2, 48000, 512, 1220) == OutputClaimState::kObserver);
    // 旧组的段这时候已经解映射了(进程内后端看不出来,所以查位):确认不能落到它上面,也不能落到新组。
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == 0);
    CHECK(probe2.connectedMask() == 0);
    CHECK(r.out.offlineInjectMask() == 0);
}

// [M] 撤轨的同时 [A] 正要补位:发布在前、清位在后,[A] 回头复核时看得见新判定,自己把位撤掉。次序反了,位就留在判定
// 之外:Input 静音、Output 不读。概率性的钉子:evaluateChannels 的次序每次都红,forceClearMask 的次序一次进程只红一到
// 三成,所以它挡得住持续的回归、挡不住偶发。看门狗那条路径的次序它够不着(写头不动,不跳闸)。
TEST_CASE("SL-254:[M] 撤轨时 [A] 正好补位,位不留在判定之外", "[output][session][SL254][race]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit); // 先判过:之后 [A] 不再看段里的采样率,下面改它不和 [A] 撞
    r.out.bumpBlockCounter();
    std::atomic<bool> stop{false};
    std::atomic<scvb::u64> audioRuns{0};
    std::thread audio([&] {
        while (!stop.load(std::memory_order_relaxed))
        {
            r.out.offlineConfirmInjected(r.out.offlineInjectMask());
            audioRuns.fetch_add(1, std::memory_order_release);
        }
    });
    // 等 [A] 再跑满两轮:它看见了这边刚写的东西,补上的位也撤回去了。forceClearMask 的清位是普通 store,不先排空的话,
    // [A] 跑两轮时可能还没看见它,第三轮才补位,这里就读到一个马上要自己消失的位(实测最多两成的进程假红)。
    const auto audioRanTwice = [&] {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const scvb::u64 from = audioRuns.load(std::memory_order_acquire);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (int spin = 1; audioRuns.load(std::memory_order_acquire) < from + 2; ++spin)
        {
            if (spin % 4096 == 0)
            {
                if (std::chrono::steady_clock::now() > deadline)
                {
                    return false;
                }
                std::this_thread::yield();
            }
        }
        return true;
    };
    int leftOver = 0;
    bool audioStuck = false;
    scvb::u64 now = 2000;
    r.in.heartbeat(now);
    // 机器忙的时候少跑几轮,不吃 ctest 的超时。
    const auto budget = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (int round = 0; round < 4000 && leftOver == 0 && !audioStuck && std::chrono::steady_clock::now() < budget;
         ++round)
    {
        now += 10;
        if ((round & 1) != 0)
        {
            r.out.forceClearMask();
        }
        else
        {
            // 槽还活跃、[M] 却把它撤出判定的,只剩采样率对不上:心跳陈旧的轨还在读(#473),位本来就会被补回来。
            r.probe.inputSlot(3)->sample_rate = 44100;
            r.out.tick(now);
            r.probe.inputSlot(3)->sample_rate = 48000;
        }
        audioStuck = !audioRanTwice();
        leftOver += r.probe.connectedMask() != 0 ? 1 : 0;
        r.in.heartbeat(now + scvb::kStaleDisplayMs + 50);
        r.out.tick(now + scvb::kStaleDisplayMs + 60); // 判定回来
        audioStuck = audioStuck || !audioRanTwice();
        now += scvb::kStaleDisplayMs + 60;
    }
    stop.store(true, std::memory_order_relaxed);
    audio.join();
    CHECK_FALSE(audioStuck);
    CHECK(leftOver == 0);
}

// 观察者不动主实例的位:它的离线 prepare 只清自己认领到的那一组。
TEST_CASE("SL-254:观察者的离线 prepare 不动主实例的位", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    r.out.offlineConfirmInjected(r.out.offlineInjectMask());
    REQUIRE(r.probe.connectedMask() == kCh3Bit);
    OutputSession observer(r.backend, 2002);
    observer.setNonRealtime(true);
    REQUIRE(observer.prepare(48000, 512, 1250) == OutputClaimState::kObserver);
    CHECK(r.probe.connectedMask() == kCh3Bit);
}

// 被旁路的 Output 不发布播放头,走带在 [M] 那边一直读到「没在跑」。离线下写头冻着不是走带停了的证据:撤了这一轨,它的
// Input 接着直通,总线又被别的轨替换,它回来之前文件里就少这一轨。实时下走带确实停了才这样,规则不变。
TEST_CASE("SL-254:走带读到「没在跑」时写头冻着的轨,离线不撤、实时撤", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    InputSession second(r.backend, 1002);
    second.setChannelId(5);
    REQUIRE(second.prepare(48000, 512, 1, 1050) == InputClaimState::kActive);
    r.out.release(1190);
    REQUIRE(r.out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    constexpr scvb::u32 kBoth = kCh3Bit | kCh5Bit;
    REQUIRE(r.out.offlineInjectMask() == kBoth);
    r.out.offlineConfirmInjected(kBoth);

    bool offline = true;
    SECTION("离线")
    {
        offline = true;
    }
    SECTION("实时")
    {
        offline = false;
    }
    r.out.setNonRealtime(offline);
    r.out.setTransportPlaying(false);
    float buf[16] = {};
    std::int64_t pos = 16;
    scvb::u64 now = 1300;
    const auto run = [&](bool ch3Writes) {
        if (ch3Writes)
        {
            scvb::AudioRing::write(r.in.audioRing().acquire(), pos, buf, 16);
        }
        scvb::AudioRing::write(second.audioRing().acquire(), pos, buf, 16);
        pos += 16;
        r.in.heartbeat(now);
        second.heartbeat(now);
        r.out.bumpBlockCounter();
        r.out.tick(now);
        now += 40;
    };
    while (now < 1420)
    {
        run(true);
    }
    while (now < 2200)
    {
        run(false);
    }
    CHECK(((r.probe.connectedMask() & kCh3Bit) != 0) == offline);
}

// Output 停调、Input 还在写:看门狗照样跳闸,位清掉,Input 回直通。判定留着(#473),Output 恢复时接着读。
TEST_CASE("SL-254:离线下看门狗跳闸清 connected 位,判定留着", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    OutputSession out(backend, 2001);
    out.setNonRealtime(true);
    out.setTransportPlaying(true);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);
    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    float buf[16] = {};
    scvb::u64 now = 1000;
    std::int64_t pos = 0;
    const auto inputRuns = [&] {
        scvb::AudioRing::write(in.audioRing().acquire(), pos, buf, 16);
        pos += 16;
        in.heartbeat(now);
        out.heartbeat(now);
    };
    // Output 一直被调用,轨在判定里。
    for (; now < 1300; now += 20)
    {
        inputRuns();
        out.bumpBlockCounter();
        out.tick(now);
    }
    REQUIRE(out.offlineInjectMask() == kCh3Bit);
    out.offlineConfirmInjected(kCh3Bit);
    REQUIRE(probe.connectedMask() == kCh3Bit);
    // Output 不再被调用,Input 还在写:跳闸的那一拍 connected 位被清。
    while (probe.connectedMask() != 0)
    {
        REQUIRE(now < 10000);
        now += 20;
        inputRuns();
        out.tick(now);
    }
    CHECK(out.offlineInjectMask() == kCh3Bit);
}

namespace
{
// 一条 ch3 的 Input、一个 Output,每 20 ms 一块一拍:先都跑着,再只有 Input 在写,直到看门狗跳闸。
struct WatchdogTripRig
{
    scvb::SegmentBackendInProcess backend;
    InputSession in{backend, 1001};
    OutputSession out{backend, 2001};
    scvb::Registry probe{backend, 1};
    float buf[16] = {};
    scvb::u64 now = 1000;
    std::int64_t pos = 0;

    explicit WatchdogTripRig(bool offline)
    {
        std::fill(std::begin(buf), std::end(buf), 0.25f);
        in.setChannelId(3);
        REQUIRE(in.prepare(48000, 512, 1, now) == InputClaimState::kActive);
        out.setNonRealtime(offline);
        out.setTransportPlaying(true);
        REQUIRE(out.prepare(48000, 512, now) == OutputClaimState::kActive);
        REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
        for (; now < 1300; now += 20)
        {
            inputRuns();
            out.bumpBlockCounter();
            out.tick(now);
        }
    }

    void inputRuns()
    {
        scvb::AudioRing::write(in.audioRing().acquire(), pos, buf, 16);
        pos += 16;
        in.heartbeat(now);
        out.heartbeat(now);
    }

    // 返回 Input 写最后一块之前看到的 connected 位。心跳一直是新的,位只能是看门狗清的。
    scvb::u32 inputAloneUntilTrip()
    {
        const scvb::u64 stopped = now;
        scvb::u32 seen = 0;
        while (probe.connectedMask() != 0)
        {
            REQUIRE(now < 10000);
            now += 20;
            seen = probe.connectedMask();
            inputRuns();
            out.tick(now);
        }
        REQUIRE(now - stopped >= 400); // 停够了才跳,不是一上来就没有位
        return seen;
    }
};
} // namespace

// #473 的另一种触发:Input 先跑出去一段,Output 停调超过 500 ms,看门狗跳闸。Input 静音着写下的那几块同样只有 Output
// 读它们才有声音。位照清,读取不停;Output 又被调用时从停下的地方接着读。
TEST_CASE("#473:离线下看门狗跳闸,清位但不停读", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    WatchdogTripRig r(/*offline=*/true);
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.offlineConfirmInjected(kCh3Bit);
    REQUIRE(r.probe.connectedMask() == kCh3Bit);

    const scvb::u32 mutedAhead = r.inputAloneUntilTrip();
    REQUIRE(mutedAhead == kCh3Bit);
    REQUIRE(r.probe.connectedMask() == 0);

    r.out.bumpBlockCounter(); // 宿主又调 Output 了
    std::array<float, 16> rd{};
    REQUIRE(r.out.mixSource(3).read(r.pos - 16, rd.data(), 16, 1, r.pos));
    REQUIRE(rd[0] == 0.25f);
    CHECK((mutedAhead & ~r.out.offlineInjectMask()) == 0);
    r.out.offlineConfirmInjected(kCh3Bit);
    CHECK(r.probe.connectedMask() == kCh3Bit);

    r.out.tick(r.now + 40);
    CHECK(r.out.offlineInjectMask() == kCh3Bit);
}

// 跳闸那一刻 Output 还有一块没跑完,它读到了,随后把位补上;宿主从此不再调 Output。判定留着,这一位不会自己撤回去,
// 得靠 [M] 下一拍清掉,否则 Input 一直静音。Output 又跑起来之后照常补位,不再被清。
TEST_CASE("#473:离线下看门狗跳闸之后才补上的位,下一拍就清", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    WatchdogTripRig r(/*offline=*/true);
    r.out.offlineConfirmInjected(kCh3Bit);
    REQUIRE(r.inputAloneUntilTrip() == kCh3Bit);
    const auto inputAndTick = [&r] {
        r.now += 20;
        r.inputRuns();
        r.out.tick(r.now);
    };

    r.out.offlineConfirmInjected(kCh3Bit);
    inputAndTick();
    CHECK(r.probe.connectedMask() == 0);

    r.out.bumpBlockCounter();
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.offlineConfirmInjected(kCh3Bit);
    inputAndTick();
    CHECK(r.probe.connectedMask() == kCh3Bit);
}

// #473 只改离线。实时照旧:心跳陈旧一拍、看门狗跳闸,都是当拍撤位、当拍退出注入。判定那一份也一起看:宿主不重新
// prepare 就切离线时,第一块用的是它。
TEST_CASE("#473:实时下心跳陈旧一拍、看门狗跳闸,当拍就不读", "[output][session][SL254][473]")
{
    scvb::SegmentBackendInProcess::resetAll();
    SECTION("心跳陈旧一拍")
    {
        OfflineStartRig r;
        r.out.setNonRealtime(false);
        r.out.bumpBlockCounter();
        r.out.tick(1300);
        r.out.tick(1510);
        REQUIRE(r.probe.connectedMask() == kCh3Bit);
        REQUIRE(r.out.injectMask() == kCh3Bit);
        REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
        r.out.tick(1100 + scvb::kStaleDisplayMs + 1);
        CHECK(r.probe.connectedMask() == 0);
        CHECK(r.out.injectMask() == 0);
        CHECK(r.out.offlineInjectMask() == 0);
    }
    SECTION("看门狗跳闸")
    {
        WatchdogTripRig r(/*offline=*/false);
        REQUIRE(r.probe.connectedMask() == kCh3Bit);
        REQUIRE(r.out.injectMask() == kCh3Bit);
        REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
        r.inputAloneUntilTrip();
        CHECK(r.probe.connectedMask() == 0);
        CHECK(r.out.injectMask() == 0);
        CHECK(r.out.offlineInjectMask() == 0);
        // 下一拍是 evaluateChannels 重新发布的判定:停摆期间一直闩着。
        r.now += 20;
        r.inputRuns();
        r.out.tick(r.now);
        CHECK(r.probe.connectedMask() == 0);
        CHECK(r.out.injectMask() == 0);
        CHECK(r.out.offlineInjectMask() == 0);
    }
}

TEST_CASE("SL-254:没有时间线清 mask 时,离线判定一起清掉", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    r.out.offlineConfirmInjected(kCh3Bit);
    r.out.forceClearMask();
    CHECK(r.out.offlineInjectMask() == 0);
    CHECK(r.probe.connectedMask() == 0);
}

// 导出之前 Output 被停调过(KI-6),看门狗闩着进离线。逐轨接回按墙钟 200 ms 一轨,离线不吃:总线一旦被先接回的轨替换,
// 没接回的轨就从文件里没了,第 k 轨缺 (k-1)×200 ms×倍速。不管 [M] 跑到哪一拍,读的都是全部轨。
TEST_CASE("SL-254:看门狗闩着进离线,不分批接回", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    InputSession a(backend, 1001);
    a.setChannelId(3);
    REQUIRE(a.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    InputSession b(backend, 1002);
    b.setChannelId(5);
    REQUIRE(b.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    OutputSession out(backend, 2001);
    out.setTransportPlaying(true);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);
    scvb::Registry probe(backend, 1);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    constexpr scvb::u32 kBoth = kCh3Bit | kCh5Bit;

    float buf[16] = {};
    scvb::u64 now = 1000;
    std::int64_t pos = 0;
    const auto inputsRun = [&] {
        scvb::AudioRing::write(a.audioRing().acquire(), pos, buf, 16);
        scvb::AudioRing::write(b.audioRing().acquire(), pos, buf, 16);
        pos += 16;
        a.heartbeat(now);
        b.heartbeat(now);
        out.heartbeat(now);
    };
    // Output 一直被调用,轨上线。
    for (; now < 1300; now += 20)
    {
        inputsRun();
        out.bumpBlockCounter();
        out.tick(now);
    }
    REQUIRE(probe.connectedMask() == kBoth);
    // Output 不再被调用,Input 还在写:看门狗跳闸。
    for (; now < 2000; now += 20)
    {
        inputsRun();
        out.tick(now);
    }
    REQUIRE(probe.connectedMask() == 0);

    out.release(now);
    out.setNonRealtime(true);
    REQUIRE(out.prepare(48000, 512, now) == OutputClaimState::kActive);
    a.release(now);
    REQUIRE(a.prepare(48000, 512, 1, now) == InputClaimState::kActive);
    b.release(now);
    REQUIRE(b.prepare(48000, 512, 1, now) == InputClaimState::kActive);
    CHECK(out.offlineInjectMask() == kBoth);
    out.offlineConfirmInjected(kBoth);
    for (int tick = 0; tick < 40; ++tick)
    {
        now += 40;
        inputsRun();
        out.bumpBlockCounter();
        out.tick(now);
        INFO("tick " << tick);
        REQUIRE(out.offlineInjectMask() == kBoth);
        REQUIRE(probe.connectedMask() == kBoth);
    }
}

// 失准的恢复窗是墙钟,离线下按倍速放大。离线只认读方的证据,且读不到时一直清着位,读到当块回来。
TEST_CASE("SL-254:离线失准不把轨踢出读取", "[output][session][SL254]")
{
    scvb::SegmentBackendInProcess::resetAll();
    OfflineStartRig r;
    scvb::AudioRing::write(r.in.audioRing().acquire(), 0, r.buf, 16);
    std::array<float, 16> rd{};
    REQUIRE(r.out.offlineInjectMask() == kCh3Bit);
    REQUIRE(r.out.mixSource(3).read(0, rd.data(), 16, 1));
    r.out.offlineConfirmInjected(kCh3Bit);
    r.out.bumpBlockCounter();
    r.out.tick(1240);

    // 写头在动,读方连续两块读不到 ⇒ 一笔缺口。
    REQUIRE_FALSE(r.out.mixSource(3).read(16, rd.data(), 16, 1));
    scvb::AudioRing::write(r.in.audioRing().acquire(), 16, r.buf, 16);
    REQUIRE_FALSE(r.out.mixSource(3).read(32, rd.data(), 16, 1));
    REQUIRE(r.out.mixSource(3).gapCount() > 0);
    r.in.heartbeat(1270);
    r.out.tick(1280);
    CHECK(r.out.offlineInjectMask() == kCh3Bit); // 还读
    CHECK(r.probe.connectedMask() == 0); // Input 回直通

    scvb::AudioRing::write(r.in.audioRing().acquire(), 32, r.buf, 16);
    scvb::AudioRing::write(r.in.audioRing().acquire(), 48, r.buf, 16);
    REQUIRE(r.out.mixSource(3).read(48, rd.data(), 16, 1));
    r.out.offlineConfirmInjected(kCh3Bit);
    r.out.tick(1320);
    CHECK(r.probe.connectedMask() == kCh3Bit); // 读到就回来,这一拍也不撤
}

TEST_CASE("SL-254:非实时标志可运行期切回,实时闸随即恢复", "[output][session][SL254]")
{
    // 守住「实时路径一字不动」:宿主 bounce 结束后切回实时,200ms 闸必须原样回来。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    InputSession in(backend, 1001);
    in.setChannelId(3);
    REQUIRE(in.prepare(48000, 512, 1, 1000) == InputClaimState::kActive);
    in.heartbeat(1100);
    float buf[16] = {};
    scvb::AudioRing::write(in.audioRing().acquire(), 0, buf, 16);

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1200) == OutputClaimState::kActive);
    REQUIRE_FALSE(out.nonRealtime()); // 默认实时

    out.tick(1300);
    REQUIRE(out.injectMask() == 0); // 实时:0 < 200ms,不注入

    out.setNonRealtime(true);
    out.tick(1340); // 仍 < 200ms,但已宣告非实时 → 当拍注入
    REQUIRE((out.injectMask() & (1u << 2)) != 0);
}

// ===========================================================================
// [SL-482] / [SL-486] audio 段几何换手 —— 写侧改写 + 读侧刷新,两端配套。
//
// 场景是用户在 DAW 里真做得出来的一件事:mono 轨上的 Input 删掉,同一个通道号换成
// stereo 轨上的 Input。段不会在这中间消亡(Output 常驻持着 audioHandles_[idx]),
// 于是新 Input 的 initHeader 走「attach 且 magic 已就绪」那条路,initData 一次不跑。
// 修前:段头 channels 停在 1,Input 的 write() 用 stride=1 把 LR 交错流当连续帧写,
// Output 按 mono 读 —— 总线上是半速交替 L/R 的撕裂噪音,直到 Output 卸载。
// ===========================================================================
TEST_CASE("[SL-482][SL-486] 新 Input 接手存活段:写侧改写几何,读侧跟着刷新快照", "[output][session][ipc]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kCh = 3;

    OutputSession out(backend, 2001);
    REQUIRE(out.prepare(48000, 512, 1000) == OutputClaimState::kActive);

    scvb::u64 epochMono = 0;
    {
        // 第一个 Input:mono 轨。
        InputSession in1(backend, 1001);
        in1.setChannelId(kCh);
        REQUIRE(in1.prepare(48000, 512, /*channels=*/1, 1000) == InputClaimState::kActive);
        in1.heartbeat(1010);

        out.tick(1040); // Output attach 到 mono 段
        REQUIRE(out.mixSource(kCh).bound());
        REQUIRE(out.mixSource(kCh).channels() == 1);
        epochMono = out.epoch(kCh);
    } // in1 析构:释放 slot 与段句柄 —— 但 Output 仍持着 audioHandles_,section 不消亡

    // Output 这边**没有**解绑:releaseSegments 只在改组/release/析构时调。
    REQUIRE(out.mixSource(kCh).bound());

    // 第二个 Input:同一个通道号,stereo 轨。
    InputSession in2(backend, 1002);
    in2.setChannelId(kCh);
    REQUIRE(in2.prepare(48000, 512, /*channels=*/2, 1100) == InputClaimState::kActive);
    in2.heartbeat(1110);

    // [SL-482] 写侧:段头几何必须被改写成 stereo,并换代(读方据此丢弃旧代数据)。
    // 删掉 createSegments 里那段「按值比对 → 回写几何」→ 下面三条当场红。
    const scvb::AudioRingBinding* wb = in2.audioRing().acquire();
    REQUIRE(wb != nullptr);
    REQUIRE(wb->bound);
    CHECK(wb->header->channels == 2); // 段头真身
    CHECK(in2.audioRing().geometry().channels == 2); // 写侧快照
    CHECK(out.epoch(kCh) > epochMono); // epoch 升:旧代数据作废

    // [SL-486] 读侧:Output 的几何快照必须在下一拍 [M] 跟上,否则一直用 stride=1 解码
    // stereo 数据。删掉 refreshAudioGeometry 的重绑(或它在 attachAudioRings 里的调用)
    // → 下面这条当场红,而上面 SL-482 那三条**仍绿** —— 这一格证明的是「写侧的修法没有把
    // 读侧一起代偿掉」。⚠ 反方向不可分:删掉写侧的几何回写,读侧这两条也会跟着红,因为
    // 段头几何压根没变、读侧就没有可刷新的东西。两条缺陷本来就是一前一后串在一条链上,
    // 只有「读侧删掉、写侧仍绿」这半边分得开,别把这一格读成双向隔离。
    out.tick(1140);
    CHECK(out.mixSource(kCh).channels() == 2);
    CHECK(out.mixSource(kCh).bound()); // 重绑没有把这一路绑废

    // 反向:几何没变时不得白重绑 —— 再 tick 两拍,快照恒定(也顺带保证 owned_ 不会每拍长一个)。
    out.tick(1180);
    out.tick(1220);
    CHECK(out.mixSource(kCh).channels() == 2);
    CHECK(out.mixSource(kCh).sampleRate() == 48000);
}

// [SL-482] 反向:attach 到几何**相同**的存活段时不得凭空换代。
// 这条钉住的是「按值比对」而不是「attach 就无条件回写」:后者每次重新 attach 都会 epoch+1,
// 读方每次都要重新等写方追上(primed_ 归零、validFrom_ 前移)—— 平白多出一段静音。
// 走法是「换走再换回」,因为只有这条路才会真正再进一次 createSegments(纯块长变化
// 走 prepare 的快路径,连 createSegments 都不进)。
TEST_CASE("[SL-482] 反向:attach 到几何相同的存活段不换代", "[output][session][ipc]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kCh = 5;

    InputSession in(backend, 1001);
    in.setChannelId(kCh);
    REQUIRE(in.prepare(48000, 512, /*channels=*/2, 1000) == InputClaimState::kActive);
    const scvb::AudioRingBinding* b0 = in.audioRing().acquire();
    REQUIRE(b0 != nullptr);
    REQUIRE(b0->bound);
    scvb::AudioRingHeader* const h = b0->header; // 段在 in-process 后端里按名字常驻,指针不变
    const scvb::u64 e0 = h->epoch.load();
    REQUIRE(h->channels == 2);

    // 换到别的 channel,再换回来 —— 换回来那次 createSegments 是 attach 到存活的旧段。
    in.setChannelId(6);
    REQUIRE(in.prepare(48000, 512, /*channels=*/2, 1100) == InputClaimState::kActive);
    in.setChannelId(kCh);
    REQUIRE(in.prepare(48000, 512, /*channels=*/2, 1200) == InputClaimState::kActive);

    const scvb::AudioRingBinding* b1 = in.audioRing().acquire();
    REQUIRE(b1 != nullptr);
    REQUIRE(b1->bound);
    REQUIRE(b1->header == h); // 确实 attach 回了同一个段(不是新建了一个)
    CHECK(h->epoch.load() == e0); // 几何没变 → 不换代
    CHECK(h->channels == 2);
    CHECK(h->sample_rate == 48000);
}

// ===========================================================================
// [A-6] E1b 正向在场与告警(修 H3)端到端:InProcess 后端 + 一条 InputSession + OutputSession,虚拟时钟逐 10 ms
// 推进。每一块:Input 写一块、Output 按自己发布的 injectMask 读这一轨(OutputProcessor::renderSpan 只读注入集里的
// 轨;读方时间线照样往前走,不在注入集里的那几块就是读方的「漏读」)。outputFirst 时同一块里 Output 先读、Input
// 后写 —— Output 要的那一块写方还没写(N2 / LS-14 的形状:宿主先算总线、人声轨没送进装 Output 的总线)。
// 拍点相位同下面 [KI-6] 那一组:Output [M] 在 t%40==0、Input [M] 在 t%40==20;Input 侧 [M] 照
// InputProcessor::timerCallback:isHealthy → 5 s 滞回状态机 → muted 确认位 = 目标档是静音。
// 判据看的是桥面口径 misalignCountRecent(> 0 = 「路由失准」横幅亮)与 injectMask,不看 A-6 的内部量。
// ===========================================================================
namespace
{
constexpr scvb::u64 kA6StepMs = 10;
constexpr int kA6Frames = 480; // 一块 = 10 ms @ 48 kHz

struct A6Sample
{
    scvb::u64 t = 0;
    bool tick = false; // 本步 Output [M] 跑了一拍(下面三项取本步末的值,只在 tick 时有意义)
    bool injected = false; // injectMask 本位
    u32 misalign = 0; // misalignCountRecent
    u32 gaps = 0; // gapCount(累计)
    int reads = 0; // 本步 Output 读这一轨的块数
    int readsOk = 0; // ……其中读成功的
    bool inputHealthy = false; // 本步末 Input 侧看到的「Output 健康 ∧ connected_mask 本位在」(InputSession::isHealthy)
};

struct A6Rig
{
    scvb::SegmentBackendInProcess backend;
    InputSession in{backend, 1001};
    scvb::input::StageSwitchStateMachine sm;
    OutputSession out{backend, 2001};
    std::vector<A6Sample> log;
    scvb::u64 now = 1000;
    std::int64_t writePos = 0;
    std::int64_t readPos = 0;
    scvb::u64 podEpoch = 1; // Output 自己的时间线代号(OutputProcessor 的 podEpoch_)
    int blocksPerStep = 1; // > 1:离线导出,音频跑在墙钟前面 N 倍
    bool outputFirst = false;
    bool inputWrites = true; // false = 写方没在写(还没开始 / 宿主没调它)
    bool outputReadsLane = true; // false = 面板上关了这一轨:注入集里有它,但启用位挡掉、Output 不读
    // [#459] true = 本轨不在注入集里也读这一块:renderSpan 的「释放中」(刚退出注入集、80 ms 淡出还没走完的那几块
    // [A] 照读)。
    bool releasingRead = false;
    std::vector<float> wbuf = std::vector<float>(static_cast<std::size_t>(kA6Frames), 0.0f);
    std::vector<float> rbuf = std::vector<float>(static_cast<std::size_t>(kA6Frames), 0.0f);

    A6Rig()
    {
        in.setChannelId(1);
        REQUIRE(in.prepare(48000, 512, 1, now) == InputClaimState::kActive); // mono
        in.heartbeat(now);
        REQUIRE(out.prepare(48000, 512, now) == OutputClaimState::kActive);
        out.setTransportPlaying(true);
    }

    void writeBlock()
    {
        if (inputWrites)
        {
            scvb::AudioRing::write(in.audioRing().acquire(), writePos, wbuf.data(), kA6Frames);
            writePos += kA6Frames;
        }
    }

    void readBlock(A6Sample& s)
    {
        // 产品路径(OutputProcessor::renderSpan):离线走 offlineInjectMask,读到才置 connected 位。
        const bool offline = out.nonRealtime();
        const scvb::u32 live = offline ? out.offlineInjectMask() : out.injectMask();
        if (outputReadsLane && ((live & 1u) != 0 || releasingRead))
        {
            ++s.reads;
            const bool ok = out.mixSource(1).read(readPos, rbuf.data(), kA6Frames, podEpoch);
            s.readsOk += ok ? 1 : 0;
            if (offline && ok)
            {
                out.offlineConfirmInjected(1u);
            }
        }
        readPos += kA6Frames;
    }

    // 宿主定位:两边同一块跳过去(写方换代 —— InputProcessor 遇时间线跳变即 bumpEpoch;读方自己的时间线代号 +1)。
    void seek(std::int64_t to)
    {
        scvb::AudioRing::bumpEpoch(in.audioRing().acquire());
        writePos = to;
        readPos = to;
        ++podEpoch;
    }

    void step()
    {
        A6Sample s;
        s.t = now;
        for (int b = 0; b < blocksPerStep; ++b)
        {
            if (outputFirst)
            {
                readBlock(s);
                writeBlock();
            }
            else
            {
                writeBlock();
                readBlock(s);
            }
            out.bumpBlockCounter(); // processBlock 首行([J52]):Output 一直在被调用
        }
        if (now % 250 == 0)
        {
            out.heartbeat(now);
            in.heartbeat(now);
        }
        if (now % 40 == 0)
        {
            out.tick(now);
            s.tick = true;
        }
        if (now % 40 == 20)
        {
            const auto target = sm.evaluate(in.isHealthy(now), now);
            in.setMuted(target == scvb::input::OutputStageMode::kSilence);
        }
        s.inputHealthy = in.isHealthy(now);
        s.injected = (out.injectMask() & 1u) != 0;
        s.misalign = out.misalignCountRecent(1);
        s.gaps = out.gapCount(1);
        log.push_back(s);
        now += kA6StepMs;
    }

    void runUntil(scvb::u64 untilMs)
    {
        while (now < untilMs)
        {
            step();
        }
    }

    // 一直跑到「告警亮起之后、本轨第一次被失准踢出注入集」那一拍(H3 条件须已设好)。返回那一拍;0 = 没等到。
    scvb::u64 runUntilKickedOut(scvb::u64 maxMs)
    {
        const scvb::u64 end = now + maxMs;
        bool lit = false;
        while (now < end)
        {
            step();
            const A6Sample& s = log.back();
            if (!s.tick)
            {
                continue;
            }
            lit = lit || s.misalign > 0;
            if (lit && !s.injected)
            {
                return s.t;
            }
        }
        return 0;
    }
};

// 告警时序。条件在 [on, off) 内成立。
struct A6Alarm
{
    scvb::u64 onset = 0; // 条件开始之后第一次亮(misalign > 0)的拍;0 = 没亮
    int flicker = 0; // 亮起之后、条件撤掉之前熄掉(misalign == 0)的拍数
    int reinjections = 0; // 亮起之后、条件撤掉之前本轨重新回到注入集的次数
    int reads = 0; // 条件期间 Output 读这一轨的块数
    int readsOk = 0; // ……其中读成功的
    scvb::u64 maxUnhealthyMs = 0; // 条件期间 Input 侧连续「不健康」(connected_mask 本位不在)的最长一段
    scvb::u64 clear = 0; // 条件撤掉之后第一次熄的拍;0 = 没熄
};

A6Alarm a6AlarmOf(const std::vector<A6Sample>& log, scvb::u64 on, scvb::u64 off)
{
    A6Alarm a;
    bool prevInjected = true;
    scvb::u64 unhealthyRun = 0;
    for (const A6Sample& s : log)
    {
        if (s.t >= on && s.t < off)
        {
            a.reads += s.reads;
            a.readsOk += s.readsOk;
            unhealthyRun = s.inputHealthy ? 0 : unhealthyRun + kA6StepMs;
            a.maxUnhealthyMs = std::max(a.maxUnhealthyMs, unhealthyRun);
            if (!s.tick)
            {
                continue;
            }
            if (a.onset == 0 && s.misalign > 0)
            {
                a.onset = s.t;
            }
            else if (a.onset != 0 && s.misalign == 0)
            {
                ++a.flicker;
            }
            if (a.onset != 0 && s.injected && !prevInjected)
            {
                ++a.reinjections;
            }
            prevInjected = s.injected;
        }
        else if (s.t >= off && s.tick && a.clear == 0 && s.misalign == 0)
        {
            a.clear = s.t;
        }
    }
    return a;
}

// 从 from 起(不含)到末尾:每一拍都不亮、每一块都读到。
bool a6CleanAfter(const std::vector<A6Sample>& log, scvb::u64 from)
{
    for (const A6Sample& s : log)
    {
        if (s.t > from && ((s.tick && s.misalign != 0) || s.readsOk != s.reads))
        {
            return false;
        }
    }
    return true;
}

// 整段 log 里亮过的拍数。
int a6LitTicks(const std::vector<A6Sample>& log)
{
    int n = 0;
    for (const A6Sample& s : log)
    {
        n += (s.tick && s.misalign != 0) ? 1 : 0;
    }
    return n;
}

// [#459] 先按 Input 先跑到「下一步之后再一步」落在 t%40 == countedPhase 上,再跑两步先算 Output:第一步写头还没动
// (只记饿读),第二步写方在推进 ⇒ 已读到过数据的这一代计一笔缺口,落在 t%40 == countedPhase 那一步(countedPhase == 0
// 时那一步同时跑 Output [M] 拍:拍落在缺口与下一次读到之间)。writerStopsAfter:计缺口那一步写方不写了、此后一直不写
// (宿主随即挂起 Input);否则那一步照旧先读后写,之后恢复先算 Input。返回计缺口那一步的时刻。
scvb::u64 a6Blip(A6Rig& rig, scvb::u64 countedPhase, bool writerStopsAfter = false)
{
    while ((rig.now + kA6StepMs) % 40 != countedPhase)
    {
        rig.step();
    }
    rig.outputFirst = true;
    rig.step();
    const scvb::u64 counted = rig.now;
    rig.inputWrites = !writerStopsAfter;
    rig.step();
    rig.outputFirst = false;
    return counted;
}

// [#459] 从 from 起(含)到末尾:本轨不在注入集里的步数、Input 侧看到不健康(connected_mask 本位不在)的步数、读了却没
// 读到的块数;第一次亮的拍与随后第一次熄的拍。
struct A6Stay
{
    int notInjected = 0;
    int unhealthy = 0;
    int failedReads = 0;
    scvb::u64 lit = 0;
    scvb::u64 clear = 0;
};

A6Stay a6StayOf(const std::vector<A6Sample>& log, scvb::u64 from)
{
    A6Stay a;
    for (const A6Sample& s : log)
    {
        if (s.t < from)
        {
            continue;
        }
        a.notInjected += s.injected ? 0 : 1;
        a.unhealthy += s.inputHealthy ? 0 : 1;
        a.failedReads += s.reads - s.readsOk;
        if (!s.tick || a.clear != 0)
        {
            continue;
        }
        if (a.lit == 0 && s.misalign > 0)
        {
            a.lit = s.t;
        }
        else if (a.lit != 0 && s.misalign == 0)
        {
            a.clear = s.t;
        }
    }
    return a;
}
} // namespace

TEST_CASE("[A-6] an injected lane the Output keeps failing to read raises misalign within 0.5 s and the alarm does not "
          "falsely recover while the lane jitters in and out of the injection set",
          "[output][session][misalign][A6]")
{
    // 四格:{从一代开始(同一周期里先定位)、播放中途(读方这一代已经读到过)} × {实时、离线 10x}。
    for (const bool fromGenerationStart : {true, false})
    {
        for (const int blocksPerStep : {1, 10})
        {
            scvb::SegmentBackendInProcess::resetAll();
            A6Rig rig;
            if (blocksPerStep > 1)
            {
                rig.out.setNonRealtime(true);
                rig.blocksPerStep = blocksPerStep;
            }
            INFO("generation start " << fromGenerationStart << ", blocks/step " << blocksPerStep);
            rig.runUntil(3000);
            // 前提:交接走完 —— 已注入、读得到、不亮。
            REQUIRE(rig.log.back().injected);
            REQUIRE(rig.log.back().readsOk > 0);
            REQUIRE(rig.out.misalignCountRecent(1) == 0);

            if (fromGenerationStart)
            {
                rig.seek(rig.readPos + 30 * 48000);
            }
            const scvb::u64 on = rig.now;
            rig.outputFirst = true;
            rig.runUntil(on + 5000);
            const scvb::u64 off = rig.now;
            rig.outputFirst = false;
            rig.runUntil(off + 3000);

            const A6Alarm a = a6AlarmOf(rig.log, on, off);
            INFO("onset +" << (a.onset != 0 ? a.onset - on : 0) << " ms, flicker " << a.flicker << ", reinjections "
                           << a.reinjections << ", reads " << a.readsOk << "/" << a.reads << ", clear +"
                           << (a.clear != 0 ? a.clear - off : 0) << " ms");
            // 前提:条件期间这一轨确实一块都没读到(真实状态:无声),而且它被踢出注入集、1 s 后又放回来过不止
            // 一次 ——「无新缺口 ∧ 数据在推进」的旧恢复判据会在放回来的那几拍假恢复。
            REQUIRE(a.reads > 0);
            REQUIRE(a.readsOk == 0);
            // 告警期间本轨被判持续读不到、踢出注入集,connected_mask 本位跟着断开(#459 起:告警之后再确认
            // kMisalignExcludeConfirmMs —— 这段时间里一块都没读到、读方还在计缺口 —— 才踢;online 只经由这条
            // 受影响),1 s 失准窗一满放回、宽限走完再踢出。每段断开都要远短于 Input 的 5 s 滞回,否则 Input 会
            // 切直通、把原声放进总线。量最长的一段(按现机制约 1 s;失准窗或放回的条件被意外拉长时这里先红)。
            // 放在下面的前提断言之前,删除式红在这一条上。
            // 离线不踢出、不放回(恢复窗是墙钟量,按倍速放大):这一轨照读,读不到就一直清着位,Input 全程直通 ——
            // 这段时间总线上没有它的混音,原声不能再被静音。
            if (blocksPerStep > 1)
            {
                CHECK(a.maxUnhealthyMs >= off - on - 100);
                CHECK(a.reinjections == 0);
            }
            else
            {
                CHECK(a.maxUnhealthyMs >= 500);
                CHECK(a.maxUnhealthyMs < 2000);
                REQUIRE(a.reinjections >= 2);
            }
            CHECK(a.onset != 0);
            CHECK(a.onset - on <= 500);
            if (blocksPerStep > 1)
            {
                CHECK(a.onset - on <= 100); // 离线 10x:200 ms 时间线只是 20 ms 墙钟 —— 宽限按样本计
            }
            CHECK(a.flicker == 0);
            // 条件撤掉之后:读到数据,告警在 1.5 s 内撤下,此后不再亮、每块都读到。
            CHECK(a.clear != 0);
            CHECK(a.clear - off <= 1500);
            CHECK(a6CleanAfter(rig.log, a.clear));
            WARN("A-6 e2e H3 genStart=" << fromGenerationStart << " blocks/step=" << blocksPerStep << ": onset +"
                                        << (a.onset != 0 ? a.onset - on : 0) << " ms, flicker " << a.flicker
                                        << ", reinjections " << a.reinjections << ", longest disconnect "
                                        << a.maxUnhealthyMs << " ms, clear +" << (a.clear != 0 ? a.clear - off : 0)
                                        << " ms");
        }
    }
}

TEST_CASE("[A-6] misalign recovery needs a successful read since the last gap; a lane the Output never reads does not "
          "pin the alarm",
          "[output][session][misalign][A6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3000);
    REQUIRE(rig.log.back().injected);
    rig.seek(rig.readPos + 30 * 48000);
    rig.outputFirst = true;
    // #459 起踢出在告警亮起之后再过 kMisalignExcludeConfirmMs(这段时间里一块都没读到、读方还在计缺口)。
    // kicked 是踢出的那一拍,失准窗也在这一拍重新起算(这一步里又计了缺口),下面两节按它量的时长不变。
    const scvb::u64 kicked = rig.runUntilKickedOut(3000);
    REQUIRE(kicked != 0); // 前提:告警亮了,本轨被判持续读不到、踢出了注入集

    SECTION("the host orders the Input first again while the lane is out: the alarm clears only after the lane is read")
    {
        rig.outputFirst = false;
        rig.runUntil(kicked + 3000);
        scvb::u64 back = 0; // 本轨回到注入集的那一拍
        bool litAtBack = false;
        scvb::u64 firstOk = 0; // 踢出之后第一次读到
        scvb::u64 clear = 0;
        for (const A6Sample& s : rig.log)
        {
            if (s.t <= kicked)
            {
                continue;
            }
            if (firstOk == 0 && s.readsOk > 0)
            {
                firstOk = s.t;
            }
            if (s.tick && back == 0 && s.injected)
            {
                back = s.t;
                litAtBack = s.misalign > 0;
            }
            if (s.tick && clear == 0 && s.misalign == 0)
            {
                clear = s.t;
            }
        }
        INFO("kicked " << kicked << ", back +" << (back - kicked) << ", first read +" << (firstOk - kicked)
                       << ", clear +" << (clear - kicked));
        REQUIRE(back != 0);
        REQUIRE(firstOk != 0);
        // 放回注入集的那一拍:「无新缺口 ∧ 数据在推进」都成立,但这一轨自上一笔缺口以来一块都还没被读到 —— 不撤。
        CHECK(litAtBack);
        CHECK(clear != 0);
        CHECK(clear >= firstOk); // 撤下只发生在读到之后(读在拍之前,同一步里读到、同一步撤下也算)
        CHECK(clear - kicked <= 1500);
        CHECK(a6CleanAfter(rig.log, clear));
        WARN("A-6 e2e recovery: back +" << (back - kicked) << " ms (lit " << litAtBack << "), first read +"
                                        << (firstOk - kicked) << " ms, clear +" << (clear - kicked) << " ms");
    }

    SECTION("the lane is switched off in the Output panel: never read, the alarm still clears (old rule as fallback)")
    {
        rig.outputReadsLane = false;
        rig.outputFirst = false;
        rig.runUntil(kicked + 4000);
        int readsAfter = 0;
        scvb::u64 clear = 0;
        for (const A6Sample& s : rig.log)
        {
            if (s.t <= kicked)
            {
                continue;
            }
            readsAfter += s.reads;
            if (s.tick && clear == 0 && s.misalign == 0)
            {
                clear = s.t;
            }
        }
        INFO("clear +" << (clear - kicked) << " ms");
        REQUIRE(readsAfter == 0); // 前提:这一轨此后真的一块都没被读
        CHECK(clear != 0);
        // 1 s 失准窗走完才回注入集,再在注入集里待满兜底时长、一次都没被读,才退回旧判据。
        CHECK(clear - kicked <= scvb::output::kMisalignRecoverMs + scvb::output::kUnreadInjectedFallbackMs + 200);
        CHECK(clear - kicked >= scvb::output::kMisalignRecoverMs + scvb::output::kUnreadInjectedFallbackMs - 100);
        WARN("A-6 e2e lane never read: clear +" << (clear - kicked) << " ms");
    }
}

TEST_CASE(
    "[A-6] an ordinary transient misalign (one gap, then the lane reads again) still clears 1 s after the gap and, "
    "since #459, never leaves the mix",
    "[output][session][misalign][A6][459]")
{
    // 正向在场按块算,不按 [M] 拍算:缺口之后同一拍里紧接着读到的那一块也算。所以一次普通的瞬时失准(这一代已经读到过
    // 数据,偶然缺了一块又接着读到)撤下的时机与修前完全相同 —— 1 s 失准窗一满就撤,不必等本轨回到注入集再读一块。
    // [#459] 横幅照旧亮满 1 s,但本轨不再因此被踢出注入集:只缺没读到的那两块,connected_mask 本位一直在。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3010);
    REQUIRE(rig.log.back().injected);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    REQUIRE(rig.now % 40 == 10); // 下面两步落在同一拍里(拍在 t%40==0)
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    // 两块先算 Output:第一块写头还没动(只记饿读),第二块写方在推进 ⇒ 已读到过数据的这一代照旧计一笔缺口(旧口径);
    // 第三块起恢复先算 Input,同一拍里就又读到了。
    rig.outputFirst = true;
    rig.step();
    rig.step();
    rig.outputFirst = false;
    rig.runUntil(rig.now + 3000);
    scvb::u64 lit = 0;
    scvb::u64 clear = 0;
    bool readAfterGapBeforeLit = false;
    for (const A6Sample& s : rig.log)
    {
        if (s.t < 3010)
        {
            continue;
        }
        if (lit == 0 && s.readsOk > 0 && s.gaps > 0)
        {
            readAfterGapBeforeLit = true;
        }
        if (s.tick && lit == 0 && s.misalign > 0)
        {
            lit = s.t;
        }
        else if (s.tick && lit != 0 && clear == 0 && s.misalign == 0)
        {
            clear = s.t;
        }
    }
    INFO("lit " << lit << ", clear +" << (clear - lit) << " ms");
    REQUIRE(lit != 0); // 前提:这一笔缺口确实在 [M] 拍上被看到、亮了
    REQUIRE(lit - 3010 <= 40);
    REQUIRE(readAfterGapBeforeLit); // 前提:缺口之后、被看到之前这一轨又读到了
    CHECK(clear != 0);
    CHECK(clear - lit == scvb::output::kMisalignRecoverMs);
    CHECK(a6CleanAfter(rig.log, clear));
    // [#459] 整段里本轨一直在注入集里、Input 一直看到 connected_mask 本位(修前在亮起的那一拍被踢出去 1 s);
    // 读不到的只有先算 Output 的那两块;累计计数(ctrl 段 gap_count 的来源)照记这一笔。
    const A6Stay stay = a6StayOf(rig.log, 3010);
    CHECK(stay.notInjected == 0);
    CHECK(stay.unhealthy == 0);
    CHECK(stay.failedReads == 2);
    CHECK(rig.out.gapCount(1) - gapsBefore == 1);
    WARN("A-6 e2e transient gap: lit at " << lit << ", clear +" << (clear - lit) << " ms");
}

// ===========================================================================
// [#459] 实时下失准(横幅)≠ 掉线。修前 [M] 一看到缺口就把本轨踢出注入集、connected_mask 本位跟着断开,整整
// kMisalignRecoverMs —— 哪怕下一块已经读到。REAPER 开 anticipative FX 时循环回跳 / 播放中定位偶发一块读不到,
// 这一轨就整圈无声约 1 s。现在只有缺口之后持续读不到的轨才踢出(见 kMisalignExcludeConfirmMs),横幅口径不变。
// 下面都在 A6Rig 上跑(同上:Output [M] 拍在 t%40==0,Input [M] 在 t%40==20)。
// ===========================================================================
TEST_CASE(
    "[#459] a transient gap after a loop jump or a seek mutes only the failed blocks: the lane stays injected and "
    "connected, the banner still lights for kMisalignRecoverMs",
    "[output][session][misalign][459]")
{
    // 循环回跳 / 定位之后这一代已经读到过数据(primed),偶然有一步先算了 Output。两种拍点相位:
    //   countedPhase 20:计缺口之后先读到一块、拍才来;
    //   countedPhase 0:计缺口的那一步就是拍,拍落在缺口与下一次读到之间 ——「只看缺口之后读没读到」的判据会在这里踢人。
    struct Jump
    {
        const char* name;
        std::int64_t delta;
    };
    for (const Jump jump : {Jump{"loop back 1.5 s", -72000}, Jump{"seek forward 30 s", 30 * 48000}})
    {
        for (const scvb::u64 countedPhase : {scvb::u64{20}, scvb::u64{0}})
        {
            scvb::SegmentBackendInProcess::resetAll();
            A6Rig rig;
            INFO(jump.name << ", counted gap at t%40 == " << countedPhase);
            rig.runUntil(3000);
            REQUIRE(rig.log.back().injected);
            rig.seek(rig.readPos + jump.delta);
            rig.runUntil(rig.now + 300);
            // 前提:新一代已经读到过数据(之后的读失败按旧口径计缺口),没亮。
            REQUIRE(rig.log.back().injected);
            REQUIRE(rig.log.back().readsOk == 1);
            REQUIRE(rig.out.misalignCountRecent(1) == 0);
            const scvb::u32 gapsBefore = rig.out.gapCount(1);
            const scvb::u64 from = rig.now;
            const scvb::u64 counted = a6Blip(rig, countedPhase);
            rig.runUntil(rig.now + 3000);
            const A6Stay a = a6StayOf(rig.log, from);
            INFO("counted " << counted << ", lit +" << (a.lit - counted) << ", clear +" << (a.clear - a.lit)
                            << " ms, not injected " << a.notInjected << ", unhealthy " << a.unhealthy
                            << ", failed reads " << a.failedReads);
            CHECK(rig.out.gapCount(1) - gapsBefore == 1); // 累计计数(ctrl 段 gap_count 的来源)照记这一笔
            CHECK(a.failedReads == 2); // 只有先算 Output 的那两块没读到
            CHECK(a.notInjected == 0); // 修前:亮起的那一拍起踢出注入集 1 s
            CHECK(a.unhealthy == 0); // connected_mask 本位一直在:Input 不转「不健康」,面板不闪
            // 横幅照旧:看到缺口的那一拍亮,亮满 kMisalignRecoverMs 才熄,之后不再亮、每块都读到。
            REQUIRE(a.lit != 0);
            CHECK(a.lit >= counted);
            CHECK(a.lit - counted <= 40);
            CHECK(a.clear != 0);
            CHECK(a.clear - a.lit == scvb::output::kMisalignRecoverMs);
            CHECK(a6CleanAfter(rig.log, a.clear));
        }
    }
}

TEST_CASE("[#459] a counted gap on the last block before a loop jump, then both sides jump on the next block: the jump "
          "block reads and the lane never leaves the mix",
          "[output][session][misalign][459]")
{
    // #459 的原形:循环回跳之前最后一块(写方已在推进)先算了 Output、计了一笔缺口,下一块两边一起跳回循环起点。
    //   countedPhase 0:拍落在计缺口那一步(缺口之后、跳回之前);
    //   countedPhase 30:跳回之后那一块读到了,拍才来。
    for (const scvb::u64 countedPhase : {scvb::u64{0}, scvb::u64{30}})
    {
        scvb::SegmentBackendInProcess::resetAll();
        A6Rig rig;
        INFO("counted gap at t%40 == " << countedPhase);
        rig.runUntil(3000);
        REQUIRE(rig.log.back().injected);
        REQUIRE(rig.out.misalignCountRecent(1) == 0);
        const scvb::u32 gapsBefore = rig.out.gapCount(1);
        const scvb::u64 from = rig.now;
        const scvb::u64 counted = a6Blip(rig, countedPhase);
        REQUIRE(rig.out.gapCount(1) - gapsBefore == 1); // 前提:跳回之前那一块计了缺口
        rig.seek(rig.readPos - 72000); // 循环回跳 1.5 s:两边同一块跳回(写方换代、读方自己的时间线代号 +1)
        rig.step();
        const A6Sample jumpBlock = rig.log.back();
        rig.runUntil(rig.now + 3000);
        const A6Stay a = a6StayOf(rig.log, from);
        INFO("counted " << counted << ", lit +" << (a.lit - counted) << ", clear +" << (a.clear - a.lit)
                        << " ms, not injected " << a.notInjected << ", unhealthy " << a.unhealthy << ", failed reads "
                        << a.failedReads);
        CHECK(jumpBlock.reads == 1);
        CHECK(jumpBlock.readsOk == 1); // 跳回之后的第一块就读到
        CHECK(rig.out.gapCount(1) - gapsBefore == 1);
        CHECK(a.failedReads == 2);
        CHECK(a.notInjected == 0);
        CHECK(a.unhealthy == 0);
        REQUIRE(a.lit != 0);
        CHECK(a.lit >= counted);
        CHECK(a.lit - counted <= 40);
        CHECK(a.clear != 0);
        CHECK(a.clear - a.lit == scvb::output::kMisalignRecoverMs);
        CHECK(a6CleanAfter(rig.log, a.clear));
    }
}

TEST_CASE("[#459] one counted gap followed by a stalled writer (failures the reader does not count) keeps the lane in "
          "the mix",
          "[output][session][misalign][459]")
{
    // 一笔缺口之后写方马上停了(宿主在静音段挂起 Input):此后的读失败是「写头停着」,读方有意不计缺口(那归 suspended)。
    // 只看「缺口之后 200 ms 一块都没读到」就会把它当成持续读不到踢出去 1 s —— 写方一恢复本该同块接回(A-8),
    // 却要等失准窗走完。判据因此还要求满 200 ms 时读方还在计缺口。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3000);
    REQUIRE(rig.log.back().injected);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    const scvb::u64 from = rig.now;
    // 计缺口那一步就是拍(拍上看到「缺口之后一块都没读到」,起算),那一步之后写方就不写了。
    const scvb::u64 counted = a6Blip(rig, 0, /*writerStopsAfter=*/true);
    // 挂起 0.4 s(短于 kSuspendStallMs,不报挂起;长过 kMisalignExcludeConfirmMs):读方照读、一块都读不到。
    rig.runUntil(counted + 400);
    const int stalledReads = static_cast<int>(rig.log.back().t - counted) / static_cast<int>(kA6StepMs);
    // 恢复:Input 的时间线跳到宿主当前位置 ⇒ 写方换代(InputProcessor 遇时间线跳变即 bumpEpoch),从读方所在的块写起。
    scvb::AudioRing::bumpEpoch(rig.in.audioRing().acquire());
    rig.writePos = rig.readPos;
    rig.inputWrites = true;
    rig.step();
    const A6Sample resumeBlock = rig.log.back();
    rig.runUntil(rig.now + 3000);
    const A6Stay a = a6StayOf(rig.log, from);
    INFO("counted " << counted << ", stalled reads " << stalledReads << ", lit +" << (a.lit - counted) << ", clear +"
                    << (a.clear - a.lit) << " ms, not injected " << a.notInjected << ", unhealthy " << a.unhealthy
                    << ", failed reads " << a.failedReads);
    // 前提:挂起期间一块都没读到、一笔缺口都没计(累计只多计缺口的那一笔),而且长过确认窗。
    REQUIRE(rig.out.gapCount(1) - gapsBefore == 1);
    REQUIRE(stalledReads * static_cast<int>(kA6StepMs) >= static_cast<int>(scvb::output::kMisalignExcludeConfirmMs));
    REQUIRE(a.failedReads == 2 + stalledReads);
    CHECK(a.notInjected == 0);
    CHECK(a.unhealthy == 0);
    CHECK(resumeBlock.readsOk == 1); // 写方一恢复,读方同一块读到
    CHECK(a.lit == counted);
    CHECK(a.clear != 0);
    CHECK(a.clear - a.lit == scvb::output::kMisalignRecoverMs);
    CHECK(a6CleanAfter(rig.log, a.clear));
}

TEST_CASE(
    "[#459] gaps that stop growing within the confirmation window do not take the lane out of the mix, however many "
    "were counted",
    "[output][session][misalign][459]")
{
    // 上一条的写方在计缺口那一步就停了;这里它还多写 extra 块、读方一直差一块没追上,然后才停。每多写一块多计一笔(停下
    // 之后的第一块读失败比的是上一次失败时的写头,也计一笔),再往后写头不动、不再计。缺口在 200 ms 之内就不涨了,所以
    // 之后停得再久也不是持续读不到:要求的是满 200 ms 时还在涨,不是起算以来涨过几笔。
    // extra 取到拍的分辨率能钉住的最紧处:起算在 countedPhase == 0 那一拍,16 块 = 最后一笔落在起算后 160 ms 那一拍。
    for (const int extra : {1, 2, 4, 16})
    {
        for (const scvb::u64 phase : {scvb::u64{0}, scvb::u64{10}, scvb::u64{20}, scvb::u64{30}})
        {
            scvb::SegmentBackendInProcess::resetAll();
            A6Rig rig;
            rig.runUntil(3000);
            REQUIRE(rig.log.back().injected);
            REQUIRE(rig.out.misalignCountRecent(1) == 0);
            const scvb::u32 gapsBefore = rig.out.gapCount(1);
            const scvb::u64 from = rig.now;
            const scvb::u64 counted = a6Blip(rig, phase); // 计缺口那一步照旧先读后写:已经多写了一块
            rig.outputFirst = true;
            for (int i = 1; i < extra; ++i)
            {
                rig.step();
            }
            rig.outputFirst = false;
            rig.inputWrites = false;
            rig.step();
            const scvb::u32 gapsAtStall = rig.out.gapCount(1);
            rig.runUntil(counted + 700);
            const scvb::u32 gapsBeforeResume = rig.out.gapCount(1);
            const int unread = static_cast<int>(rig.log.back().t - counted) / static_cast<int>(kA6StepMs);
            scvb::AudioRing::bumpEpoch(rig.in.audioRing().acquire());
            rig.writePos = rig.readPos;
            rig.inputWrites = true;
            rig.step();
            const A6Sample resumeBlock = rig.log.back();
            rig.runUntil(rig.now + 3000);
            const A6Stay a = a6StayOf(rig.log, from);
            INFO("extra " << extra << ", phase " << phase << ", counted " << counted << ", gaps "
                          << (gapsAtStall - gapsBefore) << ", lit +" << (a.lit - counted) << ", not injected "
                          << a.notInjected << ", unhealthy " << a.unhealthy << ", failed reads " << a.failedReads);
            // 前提:停下之前每块一笔,停下之后一笔都没再计;从计缺口到恢复一块都没读到,而且长过确认窗好几倍。
            REQUIRE(gapsAtStall - gapsBefore == static_cast<scvb::u32>(1 + extra));
            REQUIRE(gapsBeforeResume == gapsAtStall);
            REQUIRE(a.failedReads == 2 + unread);
            if (phase == 0)
            {
                REQUIRE(a.lit == counted); // 拍落在第一笔上:后面每一笔都是起算之后涨的
            }
            CHECK(a.notInjected == 0);
            CHECK(a.unhealthy == 0);
            CHECK(resumeBlock.readsOk == 1); // 写方一恢复,读方同一块读到
            CHECK(a.clear != 0);
            CHECK(a6CleanAfter(rig.log, a.clear));
        }
    }
}

TEST_CASE("[#459] a gap, a long stall, then a rough resume: the resumed generation counts no gap, so the lane stays in "
          "the mix",
          "[output][session][misalign][459]")
{
    // 一笔缺口之后宿主挂起 Input 0.4 s,恢复的头几块又是先算 Output、读不到。宿主挂起再恢复时 Input 的时间线跳了一截
    // ⇒ 写方换代,读方在新一代里还没读到过数据,这几块不计缺口。所以前后两段读不到不会拼成「满 200 ms 时还在涨」。
    for (const int rough : {1, 2, 4})
    {
        scvb::SegmentBackendInProcess::resetAll();
        A6Rig rig;
        rig.runUntil(3000);
        REQUIRE(rig.log.back().injected);
        REQUIRE(rig.out.misalignCountRecent(1) == 0);
        const scvb::u32 gapsBefore = rig.out.gapCount(1);
        const scvb::u64 from = rig.now;
        const scvb::u64 counted = a6Blip(rig, 0, /*writerStopsAfter=*/true);
        rig.runUntil(counted + 400);
        scvb::AudioRing::bumpEpoch(rig.in.audioRing().acquire());
        rig.writePos = rig.readPos;
        rig.inputWrites = true;
        rig.outputFirst = true;
        int roughFails = 0;
        for (int i = 0; i < rough; ++i)
        {
            rig.step();
            roughFails += rig.log.back().reads - rig.log.back().readsOk;
        }
        rig.outputFirst = false;
        rig.step();
        const A6Sample resumeBlock = rig.log.back();
        rig.runUntil(rig.now + 3000);
        const A6Stay a = a6StayOf(rig.log, from);
        INFO("rough " << rough << ", rough fails " << roughFails << ", gaps " << (rig.out.gapCount(1) - gapsBefore)
                      << ", not injected " << a.notInjected << ", unhealthy " << a.unhealthy);
        REQUIRE(roughFails == rough); // 前提:恢复的头几块确实读不到
        CHECK(rig.out.gapCount(1) - gapsBefore == 1);
        CHECK(a.notInjected == 0);
        CHECK(a.unhealthy == 0);
        CHECK(resumeBlock.readsOk == 1);
        CHECK(a.clear != 0);
        CHECK(a6CleanAfter(rig.log, a.clear));
    }
}

TEST_CASE(
    "[#459] a lane whose gaps come further apart than the [M] tick is still taken out, at the first new gap after "
    "the confirmation window",
    "[output][session][misalign][459]")
{
    // 块很大(或宿主一次连着调用好几块)时,两笔缺口隔得比 [M] 的拍长,满 200 ms 那一拍不一定正好看到新缺口:移出落在
    // 之后第一笔新缺口的那一拍,不会永远等下去。每 gapEvery 毫秒才先读后写一块,别的步什么都不调。
    for (const scvb::u64 gapEvery : {scvb::u64{90}, scvb::u64{190}, scvb::u64{350}})
    {
        scvb::SegmentBackendInProcess::resetAll();
        A6Rig rig;
        rig.runUntil(3000);
        REQUIRE(rig.log.back().injected);
        const scvb::u64 on = rig.now;
        rig.outputFirst = true;
        scvb::u64 lit = 0;
        scvb::u64 firstGrowth = 0; // 亮起满确认窗之后,第一个看到缺口又涨了的拍
        scvb::u64 kicked = 0;
        scvb::u32 gapsAtTick = rig.out.gapCount(1);
        while (rig.now < on + 3000 && kicked == 0)
        {
            rig.blocksPerStep = (rig.now - on) % gapEvery == 0 ? 1 : 0;
            rig.step();
            const A6Sample& s = rig.log.back();
            REQUIRE(s.readsOk == 0);
            if (!s.tick)
            {
                continue;
            }
            const bool grew = s.gaps != gapsAtTick;
            gapsAtTick = s.gaps;
            lit = lit == 0 && s.misalign > 0 ? s.t : lit;
            if (lit != 0 && firstGrowth == 0 && grew && s.t >= lit + scvb::output::kMisalignExcludeConfirmMs)
            {
                firstGrowth = s.t;
            }
            kicked = lit != 0 && !s.injected ? s.t : kicked;
        }
        INFO("gap every " << gapEvery << " ms: lit +" << (lit - on) << ", kicked +" << (kicked - lit)
                          << " ms after lit, first growth +" << (firstGrowth - lit));
        REQUIRE(lit != 0);
        REQUIRE(kicked != 0);
        CHECK(kicked == firstGrowth);
        CHECK(kicked - lit <= scvb::output::kMisalignExcludeConfirmMs + gapEvery + 40);
    }
}

TEST_CASE("[#459] one counted gap followed by hand-over failures (the writer bursts far ahead after a jump) keeps the "
          "lane in the mix",
          "[output][session][misalign][459]")
{
    // 一笔缺口之后下一块两边一起跳走,写方这一代一上来就领先很多(预取突发,远超量到的提前量):读方锚不到自己的落点,
    // 锚在写头上,锚点之下那几块是换代交接期读不到 —— 读方不计缺口([A-6] 锚点之下那一形的宽限 = 提前量上界 + 200 ms)。
    // 交接拖得比确认窗长也不能把它当成持续读不到踢出去。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3000);
    REQUIRE(rig.log.back().injected);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    const scvb::u32 handoverBefore = rig.out.mixSource(1).handoverLossCount() +
                                     rig.out.mixSource(1).stuckBelowAnchorCount() +
                                     rig.out.mixSource(1).unprimedFailCount();
    const scvb::u64 from = rig.now;
    const scvb::u64 counted = a6Blip(rig, 0); // 计缺口那一步就是拍:起算
    constexpr int kBurstBlocks = 19;
    rig.seek(rig.readPos + 30 * 48000);
    rig.writePos += kBurstBlocks * kA6Frames;
    int handoverFails = 0;
    while (rig.now < counted + 1000)
    {
        rig.step();
        if (rig.log.back().readsOk > 0)
        {
            break;
        }
        handoverFails += rig.log.back().reads - rig.log.back().readsOk;
    }
    rig.runUntil(rig.now + 3000);
    const A6Stay a = a6StayOf(rig.log, from);
    const scvb::u32 handoverAfter = rig.out.mixSource(1).handoverLossCount() +
                                    rig.out.mixSource(1).stuckBelowAnchorCount() +
                                    rig.out.mixSource(1).unprimedFailCount();
    INFO("counted " << counted << ", hand-over fails " << handoverFails << " (counters +"
                    << (handoverAfter - handoverBefore) << "), lit +" << (a.lit - counted) << ", clear +"
                    << (a.clear - a.lit) << " ms, not injected " << a.notInjected << ", unhealthy " << a.unhealthy);
    // 前提:跳走之后读不到的那一段一笔缺口都没计,而且长过确认窗(从拍上起算到读到之前)。
    REQUIRE(rig.out.gapCount(1) - gapsBefore == 1);
    REQUIRE(handoverFails * static_cast<int>(kA6StepMs) >= static_cast<int>(scvb::output::kMisalignExcludeConfirmMs));
    REQUIRE(a.failedReads == 2 + handoverFails);
    CHECK(a.notInjected == 0);
    CHECK(a.unhealthy == 0);
    CHECK(a.lit == counted);
    CHECK(a.clear != 0);
    CHECK(a.clear - a.lit == scvb::output::kMisalignRecoverMs);
    CHECK(a6CleanAfter(rig.log, a.clear));
}

TEST_CASE("[#459] a run of counted gaps shorter than kMisalignExcludeConfirmMs keeps the lane in the mix",
          "[output][session][misalign][459]")
{
    // 宿主块很大、或跳变那一下写方突发,读不到的不止一块,而且读方一块块都计了缺口 —— 但只持续 200 ms,之后又读到了。
    // 缺口一直在涨,只是「一块都没读到」没有凑满确认窗,本轨只缺这几块。
    // 长度取到拍的分辨率能钉住的最紧处:起算在 3040 那一拍,最后一个还读不到的拍是 3200(起算后 160 ms),3210 那一块
    // 读到。所以 kMisalignExcludeConfirmMs ≤ 160 时这里红;拍间隔 40 ms,161..200 与 200 行为相同,大于 200 由下面
    // 「taken out kMisalignExcludeConfirmMs after the alarm」那一条的字面值钉住。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3010);
    REQUIRE(rig.log.back().injected);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    REQUIRE(rig.now % 40 == 10);
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    const scvb::u64 from = rig.now;
    rig.outputFirst = true; // 第一块只记饿读,之后每块计一笔缺口;中间跨过好几拍
    rig.runUntil(from + 200);
    rig.outputFirst = false;
    rig.runUntil(rig.now + 3000);
    const A6Stay a = a6StayOf(rig.log, from);
    scvb::u64 lastGapAt = 0;
    scvb::u32 prevGaps = gapsBefore;
    for (const A6Sample& s : rig.log)
    {
        if (s.t >= from && s.gaps != prevGaps)
        {
            lastGapAt = s.t;
            prevGaps = s.gaps;
        }
    }
    INFO("gaps +" << (rig.out.gapCount(1) - gapsBefore) << ", failed reads " << a.failedReads << ", lit +"
                  << (a.lit - from) << ", clear +" << (a.clear - lastGapAt) << " ms after the last gap, not injected "
                  << a.notInjected << ", unhealthy " << a.unhealthy);
    // 前提:20 块读不到、其中 19 块计了缺口,拍上看到过「缺口之后一块都没读到」又看到缺口在涨。
    REQUIRE(a.failedReads == 20);
    REQUIRE(rig.out.gapCount(1) - gapsBefore == 19);
    CHECK(a.notInjected == 0);
    CHECK(a.unhealthy == 0);
    REQUIRE(a.lit != 0);
    CHECK(a.lit - from <= 40);
    CHECK(a.clear != 0);
    CHECK(a.clear - lastGapAt >= scvb::output::kMisalignRecoverMs);
    CHECK(a.clear - lastGapAt <= scvb::output::kMisalignRecoverMs + 40);
    CHECK(a6CleanAfter(rig.log, a.clear));
}

TEST_CASE(
    "[#459] a lane that stays unreadable after a gap is taken out kMisalignExcludeConfirmMs after the alarm, then "
    "cycles as before",
    "[output][session][misalign][459]")
{
    // H3(宿主先算 Output、人声没送进这条总线):读方每个推进的块都计缺口。告警之后再确认
    // kMisalignExcludeConfirmMs 才踢出,踢出之后的节奏不变:失准窗 1 s 一满放回、宽限走完再踢出,
    // 横幅一直亮着、不闪,每段断开远短于 Input 的 5 s 滞回。
    for (const bool fromGenerationStart : {true, false})
    {
        scvb::SegmentBackendInProcess::resetAll();
        A6Rig rig;
        INFO("generation start " << fromGenerationStart);
        rig.runUntil(3000);
        REQUIRE(rig.log.back().injected);
        if (fromGenerationStart)
        {
            rig.seek(rig.readPos + 30 * 48000);
        }
        const scvb::u64 on = rig.now;
        rig.outputFirst = true;
        rig.runUntil(on + 5000);
        const scvb::u64 off = rig.now;
        rig.outputFirst = false;
        rig.runUntil(off + 3000);

        scvb::u64 lit = 0;
        scvb::u64 kicked = 0;
        scvb::u64 outSince = 0; // 正在进行的这一段踢出从哪一拍起;0 = 本轨在注入集里
        int stretches = 0;
        scvb::u64 shortestOut = std::numeric_limits<scvb::u64>::max();
        scvb::u64 longestOut = 0;
        for (const A6Sample& s : rig.log)
        {
            if (s.t < on || !s.tick)
            {
                continue;
            }
            if (lit == 0 && s.misalign > 0)
            {
                lit = s.t;
            }
            if (lit != 0 && kicked == 0 && !s.injected)
            {
                kicked = s.t;
            }
            if (outSince == 0 && !s.injected && s.t < off)
            {
                outSince = s.t;
            }
            else if (outSince != 0 && s.injected)
            {
                ++stretches;
                shortestOut = std::min(shortestOut, s.t - outSince);
                longestOut = std::max(longestOut, s.t - outSince);
                outSince = 0;
            }
        }
        const A6Alarm a = a6AlarmOf(rig.log, on, off);
        INFO("lit +" << (lit - on) << " ms, kicked +" << (kicked - lit) << " ms after lit, out stretches " << stretches
                     << " (" << shortestOut << ".." << longestOut << " ms), reinjections " << a.reinjections
                     << ", flicker " << a.flicker << ", clear +" << (a.clear - off) << " ms");
        REQUIRE(a.readsOk == 0); // 前提:条件期间一块都没读到
        REQUIRE(lit != 0);
        REQUIRE(kicked != 0);
        CHECK(kicked - lit >= scvb::output::kMisalignExcludeConfirmMs);
        CHECK(kicked - lit <= scvb::output::kMisalignExcludeConfirmMs + 40);
        // 取值本身也钉住(冻结措辞 IPC_CONTRACT §4 与 SCVB_CONTRACT §2.3 写的是 200 ms):上面两条随常量走,改了它们照绿。
        CHECK(kicked - lit == 200);
        CHECK(a.flicker == 0);
        CHECK(a.reinjections >= 2);
        CHECK(a.maxUnhealthyMs >= 500);
        CHECK(a.maxUnhealthyMs < 2000);
        // 每段踢出都在失准窗走完的那一拍放回(踢出那一步又计了缺口,窗从踢出那一拍起算)。
        REQUIRE(stretches >= 2);
        CHECK(shortestOut >= scvb::output::kMisalignRecoverMs);
        CHECK(longestOut <= scvb::output::kMisalignRecoverMs + 40);
        CHECK(a.clear != 0);
        CHECK(a.clear - off <= 1500);
        CHECK(a6CleanAfter(rig.log, a.clear));
    }
}

TEST_CASE("[#459] a lane that keeps reading between gaps is never taken out of the mix; the banner stays lit without "
          "flicker",
          "[output][session][misalign][459]")
{
    // 读一块缺一块:每 40 ms 里两步先算 Input(读到)、两步先算 Output(第一步只记饿读,第二步计缺口,落在拍那一步)。
    // 每一拍都看到「缺口之后一块都没读到」,但两拍之间读到过:确认要从头起算,永远凑不满 kMisalignExcludeConfirmMs。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3010);
    REQUIRE(rig.log.back().injected);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    REQUIRE(rig.now % 40 == 10);
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    const scvb::u64 from = rig.now;
    const scvb::u64 patternEnd = from + 600;
    while (rig.now < patternEnd)
    {
        rig.outputFirst = rig.now % 40 == 30 || rig.now % 40 == 0;
        rig.step();
    }
    rig.outputFirst = false;
    rig.runUntil(rig.now + 3000);
    const A6Stay a = a6StayOf(rig.log, from);
    int darkTicksDuringPattern = 0;
    scvb::u64 lastGapAt = 0; // 最后一笔缺口计在哪一步(那一步同时跑拍)
    scvb::u32 prevGaps = gapsBefore;
    for (const A6Sample& s : rig.log)
    {
        if (s.t < from)
        {
            continue;
        }
        if (s.gaps != prevGaps)
        {
            lastGapAt = s.t;
            prevGaps = s.gaps;
        }
        if (s.tick && a.lit != 0 && s.t >= a.lit && s.t < patternEnd && s.misalign == 0)
        {
            ++darkTicksDuringPattern;
        }
    }
    INFO("gaps +" << (rig.out.gapCount(1) - gapsBefore) << ", failed reads " << a.failedReads << ", lit +"
                  << (a.lit - from) << ", last gap +" << (lastGapAt - from) << ", clear +" << (a.clear - lastGapAt)
                  << " ms after the last gap, not injected " << a.notInjected << ", unhealthy " << a.unhealthy);
    // 前提:每拍一笔缺口,读一块缺一块。
    REQUIRE(rig.out.gapCount(1) - gapsBefore == 600 / 40);
    REQUIRE(a.failedReads == 2 * (600 / 40));
    CHECK(a.notInjected == 0);
    CHECK(a.unhealthy == 0);
    // 横幅如实:第一笔缺口那一拍亮起,整段不熄;最后一笔缺口之后亮满 kMisalignRecoverMs 才熄。
    REQUIRE(a.lit != 0);
    CHECK(a.lit - from <= 40);
    CHECK(darkTicksDuringPattern == 0);
    CHECK(a.clear != 0);
    CHECK(lastGapAt < patternEnd);
    CHECK(a.clear - lastGapAt == scvb::output::kMisalignRecoverMs); // 最后一笔缺口那一拍起亮满 1 s 才熄
    CHECK(a6CleanAfter(rig.log, a.clear));
}

TEST_CASE("[#459] once a lane is taken out it stays out until the misalign window runs out, even if a releasing read "
          "succeeds",
          "[output][session][misalign][459]")
{
    // 本轨刚被判持续读不到、踢出注入集的那一段,[A] 还会读它的 80 ms 淡出(「释放中」)。这几块要是恰好读到了,
    // 正向在场就成立了 —— 不闩住的话下一拍它又回到注入集、connected_mask 本位抖一下,混音淡出之后又淡入。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.runUntil(3000);
    REQUIRE(rig.log.back().injected);
    rig.outputFirst = true;
    const scvb::u64 kicked = rig.runUntilKickedOut(3000);
    REQUIRE(kicked != 0);
    // 踢出之后的下一块:释放中照读,这一块写方先算,读到了。
    rig.outputFirst = false;
    rig.releasingRead = true;
    rig.step();
    REQUIRE(rig.log.back().readsOk == 1); // 前提:释放中那一块读到了
    REQUIRE(rig.out.misalignCountRecent(1) > 0);
    rig.releasingRead = false;
    rig.outputFirst = true; // 宿主照旧先算 Output(本轨不在注入集里,不读)
    rig.runUntil(kicked + 2000);
    int injectedTicks = 0;
    int healthySteps = 0;
    scvb::u64 back = 0;
    for (const A6Sample& s : rig.log)
    {
        if (s.t < kicked)
        {
            continue;
        }
        if (s.t < kicked + scvb::output::kMisalignRecoverMs)
        {
            injectedTicks += (s.tick && s.injected) ? 1 : 0;
            healthySteps += s.inputHealthy ? 1 : 0;
        }
        else if (back == 0 && s.tick && s.injected)
        {
            back = s.t;
        }
    }
    INFO("kicked " << kicked << ", injected ticks before the window ends " << injectedTicks << ", healthy steps "
                   << healthySteps << ", back +" << (back - kicked) << " ms");
    CHECK(injectedTicks == 0);
    CHECK(healthySteps == 0); // connected_mask 本位一直没回来
    CHECK(back == kicked + scvb::output::kMisalignRecoverMs); // 失准窗一满照旧放回,与修前相同
}

TEST_CASE(
    "[#459] offline is unchanged: a transient gap after a loop jump keeps the lane in reading and withdraws the bit "
    "only until the next successful read",
    "[output][session][misalign][459]")
{
    // 离线下失准的轨本来就不退出读取,#459 的判据只用在实时。这里钉住离线的形状不变:拍落在缺口与下一次读到之间时,
    // 那一拍撤掉 connected_mask 本位(Input 下一块直通),下一块读到就由 [A] 补回来。
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;
    rig.out.setNonRealtime(true);
    rig.runUntil(3000);
    REQUIRE(rig.log.back().injected);
    rig.seek(rig.readPos - 72000);
    rig.runUntil(rig.now + 300);
    REQUIRE(rig.log.back().readsOk == 1);
    REQUIRE(rig.out.misalignCountRecent(1) == 0);
    const scvb::u32 gapsBefore = rig.out.gapCount(1);
    const scvb::u64 from = rig.now;
    const scvb::u64 counted = a6Blip(rig, 0);
    rig.runUntil(rig.now + 3000);
    const A6Stay a = a6StayOf(rig.log, from);
    int unreadSteps = 0;
    scvb::u64 unhealthyAt = 0;
    for (const A6Sample& s : rig.log)
    {
        if (s.t < from)
        {
            continue;
        }
        unreadSteps += s.reads == 1 ? 0 : 1;
        if (!s.inputHealthy && unhealthyAt == 0)
        {
            unhealthyAt = s.t;
        }
    }
    INFO("counted " << counted << ", unread steps " << unreadSteps << ", unhealthy " << a.unhealthy << " at "
                    << unhealthyAt << ", lit +" << (a.lit - counted) << ", clear +" << (a.clear - a.lit) << " ms");
    CHECK(rig.out.gapCount(1) - gapsBefore == 1);
    CHECK(unreadSteps == 0); // 每一块都照读
    CHECK(a.failedReads == 2);
    CHECK(a.notInjected == 0);
    CHECK(a.unhealthy == 1); // 只有看到缺口的那一拍到下一次读到之间撤了位
    CHECK(unhealthyAt == counted);
    CHECK(a.lit == counted);
    CHECK(a.clear == counted + 40); // 离线下缺口之后读到了就不算失准,下一拍就熄
    CHECK(a6CleanAfter(rig.log, a.clear));
}

TEST_CASE("[A-6] cold start does not raise misalign", "[output][session][misalign][A6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    A6Rig rig;

    SECTION("the Input is attached but has not written anything yet, then starts at the transport position")
    {
        rig.inputWrites = false;
        rig.runUntil(3000);
        rig.inputWrites = true;
        rig.writePos = rig.readPos; // Input 从宿主当前位置开写(先算 Input、后算 Output)
        rig.runUntil(6000);
        CHECK(a6LitTicks(rig.log) == 0);
        CHECK(rig.log.back().injected);
        CHECK(a6CleanAfter(rig.log, 5000));
    }

    SECTION("Output-first only around the hand-over (< 200 ms unreadable), then the host orders the Input first")
    {
        rig.outputFirst = true;
        while (rig.now < 4000 && (rig.log.empty() || !rig.log.back().injected))
        {
            rig.step();
        }
        REQUIRE(rig.log.back().injected);
        const scvb::u64 handedOver = rig.now;
        rig.runUntil(handedOver + 150);
        rig.outputFirst = false;
        rig.runUntil(handedOver + 3000);
        const A6Alarm a = a6AlarmOf(rig.log, handedOver, handedOver + 150);
        INFO("reads during Output-first " << a.readsOk << "/" << a.reads);
        REQUIRE(a.reads >= 10); // 前提:注入之后确有一段「已注入却读不到」
        REQUIRE(a.readsOk == 0);
        CHECK(a6LitTicks(rig.log) == 0);
        CHECK(a6CleanAfter(rig.log, handedOver + 1000));
    }

    SECTION("offline export at 10x: Output-first for 100 ms of timeline around the hand-over")
    {
        rig.out.setNonRealtime(true);
        rig.blocksPerStep = 10;
        rig.outputFirst = true;
        while (rig.now < 4000 && (rig.log.empty() || !rig.log.back().injected))
        {
            rig.step();
        }
        REQUIRE(rig.log.back().injected);
        rig.step(); // 10 块 = 100 ms 时间线,全读不到
        rig.outputFirst = false;
        const scvb::u64 switched = rig.now;
        rig.runUntil(switched + 3000);
        const A6Alarm a = a6AlarmOf(rig.log, switched - kA6StepMs, switched);
        REQUIRE(a.reads == 10);
        REQUIRE(a.readsOk == 0);
        CHECK(a6LitTicks(rig.log) == 0);
        CHECK(a6CleanAfter(rig.log, switched + 1000));
    }
}

// ===========================================================================
// [KI-6] 停摆看门狗闩锁(修 H5)端到端:InProcess 后端 + 3 个 InputSession + OutputSession,
// 虚拟时钟逐 10 ms 推进。宿主停调 Output 7 s(Input 照写、两边心跳都由 [M] 写着)→ Input 不健康满 5 s
// 转直通(从停调起算 5.5 ± 0.5 s);恢复调用后逐轨接回,接回时重走 [J32] 握手,双路叠加不超出 J32 窗。
//
// Input 那一侧的 [M] 逐行照 InputProcessor::timerCallback:isHealthy → StageSwitchStateMachine(5 s 滞回)
// → muted 确认位 = 「目标档是静音」。[A] 的 80 ms 等功率 ramp 记成「目标档转静音后 kStageRampMs 内仍有原声」。
// 拍点相位:Output [M] 在 t%40==0、Input [M] 在 t%40==20(两个 25Hz 定时器互不对齐);每一步先「音频」
// (各 Input 写一块、Output 没被停调就 bumpBlockCounter)再「[M]」,与宿主「先人声轨后总线」同序。
// ===========================================================================
namespace
{
using scvb::u64;
using scvb::input::OutputStageMode;
using scvb::input::StageSwitchStateMachine;

constexpr u64 kKi6StepMs = 10; // 一步 = 一块 = 10 ms(480 帧 @48k)
constexpr int kKi6BlockFrames = 480;
constexpr int kKi6Lanes = 3;
constexpr u64 kKi6ReacquireMs = 200; // CtrlPlane.cpp kReacquireIntervalMs(§4.3-b 让位间隔)

struct Ki6Lane
{
    Ki6Lane(scvb::SegmentBackendInProcess& backend, u32 pid, u32 ch) : session(backend, pid), channel(ch) {}

    InputSession session;
    StageSwitchStateMachine sm;
    u32 channel;
    OutputStageMode target = OutputStageMode::kPassthrough;
    u64 silenceSinceMs = 0; // 目标档最近一次转静音的时刻(ramp 起点)
    std::int64_t pos = 0;

    void writeBlock()
    {
        float buf[kKi6BlockFrames] = {};
        scvb::AudioRing::write(session.audioRing().acquire(), pos, buf, kKi6BlockFrames);
        pos += kKi6BlockFrames;
    }

    void tickM(u64 now)
    {
        const bool healthy = session.isHealthy(now);
        const OutputStageMode t = sm.evaluate(healthy, now);
        if (t == OutputStageMode::kSilence && target != OutputStageMode::kSilence)
        {
            silenceSinceMs = now;
        }
        target = t;
        session.setMuted(t == OutputStageMode::kSilence);
    }

    // 本轨此刻在总线上是否还有 Input 直通出来的原声(直通档,或转静音的 80 ms ramp 还没走完)。
    bool rawAudible(u64 now) const
    {
        if (target == OutputStageMode::kPassthrough)
        {
            return true;
        }
        return static_cast<double>(now - silenceSinceMs) < scvb::input::kStageRampMs;
    }
};

struct Ki6Sample
{
    u64 t = 0;
    bool outputCalled = false;
    bool outputTick = false; // 本步 Output [M] 跑了一拍
    u32 mask = 0;
    u32 inject = 0;
    bool raw[kKi6Lanes] = {};
    bool muted[kKi6Lanes] = {};
    bool healthy[kKi6Lanes] = {};
};

struct Ki6Rig
{
    scvb::SegmentBackendInProcess backend;
    std::vector<std::unique_ptr<Ki6Lane>> lanes;
    OutputSession out{backend, 2001};
    scvb::Registry probe{backend, 1};
    std::vector<Ki6Sample> log;
    u64 now = 1000;

    Ki6Rig()
    {
        for (u32 i = 0; i < static_cast<u32>(kKi6Lanes); ++i)
        {
            lanes.push_back(std::make_unique<Ki6Lane>(backend, 1001 + i, i + 1)); // channel 1..3
            lanes.back()->session.setChannelId(i + 1);
            REQUIRE(lanes.back()->session.prepare(48000, 512, 1, now) == InputClaimState::kActive);
            lanes.back()->session.heartbeat(now);
        }
        REQUIRE(out.prepare(48000, 512, now) == OutputClaimState::kActive);
        REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
        out.setTransportPlaying(true);
    }

    // 推进到 untilMs(不含);outputCalled = 宿主这段时间里调不调 Output 的 processBlock。
    void runUntil(u64 untilMs, bool outputCalled)
    {
        for (; now < untilMs; now += kKi6StepMs)
        {
            for (auto& l : lanes)
            {
                l->writeBlock();
            }
            if (outputCalled)
            {
                out.bumpBlockCounter(); // processBlock 首行([J52])
            }
            Ki6Sample s;
            s.t = now;
            s.outputCalled = outputCalled;
            if (now % 250 == 0)
            {
                out.heartbeat(now); // 心跳在 [M]:宿主停调 Output 不停它
                for (auto& l : lanes)
                {
                    l->session.heartbeat(now);
                }
            }
            if (now % 40 == 0)
            {
                out.tick(now);
                s.outputTick = true;
            }
            if (now % 40 == 20)
            {
                for (auto& l : lanes)
                {
                    l->tickM(now);
                }
            }
            s.mask = probe.connectedMask();
            s.inject = out.injectMask();
            for (int i = 0; i < kKi6Lanes; ++i)
            {
                const Ki6Lane& l = *lanes[static_cast<std::size_t>(i)];
                s.raw[i] = l.rawAudible(now);
                s.muted[i] = l.target == OutputStageMode::kSilence;
                s.healthy[i] = l.session.isHealthy(now);
            }
            log.push_back(s);
        }
    }
};

constexpr u32 ki6Bit(int lane)
{
    return 1u << static_cast<u32>(lane);
}
} // namespace

TEST_CASE("[KI-6] Output not called: lanes fall back to raw after 5.5 +/- 0.5 s and rejoin lane by lane",
          "[output][session][watchdog][KI6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    Ki6Rig rig;

    constexpr u64 kStall = 3000; // 宿主从这一刻起不调 Output(Live 停用设备 / FL smart disable 一类)
    constexpr u64 kResume = 10000; // 停调 7 s 后恢复
    constexpr u64 kEnd = 13000;
    rig.runUntil(kStall, /*outputCalled=*/true);

    // 前提:停调前三轨都已接管(在 mask、在注入、Input 在静音档)。
    {
        const Ki6Sample& s = rig.log.back();
        REQUIRE(s.mask == 0x7u);
        REQUIRE(s.inject == 0x7u);
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            REQUIRE(s.muted[i]);
        }
    }

    rig.runUntil(kResume, /*outputCalled=*/false);
    rig.runUntil(kEnd, /*outputCalled=*/true);

    // ---- 停调段 ------------------------------------------------------------
    // 看门狗触发:停调 0.5 s(+ 至多一拍)后 mask 清空。
    u64 tripMs = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t >= kStall && s.t < kResume && s.outputTick && s.mask == 0)
        {
            tripMs = s.t;
            break;
        }
    }
    REQUIRE(tripMs != 0);
    CHECK(tripMs >= kStall + 500);
    CHECK(tripMs <= kStall + 540);

    // H5 的修法:触发之后整个停调段,Output 的每一拍都**不得**再把位置回去、也不得注入(修前下一拍就置回)。
    int relatchedTicks = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t >= tripMs && s.t < kResume && s.outputTick && (s.mask != 0 || s.inject != 0))
        {
            ++relatchedTicks;
        }
    }
    CHECK(relatchedTicks == 0);

    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i);
        u64 unhealthySince = 0;
        u64 passthroughAt = 0;
        for (const Ki6Sample& s : rig.log)
        {
            if (s.t < kStall || s.t >= kResume)
            {
                continue;
            }
            if (unhealthySince == 0 && !s.healthy[i])
            {
                unhealthySince = s.t;
            }
            if (passthroughAt == 0 && !s.muted[i])
            {
                passthroughAt = s.t;
            }
        }
        REQUIRE(unhealthySince != 0);
        REQUIRE(passthroughAt != 0);
        // Input 不健康满 5 s 才转直通(J12 滞回),从停调起算落在 5.5 ± 0.5 s(LS-11a 同一判据)。
        CHECK(passthroughAt - unhealthySince >= 5000);
        CHECK(passthroughAt >= kStall + 5000);
        CHECK(passthroughAt <= kStall + 6000);
        // 转直通之后一直直通到恢复(没有被下一拍置回的 mask 又拉回静音)。
        int backToSilence = 0;
        for (const Ki6Sample& s : rig.log)
        {
            if (s.t >= passthroughAt && s.t < kResume && s.muted[i])
            {
                ++backToSilence;
            }
        }
        CHECK(backToSilence == 0);
    }

    // ---- 恢复段:逐轨接回 ---------------------------------------------------
    u64 rejoinAt[kKi6Lanes] = {};
    u64 injectAt[kKi6Lanes] = {};
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kResume)
        {
            continue;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            if (rejoinAt[i] == 0 && (s.mask & ki6Bit(i)) != 0)
            {
                rejoinAt[i] = s.t;
            }
            if (injectAt[i] == 0 && (s.inject & ki6Bit(i)) != 0)
            {
                injectAt[i] = s.t;
            }
        }
    }
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i << " rejoin " << rejoinAt[i] << " inject " << injectAt[i]);
        REQUIRE(rejoinAt[i] != 0);
        REQUIRE(injectAt[i] != 0);
        CHECK(rejoinAt[i] <= kResume + 2000); // LS-11a:恢复后 2 s 内接回
        CHECK(injectAt[i] >= rejoinAt[i]); // 不在 mask 里的轨不注入
    }
    // 接回顺序:channel 升序,相邻两轨间隔 ≥ 200 ms(§4.3-b 让位,不得硬切)。
    CHECK(rejoinAt[0] < rejoinAt[1]);
    CHECK(rejoinAt[1] < rejoinAt[2]);
    CHECK(rejoinAt[1] - rejoinAt[0] >= kKi6ReacquireMs);
    CHECK(rejoinAt[2] - rejoinAt[1] >= kKi6ReacquireMs);

    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i);
        // [J32] 握手:置位之后要等这一轨 Input 的 muted 确认位、或满 200 ms,才开始注入。
        bool mutedBeforeInject = false;
        for (const Ki6Sample& s : rig.log)
        {
            if (s.t >= rejoinAt[i] && s.t < injectAt[i] && s.muted[i])
            {
                mutedBeforeInject = true;
            }
        }
        CHECK((mutedBeforeInject || injectAt[i] - rejoinAt[i] >= scvb::output::kInjectDelayMs));

        // 双路叠加(Output 在出混音 ∧ 这一轨 Input 还在直通原声)不超出 J32 窗。
        u64 overlapMs = 0;
        for (const Ki6Sample& s : rig.log)
        {
            if (s.t >= kResume && s.outputCalled && (s.inject & ki6Bit(i)) != 0 && s.raw[i])
            {
                overlapMs += kKi6StepMs;
            }
        }
        CHECK(overlapMs <= scvb::output::kInjectDelayMs);
        WARN("KI-6 e2e lane " << i << ": trip +" << (tripMs - kStall) << " ms, rejoin +" << (rejoinAt[i] - kResume)
                              << " ms, inject +" << (injectAt[i] - kResume) << " ms, overlap " << overlapMs << " ms");
    }

    // 收尾:三轨都回到「在 mask、在注入、Input 静音」。
    const Ki6Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        CHECK(last.muted[i]);
    }
}

// 短停调(看门狗已触发、Input 还没等满 5 s 滞回):恢复时各 Input 仍报 muted、没有原声可叠,让位不必排队 ——
// 三轨在恢复后的同一拍接回。修 H5 之前这种短停调本来就是立即接回的(mask 根本没真断过);hold 若对它们也
// 逐轨排队,排第 k 的轨会白白多静音 (k−1)×200 ms(PR #379 第 1 轮评审)。
TEST_CASE("[KI-6] short Output stall: lanes whose Input is still muted rejoin together, without queueing",
          "[output][session][watchdog][KI6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    Ki6Rig rig;

    constexpr u64 kStall = 3000;
    constexpr u64 kResume = 5000; // 停调 2 s:> 0.5 s(看门狗触发),< 5.5 s(Input 还没切直通)
    constexpr u64 kEnd = 7000;
    rig.runUntil(kStall, /*outputCalled=*/true);
    REQUIRE(rig.log.back().inject == 0x7u);
    rig.runUntil(kResume, /*outputCalled=*/false);
    rig.runUntil(kEnd, /*outputCalled=*/true);

    // 前提:停调期间看门狗确实触发、闩住了(mask 空过,且之后再没回来),Input 一直没切直通。
    u64 tripMs = 0;
    int relatched = 0;
    int passthroughSamples = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kStall || s.t >= kResume)
        {
            continue;
        }
        if (tripMs == 0 && s.outputTick && s.mask == 0)
        {
            tripMs = s.t;
        }
        if (tripMs != 0 && s.outputTick && s.mask != 0)
        {
            ++relatched;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            passthroughSamples += s.muted[i] ? 0 : 1;
        }
    }
    REQUIRE(tripMs != 0);
    REQUIRE(relatched == 0);
    REQUIRE(passthroughSamples == 0);

    u64 rejoinAt[kKi6Lanes] = {};
    u64 injectAt[kKi6Lanes] = {};
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kResume)
        {
            continue;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            if (rejoinAt[i] == 0 && (s.mask & ki6Bit(i)) != 0)
            {
                rejoinAt[i] = s.t;
            }
            if (injectAt[i] == 0 && (s.inject & ki6Bit(i)) != 0)
            {
                injectAt[i] = s.t;
            }
        }
    }
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i << " rejoin " << rejoinAt[i] << " inject " << injectAt[i]);
        REQUIRE(rejoinAt[i] != 0);
        REQUIRE(injectAt[i] != 0);
        // 恢复后一到两拍内接回(恢复那一拍 evaluateChannels 先跑、看门狗后跑,所以是下一拍),muted 已在 ⇒ 当拍注入。
        CHECK(rejoinAt[i] <= kResume + 80);
        CHECK(injectAt[i] == rejoinAt[i]);
    }
    CHECK(rejoinAt[1] == rejoinAt[0]);
    CHECK(rejoinAt[2] == rejoinAt[0]);
    WARN("KI-6 short stall: trip +" << (tripMs - kStall) << " ms, rejoin +" << (rejoinAt[0] - kResume) << "/+"
                                    << (rejoinAt[1] - kResume) << "/+" << (rejoinAt[2] - kResume) << " ms");

    const Ki6Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
}

// 宿主停用再启用 Output(releaseResources → prepareToPlay),其间别的轨照常在播、Input 照写:停用那一段**不算**
// 停调。release 到重新 prepare 之间 tick 不跑看门狗、基线冻在停用前;不清的话重新 prepare 后首拍(宿主首块还没来,
// 这里晚 [M] 一拍多)会把 7 s 停用整段算成「blockCounter 停滞」→ 误触发、闩住全部轨,已转直通的三轨恢复时再逐轨
// 排队(第 2、3 轨各多等 200 / 400 ms 无声)。修 H5 之前误触发只清一拍、无害;有了 hold 才可感知。
TEST_CASE("[KI-6] Output released and re-prepared while Inputs keep writing: the released span is not a stall",
          "[output][session][watchdog][KI6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    Ki6Rig rig;

    constexpr u64 kRelease = 3010; // 紧跟 3000 那一拍之后停用:那一拍 Output 刚 bump 过、看门狗刚取过基线
    constexpr u64 kPrepare = 10000; // 停用 ~7 s:三条 Input 早已转直通
    constexpr u64 kFirstBlock = 10050; // 重新 prepare 后 10000、10040 两拍都在宿主首块之前
    constexpr u64 kEnd = 12000;
    rig.runUntil(kRelease, /*outputCalled=*/true);
    REQUIRE(rig.log.back().inject == 0x7u);
    rig.out.release(rig.now);
    rig.runUntil(kPrepare, /*outputCalled=*/false);
    // 前提:三条 Input 都已转直通。还在静音档的话恢复时走 muted 例外、当拍接回,本格分不出排没排队。
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i);
        REQUIRE_FALSE(rig.log.back().muted[i]);
    }
    REQUIRE(rig.out.prepare(48000, 512, rig.now) == OutputClaimState::kActive);
    rig.runUntil(kFirstBlock, /*outputCalled=*/false);
    rig.runUntil(kEnd, /*outputCalled=*/true);

    u64 rejoinAt[kKi6Lanes] = {};
    u64 injectAt[kKi6Lanes] = {};
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kPrepare)
        {
            continue;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            if (rejoinAt[i] == 0 && (s.mask & ki6Bit(i)) != 0)
            {
                rejoinAt[i] = s.t;
            }
            if (injectAt[i] == 0 && (s.inject & ki6Bit(i)) != 0)
            {
                injectAt[i] = s.t;
            }
        }
    }
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i << " rejoin " << rejoinAt[i] << " inject " << injectAt[i]);
        REQUIRE(rejoinAt[i] != 0);
        REQUIRE(injectAt[i] != 0);
        // 常规上线:重新 prepare 后的首拍三轨同时置位(误触发的话首拍就被清掉,恢复后再逐轨放)。
        CHECK(rejoinAt[i] <= kPrepare + 40);
        // [J32] 握手照走:Input 看到位、转静音、报 muted 之后才注入,且不晚于 200 ms 窗。
        CHECK(injectAt[i] > rejoinAt[i]);
        CHECK(injectAt[i] - rejoinAt[i] <= scvb::output::kInjectDelayMs);
    }
    CHECK(rejoinAt[1] == rejoinAt[0]);
    CHECK(rejoinAt[2] == rejoinAt[0]);

    // 置位之后 Output 的每一拍 mask 都在(没有任何一拍被看门狗清掉)。
    int clearedTicks = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t > rejoinAt[0] && s.outputTick && s.mask != 0x7u)
        {
            ++clearedTicks;
        }
    }
    CHECK(clearedTicks == 0);
    WARN("KI-6 release/re-prepare: rejoin +" << (rejoinAt[0] - kPrepare) << "/+" << (rejoinAt[1] - kPrepare) << "/+"
                                             << (rejoinAt[2] - kPrepare) << " ms, inject +" << (injectAt[0] - kPrepare)
                                             << " ms");

    const Ki6Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
}

// 反过来:停摆**之中**被 release 的,重新 prepare 后停摆照样成立 —— Output 从停摆起一块都没跑过。闩锁不跟着
// release 清掉:重新 prepare 后宿主还是不调 Output 的话,各 Input 一直不健康、5 s 滞回接着数,不会因为
// 「Output 重新 prepare 了」被叫回静音、白白重计一轮(清掉的话 0.5 s 后看门狗会再触发,Input 已被拉回静音)。
TEST_CASE("[KI-6] Output released while stalled: the latch survives re-prepare until the Output runs again",
          "[output][session][watchdog][KI6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    Ki6Rig rig;

    constexpr u64 kStall = 3000;
    constexpr u64 kRelease = 4000; // 停调 1 s 后停用:看门狗已触发并闩住
    constexpr u64 kPrepare = 4500;
    constexpr u64 kFirstBlock = 5500; // 重新 prepare 之后又 1 s 没被调用
    constexpr u64 kEnd = 7000;
    rig.runUntil(kStall, /*outputCalled=*/true);
    REQUIRE(rig.log.back().inject == 0x7u);
    rig.runUntil(kRelease, /*outputCalled=*/false);

    u64 tripMs = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t >= kStall && s.outputTick && s.mask == 0)
        {
            tripMs = s.t;
            break;
        }
    }
    REQUIRE(tripMs != 0); // 前提:停用前确实已停摆

    rig.out.release(rig.now);
    rig.runUntil(kPrepare, /*outputCalled=*/false);
    REQUIRE(rig.out.prepare(48000, 512, rig.now) == OutputClaimState::kActive);
    rig.runUntil(kFirstBlock, /*outputCalled=*/false);
    rig.runUntil(kEnd, /*outputCalled=*/true);

    // 重新 prepare 后、宿主首块之前:Output 每一拍都不置位、不注入;Input 一直不健康(滞回没被打断)。
    int ticksBeforeBlock = 0;
    int leakedTicks = 0;
    int healthySamples = 0;
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kPrepare || s.t >= kFirstBlock)
        {
            continue;
        }
        if (s.outputTick)
        {
            ++ticksBeforeBlock;
            leakedTicks += (s.mask != 0 || s.inject != 0) ? 1 : 0;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            healthySamples += s.healthy[i] ? 1 : 0;
        }
    }
    REQUIRE(ticksBeforeBlock >= 20); // 前提:这一段 Output 的 [M] 真在跑
    CHECK(leakedTicks == 0);
    CHECK(healthySamples == 0);

    // Output 真正恢复推进后照常接回:停调 2.5 s < 5.5 s,Input 仍报 muted ⇒ 三轨同拍接回、当拍注入。
    u64 rejoinAt[kKi6Lanes] = {};
    for (const Ki6Sample& s : rig.log)
    {
        if (s.t < kFirstBlock)
        {
            continue;
        }
        for (int i = 0; i < kKi6Lanes; ++i)
        {
            if (rejoinAt[i] == 0 && (s.mask & ki6Bit(i)) != 0)
            {
                rejoinAt[i] = s.t;
            }
        }
    }
    for (int i = 0; i < kKi6Lanes; ++i)
    {
        INFO("lane " << i << " rejoin " << rejoinAt[i]);
        REQUIRE(rejoinAt[i] != 0);
        CHECK(rejoinAt[i] <= kFirstBlock + 80);
    }
    WARN("KI-6 stalled release: trip +" << (tripMs - kStall) << " ms, rejoin +" << (rejoinAt[0] - kFirstBlock)
                                        << " ms after the first block");

    const Ki6Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
}

// ===========================================================================
// [A-8] E2「挂起 ≠ 掉线」端到端:InProcess 后端 + 3 个 InputSession + OutputSession,虚拟时钟逐 10 ms 推进
// (拍点相位与上面 [KI-6] 那组相同:Output [M] 在 t%40==0、Input [M] 在 t%40==20,心跳 4 Hz)。
// 每一步先「音频」:各 Input 在写就写一块(宿主暂停调用某条 Input = 它不写,写头冻结),Output 被调用就
// bumpBlockCounter 并按同一时间线位置读注入集里的每一条(读不到的那几块就是 stallFail 的来源),再「[M]」。
// 判据(设计稿 §3.6 / 用户裁定 U3):
//   · 走带在跑 ∧ 心跳新鲜 ∧ 其余在线条件成立时,写头冻结的轨保留 connected_mask 位与 inject 位,报进 stalledMask,
//     「挂起」照常上桥;Input 侧一直健康、一直静音(U3(c):Input 面板仍显示已连接);写方一恢复,同一块就读到;
//   · 走带停住时沿用 500 ms 规则(掉线);心跳陈旧照旧掉线;
//   · 看门狗 hold 闩住期间不因挂起被置位(A-7 的闩锁优先)。
// ===========================================================================
namespace
{
constexpr int kE2Lanes = 3;
constexpr int kE2BlockFrames = 480; // 10 ms @48k

struct E2Lane
{
    E2Lane(scvb::SegmentBackendInProcess& backend, u32 pid, u32 ch) : session(backend, pid), channel(ch) {}

    InputSession session;
    StageSwitchStateMachine sm;
    u32 channel;
    OutputStageMode target = OutputStageMode::kPassthrough;
    bool writing = true; // 宿主调不调这条 Input(false = 静音段挂起 / 无 region / 旁路:写头冻结)
    bool alive = true; // 这条 Input 的 [M] 还在不在跑(false = 心跳不再更新)
    std::int64_t nextPos = -1; // 上一块写到哪(InputProcessor 的 expectedNext_)
    std::int64_t lastPos = -1; // 上一块从哪写起(InputProcessor 的 lastT0_)

    // 照 InputProcessor::processBlock 步骤 3/4:位置不连续 ∧(在播放 ∨ 位置变了)⇒ 换代;停走带原地重写不换代。
    void write(std::int64_t pos, bool playing)
    {
        const scvb::AudioRingBinding* b = session.audioRing().acquire();
        if (nextPos >= 0 && pos != nextPos && (playing || pos != lastPos))
        {
            scvb::AudioRing::bumpEpoch(b);
        }
        float buf[kE2BlockFrames];
        for (int i = 0; i < kE2BlockFrames; ++i)
        {
            buf[i] = 0.25f;
        }
        scvb::AudioRing::write(b, pos, buf, kE2BlockFrames);
        lastPos = pos;
        nextPos = pos + kE2BlockFrames;
    }

    void tickM(u64 now)
    {
        target = sm.evaluate(session.isHealthy(now), now);
        session.setMuted(target == OutputStageMode::kSilence);
    }
};

struct E2Sample
{
    u64 t = 0;
    bool outputTick = false;
    u32 mask = 0;
    u32 inject = 0;
    u32 stalled = 0;
    bool read[kE2Lanes] = {}; // 本块 Output 读这一轨读到了(只在它在注入集里时才读)
    bool suspended[kE2Lanes] = {}; // 桥面 channelConn(..).suspended
    bool muted[kE2Lanes] = {};
    bool healthy[kE2Lanes] = {};
};

struct E2Rig
{
    scvb::SegmentBackendInProcess backend;
    std::vector<std::unique_ptr<E2Lane>> lanes;
    OutputSession out{backend, 2001};
    scvb::Registry probe{backend, 1};
    std::vector<E2Sample> log;
    u64 now = 1000;
    std::int64_t pos = 0; // 时间线位置(走带在跑时每步推进一块)
    bool playing = true;
    bool outputCalled = true;

    E2Rig()
    {
        for (u32 i = 0; i < static_cast<u32>(kE2Lanes); ++i)
        {
            lanes.push_back(std::make_unique<E2Lane>(backend, 1001 + i, i + 1)); // channel 1..3
            lanes.back()->session.setChannelId(i + 1);
            REQUIRE(lanes.back()->session.prepare(48000, 512, 1, now) == InputClaimState::kActive);
            lanes.back()->session.heartbeat(now);
        }
        REQUIRE(out.prepare(48000, 512, now) == OutputClaimState::kActive);
        REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
        out.setTransportPlaying(playing);
    }

    E2Lane& lane(int i) { return *lanes[static_cast<std::size_t>(i)]; }

    void runUntil(u64 untilMs)
    {
        for (; now < untilMs; now += 10)
        {
            E2Sample s;
            s.t = now;
            // 停走带时宿主照样给块、时间线不动:写方原地重写同一段(不换代),写头只在停下那一块动一次,之后冻结
            // —— 对 Output 来说与「写头冻结」同形,这正是 500 ms 规则要按走带分开的那一类。
            for (auto& l : lanes)
            {
                if (l->writing)
                {
                    l->write(pos, playing);
                }
            }
            if (outputCalled)
            {
                out.bumpBlockCounter();
                const u32 inject = out.injectMask();
                float dst[kE2BlockFrames];
                for (int i = 0; i < kE2Lanes; ++i)
                {
                    if ((inject & (1u << static_cast<u32>(i))) != 0)
                    {
                        s.read[i] = out.mixSource(static_cast<u32>(i + 1)).read(pos, dst, kE2BlockFrames);
                    }
                }
            }
            if (playing)
            {
                pos += kE2BlockFrames;
            }
            if (now % 250 == 0)
            {
                out.heartbeat(now);
                for (auto& l : lanes)
                {
                    if (l->alive)
                    {
                        l->session.heartbeat(now);
                    }
                }
            }
            if (now % 40 == 0)
            {
                out.setTransportPlaying(playing);
                out.tick(now);
                s.outputTick = true;
            }
            if (now % 40 == 20)
            {
                for (auto& l : lanes)
                {
                    if (l->alive)
                    {
                        l->tickM(now);
                    }
                }
            }
            s.mask = probe.connectedMask();
            s.inject = out.injectMask();
            s.stalled = out.stalledMask();
            for (int i = 0; i < kE2Lanes; ++i)
            {
                s.suspended[i] = out.channelConn(static_cast<u32>(i + 1), now).suspended;
                s.muted[i] = lane(i).target == OutputStageMode::kSilence;
                s.healthy[i] = lane(i).session.isHealthy(now);
            }
            log.push_back(s);
        }
    }

    // 前提:三轨都已接管(在 mask、在注入、Input 静音),且没有一条在报停滞。
    void requireAllInjected() const
    {
        const E2Sample& s = log.back();
        REQUIRE(s.mask == 0x7u);
        REQUIRE(s.inject == 0x7u);
        REQUIRE(s.stalled == 0u);
        for (int i = 0; i < kE2Lanes; ++i)
        {
            REQUIRE(s.muted[i]);
        }
    }
};

constexpr u32 e2Bit(int lane)
{
    return 1u << static_cast<u32>(lane);
}
} // namespace

TEST_CASE("[A-8] transport running: a lane whose writer freezes keeps its connected_mask and inject bits",
          "[output][session][e2][a8]")
{
    scvb::SegmentBackendInProcess::resetAll();
    E2Rig rig;
    constexpr u64 kFreeze = 3000; // 宿主从这一刻起不调 lane 1 的 Input(静音段挂起 / 无 region)
    constexpr u64 kResume = 10000; // 停 7 s 后恢复(> 5.5 s:修前 Input 此时早已切直通)
    constexpr u64 kEnd = 11000;
    rig.runUntil(kFreeze);
    rig.requireAllInjected();
    rig.lane(1).writing = false;
    rig.runUntil(kResume);
    rig.lane(1).writing = true;
    rig.runUntil(kEnd);

    // 挂起段:Output 的每一拍 lane 1 都在 mask、在注入;写头冻结 500 ms(+ 至多一拍)后报进 stalledMask 与桥面 suspended。
    int droppedTicks = 0;
    int ticks = 0;
    u64 stalledAt = 0;
    u64 suspendedAt = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t < kFreeze || s.t >= kResume || !s.outputTick)
        {
            continue;
        }
        ++ticks;
        droppedTicks += ((s.mask & e2Bit(1)) == 0 || (s.inject & e2Bit(1)) == 0) ? 1 : 0;
        if (stalledAt == 0 && (s.stalled & e2Bit(1)) != 0)
        {
            stalledAt = s.t;
        }
        if (suspendedAt == 0 && s.suspended[1])
        {
            suspendedAt = s.t;
        }
    }
    REQUIRE(ticks >= 150);
    CHECK(droppedTicks == 0); // ← 修前:写头冻结 500 ms 即掉线、退出注入集
    REQUIRE(stalledAt != 0);
    CHECK(stalledAt >= kFreeze + scvb::output::kSuspendStallMs);
    CHECK(stalledAt <= kFreeze + scvb::output::kSuspendStallMs + 50);
    REQUIRE(suspendedAt != 0); // 「挂起」照常上桥(中性提示)
    CHECK(suspendedAt <= kFreeze + scvb::output::kSuspendStallMs + 50);
    int stalledGone = 0;
    int suspendedGone = 0;
    int notHealthyMuted = 0;
    int otherLanesOff = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t >= stalledAt && s.t < kResume)
        {
            stalledGone += (s.stalled & e2Bit(1)) == 0 ? 1 : 0;
            suspendedGone += s.suspended[1] ? 0 : 1;
        }
        if (s.t >= kFreeze)
        {
            // U3(c):挂起期间 Input 一直认为 Output 健康、一直在静音档 —— 不会 5 s 后切直通出原声。
            notHealthyMuted += (s.healthy[1] && s.muted[1]) ? 0 : 1;
            // 对照轨不受影响:一直在注入,从不报停滞。
            otherLanesOff += ((s.inject & (e2Bit(0) | e2Bit(2))) != (e2Bit(0) | e2Bit(2)) ||
                              (s.stalled & (e2Bit(0) | e2Bit(2))) != 0u)
                                 ? 1
                                 : 0;
        }
    }
    CHECK(stalledGone == 0);
    CHECK(suspendedGone == 0);
    CHECK(notHealthyMuted == 0);
    CHECK(otherLanesOff == 0);
    CHECK(rig.out.misalignCountRecent(2) == 0); // 写方停着不是失准

    // 恢复:写方第一块(时间线跳到当前位置、换代)Output 同一块就读到;stalledMask 与 suspended 在下一拍撤下。
    const E2Sample* first = nullptr;
    u64 clearedAt = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t < kResume)
        {
            continue;
        }
        if (first == nullptr)
        {
            first = &s;
        }
        if (clearedAt == 0 && s.outputTick && (s.stalled & e2Bit(1)) == 0 && !s.suspended[1])
        {
            clearedAt = s.t;
        }
    }
    REQUIRE(first != nullptr);
    CHECK(first->read[1]); // ← 修前:先要等 [M] 发现写头动了、重新置位,再走 80 ms 淡入
    REQUIRE(clearedAt != 0);
    CHECK(clearedAt <= kResume + 40);
    const E2Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
    CHECK(last.stalled == 0u);
    WARN("A-8 e2e keep: stalled +" << (stalledAt - kFreeze) << " ms, suspended +" << (suspendedAt - kFreeze)
                                   << " ms, cleared +" << (clearedAt - kResume) << " ms after resume");
}

TEST_CASE("[A-8] transport stopped: frozen writers still drop out after 500 ms (unchanged rule)",
          "[output][session][e2][a8]")
{
    scvb::SegmentBackendInProcess::resetAll();
    E2Rig rig;
    constexpr u64 kStop = 3000; // 停走带:宿主照样调用,时间线不动,写头全部冻结
    constexpr u64 kStart = 5000;
    constexpr u64 kEnd = 6500;
    rig.runUntil(kStop);
    rig.requireAllInjected();
    rig.playing = false;
    rig.runUntil(kStart);
    rig.playing = true;
    rig.runUntil(kEnd);

    // 停走带 ≥ 500 ms(+ 至多一拍):三轨都掉线、退出注入集(LS-15 钉住的现行行为),stalledMask 一直是 0,桥面不报挂起。
    u64 droppedAt = 0;
    int stalledOrSuspended = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t < kStop || s.t >= kStart)
        {
            continue;
        }
        if (droppedAt == 0 && s.outputTick && s.mask == 0 && s.inject == 0)
        {
            droppedAt = s.t;
        }
        stalledOrSuspended += (s.stalled != 0 || s.suspended[0] || s.suspended[1] || s.suspended[2]) ? 1 : 0;
    }
    REQUIRE(droppedAt != 0); // ← 删掉 transportPlaying 守卫(停走带也保持在线)时红在这里
    CHECK(droppedAt >= kStop + scvb::output::kSuspendStallMs);
    CHECK(droppedAt <= kStop + scvb::output::kSuspendStallMs + 50);
    int backOnline = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t >= droppedAt && s.t < kStart && s.outputTick)
        {
            backOnline += s.mask != 0 ? 1 : 0;
        }
    }
    CHECK(backOnline == 0);
    CHECK(stalledOrSuspended == 0);

    // 起播后写头推进,三轨按现行规则接回。
    const E2Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK(last.inject == 0x7u);
    WARN("A-8 e2e stop: dropped +" << (droppedAt - kStop) << " ms after the transport stopped");
}

TEST_CASE("[A-8] stale heartbeat: a stalled lane whose Input stopped heart-beating disconnects",
          "[output][session][e2][a8]")
{
    scvb::SegmentBackendInProcess::resetAll();
    E2Rig rig;
    constexpr u64 kFreeze = 3000; // lane 1 的写头冻结,且它的 [M] 也不再跑(心跳停在这一刻之前)
    constexpr u64 kEnd = 7000;
    rig.runUntil(kFreeze);
    rig.requireAllInjected();
    rig.lane(1).writing = false;
    rig.lane(1).alive = false;
    rig.runUntil(kEnd);

    // 心跳还新鲜(≤ 2000 ms)时它是「挂起」,按 E2 保持在线;心跳一陈旧就掉线、退出注入集,stalledMask 随之撤下。
    const u64 lastBeatMs = ((kFreeze - 1) / 250) * 250; // 心跳 4 Hz、在 t%250==0 的那一步
    const u64 staleAt = lastBeatMs + scvb::kStaleDisplayMs;
    u64 droppedAt = 0;
    int keptWhileFresh = 0;
    int freshTicks = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t < kFreeze || !s.outputTick)
        {
            continue;
        }
        if (s.t >= kFreeze + scvb::output::kSuspendStallMs + 50 && s.t <= staleAt)
        {
            ++freshTicks;
            keptWhileFresh += ((s.mask & e2Bit(1)) != 0 && (s.stalled & e2Bit(1)) != 0) ? 1 : 0;
        }
        if (droppedAt == 0 && (s.mask & e2Bit(1)) == 0)
        {
            droppedAt = s.t;
        }
    }
    REQUIRE(freshTicks >= 10);
    CHECK(keptWhileFresh == freshTicks);
    REQUIRE(droppedAt != 0);
    CHECK(droppedAt > staleAt);
    CHECK(droppedAt <= staleAt + 50);
    int leaked = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t >= droppedAt)
        {
            leaked += ((s.mask | s.inject | s.stalled) & e2Bit(1)) != 0 ? 1 : 0;
        }
    }
    CHECK(leaked == 0);
    const E2Sample& last = rig.log.back();
    CHECK((last.inject & (e2Bit(0) | e2Bit(2))) == (e2Bit(0) | e2Bit(2))); // 对照轨照常
    WARN("A-8 e2e stale heartbeat: dropped +" << (droppedAt - staleAt) << " ms after the heartbeat went stale");
}

TEST_CASE("[A-8] watchdog hold wins: a lane frozen while the Output is not called is not kept online by E2",
          "[output][session][e2][a8][KI6]")
{
    scvb::SegmentBackendInProcess::resetAll();
    E2Rig rig;
    constexpr u64 kStall = 3000; // 宿主停调 Output(lane 0/2 照写)
    constexpr u64 kFreeze = 4500; // 停调之中 lane 1 的写头也冻结(它的心跳照常、走带在跑)
    constexpr u64 kResume = 7000;
    constexpr u64 kEnd = 9500;
    rig.runUntil(kStall);
    rig.requireAllInjected();
    rig.outputCalled = false;
    rig.runUntil(kFreeze);
    rig.lane(1).writing = false;
    rig.runUntil(kResume);
    rig.outputCalled = true;
    rig.runUntil(kEnd);

    u64 tripMs = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t >= kStall && s.outputTick && s.mask == 0)
        {
            tripMs = s.t;
            break;
        }
    }
    REQUIRE(tripMs != 0); // 前提:看门狗确实触发(lane 0/2 在写,Output 不动)
    REQUIRE(tripMs < kFreeze);

    // 停摆期间(含 lane 1 写头冻结 ≥ 500 ms、按 E2 本该「保持在线」的那一段):每一拍都不置位、不注入、不报停滞。
    int leakedTicks = 0;
    int frozenTicks = 0;
    for (const E2Sample& s : rig.log)
    {
        if (s.t < tripMs || s.t >= kResume || !s.outputTick)
        {
            continue;
        }
        leakedTicks += (s.mask != 0 || s.inject != 0 || s.stalled != 0) ? 1 : 0;
        frozenTicks += s.t >= kFreeze + scvb::output::kSuspendStallMs + 50 ? 1 : 0;
    }
    REQUIRE(frozenTicks >= 20); // 前提:lane 1 写头冻结过了 500 ms 门限,E2 的条件在 hold 之外都成立
    CHECK(leakedTicks == 0); // ← E2 不服从 hold 时,lane 1 在这一段被置回

    // 恢复后照常接回;lane 1 接回之后按 E2 规则保持在线(写头仍冻结 ⇒ 报进 stalledMask)。
    u64 rejoin[kE2Lanes] = {};
    for (const E2Sample& s : rig.log)
    {
        for (int i = 0; i < kE2Lanes; ++i)
        {
            if (s.t >= kResume && rejoin[i] == 0 && (s.mask & e2Bit(i)) != 0)
            {
                rejoin[i] = s.t;
            }
        }
    }
    for (int i = 0; i < kE2Lanes; ++i)
    {
        INFO("lane " << i << " rejoin " << rejoin[i]);
        REQUIRE(rejoin[i] != 0);
        CHECK(rejoin[i] <= kResume + 2000);
    }
    const E2Sample& last = rig.log.back();
    CHECK(last.mask == 0x7u);
    CHECK((last.stalled & e2Bit(1)) != 0u);
    CHECK((last.stalled & (e2Bit(0) | e2Bit(2))) == 0u);
    WARN("A-8 e2e hold: trip +" << (tripMs - kStall) << " ms, rejoin +" << (rejoin[0] - kResume) << " / +"
                                << (rejoin[1] - kResume) << " / +" << (rejoin[2] - kResume) << " ms");
}

// ---- 起播判定:走带刚起的第一块,[M] 还没看到走带在跑(OutputSession::noteBlockTransport)----
// 每条都从同一个样子出发:两条 Input 在线、都确认了静音,走带停满 500 ms,injectMask 已经清了。

namespace
{
struct PlayStartFixture
{
    static constexpr u32 kBits = (1u << 0) | (1u << 2); // channel 1、3

    scvb::SegmentBackendInProcess backend;
    std::unique_ptr<InputSession> a;
    std::unique_ptr<InputSession> b;
    std::unique_ptr<OutputSession> out;
    std::uint64_t now = 1000;
    std::uint64_t head = 0;

    PlayStartFixture()
    {
        scvb::SegmentBackendInProcess::resetAll();
        a = std::make_unique<InputSession>(backend, 1001);
        b = std::make_unique<InputSession>(backend, 1002);
        out = std::make_unique<OutputSession>(backend, 2001);
        a->setChannelId(1);
        b->setChannelId(3);
        REQUIRE(a->prepare(48000, 512, 1, now) == InputClaimState::kActive);
        REQUIRE(b->prepare(48000, 512, 1, now) == InputClaimState::kActive);
        a->setMuted(true);
        b->setMuted(true);
        advanceHeads();
        REQUIRE(out->prepare(48000, 512, now) == OutputClaimState::kActive);
        tick();
        REQUIRE(out->injectMask() == kBits);
        out->setTransportPlaying(false);
        out->setTransportPosition(0); // 写头 16,正好领先 Output 停的位置不到一块
        now += 600;
        tick();
        REQUIRE(out->injectMask() == 0);
    }

    void advanceHeads()
    {
        float buf[16] = {};
        scvb::AudioRing::write(a->audioRing().acquire(), head, buf, 16);
        scvb::AudioRing::write(b->audioRing().acquire(), head, buf, 16);
        head += 16;
    }

    // 一拍 [M]。块计数跟着走:这里测的不是看门狗。
    void tick()
    {
        now += 40;
        a->heartbeat(now);
        b->heartbeat(now);
        out->bumpBlockCounter();
        out->tick(now);
    }
};
} // namespace

// 起播的位置和 Input 停着时重写的位置对不上,读方放宽下锚就可能读到环槽里的旧内容:这几种都不接。
// 反向 = 判定不看位置 / 不看停着时的轨掩码(stoppedAt_ 的低 16 位)⇒ 对应的 SECTION 红。
TEST_CASE("起播判定:Input 不是从这里起写的 → 不接,照旧等 [M]", "[output][session][playstart]")
{
    PlayStartFixture f;
    SECTION("Output 起播的位置不是它停着的位置(起播时间戳怪癖)")
    {
        f.out->noteBlockTransport(true, 4096);
    }
    SECTION("Output 停在这里,Input 的写头不在这里(被旁路,或者这里宿主不调用它)")
    {
        f.out->setTransportPosition(100000);
        f.tick();
        f.out->noteBlockTransport(true, 100000);
    }
    SECTION("只有一条 Input 的写头在这里")
    {
        float buf[16] = {};
        f.out->setTransportPosition(100000);
        scvb::AudioRing::write(f.a->audioRing().acquire(), 100000, buf, 16);
        f.tick();
        f.out->noteBlockTransport(true, 100000);
    }
    SECTION("这一块没有时间线")
    {
        f.out->noteBlockTransport(true, -1);
    }
    SECTION("[M] 看到的位置没有时间线")
    {
        f.out->setTransportPosition(-1);
        f.tick();
        f.out->noteBlockTransport(true, -1);
    }
    SECTION("上一拍走带在跑(停了又播,[M] 还没看到停)")
    {
        f.out->setTransportPlaying(true);
        f.tick();
        f.out->noteBlockTransport(true, 0);
    }
    CHECK(f.out->startOnlyMask() == 0);
    CHECK_FALSE(f.out->mixSource(1).startWindow());
}

// REAPER 主轨上的 Output 比各轨晚 8–10 ms 才算第一块,[M] 可能在这中间跑一拍:写方已经从停着的位置起播先走了,
// Output 自己还停着。这一拍不能把停着时的证据清掉;位置变了、上一拍本来就没有证据的,照旧不认。
// 反向 = 只认「写头正好在这里」⇒ 第一条 SECTION 红;不看上一拍的位置 / 写头是不是往前走了 / 上一拍的证据 ⇒ 后三条红。
TEST_CASE("起播判定:按下播放到 Output 第一块之间跑了一拍 [M] → 停着时的证据还算", "[output][session][playstart]")
{
    PlayStartFixture f;
    float buf[2048] = {};
    const auto runAhead = [&](std::uint64_t from) {
        scvb::AudioRing::write(f.a->audioRing().acquire(), from, buf, 2048);
        scvb::AudioRing::write(f.b->audioRing().acquire(), from, buf, 2048);
    };
    SECTION("写方从停着的位置先走了")
    {
        runAhead(0);
        f.tick();
        f.out->noteBlockTransport(true, 0);
        // 这一拍 [M] 已经放行了注入(写头在动、Input 静音),要看的是读方的起播窗口开没开。
        CHECK(f.out->realtimeInjectMask() == PlayStartFixture::kBits);
        CHECK(f.out->mixSource(1).startWindow());
        CHECK(f.out->mixSource(3).startWindow());
    }
    SECTION("Output 停着时换了位置,写方从新位置先走了")
    {
        f.out->setTransportPosition(100000);
        runAhead(100000);
        f.tick();
        f.out->noteBlockTransport(true, 100000);
        CHECK_FALSE(f.out->mixSource(1).startWindow());
        CHECK_FALSE(f.out->mixSource(3).startWindow());
    }
    SECTION("写头回到了停着的位置前面(Input 重新 prepare 之类)")
    {
        f.out->setTransportPosition(4096);
        scvb::AudioRing::write(f.a->audioRing().acquire(), 4096, buf, 16);
        scvb::AudioRing::write(f.b->audioRing().acquire(), 4096, buf, 16);
        f.tick();
        runAhead(0);
        f.tick();
        f.out->noteBlockTransport(true, 4096);
        CHECK_FALSE(f.out->mixSource(1).startWindow());
        CHECK_FALSE(f.out->mixSource(3).startWindow());
    }
    SECTION("上一拍写头就不在这里")
    {
        f.out->setTransportPosition(100000);
        f.tick();
        runAhead(100000);
        f.tick();
        f.out->noteBlockTransport(true, 100000);
        CHECK_FALSE(f.out->mixSource(1).startWindow());
        CHECK_FALSE(f.out->mixSource(3).startWindow());
    }
}

// 判定是逐块核的那份 reachable 兜不住这一格:[M] 判可达,但还没放行注入(Input 的 muted 这一拍清了,不满 200 ms)。
// 这时 Input 已回直通,Output 再读就是两路叠加。
// 反向 = 交还之后 startMask_ 留着 ⇒ 这里红。
TEST_CASE("起播判定:[M] 判可达但没放行注入 → 这一轨退出读取", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(true, 0);
    REQUIRE(f.out->realtimeInjectMask() == PlayStartFixture::kBits);

    f.b->setMuted(false);
    f.advanceHeads();
    f.out->setTransportPlaying(true);
    f.tick();
    constexpr u32 kB = 1u << 2;
    REQUIRE((f.out->injectMask() & kB) == 0);
    f.out->noteBlockTransport(true, 512);
    CHECK((f.out->realtimeInjectMask() & kB) == 0);
    CHECK((f.out->startOnlyMask() & kB) == 0);
}

// 离线的交接归 offlineInjectMask。只在 ProcessData 里报离线、不重新 prepare 的宿主,实时留下的判定还在。
// 反向 = noteBlockTransport 不看 nonRealtime ⇒ 窗口开了,这一轨读失败就不计。
TEST_CASE("起播判定:离线时不开窗口,已开的也关", "[output][session][playstart]")
{
    PlayStartFixture f;
    SECTION("上升沿已经是离线")
    {
        f.out->setNonRealtime(true);
        f.out->noteBlockTransport(true, 0);
    }
    SECTION("窗口开着时切离线")
    {
        f.out->noteBlockTransport(true, 0);
        REQUIRE(f.out->mixSource(1).startWindow());
        f.out->setNonRealtime(true);
        f.out->noteBlockTransport(true, 0);
    }
    CHECK_FALSE(f.out->mixSource(1).startWindow());
    CHECK(f.out->startOnlyMask() == 0);
}

// 反向 = noteBlockTransport 不判 ⇒ 第二条 CHECK 红;不交还 ⇒ 下一条用例对 startWindow() 的断言红。
TEST_CASE("起播判定:全部确认静音 → 第一块就读,[M] 看到走带在跑后交还", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(false, 0);
    CHECK(f.out->realtimeInjectMask() == 0);

    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == PlayStartFixture::kBits);
    CHECK(f.out->startOnlyMask() == PlayStartFixture::kBits);
    f.out->noteBlockTransport(true, 0); // [M] 一拍都没跑:接着读
    CHECK(f.out->realtimeInjectMask() == PlayStartFixture::kBits);

    // [M] 看到走带在跑,这一拍 a 的心跳断了:以 injectMask 为准,起播判定不能把它留在读取集里。
    f.advanceHeads();
    f.out->setTransportPlaying(true);
    f.now += 3000;
    f.b->heartbeat(f.now);
    f.out->bumpBlockCounter();
    f.out->tick(f.now);
    REQUIRE(f.out->injectMask() == (1u << 2));
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == (1u << 2));
    CHECK(f.out->startOnlyMask() == 0);
}

// 反向 = 不给读方开窗口 ⇒ 第一条红;窗口不跟着判定关 ⇒ 后面红。
TEST_CASE("起播判定:只给判定通过的轨开读方的起播窗口,交还时关", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->mixSource(1).startWindow());
    CHECK_FALSE(f.out->mixSource(2).startWindow());
    CHECK(f.out->mixSource(3).startWindow());

    f.advanceHeads();
    f.out->setTransportPlaying(true);
    f.tick();
    f.out->noteBlockTransport(true, 0);
    CHECK_FALSE(f.out->mixSource(1).startWindow());
    CHECK_FALSE(f.out->mixSource(3).startWindow());
}

TEST_CASE("起播判定:走带又停了 → 立刻不读,窗口关", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(true, 0);
    REQUIRE(f.out->realtimeInjectMask() == PlayStartFixture::kBits);
    f.out->noteBlockTransport(false, 0); // [M] 还没看到起播,就又停了
    CHECK(f.out->realtimeInjectMask() == 0);
    CHECK_FALSE(f.out->mixSource(1).startWindow());
}

// 反向 = realtimeStartVerdict 跳过没确认的轨 ⇒ 这里是 channel 1 的位,不是 0。
TEST_CASE("起播判定:有一条没确认静音 → 全部不读", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.b->setMuted(false);
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == 0);
    CHECK_FALSE(f.out->mixSource(1).startWindow());
}

// 判定是全有或全无:一条不可达,别的轨也不读。心跳断了、新上线的那两格另外被停着时的轨掩码挡着;采样率不符那一格
// 写头就在这里,只有逐位的 reachable 挡得住。forceClearMask 那格靠 startReachable 的掩码。
// 反向 = 判定不看逐位的 reachable ⇒ 采样率不符那一格读了另一条轨,这条的声音没了。
TEST_CASE("起播判定:[M] 上一拍判不可达的轨在 → 全部不读", "[output][session][playstart]")
{
    PlayStartFixture f;
    SECTION("采样率不符,写头在这里")
    {
        float buf[16] = {};
        REQUIRE(f.b->prepare(44100, 512, 1, f.now) == InputClaimState::kActive);
        f.b->setMuted(true);
        scvb::AudioRing::write(f.b->audioRing().acquire(), 0, buf, 16);
        f.tick();
    }
    SECTION("心跳断了")
    {
        f.now += 3000;
        f.b->heartbeat(f.now);
        f.out->bumpBlockCounter();
        f.out->tick(f.now);
    }
    SECTION("新上线的 Input,[M] 还没判过")
    {
        InputSession c(f.backend, 1003);
        c.setChannelId(5);
        REQUIRE(c.prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
        c.setMuted(true);
        f.out->noteBlockTransport(true, 0);
        CHECK(f.out->realtimeInjectMask() == 0);
    }
    SECTION("看门狗清位(forceClearMask)")
    {
        f.out->forceClearMask();
    }
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == 0);
}

// 走带在跑时停着时的轨掩码也是 0,所以这条不单独钉 kClearMask 分支对 reachableMask_ 的清零,那一处是多一层防护。
TEST_CASE("起播判定:看门狗跳闸之后 → 全部不读", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->setTransportPlaying(true);
    bool tripped = false;
    for (int i = 0; i < 40 && !tripped; ++i) // Output 没被调用(块计数不动),写头还在走
    {
        f.advanceHeads();
        f.now += 100;
        f.a->heartbeat(f.now);
        f.b->heartbeat(f.now);
        const bool wasInjecting = f.out->injectMask() != 0;
        f.out->tick(f.now);
        tripped = wasInjecting && f.out->injectMask() == 0;
    }
    REQUIRE(tripped);
    f.out->noteBlockTransport(false, 0);
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == 0);
}

// 改组之前算的判定不能打到新组的环上。反向 = changeGroup 不清 reachableMask_ ⇒ 这里还带着旧组的位。
TEST_CASE("起播判定:起播窗口里改组 → 当块失效,新组 [M] 判过才算", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(true, 0);
    REQUIRE(f.out->realtimeInjectMask() == PlayStartFixture::kBits);

    InputSession other(f.backend, 1004);
    other.setGroupId(2);
    other.setChannelId(1);
    REQUIRE(other.prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
    other.setMuted(true);
    other.heartbeat(f.now);
    REQUIRE(f.out->changeGroup(2, 48000, 512, f.now) == OutputClaimState::kActive);

    CHECK(f.out->realtimeInjectMask() == 0); // 还没到下一块
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == 0);
    f.out->noteBlockTransport(false, 0);
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == 0);
}

// 没停走带就重新 prepare。反向 = prepare 不清这两个 ⇒ 第一条红 / 第二段判不出上升沿。
TEST_CASE("起播判定:重新 prepare 之后 [M] 判过才算", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.out->noteBlockTransport(true, 0);
    REQUIRE(f.out->realtimeInjectMask() == PlayStartFixture::kBits);

    f.now += 40;
    REQUIRE(f.out->prepare(48000, 512, f.now) == OutputClaimState::kActive);
    CHECK(f.out->realtimeInjectMask() == 0);

    f.tick();
    f.out->noteBlockTransport(true, 0); // 走带一直报在跑:prepare 之后这一块算新的上升沿
    CHECK(f.out->realtimeInjectMask() == PlayStartFixture::kBits);
}

// 轨没了(Input 删掉)不挡别的轨:判定只看此刻活跃的槽。
TEST_CASE("起播判定:已释放的轨不算在内", "[output][session][playstart]")
{
    PlayStartFixture f;
    f.a->release(f.now);
    f.out->noteBlockTransport(true, 0);
    CHECK(f.out->realtimeInjectMask() == (1u << 2));
}

TEST_CASE("起播判定:observer 判定恒为 0(冒烟,host 那条才钉总线)", "[output][session][playstart]")
{
    PlayStartFixture f;
    OutputSession observer(f.backend, 2002);
    REQUIRE(observer.prepare(48000, 512, f.now) == OutputClaimState::kObserver);
    f.now += 40;
    f.a->heartbeat(f.now);
    f.b->heartbeat(f.now);
    observer.tick(f.now);
    observer.noteBlockTransport(true, 0);
    CHECK(observer.realtimeInjectMask() == 0);
}

// ---- [M] 置位之后、放行之前:这一组全部静音了,[A] 当块就读,不等 [M] 的下一拍(OutputSession::mutedHandoff)----
// 从同一个样子出发:两条 Input 在线、写头在走、走带在跑,[M] 刚置好 connected 位;Input 都还没静音,injectMask 是 0。

namespace
{
struct MutedHandoffFixture
{
    static constexpr u32 kA = 1u << 0; // channel 1
    static constexpr u32 kB = 1u << 2; // channel 3
    static constexpr u32 kBits = kA | kB;

    scvb::SegmentBackendInProcess backend;
    std::unique_ptr<InputSession> a;
    std::unique_ptr<InputSession> b;
    std::unique_ptr<OutputSession> out;
    std::uint64_t now = 1000;
    std::uint64_t head = 0;

    MutedHandoffFixture()
    {
        scvb::SegmentBackendInProcess::resetAll();
        a = std::make_unique<InputSession>(backend, 1001);
        b = std::make_unique<InputSession>(backend, 1002);
        out = std::make_unique<OutputSession>(backend, 2001);
        a->setChannelId(1);
        b->setChannelId(3);
        REQUIRE(a->prepare(48000, 512, 1, now) == InputClaimState::kActive);
        REQUIRE(b->prepare(48000, 512, 1, now) == InputClaimState::kActive);
        write(*a);
        write(*b);
        head += 16;
        REQUIRE(out->prepare(48000, 512, now) == OutputClaimState::kActive);
        out->setTransportPlaying(true);
        out->noteBlockTransport(true, 4096);
        REQUIRE(out->realtimeInjectMask() == 0); // [M] 一拍都没跑过:位还没置
        tick();
        REQUIRE(out->injectMask() == 0);
        REQUIRE(out->realtimeInjectMask() == 0);
    }

    void write(InputSession& in)
    {
        float buf[16] = {};
        scvb::AudioRing::write(in.audioRing().acquire(), head, buf, 16);
    }

    void tick(std::uint64_t stepMs = 40)
    {
        now += stepMs;
        write(*a);
        write(*b);
        head += 16;
        a->heartbeat(now);
        b->heartbeat(now);
        out->bumpBlockCounter();
        out->tick(now);
    }

    void check(u32 inject, u32 startOnly) const
    {
        const auto r = out->realtimeInject();
        CHECK(r.inject == inject);
        CHECK(r.startOnly == startOnly);
        CHECK(r.handoff == startOnly); // 这里没有起播判定,[A] 先带进来的都是这一种
    }
};
} // namespace

// 反向 = realtimeInject 不看 mutedHandoff ⇒ 第三条红;只加已静音的那几条 ⇒ 第二条红。
TEST_CASE("静音即接:全部确认静音才读,少一条都等 [M]", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.check(0, 0);
    f.a->setMuted(true);
    f.check(0, 0);
    f.b->setMuted(true);
    f.check(MutedHandoffFixture::kBits, MutedHandoffFixture::kBits); // [M] 还没放行:都算 startOnly
    CHECK(f.out->injectMask() == 0);

    f.b->setMuted(false); // 又回直通了:退回去等 [M]
    f.check(0, 0);
    f.b->setMuted(true);

    f.tick(); // [M] 自己也看到了,之后以它为准
    CHECK(f.out->injectMask() == MutedHandoffFixture::kBits);
    f.check(MutedHandoffFixture::kBits, 0);
}

// 200 ms 兜底归 [M],计时从它自己置位那一拍算,[A] 先读了多少块都不改它。
TEST_CASE("静音即接:一直不确认静音的轨仍走 [M] 的 200 ms 兜底", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.a->setMuted(true);
    for (int i = 0; i < 4; ++i) // 置位之后 160 ms
    {
        f.tick();
        f.check(MutedHandoffFixture::kA, 0); // a 由 [M] 放行,b 还在等
    }
    f.tick();
    f.check(MutedHandoffFixture::kBits, 0);
}

// 已经在混音里的轨不受后来者影响;后来者没静音就只是等着,静音了当块加入。
// 它等的时候原声已经被总线替换盖住,这一段和 [M] 放行的做法一样;[A] 只会让它早一点接上。
TEST_CASE("静音即接:播放中加入的轨", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.a->setMuted(true);
    f.b->setMuted(true);
    f.tick();
    REQUIRE(f.out->injectMask() == MutedHandoffFixture::kBits);

    InputSession c(f.backend, 1003);
    c.setChannelId(5);
    REQUIRE(c.prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
    f.write(c);
    c.setMuted(true);
    f.check(MutedHandoffFixture::kBits, 0); // [M] 还没判过、没置位:静音了也不读
    c.setMuted(false);
    f.tick();
    constexpr u32 kC = 1u << 4;
    f.check(MutedHandoffFixture::kBits, 0);
    c.setMuted(true);
    f.check(MutedHandoffFixture::kBits | kC, kC);

    f.a->setMuted(false); // 已放行的轨没静音:后来者照旧等 [M],已放行的不动
    f.check(MutedHandoffFixture::kBits, 0);
}

// 反向 = 走带在跑时只看已置位的轨 ⇒「在跑」那一节读了 a,b 的原声没了。
TEST_CASE("静音即接:可达但还没置位的轨", "[output][session][mutedhandoff]")
{
    // 停着时 b 的写头冻住满 500 ms,只有 a 还连着;b 仍然可达。
    MutedHandoffFixture f;
    f.out->setTransportPlaying(false);
    f.out->noteBlockTransport(false, 4096);
    for (int i = 0; i < 15; ++i)
    {
        f.now += 40;
        f.a->setMuted(false);
        f.a->heartbeat(f.now);
        f.b->heartbeat(f.now);
        f.out->bumpBlockCounter();
        if (i == 14)
        {
            f.write(*f.a); // a 的写头刚动:这一拍它重新置位
        }
        f.head += 16;
        f.out->tick(f.now);
    }
    REQUIRE(f.out->injectMask() == 0);
    f.a->setMuted(true);
    SECTION("走带在跑:等它")
    {
        f.out->noteBlockTransport(true, 8192);
        f.check(0, 0);
        f.b->setMuted(true);
        f.check(MutedHandoffFixture::kA, MutedHandoffFixture::kA); // 没置位的轨不挡了,但也不读
    }
    SECTION("走带停着:写头冻着的轨本来就不置位,不等")
    {
        f.check(MutedHandoffFixture::kA, MutedHandoffFixture::kA);
    }
}

// [M] 撤掉的轨当场失效。反向 = 不看 reachableMask_ ⇒ 前三节里有红的;不看 nonRealtime ⇒ 离线那节红。
TEST_CASE("静音即接:[M] 撤了判定、换了组、重新 prepare、离线 → 不读", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.a->setMuted(true);
    f.b->setMuted(true);
    REQUIRE(f.out->realtimeInjectMask() == MutedHandoffFixture::kBits);
    SECTION("连续无时间线")
    {
        f.out->forceClearMask();
        f.out->forceSetConnectedMaskBit(1); // 位还在也不算:可达判定已经撤了
        f.check(0, 0);
    }
    SECTION("改组")
    {
        REQUIRE(f.out->changeGroup(2, 48000, 512, f.now) == OutputClaimState::kActive);
        f.check(0, 0);
    }
    SECTION("重新 prepare:不走 claim 里的清零,位还在")
    {
        REQUIRE(f.out->prepare(48000, 512, f.now) == OutputClaimState::kActive);
        f.check(0, 0);
    }
    SECTION("离线")
    {
        f.out->setNonRealtime(true);
        f.check(0, 0);
    }
    SECTION("槽已释放的轨不读,也不挡别的轨")
    {
        f.b->release(f.now);
        f.check(MutedHandoffFixture::kA, MutedHandoffFixture::kA);
    }
}

// 采样率不符的轨 [M] 判不可达:它没静音也不挡别的轨(和 [M] 的做法一样)。
TEST_CASE("静音即接:判了不可达的轨不挡别的轨", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    REQUIRE(f.b->prepare(44100, 512, 1, f.now) == InputClaimState::kActive);
    f.b->setMuted(false);
    f.tick();
    f.a->setMuted(true);
    f.check(MutedHandoffFixture::kA, MutedHandoffFixture::kA);
}

// 看门狗跳闸:[M] 清位并闩住,恢复之后逐轨放开。没放开的轨不读。
TEST_CASE("静音即接:看门狗跳闸之后 → 不读,放开一条接一条", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.a->setMuted(true);
    f.b->setMuted(true);
    f.tick();
    REQUIRE(f.out->injectMask() == MutedHandoffFixture::kBits);
    bool tripped = false;
    for (int i = 0; i < 40 && !tripped; ++i) // Output 没被调用(块计数不动),写头还在走
    {
        f.write(*f.a);
        f.write(*f.b);
        f.head += 16;
        f.now += 100;
        f.a->heartbeat(f.now);
        f.b->heartbeat(f.now);
        f.out->tick(f.now);
        tripped = f.out->injectMask() == 0;
    }
    REQUIRE(tripped);
    f.check(0, 0);

    // 停得够久,Input 已经切回直通;恢复之后逐轨放开。没放开的轨还在直通,也不可达。
    f.a->setMuted(false);
    f.b->setMuted(false);
    bool oneByOne = false;
    for (int i = 0; i < 40 && !oneByOne; ++i)
    {
        f.tick();
        f.a->setMuted(f.a->isHealthy(f.now));
        f.b->setMuted(f.b->isHealthy(f.now));
        const u32 inject = f.out->realtimeInjectMask();
        oneByOne = inject == MutedHandoffFixture::kA || inject == MutedHandoffFixture::kB;
        CHECK(inject != MutedHandoffFixture::kBits); // 不会一次全放开
    }
    CHECK(oneByOne);
}

// 起播现场(只给诊断行):掩码、写头领先多少、写方换没换代。
TEST_CASE("起播现场:第一块看到的各轨状态", "[output][session][streamlog]")
{
    using Scene = scvb::diag::PlayStartScene;
    PlayStartFixture f; // 停在 0,两条 Input 都在重写 0
    f.b->setMuted(false);
    Scene scene;
    f.out->sampleStartScene(false, 0, scene);
    CHECK(scene.values == Scene{}.values); // 不是起播:什么都不填
    f.a->audioRing().acquire()->header->epoch.fetch_add(1); // 轨 1 的写方已经从新位置写了
    f.out->sampleStartScene(true, 0, scene);
    CHECK(scene[Scene::kAt] == 0);
    CHECK(scene[Scene::kParked] == 0);
    CHECK(scene[Scene::kActive] == PlayStartFixture::kBits);
    CHECK(scene[Scene::kBound] == PlayStartFixture::kBits);
    CHECK(scene[Scene::kReachable] == PlayStartFixture::kBits);
    CHECK(scene[Scene::kStopped] == PlayStartFixture::kBits);
    CHECK(scene[Scene::kMuted] == 1);
    CHECK(scene[Scene::kFresh] == 1);
    CHECK(scene[Scene::kLeadMin] == 16);
    CHECK(scene[Scene::kLeadMax] == 16);

    Scene next;
    f.out->sampleStartScene(true, 64, next); // 上一块之后没再换代;写头落在这一块后面
    CHECK(next[Scene::kFresh] == 0);
    CHECK(next[Scene::kLeadMin] == -48);
}

TEST_CASE("静音即接:只读观察实例恒为 0", "[output][session][mutedhandoff]")
{
    MutedHandoffFixture f;
    f.a->setMuted(true);
    f.b->setMuted(true);
    OutputSession observer(f.backend, 2002);
    REQUIRE(observer.prepare(48000, 512, f.now) == OutputClaimState::kObserver);
    f.now += 40;
    f.a->heartbeat(f.now);
    f.b->heartbeat(f.now);
    observer.tick(f.now);
    observer.noteBlockTransport(true, 4096);
    CHECK(observer.realtimeInjectMask() == 0);
    CHECK(f.out->realtimeInjectMask() == MutedHandoffFixture::kBits);
}

// ---- 起播时先接(OutputSession::noteEarlyStart,KI-29)----
// 从同一个样子出发:两条 Input 在线、都没静音(停够滞回之后就是直通),走带停在 kParked,[M] 判过可达、已掉线。[A] 的一块 =
// 写方先写(startWriters / writeBoth),再 block():报块首、整组读、读齐了换总线 —— 和 OutputProcessor 的顺序一样。

namespace
{
struct EarlyStartFixture
{
    static constexpr u32 kA = 1u << 0; // channel 1
    static constexpr u32 kB = 1u << 2; // channel 3
    static constexpr u32 kBits = kA | kB;
    static constexpr int kN = 512;
    static constexpr std::int64_t kParked = 48000;
    static constexpr std::int64_t kFrom = 480000;

    scvb::SegmentBackendInProcess backend;
    std::unique_ptr<InputSession> a;
    std::unique_ptr<InputSession> b;
    std::unique_ptr<OutputSession> out;
    std::uint64_t now = 1000;
    int n = kN; // Output 的块长;写方一块恒是 kN
    u32 enabled = ~0u;
    u32 readerEpoch = 1;
    std::int64_t readerNext = -1;
    std::vector<float> pcm = std::vector<float>(static_cast<std::size_t>(kN) * 2);

    EarlyStartFixture()
    {
        scvb::SegmentBackendInProcess::resetAll();
        a = std::make_unique<InputSession>(backend, 1001);
        b = std::make_unique<InputSession>(backend, 1002);
        out = std::make_unique<OutputSession>(backend, 2001);
        a->setChannelId(1);
        b->setChannelId(3);
        REQUIRE(a->prepare(48000, kN, 1, now) == InputClaimState::kActive);
        REQUIRE(b->prepare(48000, kN, 1, now) == InputClaimState::kActive);
        write(*a, kParked);
        write(*b, kParked);
        REQUIRE(out->prepare(48000, kN, now) == OutputClaimState::kActive);
        park();
        block(false, kParked);
        REQUIRE(out->earlyWhy() == 0);
    }

    static void writeSamples(InputSession& in, std::int64_t t0, int count)
    {
        const std::vector<float> buf(static_cast<std::size_t>(count), 0.5f);
        scvb::AudioRing::write(in.audioRing().acquire(), t0, buf.data(), count);
    }
    static void write(InputSession& in, std::int64_t t0, int blocks = 1) { writeSamples(in, t0, kN * blocks); }
    static void jump(InputSession& in, std::int64_t t0, int blocks = 1, scvb::u64 by = 1)
    {
        scvb::AudioRing::bumpEpoch(in.audioRing().acquire(), by);
        write(in, t0, blocks);
    }
    void startWriters(std::int64_t t0)
    {
        jump(*a, t0);
        jump(*b, t0);
    }
    void writeBoth(std::int64_t t0)
    {
        write(*a, t0);
        write(*b, t0);
    }

    // [M] 看到走带停着,写头停够 500 ms:掉线,但仍判可达。
    void park()
    {
        out->setTransportPlaying(false);
        out->setTransportPosition(kParked);
        tick();
        now += 600;
        tick();
        REQUIRE(out->injectMask() == 0);
    }
    void tick()
    {
        now += 40;
        a->heartbeat(now);
        b->heartbeat(now);
        out->bumpBlockCounter();
        out->tick(now);
    }

    // [A] 块首。返回这一块先接的候选(或已经先接的)轨。
    u32 begin(bool playing, std::int64_t t0, bool haveTime = true)
    {
        if (t0 != readerNext)
        {
            ++readerEpoch;
        }
        readerNext = t0 + n;
        out->noteBlockTransport(playing, haveTime ? t0 : -1);
        OutputSession::EarlyStartBlock b1;
        b1.playing = playing;
        b1.haveTime = haveTime;
        b1.t0 = t0;
        b1.total = n;
        b1.span = n;
        b1.enabled = enabled;
        out->noteEarlyStart(b1);
        return out->realtimeInject().early;
    }
    bool read(u32 channel, std::int64_t t0) { return out->mixSource(channel).read(t0, pcm.data(), n, readerEpoch); }
    // 整一块:候选整组读齐了就换。返回这一块先接着的轨。
    u32 block(bool playing, std::int64_t t0)
    {
        const u32 early = begin(playing, t0);
        const bool ok = ((early & kA) == 0 || read(1, t0)) && ((early & kB) == 0 || read(3, t0));
        if (early != 0 && ok && !out->earlyTaken())
        {
            out->takeEarlyStart();
        }
        return ok ? out->realtimeInject().early : 0;
    }

    // 平时播放时写方领先读方 lead 个样本,读方量到这个数。
    void measureLead(int lead)
    {
        std::int64_t t = 96000;
        for (InputSession* in : {a.get(), b.get()})
        {
            scvb::AudioRing::bumpEpoch(in->audioRing().acquire());
            writeSamples(*in, t, lead);
        }
        ++readerEpoch;
        for (int i = 0; i < 8; ++i)
        {
            read(1, t);
            read(3, t);
            writeBoth(t + lead);
            t += kN;
        }
        REQUIRE(read(1, t));
        REQUIRE(read(3, t));
    }
};

u32 whyCode(scvb::diag::EarlyWhy why, u32 channel = 0)
{
    return scvb::diag::earlyWhyCode(why, channel);
}
} // namespace

// 反向 = 判定恒不通过 ⇒ 前几条红;起播第一块不记 ⇒ earlyFirstBlock 那条红。
TEST_CASE("先接:两条都是这次起播写的,第一块就整组接上", "[output][session][earlystart]")
{
    EarlyStartFixture f;
    f.startWriters(EarlyStartFixture::kFrom);
    CHECK(f.block(true, EarlyStartFixture::kFrom) == EarlyStartFixture::kBits);
    CHECK(f.out->earlyFirstBlock());
    CHECK(f.out->earlyTaken());
    CHECK(f.out->earlyWhy() == 0);
    CHECK(f.out->injectMask() == 0); // [M] 一拍都没跑
    CHECK(f.out->mixSource(1).earlyStart());
    CHECK(f.out->mixSource(3).earlyStart());
    CHECK_FALSE(f.out->mixSource(2).earlyStart());
    const auto inject = f.out->realtimeInject();
    CHECK(inject.inject == EarlyStartFixture::kBits);
    CHECK(inject.startOnly == EarlyStartFixture::kBits); // 读不到不算失准
    CHECK(inject.handoff == 0); // 总线上有原声是正常的,不等它静下来

    f.writeBoth(EarlyStartFixture::kFrom + EarlyStartFixture::kN);
    CHECK(f.block(true, EarlyStartFixture::kFrom + EarlyStartFixture::kN) == EarlyStartFixture::kBits);
    CHECK_FALSE(f.out->earlyFirstBlock());
}

// 判据逐条:哪一条不满足都整组不接,原因写清是哪条、哪一轨。
// 反向 = 去掉 earlyStartVerdict 里对应的那一条 ⇒ 对应的 SECTION 红。
TEST_CASE("先接:有一条不满足就整组不接,说得出是哪一条", "[output][session][earlystart]")
{
    using scvb::diag::EarlyWhy;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    u32 expected = 0;
    bool haveTime = true;
    std::int64_t from = kFrom;
    std::unique_ptr<InputSession> extra;
    SECTION("轨 3 这次起播没写过")
    {
        f.jump(*f.a, kFrom);
        expected = whyCode(EarlyWhy::kStale, 3);
    }
    SECTION("轨 3 没写过,起播位置就是停着的位置(环里有停着时写的那一块)")
    {
        from = EarlyStartFixture::kParked;
        f.jump(*f.a, from);
        expected = whyCode(EarlyWhy::kStale, 3);
    }
    SECTION("轨 3 换了代,还没写到这一块")
    {
        f.jump(*f.a, kFrom);
        f.jump(*f.b, kFrom - EarlyStartFixture::kN);
        expected = whyCode(EarlyWhy::kBehind, 3);
    }
    SECTION("轨 3 领先五块")
    {
        f.jump(*f.a, kFrom);
        f.jump(*f.b, kFrom, 5);
        expected = whyCode(EarlyWhy::kAhead, 3);
    }
    SECTION("轨 5 刚上线,[M] 还没判过")
    {
        extra = std::make_unique<InputSession>(f.backend, 1003);
        extra->setChannelId(5);
        REQUIRE(extra->prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
        f.startWriters(kFrom);
        f.jump(*extra, kFrom);
        expected = whyCode(EarlyWhy::kReach, 5);
    }
    SECTION("轨 5 判过可达了,但起播之前 Output 没见过它的环,没有代可比")
    {
        extra = std::make_unique<InputSession>(f.backend, 1003);
        extra->setChannelId(5);
        REQUIRE(extra->prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
        extra->heartbeat(f.now + 40);
        f.tick();
        f.startWriters(kFrom);
        f.jump(*extra, kFrom);
        expected = whyCode(EarlyWhy::kNoBase, 5);
    }
    SECTION("轨 3 的心跳断了,[M] 判过")
    {
        f.now += 3000;
        f.a->heartbeat(f.now);
        f.out->bumpBlockCounter();
        f.out->tick(f.now);
        f.startWriters(kFrom);
        expected = whyCode(EarlyWhy::kReach, 3);
    }
    SECTION("轨 3 在 [M] 判过之后换了采样率")
    {
        REQUIRE(f.b->prepare(44100, 512, 1, f.now) == InputClaimState::kActive);
        f.startWriters(kFrom);
        expected = whyCode(EarlyWhy::kRate, 3);
    }
    SECTION("轨 3 在 [M] 判过之后改成了立体声")
    {
        REQUIRE(f.b->prepare(48000, 512, 2, f.now) == InputClaimState::kActive);
        f.jump(*f.a, kFrom);
        scvb::AudioRing::bumpEpoch(f.b->audioRing().acquire());
        scvb::AudioRing::publishWriteHead(f.b->audioRing().acquire(), kFrom + EarlyStartFixture::kN);
        expected = whyCode(EarlyWhy::kLayout, 3);
    }
    SECTION("没有时间线")
    {
        f.startWriters(kFrom);
        haveTime = false;
        expected = whyCode(EarlyWhy::kNoTime);
    }
    SECTION("一条在用的 Input 都没有")
    {
        f.a->release(f.now);
        f.b->release(f.now);
        expected = whyCode(EarlyWhy::kNoInput);
    }
    SECTION("在用的轨全被面板关着")
    {
        f.enabled = 0;
        f.startWriters(kFrom);
        expected = whyCode(EarlyWhy::kAllOff);
    }
    CHECK(f.begin(true, from, haveTime) == 0);
    CHECK(f.out->realtimeInject().inject == 0);
    INFO(scvb::diag::earlyWhyText(f.out->earlyWhy()) << " / 要 " << scvb::diag::earlyWhyText(expected));
    CHECK(f.out->earlyWhy() == expected);
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
    CHECK_FALSE(f.out->mixSource(3).earlyStart());
}

// 面板关着的那一轨不要求读得到(它本来就没声),但它的写方没写过,说明各轨不是一起起播的,照样不接。
// 反向 = 关着的轨也看写头 ⇒ 第一节红;关着的轨不判代 ⇒ 第二节红。
TEST_CASE("先接:面板关着的轨不看写头,但要有这次起播的证据", "[output][session][earlystart]")
{
    EarlyStartFixture f;
    f.enabled = EarlyStartFixture::kA;
    f.jump(*f.a, EarlyStartFixture::kFrom);
    SECTION("写头还没到")
    {
        f.jump(*f.b, EarlyStartFixture::kFrom - EarlyStartFixture::kN);
        CHECK(f.begin(true, EarlyStartFixture::kFrom) == EarlyStartFixture::kBits);
    }
    SECTION("这次没写过")
    {
        CHECK(f.begin(true, EarlyStartFixture::kFrom) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kStale, 3));
    }
}

// 第一块没凑齐,下一块齐了就接上。基线还是起播之前那一块:不能拿起播之后看到的代来比,那样第一块就写了的轨会变成「没写过」。
// 反向 = 基线每块都更新 ⇒ 最后红在 stale#1。
TEST_CASE("先接:第一块没凑齐,之后齐了再接,基线不跟着动", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    f.jump(*f.a, kFrom);
    CHECK(f.block(true, kFrom) == 0);
    f.write(*f.a, kFrom + kN);
    f.jump(*f.b, kFrom + kN);
    CHECK(f.block(true, kFrom + kN) == EarlyStartFixture::kBits);
    CHECK_FALSE(f.out->earlyFirstBlock());
    CHECK(f.out->earlyWhy() == 0);
}

// 别的路径带进过轨,就没有先接的事:稳态、播放中循环 / 定位 / 插轨、起播判定、静音即接,读方都不碰。
// 反向 = 判定之前不看这三样 ⇒ 对应的 SECTION 红(先接窗口开了)。
TEST_CASE("先接:已经有轨在混,或别的路径接上了,就不先接", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    const auto closed = [&f] {
        CHECK(f.out->realtimeInject().early == 0);
        CHECK_FALSE(f.out->mixSource(1).earlyStart());
        CHECK_FALSE(f.out->mixSource(3).earlyStart());
        CHECK_FALSE(f.out->earlyTaken());
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOther));
    };
    SECTION("播放中定位:[M] 已放行")
    {
        f.a->setMuted(true);
        f.b->setMuted(true);
        f.startWriters(kFrom);
        f.block(true, kFrom);
        f.out->setTransportPlaying(true);
        f.tick();
        REQUIRE(f.out->injectMask() == EarlyStartFixture::kBits);
        f.writeBoth(kFrom + EarlyStartFixture::kN);
        f.block(true, kFrom + EarlyStartFixture::kN);
        f.startWriters(2 * kFrom);
        f.begin(true, 2 * kFrom);
        closed();
    }
    SECTION("停不到 5 秒从原位再播:起播判定接上")
    {
        f.a->setMuted(true);
        f.b->setMuted(true);
        f.tick();
        f.startWriters(EarlyStartFixture::kParked);
        f.begin(true, EarlyStartFixture::kParked);
        REQUIRE(f.out->realtimeInjectMask() == EarlyStartFixture::kBits);
        closed();
    }
    SECTION("connected 位置了、Input 全静音:静音即接")
    {
        // 写头每一拍都动过,[M] 就把位置回来;Input 还没静音,不放行。
        f.startWriters(kFrom);
        f.out->setTransportPlaying(true);
        f.tick();
        REQUIRE(f.out->injectMask() == 0);
        f.a->setMuted(true);
        f.b->setMuted(true);
        f.begin(true, kFrom);
        REQUIRE(f.out->realtimeInjectMask() == EarlyStartFixture::kBits);
        closed();
    }
}

// 逐轨交还:[M] 放行哪一条,哪一条就不再算先接的。[M] 看到走带在跑的那一拍 Input 还没静音,它一条都不放行,这时整组清掉的话
// Input 一静音总线就空了。
// 反向 = tickSawPlaying_ 那一刻整组清掉 ⇒ 第二段红;放行了不关窗口 ⇒ 第三段红。
TEST_CASE("先接:[M] 放行哪一条就交还哪一条", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    std::int64_t t = EarlyStartFixture::kFrom;
    f.startWriters(t);
    REQUIRE(f.block(true, t) == EarlyStartFixture::kBits);
    const auto next = [&] {
        t += kN;
        f.writeBoth(t);
        return f.block(true, t);
    };
    // [M] 看到走带在跑,置位,Input 还没静音:一条都没放行。
    f.out->setTransportPlaying(true);
    next();
    f.tick();
    REQUIRE(f.out->injectMask() == 0);
    CHECK(next() == EarlyStartFixture::kBits);
    CHECK(f.out->realtimeInjectMask() == EarlyStartFixture::kBits);

    // 轨 1 静音了,先放行它。
    f.a->setMuted(true);
    f.tick();
    REQUIRE(f.out->injectMask() == EarlyStartFixture::kA);
    CHECK(next() == EarlyStartFixture::kB);
    CHECK(f.out->realtimeInjectMask() == EarlyStartFixture::kBits); // 读的始终是两条
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
    CHECK(f.out->mixSource(3).earlyStart());
    CHECK(f.out->earlyTaken());

    f.b->setMuted(true);
    f.tick();
    REQUIRE(f.out->injectMask() == EarlyStartFixture::kBits);
    CHECK(next() == 0);
    CHECK(f.out->realtimeInjectMask() == EarlyStartFixture::kBits);
    CHECK_FALSE(f.out->mixSource(3).earlyStart());
    CHECK_FALSE(f.out->earlyTaken());
}

// 先接着的时候 [M] 判哪一条不可达(Input 没了),哪一条就退出。还没接上的时候少一条就整组不算。
// 反向 = 不和 reachableMask_ 求交 ⇒ 两段都红;没接上时不要求整组 ⇒ 第二段红(剩一条,把另一条的原声吞了)。
TEST_CASE("先接:[M] 判不可达的那一条退出;还没接上时整组都不算", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.startWriters(kFrom);
    const bool taken = f.begin(true, kFrom) == EarlyStartFixture::kBits;
    REQUIRE(taken);
    SECTION("已经接上")
    {
        REQUIRE(f.read(1, kFrom));
        REQUIRE(f.read(3, kFrom));
        f.out->takeEarlyStart();
        f.now += 3000;
        f.a->heartbeat(f.now);
        f.out->setTransportPlaying(true);
        f.out->bumpBlockCounter();
        f.out->tick(f.now);
        CHECK((f.out->realtimeInjectMask() & EarlyStartFixture::kB) == 0);
        CHECK((f.out->realtimeInjectMask() & EarlyStartFixture::kA) != 0);
    }
    SECTION("判定之后、读之前")
    {
        f.now += 3000;
        f.a->heartbeat(f.now);
        f.out->bumpBlockCounter();
        f.out->tick(f.now);
        CHECK(f.out->realtimeInject().early == 0);
        CHECK(f.out->realtimeInjectMask() == 0);
    }
}

// 停了就清;从停着的位置再按一次、写方没再写,环里只有上一次的,不接。
// 反向 = 停着不清 ⇒ 第一条红;基线不更新到停着的那一块 ⇒ 最后一条红。
TEST_CASE("先接:停了就清,下一次重新要证据", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    f.startWriters(kFrom);
    REQUIRE(f.block(true, kFrom) == EarlyStartFixture::kBits);
    f.writeBoth(kFrom + kN);
    REQUIRE(f.block(true, kFrom + kN) == EarlyStartFixture::kBits);

    CHECK(f.block(false, kFrom) == 0);
    CHECK_FALSE(f.out->earlyTaken());
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
    CHECK(f.block(true, kFrom) == 0);
    CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kStale, 1));
}

// 宿主停着时一块都不给:上一块还算在跑,只有位置对不上。这也是新的一次起播,基线要重新取 ——
// 拿上一次的基线来比,上一次写过、 这一次没写的轨会被当成刚写的,读出来的是上一次的声音。 反向 =
// 起播只看「上一块没在跑」⇒ 第二次接上了。
TEST_CASE("先接:停着时一块都不给,从原处再播也算新的一次", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.jump(*f.a, kFrom); // 第一次:只有轨 1 在写,没接上,放了一块就停
    REQUIRE(f.block(true, kFrom) == 0);
    f.jump(*f.b, kFrom); // 第二次从同一个位置起:这次只有轨 3 在写
    CHECK(f.block(true, kFrom) == 0);
    CHECK(f.out->earlyFirstBlock());
    CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kStale, 1));
}

// 已经接上、[M] 还没放行时循环回跳 / 定位:和稳态一样由读方自己跟过去,不退回原声重来。
// 反向 = 位置一跳就重新判 ⇒ 写方晚一块换代的宿主上退回原声,最后两条红。
TEST_CASE("先接:接上之后播放中跳了,不重新判", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.startWriters(kFrom);
    REQUIRE(f.block(true, kFrom) == EarlyStartFixture::kBits);
    f.begin(true, 2 * kFrom); // 写方还没跳
    CHECK(f.out->earlyTaken());
    CHECK(f.out->realtimeInject().early == EarlyStartFixture::kBits);
}

// 宿主不报在播、时间线一块接一块往前走。跳过去的那一块看不出在跑,写方却在那一块就换了代,基线要取跳之前的。
// 反向 = 起播只认宿主报的在播 ⇒ 第二条红;基线取上一块的 ⇒ 第二条红在 stale。
TEST_CASE("先接:宿主没报在播,时间线接着走的第二块起算起播", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    f.startWriters(kFrom);
    CHECK(f.block(false, kFrom) == 0);
    f.writeBoth(kFrom + kN);
    CHECK(f.block(false, kFrom + kN) == EarlyStartFixture::kBits);
    f.writeBoth(kFrom + 2 * kN);
    CHECK(f.block(false, kFrom + 2 * kN) == EarlyStartFixture::kBits);
    // 时间线停了:静止重写,不是在跑。
    CHECK(f.block(false, kFrom + 2 * kN) == 0);
}

// 旧状态作废:[M] 侧的 prepare / 换组 / release 和 [A] 侧的切离线,之前的先接、之前的基线都不能接着用。
// 反向 = 对应的地方不加 startGen_ / 不看 nonRealtime_ ⇒ 对应的 SECTION 红。
TEST_CASE("先接:重新 prepare / 换组 / release / 切离线之后从头来", "[output][session][earlystart]")
{
    using scvb::diag::EarlyWhy;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    f.startWriters(kFrom);
    REQUIRE(f.block(true, kFrom) == EarlyStartFixture::kBits);
    u32 expected = whyCode(EarlyWhy::kNoBase);
    SECTION("重新 prepare")
    {
        REQUIRE(f.out->prepare(48000, 512, f.now) == OutputClaimState::kActive);
        CHECK(f.out->realtimeInjectMask() == 0); // 还没到下一块:reachableMask_ 已经清了
        f.tick(); // [M] 重新判过可达,光靠它挡不住
    }
    SECTION("release 再 prepare")
    {
        f.out->release(f.now);
        REQUIRE(f.out->prepare(48000, 512, f.now) == OutputClaimState::kActive);
        f.tick();
    }
    SECTION("换到别的组")
    {
        f.a->release(f.now);
        f.b->release(f.now);
        for (InputSession* in : {f.a.get(), f.b.get()})
        {
            in->setGroupId(2);
            REQUIRE(in->prepare(48000, 512, 1, f.now) == InputClaimState::kActive);
        }
        f.startWriters(kFrom);
        REQUIRE(f.out->changeGroup(2, 48000, 512, f.now) == OutputClaimState::kActive);
        f.tick();
    }
    SECTION("切离线")
    {
        f.out->setNonRealtime(true);
        expected = whyCode(EarlyWhy::kOffline);
    }
    f.writeBoth(kFrom + kN);
    CHECK(f.begin(true, kFrom + kN) == 0);
    CHECK_FALSE(f.out->earlyTaken());
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
    CHECK_FALSE(f.out->mixSource(3).earlyStart());
    INFO(scvb::diag::earlyWhyText(f.out->earlyWhy()));
    CHECK(f.out->earlyWhy() == expected);

    // 停一块、重新起播就又能接。
    f.out->setNonRealtime(false);
    f.tick();
    f.block(false, kFrom + kN);
    f.startWriters(2 * kFrom);
    REQUIRE(f.out->injectMask() == 0);
    CHECK(f.block(true, 2 * kFrom) == EarlyStartFixture::kBits);
}

// Input 一次加 2 = 它说自己是从停着的位置后面起播的(契约 §2)。Output 却从停着的位置起:两边对不上,写方领先的那几块里开头
// 一段就没写过,平时量到的提前量这时不能认。
// 反向 = 不看加几 ⇒ 第二节照样接上。
TEST_CASE("先接:写方说从后面起、Output 从停着的位置起,只认一块的领先", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    EarlyStartFixture f;
    f.measureLead(3 * kN); // 平时写方领先三块
    // 停在 kParked。
    f.startWriters(EarlyStartFixture::kParked);
    f.block(false, EarlyStartFixture::kParked);
    SECTION("都从后面起")
    {
        const std::int64_t from = EarlyStartFixture::kParked + 48000;
        f.jump(*f.a, from, 3, 2);
        f.jump(*f.b, from, 3, 2);
        CHECK(f.block(true, from) == EarlyStartFixture::kBits);
    }
    SECTION("Output 从停着的位置起")
    {
        f.jump(*f.a, EarlyStartFixture::kParked + kN, 2, 2);
        f.jump(*f.b, EarlyStartFixture::kParked + kN, 2, 2);
        CHECK(f.block(true, EarlyStartFixture::kParked) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOffset, 1));
    }
}

// 平时领先几块的宿主,起播后有一轨晚几块才被调用(静音段宿主不调它):它第一次写的位置在 Output
// 的起点后面,中间那段环里是旧的。 领先还在平时量到的提前量以内,只看写头看不出来。 反向 = 不记「这次起播里还没换代」⇒
// 第一节红;只在碰到第一条不满足的轨时记 ⇒ 第二节红。
TEST_CASE("先接:平时领先几块的宿主,起播后晚几块才写的轨只认一块", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.measureLead(8 * kN);
    f.startWriters(EarlyStartFixture::kParked);
    f.block(false, EarlyStartFixture::kParked);
    // 前四块:轨 3 没被调用。轨 1 在第一节里正常领先;第二节里也没被调用,第五块才写到、只领先一块,自己没有问题。
    const bool bothLate = GENERATE(false, true);
    INFO("两条都晚:" << bothLate);
    if (!bothLate)
    {
        f.jump(*f.a, kFrom, 8, 2);
    }
    for (int i = 0; i < 4; ++i)
    {
        CHECK(f.block(true, kFrom + static_cast<std::int64_t>(i) * kN) == 0);
        if (!bothLate)
        {
            f.write(*f.a, kFrom + static_cast<std::int64_t>(8 + i) * kN);
        }
    }
    // 第五块:轨 3 从领先八块的位置起写,前面七块是旧内容。
    if (bothLate)
    {
        f.jump(*f.a, kFrom + 4 * kN, 1, 2);
    }
    f.jump(*f.b, kFrom + 11 * kN, 1, 2);
    CHECK(f.block(true, kFrom + 4 * kN) == 0);
    INFO(scvb::diag::earlyWhyText(f.out->earlyWhy()));
    CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOffset, 3));
    CHECK_FALSE(f.out->mixSource(3).earlyStart());
}

// 锁步的宿主,晚几块才写的轨一写到就接上:只认一块也够。
// 反向 = 晚过的轨一律不接 ⇒ 红。
TEST_CASE("先接:锁步宿主上晚几块才写的轨,写到了照样接上", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.jump(*f.a, kFrom, 1, 2);
    CHECK(f.block(true, kFrom) == 0);
    CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kStale, 3));
    f.write(*f.a, kFrom + kN);
    f.jump(*f.b, kFrom + kN, 1, 2);
    CHECK(f.block(true, kFrom + kN) == EarlyStartFixture::kBits);
}

// 起播时间戳又跳了几次:代加得比一次起播该加的多,写方最后落脚的位置可能在 Output 起点的后面。
// 反向 = 只看「加 2 而 Output 没往后起播」⇒ 第一节接上了。
TEST_CASE("先接:代加得比一次起播该加的多,只认一块", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    f.measureLead(4 * kN);
    f.startWriters(EarlyStartFixture::kParked);
    f.block(false, EarlyStartFixture::kParked);
    SECTION("往后起播加了 4")
    {
        f.jump(*f.a, kFrom, 4, 4);
        f.jump(*f.b, kFrom, 4, 4);
        CHECK(f.block(true, kFrom) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOffset, 1));
    }
    SECTION("往后起播加 2,是正常的一次")
    {
        f.jump(*f.a, kFrom, 4, 2);
        f.jump(*f.b, kFrom, 4, 2);
        CHECK(f.block(true, kFrom) == EarlyStartFixture::kBits);
    }
    SECTION("往前起播加 1,也是正常的一次")
    {
        const std::int64_t before = EarlyStartFixture::kParked - 24000;
        f.jump(*f.a, before, 4, 1);
        f.jump(*f.b, before, 4, 1);
        CHECK(f.block(true, before) == EarlyStartFixture::kBits);
    }
}

// 宿主按延迟补偿给 Output 的位置比 Input 早 d 个样本:平时量到的提前量正好是一块加 d,按它放行的话,开头 d 个样本是环里的
// 旧内容。停着时的写头看得出两边对不齐,那就只认一块。对得齐的(上面那条「都从后面起」),平时领先几块、起播也领先几块照样
// 接上。
// 反向 = 只认一块不看停着时对不对得齐 ⇒ 第一块就接上了。
TEST_CASE("先接:停着时两边位置对不齐,不认量到的提前量", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    const int d = GENERATE(179, 3000);
    INFO("Output 比 Input 早 " << d << " 个样本");
    EarlyStartFixture f;
    f.measureLead(kN + d);
    // 停着:Input 在重写 kParked + d,Output 在 kParked。
    f.startWriters(EarlyStartFixture::kParked + d);
    f.block(false, EarlyStartFixture::kParked);
    f.writeBoth(EarlyStartFixture::kParked + d);
    f.block(false, EarlyStartFixture::kParked);

    f.jump(*f.a, kFrom, 1, 2);
    f.jump(*f.b, kFrom, 1, 2);
    for (int i = 0; i < 16; ++i)
    {
        INFO("第 " << i << " 块");
        CHECK(f.block(true, kFrom - d + static_cast<std::int64_t>(i) * kN) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOffset, 1));
        f.writeBoth(kFrom + static_cast<std::int64_t>(i + 1) * kN);
    }
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
}

// 同一种宿主从停着的位置起播(LUNA
// 导出就是先挪到起点再播)。写头和停着时一样,停着时只给了一块的连基线都不作数,但第一块就要
// 说得出是对不齐:日志只有这一行,写成「还没写到」「没有基线」会把人引到别的原因上。
// 反向 = 先看写头动没动 ⇒ 停两块那格红在 behind#1;不作数一律报 nobase ⇒ 停一块那格红。
TEST_CASE("先接:两边位置对不齐、从停着的位置起播,第一块就报对不齐", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr int kD = 179;
    constexpr std::int64_t kTo = EarlyStartFixture::kParked + 24000;
    const int parkedBlocks = GENERATE(1, 2);
    INFO("停着给了 " << parkedBlocks << " 块");
    EarlyStartFixture f;
    f.measureLead(kN + kD);
    f.startWriters(kTo + kD);
    f.block(false, kTo);
    for (int i = 1; i < parkedBlocks; ++i)
    {
        f.writeBoth(kTo + kD);
        f.block(false, kTo);
    }

    f.startWriters(kTo + kD);
    for (int i = 0; i < 8; ++i)
    {
        INFO("第 " << i << " 块:" << scvb::diag::earlyWhyText(f.out->earlyWhy()));
        CHECK(f.block(true, kTo + static_cast<std::int64_t>(i) * kN) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kOffset, 1));
        f.writeBoth(kTo + kD + static_cast<std::int64_t>(i + 1) * kN);
    }
    CHECK_FALSE(f.out->mixSource(1).earlyStart());
}

// 基线那一块写方该换代的,要已经换完、写完。Output 排在 Input 前面跑的宿主,位置刚跳过来的那一块看到的还是旧的代,Input
// 随后才写下停着时的内容;接着从这里起播,「代变了、写头也盖过这一块」都成立,读出来的却是停着时那一块。
// 反向 = 不看 settled ⇒ 前三节都接上了。settled 对得齐时不看换没换 ⇒ 第二节红;对不齐时不看换没换 ⇒ 第三节红。
TEST_CASE("先接:Output 排在 Input 前面跑时,起播前那一块的代不作数", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kParked = EarlyStartFixture::kParked;
    constexpr std::int64_t kTo = kParked + 24000;
    EarlyStartFixture f;
    // 写方都排在 Output 后面写。起播后一块都不该读。
    const auto stays = [&](std::int64_t from, u32 why) {
        CHECK(f.block(true, from) == 0);
        INFO(scvb::diag::earlyWhyText(f.out->earlyWhy()));
        CHECK(f.out->earlyWhy() == why);
        f.startWriters(from);
        for (std::int64_t t = from + kN; t < from + 8 * kN; t += kN)
        {
            CHECK(f.block(true, t) == 0);
            f.writeBoth(t);
        }
    };
    const u32 noBase = whyCode(scvb::diag::EarlyWhy::kNoBase, 1);
    SECTION("停着只挪了一块就起播")
    {
        f.block(false, kTo);
        f.startWriters(kTo);
        stays(kTo, noBase);
    }
    SECTION("只放了一块,停着时宿主一块都不给,又从原处起播")
    {
        f.block(true, kParked);
        f.startWriters(kParked);
        stays(kParked, noBase);
    }
    SECTION("停着时 Input 重新 prepare(换代、写头归 0),一块之后就起播")
    {
        for (InputSession* in : {f.a.get(), f.b.get()})
        {
            in->audioRing().acquire()->header->write_head_samples.store(0, std::memory_order_release);
            scvb::AudioRing::bumpEpoch(in->audioRing().acquire());
        }
        f.block(false, kParked);
        f.startWriters(kParked);
        stays(kParked, noBase);
    }
    SECTION("挪过去停了两块:基线已经是新的代,之后写方一直没写到")
    {
        f.block(false, kTo);
        f.startWriters(kTo);
        f.block(false, kTo);
        stays(kTo, whyCode(scvb::diag::EarlyWhy::kStale, 1));
    }
}

// 同样只挪了一块就起播,Input 排在前面:Output 看到时它已经换完代、写完了,是好基线。LUNA 从选区起点导出多半就是这个样子。
// 反向 = 位置刚跳过来的那一块一律不当基线 ⇒ 红。
TEST_CASE("先接:Input 先跑,停着只挪一块就起播,第一块就接上", "[output][session][earlystart]")
{
    constexpr std::int64_t kTo = EarlyStartFixture::kParked + 24000;
    EarlyStartFixture f;
    f.startWriters(kTo);
    f.block(false, kTo);
    f.startWriters(kTo);
    CHECK(f.block(true, kTo) == EarlyStartFixture::kBits);
    CHECK(f.out->earlyFirstBlock());
}

// 读写真并发的宿主:换了代、第一笔还没发布,写头还是停着时那个。平时领先几块的话,从停着的位置前面一点起播,这个旧写头正好
// 落在量到的提前量以内。
// 反向 = 不看写头动没动过 ⇒ 第一块就接上了,读的是旧内容。
TEST_CASE("先接:换了代、写头还没动,不算写到", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kParked - 2 * kN;
    EarlyStartFixture f;
    f.measureLead(4 * kN);
    f.startWriters(EarlyStartFixture::kParked);
    f.block(false, EarlyStartFixture::kParked);
    scvb::AudioRing::bumpEpoch(f.a->audioRing().acquire());
    scvb::AudioRing::bumpEpoch(f.b->audioRing().acquire());
    CHECK(f.block(true, kFrom) == 0);
    CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kBehind, 1));
    f.write(*f.a, kFrom, 2);
    f.write(*f.b, kFrom, 2);
    CHECK(f.block(true, kFrom + kN) == EarlyStartFixture::kBits);
}

// Input 的块比 Output 长(LUNA 没开监听的轨固定按 512 跑,Output 按缓冲设置跑):停着时写头总在 Output 那一块的尾后面,只认
// 一块。从停着的位置起播,Input 第一块写完,写头和停着时一样,看不出写没写;这时接上的话,下一个 Input 块一到写头就越过了
// Output 这一小块的尾,锚被撤掉,整整一个 Input 块读不到。等写头动了再接。
// 反向 = 写头正好在块尾就算写到了,不管是不是只认一块 ⇒ 第一节第四块就接上,之后断一个 Input 块。
TEST_CASE("先接:Input 的块比 Output 长、从停着的位置起播,写头动了才接,接上不断", "[output][session][earlystart]")
{
    using scvb::diag::EarlyWhy;
    constexpr int kN = EarlyStartFixture::kN;
    constexpr int kSmall = 128;
    constexpr int kParts = kN / kSmall;
    EarlyStartFixture f;
    f.n = kSmall;
    for (int i = 0; i < 2 * kParts; ++i)
    {
        if (i % kParts == 0)
        {
            f.writeBoth(EarlyStartFixture::kParked);
        }
        f.block(false, EarlyStartFixture::kParked);
    }
    std::int64_t from = EarlyStartFixture::kParked;
    int takenAt = 2 * kParts - 1; // 第几小块接上
    SECTION("从停着的位置起播") {}
    SECTION("从别处起播:写头和停着时不一样,第一个 Input 块的最后一小块就接上")
    {
        from = EarlyStartFixture::kFrom;
        takenAt = kParts - 1;
    }
    for (int i = 0; i < 8 * kParts; ++i)
    {
        const std::int64_t t = from + static_cast<std::int64_t>(i) * kSmall;
        if (i == 0)
        {
            f.startWriters(from);
        }
        else if (i % kParts == 0)
        {
            f.writeBoth(t);
        }
        const u32 early = f.block(true, t);
        INFO("第 " << i << " 小块:" << scvb::diag::earlyWhyText(f.out->earlyWhy()));
        CHECK(early == (i >= takenAt ? EarlyStartFixture::kBits : 0u));
        if (i < takenAt)
        {
            CHECK(f.out->earlyWhy() == whyCode(i % kParts == kParts - 1 ? EarlyWhy::kBehind : EarlyWhy::kOffset, 1));
        }
    }
}

// 只认一块不只有「停着时对不齐」一种。停着时对得齐,可是代加多了、或者换代比 Output 晚的轨,写头还和停着时一样的话,
// 也看不出写过没有,等它动了再接。
// 反向 = 写头没动时只看停着时对不对得齐 ⇒ 两节都接上了。
TEST_CASE("先接:只认一块的轨写头没动就不接,不管为什么只认一块", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kParked = EarlyStartFixture::kParked;
    EarlyStartFixture f;
    const u32 behind = whyCode(scvb::diag::EarlyWhy::kBehind, 3);
    SECTION("写方说从后面起(加 2),Output 从停着的位置起")
    {
        f.jump(*f.a, kParked);
        scvb::AudioRing::bumpEpoch(f.b->audioRing().acquire(), 2);
        CHECK(f.block(true, kParked) == 0);
        CHECK(f.out->earlyWhy() == behind);
        f.write(*f.a, kParked + kN);
        f.write(*f.b, kParked + kN);
        CHECK(f.block(true, kParked + kN) == EarlyStartFixture::kBits);
    }
    SECTION("晚一块换代")
    {
        const std::int64_t from = kParked - kN; // 第二块的块尾 = 停着时的写头
        f.jump(*f.a, from);
        CHECK(f.block(true, from) == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kStale, 3));
        f.write(*f.a, kParked);
        scvb::AudioRing::bumpEpoch(f.b->audioRing().acquire());
        CHECK(f.block(true, kParked) == 0);
        CHECK(f.out->earlyWhy() == behind);
        f.writeBoth(kParked + kN);
        CHECK(f.block(true, kParked + kN) == EarlyStartFixture::kBits);
    }
}

// 面板关着的轨不看写头。先接上之后才打开的话,读方可能对着起播之前的写头下锚(换了代,第一笔还没发布)。写方其实从更后面
// 起写时,中间那一段环里是旧的,写头一动就要撤。
// 反向 = 起播之前的写头不交给读方 ⇒ 打开之后第二块读成功,读出来的是没写过的。
TEST_CASE("先接:接上之后才在面板上打开的轨,写头第一次动时再核一次", "[output][session][earlystart]")
{
    constexpr int kN = EarlyStartFixture::kN;
    constexpr std::int64_t kFrom = EarlyStartFixture::kParked - kN;
    EarlyStartFixture f;
    f.enabled = EarlyStartFixture::kA;
    f.jump(*f.a, kFrom);
    scvb::AudioRing::bumpEpoch(f.b->audioRing().acquire(), 2); // 写头还停在 kParked + 一块
    REQUIRE(f.begin(true, kFrom) == EarlyStartFixture::kBits);
    REQUIRE(f.read(1, kFrom));
    f.out->takeEarlyStart();

    f.enabled = ~0u;
    f.write(*f.a, EarlyStartFixture::kParked);
    f.begin(true, EarlyStartFixture::kParked);
    CHECK(f.read(3, EarlyStartFixture::kParked));
    f.write(*f.b, EarlyStartFixture::kParked + 4 * kN);
    f.begin(true, EarlyStartFixture::kParked + kN);
    CHECK_FALSE(f.read(3, EarlyStartFixture::kParked + kN));
}

// 只读观察实例没有槽,从来不先接;[M] 还没判过的也不接。
TEST_CASE("先接:只读观察实例、[M] 还没判过的,都不接", "[output][session][earlystart]")
{
    constexpr std::int64_t kFrom = EarlyStartFixture::kFrom;
    EarlyStartFixture f;
    OutputSession::EarlyStartBlock b;
    b.haveTime = true;
    b.t0 = EarlyStartFixture::kParked;
    b.total = b.span = EarlyStartFixture::kN;
    b.enabled = ~0u;
    SECTION("只读观察实例")
    {
        OutputSession observer(f.backend, 2002);
        REQUIRE(observer.prepare(48000, 512, f.now) == OutputClaimState::kObserver);
        f.a->heartbeat(f.now);
        f.b->heartbeat(f.now);
        observer.tick(f.now);
        observer.noteEarlyStart(b);
        f.startWriters(kFrom);
        b.playing = true;
        b.t0 = kFrom;
        observer.noteEarlyStart(b);
        CHECK(observer.realtimeInject().inject == 0);
        CHECK(observer.earlyWhy() == whyCode(scvb::diag::EarlyWhy::kNoSlot));
    }
    SECTION("重新 prepare 之后 [M] 一拍都没跑")
    {
        REQUIRE(f.out->prepare(48000, 512, f.now) == OutputClaimState::kActive);
        f.out->noteEarlyStart(b); // 停着的一块:基线有了
        f.startWriters(kFrom);
        b.playing = true;
        b.t0 = kFrom;
        f.out->noteEarlyStart(b);
        CHECK(f.out->realtimeInject().inject == 0);
        CHECK(f.out->earlyWhy() == whyCode(scvb::diag::EarlyWhy::kUnjudged));
    }
}
