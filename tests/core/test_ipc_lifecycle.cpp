// SPDX-License-Identifier: GPL-3.0-or-later
// test_ipc_lifecycle —— IPC 生命周期状态机单测(T07)。用 SegmentBackendInProcess 模拟多实例
// (快速回归;跨进程用例归 T07b)。覆盖 01 §4.3 a-h 八场景 + 接管四格 + 组隔离 + 命令环 + 看门狗。

#include <catch2/catch_test_macros.hpp>

// [SL-324] 同机独占守卫(四套共用一把 `Local\SCVB-tests-proc`)——本套也建段:
// 见该头注的组号重叠表。每个二进制只需在任意一个 TU 里包含它。
#include "support/exclusive_guard.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <vector>

#include "ipc/CtrlPlane.h"
#include "ipc/Registry.h"
#include "ipc/SegmentBackendInProcess.h"

using scvb::kMaxChannels;
using scvb::kSlotActive;
using scvb::kSlotClaimed;
using scvb::kSlotFree;
using scvb::u32;
using scvb::u64;

namespace
{
constexpr u64 kT0 = 1000;
}

// ---------------------------------------------------------------------------
// ① 01 §4.3 八个时序场景
// ---------------------------------------------------------------------------

TEST_CASE("§4.3-a 冷启动 Output 先加载", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry out(backend, 1);
    REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(out.generation() == 1); // 创建者路径 generation=1
    REQUIRE(out.claimOutput(/*pid=*/2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(out.outputSlot()->state.load() == kSlotActive);

    scvb::Registry in(backend, 1);
    REQUIRE(in.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in.claimInput(/*ch=*/3, /*pid=*/1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in.inputSlot(3)->state.load() == kSlotActive);

    // Output 判 CH_ONLINE 后置 mask 位,Input 侧可读(同组共享 OutputSlot)。
    out.setConnectedMaskBit(3);
    REQUIRE(out.connectedMask() == (1u << 2));
    REQUIRE(in.connectedMask() == (1u << 2));
}

TEST_CASE("§4.3-b 冷启动 Input 先加载(让位协议)", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry in(backend, 1);
    REQUIRE(in.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    // OutputSlot 空 → 健康判定不成立(Input 直通,状态灯「Output 离线」)。
    REQUIRE(in.outputSlot()->state.load() == kSlotFree);

    // Output 加载 → O2 → 判 CH_ONLINE → 置 mask 位。
    scvb::Registry out(backend, 1);
    REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(out.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
    out.setConnectedMaskBit(3);

    // Input 25Hz 轮询见 mask 位 → 健康判定成立。
    REQUIRE(in.connectedMask() == (1u << 2));
    REQUIRE((in.connectedMask() & (1u << 2)) != 0);
}

TEST_CASE("§4.3-c channel 冲突(组内)", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry in1(backend, 1);
    REQUIRE(in1.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in1.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    in1.heartbeatInput(3, kT0 + 100); // 保持心跳新鲜

    scvb::Registry in2(backend, 1);
    REQUIRE(in2.open() == scvb::Registry::ClaimResult::kClaimed);
    // 后到者 CAS 失败且心跳新鲜 → kConflict。
    REQUIRE(in2.claimInput(3, 1002, 48000, 512, kT0 + 200) == scvb::Registry::ClaimResult::kConflict);
    // 绝不双写同环:仍只有 in1 持有。
    REQUIRE(in1.inputSlot(3)->pid == 1001);
    REQUIRE(in1.inputSlot(3)->state.load() == kSlotActive);
}

TEST_CASE("§4.3-d 心跳丢失(对端失联)", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry out(backend, 1);
    REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(out.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
    const u64 hb = out.outputSlot()->heartbeat_ms.load();

    // 2100ms 后陈旧(>2000ms 显示阈值),但未到 5000ms 接管阈值。
    REQUIRE(scvb::isStaleDisplay(hb, kT0 + 2100));
    REQUIRE_FALSE(scvb::isTakeoverStale(hb, kT0 + 2100));
}

TEST_CASE("§4.3-e DAW 崩溃残段(陈旧接管)", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry in1(backend, 1);
    REQUIRE(in1.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in1.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    // 崩溃:无清理;心跳陈旧化由对端处理。

    const bool holderAlive = false; // pid 已死
    scvb::Registry in2(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(in2.open() == scvb::Registry::ClaimResult::kClaimed);
    // 5100ms 后:陈旧 + 死 pid → 覆盖式接管。
    REQUIRE(in2.claimInput(3, 1002, 48000, 512, kT0 + 5100) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in2.inputSlot(3)->pid == 1002);
}

TEST_CASE("§4.3-f 采样率不符", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry in(backend, 1);
    REQUIRE(in.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in.claimInput(3, 1001, 44100, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    const u32 outputSr = 48000;
    // Output 读到 slot.sample_rate != 自身 SR → CH_SR_MISMATCH(禁用不崩溃)。
    REQUIRE(in.inputSlot(3)->sample_rate == 44100);
    REQUIRE(in.inputSlot(3)->sample_rate != outputSr);
    // updateOwnedInputSlot:采样率切换重认领后一致。
    in.updateOwnedInputSlot(3, 1001, 48000, 512);
    REQUIRE(in.inputSlot(3)->sample_rate == 48000);
}

TEST_CASE("§4.3-g DAW 卸载单个插件", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry in(backend, 1);
    REQUIRE(in.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    // 析构路径释放 slot(state→0)。
    in.releaseInput(3, 1001);
    REQUIRE(in.inputSlot(3)->state.load() == kSlotFree);
}

TEST_CASE("§4.3-h 复制粘贴 Input(同 channel 冲突)", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // 复制实例携带同一 channel_id state → 解析到同号。
    const u32 ch = scvb::resolveInputChannelForClaim(/*env=*/0, /*state=*/5, false, 0);
    REQUIRE(ch == 5);

    scvb::Registry in1(backend, 1);
    REQUIRE(in1.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in1.claimInput(ch, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);

    scvb::Registry in2(backend, 1);
    REQUIRE(in2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(in2.claimInput(ch, 1002, 48000, 512, kT0 + 100) == scvb::Registry::ClaimResult::kConflict);
}

// ---------------------------------------------------------------------------
// ② 双实例抢同 channel 只有一个活跃
// ---------------------------------------------------------------------------

TEST_CASE("双实例抢同 channel 只有一个活跃", "[ipc][lifecycle][conflict]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    a.heartbeatInput(3, kT0 + 100);

    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b.claimInput(3, 1002, 48000, 512, kT0 + 200) == scvb::Registry::ClaimResult::kConflict);

    // 只有一个活跃:slot 仍属 a。
    REQUIRE(a.inputSlot(3)->state.load() == kSlotActive);
    REQUIRE(a.inputSlot(3)->pid == 1001);
}

// ---------------------------------------------------------------------------
// ③ 接管判定四格(J10 双条件)
// ---------------------------------------------------------------------------

TEST_CASE("接管判定四格(J10 双条件)", "[ipc][lifecycle][takeover]")
{
    SECTION("4900ms × pid 存活 → 不接管")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool holderAlive = true;
        scvb::Registry second(backend, 1, [&](u32) { return holderAlive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimInput(3, 1002, 48000, 512, kT0 + 4900) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.inputSlot(3)->pid == 1001);
    }

    SECTION("4900ms × pid 已死 → 不接管(未过 5000ms)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool holderAlive = false;
        scvb::Registry second(backend, 1, [&](u32) { return holderAlive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimInput(3, 1002, 48000, 512, kT0 + 4900) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.inputSlot(3)->pid == 1001);
    }

    SECTION("5100ms × pid 存活 → 不接管(探活是第二必要条件)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool holderAlive = true;
        scvb::Registry second(backend, 1, [&](u32) { return holderAlive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimInput(3, 1002, 48000, 512, kT0 + 5100) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.inputSlot(3)->pid == 1001);
    }

    SECTION("5100ms × pid 已死 → CAS 接管且唯一胜者")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool holderAlive = false;
        scvb::Registry second(backend, 1, [&](u32) { return holderAlive; });
        scvb::Registry third(backend, 1, [&](u32) { return holderAlive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(third.open() == scvb::Registry::ClaimResult::kClaimed);
        const auto r2 = second.claimInput(3, 1002, 48000, 512, kT0 + 5100);
        const auto r3 = third.claimInput(3, 1003, 48000, 512, kT0 + 5100);
        const bool r2won = (r2 == scvb::Registry::ClaimResult::kClaimed);
        const bool r3won = (r3 == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(r2won != r3won); // 恰好一个胜者(CAS 保证唯一)
        const bool atLeastOne = r2won || r3won;
        REQUIRE(atLeastOne);
    }
}

// ---------------------------------------------------------------------------
// ④ 2000ms 边界两格(仅 UI 陈旧,不触发接管)
// ---------------------------------------------------------------------------

TEST_CASE("2000ms 边界只影响 UI 陈旧显示", "[ipc][lifecycle][threshold]")
{
    const u64 hb = kT0;
    REQUIRE_FALSE(scvb::isStaleDisplay(hb, hb + 1900)); // 1900ms 未陈旧
    REQUIRE(scvb::isStaleDisplay(hb, hb + 2100)); // 2100ms 陈旧
    REQUIRE_FALSE(scvb::isTakeoverStale(hb, hb + 1900)); // 都不触发接管
    REQUIRE_FALSE(scvb::isTakeoverStale(hb, hb + 2100));

    // 2100ms × pid 已死 → 仍 kConflict(未过 5000ms 接管阈值)。
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    scvb::Registry first(backend, 1);
    REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(first.claimInput(3, 1001, 48000, 512, hb) == scvb::Registry::ClaimResult::kClaimed);
    const bool holderAlive = false;
    scvb::Registry second(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(second.claimInput(3, 1002, 48000, 512, hb + 2100) == scvb::Registry::ClaimResult::kConflict);
}

// ---------------------------------------------------------------------------
// ⑤ J40 abi 不符 → 不连接 + 横幅回调
// ---------------------------------------------------------------------------

TEST_CASE("J40 abi 不符 → 不连接 + 横幅回调", "[ipc][lifecycle][abi]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // 预置一个 magic 相符但 abi=99 的段(模拟旧/新版本不互认)。
    scvb::SegmentView view;
    REQUIRE(backend.createOrOpen(L"Local\\SynchainSCVB.v1.g1.registry", scvb::kRegistrySegmentSize, view) ==
            scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::RegistryHeader*>(view.base);
    hdr->magic.store(scvb::kScvbMagic, std::memory_order_release);
    hdr->abi.store(99, std::memory_order_release);

    bool called = false;
    u32 localAbi = 0;
    u32 remoteAbi = 0;
    scvb::Registry reg(backend, 1);
    reg.setAbiMismatchHandler([&](u32 l, u32 r) {
        called = true;
        localAbi = l;
        remoteAbi = r;
    });
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kAbiMismatch);
    REQUIRE(called);
    REQUIRE(localAbi == scvb::kScvbAbi);
    REQUIRE(remoteAbi == 99);
    REQUIRE_FALSE(reg.isOpen()); // 绝不半兼容
}

// ---------------------------------------------------------------------------
// ⑥ OutputGlobalInfo 单测(Output 写 → Input 读同值,gap_count 可读)
// ---------------------------------------------------------------------------

TEST_CASE("OutputGlobalInfo Output 写 → Input 读", "[ipc][lifecycle][globalinfo]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::CtrlPlane out(backend, 1);
    REQUIRE(out.open() == scvb::InitResult::kOk);
    scvb::CtrlPlane in(backend, 1);
    REQUIRE(in.open() == scvb::InitResult::kOk);

    scvb::OutputGlobalInfoSnapshot s;
    s.capture_enabled = 1;
    s.output_sample_rate = 48000;
    s.flags = scvb::kOutputEnabled;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        s.gap_count[i] = i + 100;
        s.overlap_count[i] = i + 200;
        s.epoch_summary[i] = i + 300;
    }
    out.refreshGlobalInfo(s);

    const auto got = in.readGlobalInfo();
    REQUIRE(got.capture_enabled == 1);
    REQUIRE(got.output_sample_rate == 48000);
    REQUIRE(got.flags == scvb::kOutputEnabled);
    REQUIRE(got.gap_count[0] == 100);
    REQUIRE(got.gap_count[14] == 114);
    REQUIRE(got.overlap_count[14] == 214);
    REQUIRE(got.epoch_summary[14] == 314);
}

// ---------------------------------------------------------------------------
// ⑦ CtrlOp 单测(底层类型 u32、三值、未知 op 安全忽略)
// ---------------------------------------------------------------------------

TEST_CASE("CtrlOp 底层类型 u32 且三值与 01 §4.4-c 一致", "[ipc][lifecycle][ctrlop]")
{
    static_assert(std::is_same_v<std::underlying_type_t<scvb::CtrlOp>, u32>);
    REQUIRE(static_cast<u32>(scvb::CtrlOp::kNone) == 0);
    REQUIRE(static_cast<u32>(scvb::CtrlOp::kSetPriority) == 1);
    REQUIRE(static_cast<u32>(scvb::CtrlOp::kFpReport) == 2);

    REQUIRE(scvb::isKnownCtrlOp(scvb::CtrlOp::kNone));
    REQUIRE(scvb::isKnownCtrlOp(scvb::CtrlOp::kSetPriority));
    REQUIRE(scvb::isKnownCtrlOp(scvb::CtrlOp::kFpReport));
    REQUIRE_FALSE(scvb::isKnownCtrlOp(static_cast<scvb::CtrlOp>(99))); // 未知 op 读方安全忽略
}

// ---------------------------------------------------------------------------
// ⑧ J46 fp_report 打包/解包往返
// ---------------------------------------------------------------------------

TEST_CASE("fp_report 打包/解包往返(J46)", "[ipc][lifecycle][fpreport]")
{
    const u32 tiles[] = {0, 1, 0xFFFF};
    const u64 hashes[] = {0, 1, 0xFFFFFFFFFFFFull, 0x123456789ABCull, 0xFFFFFFFFFFFFFFFFull};
    for (const u32 tile : tiles)
    {
        for (const u64 hash : hashes)
        {
            const u64 v = scvb::packFpReport(tile, hash);
            INFO("tile=" << tile << " hash=" << hash);
            REQUIRE((v >> 48) == tile);
            REQUIRE((v & 0xFFFFFFFFFFFFull) == (hash & 0xFFFFFFFFFFFFull));
            REQUIRE(scvb::unpackFpReportTileIdx(v) == tile);
            REQUIRE(scvb::unpackFpReportHash(v) == (hash & 0xFFFFFFFFFFFFull));
        }
    }

    // tile_idx > 0xFFFF → 钳制到 0xFFFF(明确定义,非未定义行为)。
    REQUIRE(scvb::unpackFpReportTileIdx(scvb::packFpReport(0x10000, 0xAB)) == 0xFFFF);
    REQUIRE(scvb::unpackFpReportTileIdx(scvb::packFpReport(0xFFFFFFFF, 0)) == 0xFFFF);
    // hash 高位(>48 位)被截断。
    REQUIRE(scvb::unpackFpReportHash(scvb::packFpReport(0, 0x0001FFFFFFFFFFFFull)) == 0xFFFFFFFFFFFFull);
}

// ---------------------------------------------------------------------------
// ⑨ 命令环满 → 丢最旧 + 计数递增
// ---------------------------------------------------------------------------

TEST_CASE("命令环满 → 丢最旧 + 计数递增", "[ipc][lifecycle][cmdring]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::CtrlPlane in(backend, 1);
    REQUIRE(in.open() == scvb::InitResult::kOk);

    for (u32 i = 0; i < scvb::kCtrlRingCapacity; ++i)
    {
        REQUIRE(in.enqueue(3, scvb::CtrlOp::kSetPriority, i));
    }
    REQUIRE(in.overflowCount(3) == 0); // 恰好填满,未溢出

    REQUIRE(in.enqueue(3, scvb::CtrlOp::kSetPriority, 100)); // 第 17 条 → 丢最旧
    REQUIRE(in.overflowCount(3) == 1);

    scvb::CtrlRecord rec;
    u32 count = 0;
    u64 firstValue = 0;
    while (in.dequeue(3, rec))
    {
        if (count == 0)
        {
            firstValue = rec.value;
        }
        ++count;
    }
    REQUIRE(count == scvb::kCtrlRingCapacity);
    REQUIRE(firstValue == 1); // 最旧(value 0)被丢
}

// ---------------------------------------------------------------------------
// ⑩ R3/J52 停摆看门狗四格
// ---------------------------------------------------------------------------

TEST_CASE("停摆看门狗四格(R3/J52)", "[ipc][lifecycle][watchdog]")
{
    SECTION("停滞 400ms × write_head 推进 → 不清 mask")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1); // channel 1 在线

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0; // blockCounter 停滞
        u64 wh = 0; // write_head 推进
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone); // init
        wh = 100;
        const auto r = cp.tickWatchdog(400);
        REQUIRE(r.action == scvb::WatchdogAction::kNone); // 未过 0.5s
        REQUIRE(out.connectedMask() == (1u << 0));
    }

    SECTION("停滞 600ms × write_head 推进 → 清 mask")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1);

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        wh = 100;
        const auto r = cp.tickWatchdog(600);
        REQUIRE(r.action == scvb::WatchdogAction::kClearMask);
    }

    SECTION("停滞 600ms × write_head 也停 → 不清 mask(工程停止播放)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1);

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        const u64 wh = 0; // write_head 也停
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        const auto r = cp.tickWatchdog(600);
        REQUIRE(r.action == scvb::WatchdogAction::kNone); // 两个条件缺一不可
        REQUIRE(out.connectedMask() == (1u << 0));
    }

    SECTION("清 mask 后恢复推进 → 让位协议逐轨重置信位(不得硬切)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1);
        out.setConnectedMaskBit(2);
        out.setConnectedMaskBit(3); // 在线轨 1,2,3

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        wh = 100;
        REQUIRE(cp.tickWatchdog(600).action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask(); // 执行器清 mask

        block = 1; // blockCounter 恢复推进
        const auto r1 = cp.tickWatchdog(700);
        REQUIRE(r1.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r1.channel == 1); // 让位协议:最小号在线轨先置位,不得硬切

        const auto r2 = cp.tickWatchdog(800);
        REQUIRE(r2.action == scvb::WatchdogAction::kNone); // ≥200ms 窗口内

        const auto r3 = cp.tickWatchdog(900);
        REQUIRE(r3.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r3.channel == 2);

        const auto r4 = cp.tickWatchdog(1100);
        REQUIRE(r4.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r4.channel == 3);

        const auto r5 = cp.tickWatchdog(1300);
        REQUIRE(r5.action == scvb::WatchdogAction::kNone); // 重置信位序列结束
    }

    SECTION("blockCounter 持续推进 × write_head 推进 → 不误判停摆(bumpBlockCounter 语义)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1);

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        // bypass 期间 processBlockBypassed 也 bumpBlockCounter:blockCounter 与 write_head 同时推进 → 不误判停摆。
        for (u64 t = 100; t <= 1000; t += 100)
        {
            block = t;
            wh = t;
            const auto r = cp.tickWatchdog(t);
            REQUIRE(r.action == scvb::WatchdogAction::kNone);
        }
        REQUIRE(out.connectedMask() == (1u << 0)); // mask 未被清
    }
}

// ---------------------------------------------------------------------------
// ⑪ J66 组隔离两格
// ---------------------------------------------------------------------------

TEST_CASE("组隔离两格(J66)", "[ipc][lifecycle][group]")
{
    SECTION("两组各自 claim 同号 channel → 零冲突 + 互不可见")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;

        scvb::Registry g1in(backend, 1);
        REQUIRE(g1in.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g1in.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        scvb::Registry g1out(backend, 1);
        REQUIRE(g1out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g1out.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        g1out.setConnectedMaskBit(3);

        // g2 同号 channel 零冲突(独立段)。
        scvb::Registry g2in(backend, 2);
        REQUIRE(g2in.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g2in.claimInput(3, 1002, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        scvb::Registry g2out(backend, 2);
        REQUIRE(g2out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g2out.claimOutput(2002, kT0) == scvb::Registry::ClaimResult::kClaimed);

        // mask 互不可见。
        REQUIRE(g1out.connectedMask() == (1u << 2));
        REQUIRE(g2out.connectedMask() == 0);

        // 心跳互不可见(同号 slot 各自独立)。
        g1in.heartbeatInput(3, kT0 + 100);
        g2in.heartbeatInput(3, kT0 + 500);
        REQUIRE(g1in.inputSlot(3)->heartbeat_ms.load() == kT0 + 100);
        REQUIRE(g2in.inputSlot(3)->heartbeat_ms.load() == kT0 + 500);
    }

    SECTION("改组 API → 旧组归零 + 新组 claim + 异组 O3 不触发")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;

        scvb::Registry reg(backend, 1);
        REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.inputSlot(3)->state.load() == kSlotActive);

        // 改组到 g2。
        REQUIRE(reg.changeGroup(2) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.group() == 2);

        // 旧组 g1 slot 3 归零。
        scvb::Registry probe(backend, 1);
        REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(probe.inputSlot(3)->state.load() == kSlotFree);

        // 新组 claim 成功。
        REQUIRE(reg.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.inputSlot(3)->state.load() == kSlotActive);

        // 异组 OutputSlot 占用不触发本组 O3(只读观察为同组内语义)。
        scvb::Registry g1out(backend, 1);
        REQUIRE(g1out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g1out.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        scvb::Registry g2out(backend, 2);
        REQUIRE(g2out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(g2out.claimOutput(2002, kT0) == scvb::Registry::ClaimResult::kClaimed); // 非 O3 冲突
    }
}

// ---------------------------------------------------------------------------
// 辅助语义:resolveInputChannelForClaim + 时钟/pid 探活基础
// ---------------------------------------------------------------------------

TEST_CASE("resolveInputChannelForClaim 解析优先级", "[ipc][lifecycle]")
{
    using scvb::kMaxChannels;
    using scvb::resolveInputChannelForClaim;
    // env 优先。
    REQUIRE(resolveInputChannelForClaim(2, 3, false, 0) == 2);
    // 无 env → state。
    REQUIRE(resolveInputChannelForClaim(0, 4, false, 0) == 4);
    // 无 env/state → 已认领保持。
    REQUIRE(resolveInputChannelForClaim(0, 0, true, 7) == 7);
    // 全无 → 0(自动)。
    REQUIRE(resolveInputChannelForClaim(0, 0, false, 0) == 0);
    // env 越界 → 回落 state。
    REQUIRE(resolveInputChannelForClaim(99, 5, false, 0) == 5);
    // 边界:env=15 有效,env=16 越界。
    REQUIRE(resolveInputChannelForClaim(15, 0, false, 0) == 15);
    REQUIRE(resolveInputChannelForClaim(16, 0, false, 0) == 0);
    (void)kMaxChannels;
}

TEST_CASE("时钟与 pid 探活基础", "[ipc][lifecycle]")
{
    const u64 a = scvb::steadyNowMs();
    const u64 b = scvb::steadyNowMs();
    REQUIRE(b >= a); // 单调
    REQUIRE_FALSE(scvb::isProcessAlive(0)); // pid 0 恒判死
}

// ---------------------------------------------------------------------------
// DeepSeek 复审【重要】1:SegmentHandle 引用计数租约 + 消息线程握手释放
// ---------------------------------------------------------------------------

TEST_CASE("SegmentHandle 引用计数租约与握手释放", "[ipc][lifecycle][handle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::SegmentView v;
    REQUIRE(backend.createOrOpen(L"Local\\SynchainSCVB.v1.g1.registry", scvb::kRegistrySegmentSize, v) ==
            scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::RegistryHeader*>(v.base);
    REQUIRE(backend.initHeader(v, &hdr->magic, &hdr->abi, &hdr->generation, sizeof(scvb::RegistryHeader)) ==
            scvb::InitResult::kOk);

    scvb::SegmentHandle handle(std::move(v), &backend);
    REQUIRE(handle.valid());
    const void* base = handle.base();
    REQUIRE(base != nullptr);

    // 音频线程按块租约:持有期内不解映射。
    {
        auto lease = handle.lease();
        REQUIRE(static_cast<bool>(lease));
        REQUIRE(lease.base() == base);
        // 消息线程请求释放 → 有租约在途,推迟(宽限期)。
        REQUIRE_FALSE(handle.release(0));
        REQUIRE_FALSE(handle.valid()); // 已摘指针(阻止新租约),但映射未解(租约在途)
    } // lease 析构 → 租约归还

    // 宽限期:leaseCount 归零后记录宽限期起始,宽限期届满才解映射。
    REQUIRE_FALSE(handle.release(1000)); // 首次:记录宽限期起始(未解映射)
    REQUIRE(handle.release(1000 + scvb::SegmentHandle::kReleaseGraceMs)); // 届满 → 解映射
    REQUIRE_FALSE(handle.valid());
    REQUIRE(handle.base() == nullptr);
}

// ---------------------------------------------------------------------------
// DeepSeek 复审【重要】3:initHeader 覆盖式重初始化分支仅限段 owner
// ---------------------------------------------------------------------------

TEST_CASE("initHeader allowOverwrite=false 只读方不覆盖残段", "[ipc][lifecycle][init]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::SegmentView created;
    REQUIRE(backend.createOrOpen(L"Local\\SynchainSCVB.v1.g1.registry", scvb::kRegistrySegmentSize, created) ==
            scvb::InitResult::kOk);
    // 残段:magic==0(创建者死于初始化,未 initHeader)。
    scvb::SegmentView attached;
    REQUIRE(backend.openExisting(L"Local\\SynchainSCVB.v1.g1.registry", attached) == scvb::InitResult::kOk);
    auto* hdr = static_cast<scvb::RegistryHeader*>(attached.base);
    REQUIRE(hdr->magic.load() == 0);

    // 只读方(allowOverwrite=false):非阻塞单次 magic/abi 校验,不覆盖、不重写,直接 kFailed。
    const auto r = backend.initHeader(attached, &hdr->magic, &hdr->abi, &hdr->generation, sizeof(scvb::RegistryHeader),
                                      {}, /*allowOverwrite=*/false);
    REQUIRE(r == scvb::InitResult::kFailed);
    REQUIRE(hdr->magic.load() == 0); // 未覆盖
    REQUIRE(hdr->abi.load() == 0); // 未重写
}

// ---------------------------------------------------------------------------
// PR#38 复审【重要】1:命令环 SPSC 双线程混跑(丢最旧 + 撕裂防护自洽)
// ---------------------------------------------------------------------------

TEST_CASE("命令环双线程混跑(SPSC 丢最旧自洽)", "[ipc][lifecycle][cmdring][concurrent]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;
    scvb::CtrlPlane plane(backend, 1);
    REQUIRE(plane.open() == scvb::InitResult::kOk);

    constexpr u32 kN = 100000;
    std::atomic<bool> producerDone{false};

    // 生产者:持续 enqueue;seq 从 1 递增(0 保留为「在写」标记),value == i == seq-1。
    std::thread producer([&] {
        for (u32 i = 0; i < kN; ++i)
        {
            plane.enqueue(3, scvb::CtrlOp::kSetPriority, i);
        }
        producerDone.store(true, std::memory_order_release);
    });
    // [B 线 M06a] 下面消费循环里的 REQUIRE 一旦抛出,栈展开时 producer 还没 join,std::thread 析构即
    // std::terminate —— 整个 scvb_tests 进程 SIGABRT,后面所有用例都不跑,结论被一条用例连坐遮掉
    // (arm64 上实测)。展开时先 join(生产者是有界循环,自己会跑完),这条用例照常记红、其余照常跑。
    struct JoinOnUnwind
    {
        std::thread& t;
        ~JoinOnUnwind()
        {
            if (t.joinable())
            {
                t.join();
            }
        }
    } joinOnUnwind{producer};

    // 消费者:持续 dequeue;校验 seq 单调、无 0、value==seq-1(无撕裂记录)。
    u32 lastSeq = 0;
    bool first = true;
    u32 dequeued = 0;
    for (;;)
    {
        scvb::CtrlRecord rec;
        if (plane.dequeue(3, rec))
        {
            const u32 seq = rec.seq.load(std::memory_order_relaxed);
            const u32 ch = rec.channel.load(std::memory_order_relaxed);
            const u64 val = rec.value.load(std::memory_order_relaxed);
            REQUIRE(seq != 0); // 无「在写」记录泄漏
            REQUIRE(ch == 3);
            REQUIRE(val == static_cast<u64>(seq - 1)); // 无撕裂(seq 与 value 同记录)
            if (!first)
            {
                REQUIRE(seq > lastSeq); // 单调递增无回退
            }
            lastSeq = seq;
            first = false;
            ++dequeued;
        }
        else if (producerDone.load(std::memory_order_acquire))
        {
            break;
        }
        else
        {
            std::this_thread::yield();
        }
    }
    producer.join();

    // 溢出计数与丢记录数自洽:生产者只在「见满」时 overflow++,其 read_pos 快照可能略陈旧
    // (消费者刚消费/跳过的槽被误判为满)→ overflow 是丢记录数的上界,绝不低估。
    // 守恒律(每条记录要么被消费、要么被丢)给出 exact 关系:overflow >= kN - dequeued。
    const u32 overflow = plane.overflowCount(3);
    REQUIRE(dequeued + overflow >= kN); // overflow 是丢记录上界(生产者的陈旧 read_pos 可能少量高估)
    REQUIRE(overflow <= kN); // 显然上界:每 enqueue 至多 overflow++ 一次
}

// ---------------------------------------------------------------------------
// PR#38 复审【重要】2:接管分支仅限 kSlotActive(kSlotClaimed 进行中绝不接管)
// ---------------------------------------------------------------------------

TEST_CASE("claimInput 接管分支仅限 kSlotActive", "[ipc][lifecycle][takeover]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    // 手工把槽置为 kSlotClaimed(进行中)+ pid=0/hb=0。
    auto* slot = a.inputSlot(3);
    slot->state.store(kSlotClaimed, std::memory_order_release);
    slot->pid = 0;
    slot->heartbeat_ms.store(0, std::memory_order_relaxed);

    // 第二 claimer(死 pid 探活、时间远超 5000ms)必须 kConflict,不得接管进行中的槽。
    const bool holderAlive = false;
    scvb::Registry b(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b.claimInput(3, 1002, 48000, 512, kT0 + 6000) == scvb::Registry::ClaimResult::kConflict);

    // 槽仍 kSlotClaimed、pid 0(未被接管)。
    REQUIRE(slot->state.load() == kSlotClaimed);
    REQUIRE(slot->pid == 0);
}

TEST_CASE("claimOutput 接管分支仅限 kSlotActive", "[ipc][lifecycle][takeover]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* oslot = a.outputSlot();
    oslot->state.store(kSlotClaimed, std::memory_order_release);
    oslot->pid = 0;
    oslot->heartbeat_ms.store(0, std::memory_order_relaxed);

    const bool holderAlive = false;
    scvb::Registry b(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b.claimOutput(2002, kT0 + 6000) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(oslot->state.load() == kSlotClaimed);
    REQUIRE(oslot->pid == 0);
}

// ---------------------------------------------------------------------------
// PR#38 复审【重要】3:延迟释放句柄(租约在途入 pending,reap 回收,不泄漏)
// ---------------------------------------------------------------------------

TEST_CASE("延迟释放句柄:租约在途入 pending,reap 回收", "[ipc][lifecycle][handle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry reg(backend, 1);
    REQUIRE(reg.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(reg.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);

    {
        // 音频线程持有租约(旧组 g1 段)。
        auto lease = reg.lease();
        REQUIRE(static_cast<bool>(lease));

        // 改组:租约在途 → 旧句柄入 pendingReleases_(未解映射,不泄漏)。
        REQUIRE(reg.changeGroup(2) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(reg.pendingReleaseCount() == 1);
    } // lease 析构 → 租约归还

    // [M] reap:leaseCount 归零后记录宽限期起始,宽限期届满才解映射。
    reg.reapPendingReleases(1000);
    REQUIRE(reg.pendingReleaseCount() == 1); // 宽限期未满,仍在 pending
    reg.reapPendingReleases(1000 + scvb::SegmentHandle::kReleaseGraceMs); // 届满
    REQUIRE(reg.pendingReleaseCount() == 0);
}
// ---------------------------------------------------------------------------
// PR#38 复审【红旗】1d:SegmentHandle 并发 lease/release(原子裸指针无 UAF)
// ---------------------------------------------------------------------------

TEST_CASE("SegmentHandle 并发 lease/release(原子裸指针无 UAF)", "[ipc][lifecycle][handle][concurrent]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    // [SL-453] Catch2 断言宏不是线程安全的:在工作线程里跑 REQUIRE/CHECK(哪怕是成功的那次)
    // 会与主线程并发改它的内部状态,Debug 下偶发 HEAP CORRUPTION、Release 下偶发挂死;失败时
    // 在工作线程里抛出又会直接 std::terminate。publish() 下面还要在「消息」工作线程上调用,
    // 所以它**不放断言宏**,失败只计数,join 之后在主线程上断言。
    std::atomic<u64> createFailures{0};
    std::atomic<u64> initFailures{0};
    auto publish = [&]() -> scvb::SegmentHandle {
        scvb::SegmentView v;
        if (backend.createOrOpen(L"Local\\SynchainSCVB.v1.g1.registry", scvb::kRegistrySegmentSize, v) !=
            scvb::InitResult::kOk)
        {
            ++createFailures;
            return scvb::SegmentHandle{}; // 没映射出来:空句柄(release() 恒 true,不碰 backend)
        }
        auto* hdr = static_cast<scvb::RegistryHeader*>(v.base);
        if (backend.initHeader(v, &hdr->magic, &hdr->abi, &hdr->generation, sizeof(scvb::RegistryHeader)) !=
            scvb::InitResult::kOk)
        {
            ++initFailures; // 已映射:仍交给句柄,照常走释放流程
        }
        return scvb::SegmentHandle(std::move(v), &backend);
    };

    scvb::SegmentHandle handle = publish();
    REQUIRE(createFailures.load() == 0);
    REQUIRE(initFailures.load() == 0);
    std::vector<scvb::SegmentHandle> pending; // 消息线程延迟释放列表(保活)

    std::atomic<bool> stop{false};
    std::atomic<u64> leases{0};
    std::atomic<u64> nullBaseLeases{0}; // [SL-453] 拿到租约却基址为空的次数;join 后在主线程断言

    // [B 线 M04] 虚拟时钟下的宽限期模型。
    // SegmentHandle 的设计前提(ISegmentBackend.h 类头注)是「宽限期 500ms > 音频线程任何一次在途
    // 访问」:lease() 先读裸指针、再对 p->leaseCount 做 fetch_add —— 这两步之间线程若被挂起,能保证
    // p 指向的映射块还活着的只有宽限期,租约握手管不到这一段(那时 leaseCount 还没 +1)。
    // 本用例用虚拟时钟(每拍 +100ms),宽限期 = 5 拍,真实时间只有几微秒:音频线程在那两步之间被挂起
    // 几微秒,映射块就已解映射并释放,随后的 fetch_add / 查 releaseRequested / 取 base 落在已释放
    // 的内存上 —— 那是本用例自己违反了被测对象的前提,不是被测对象的缺陷(B 线 M06a 在 arm64 上
    // 观察到的 nullBaseLeases == 1,3/40,按代码推断即此形态)。所以消息线程每拍结束前做一次「静默点」:
    //   · 音频线程进 lease() 前把 attemptPhase 置奇、返回后置偶;
    //   · 消息线程在本拍摘指针 / 重发布之后读 attemptPhase,读到奇数就等它变,即等「本拍摘指针时
    //     可能已读到旧裸指针的那一次 lease()」走完。两侧各一道 seq_cst fence(Dekker):要么消息线程
    //     读到这次的奇数,要么音频线程的 lease() 读到的已是摘过的指针 —— 不会两边都落空。
    // 这只把真实时间里由 500ms 保证的那一段补成显式等待;租约**发放之后**的保护仍全靠被测代码:
    // 每 kHoldEvery 个租约里有一个被持有 kHoldTicks 拍(> 宽限期 5 拍),跨过宽限期届满那一拍,
    // 期间它的映射不许被解映射 —— 那靠 unmapIfIdle() 的 leaseCount 复核与 lease() / release() 的握手。
    constexpr u64 kHoldEvery = 8;
    constexpr u64 kHoldTicks = 7; // 宽限期 500ms / 每拍 100ms = 5 拍;多持 2 拍,确保跨过届满那一拍
    std::atomic<u64> attemptPhase{0}; // 奇 = 音频线程正在 lease() 里
    std::atomic<u64> messageTicks{0}; // 消息线程已走完的拍数
    std::atomic<u64> heldAcrossGrace{0}; // 实际持满 kHoldTicks 拍的租约数(非空洞断言用)
    // [#482] 起跑线:3000 拍真实时间只有几毫秒,音频线程被晚调度时消息线程会先跑完,一次租约都没有。
    // 所以消息线程等音频线程第一次进入「持有」(此前必已拿过 kHoldEvery 个租约)才开始计拍;只等第一次
    // 租约的话,音频线程随后被挂起,下面 heldAcrossGrace 那条仍可能落空。等待有上界:租约路径真坏了
    // 就停表收工,由 join 后的 leases > 0 判红,不挂死。
    constexpr auto kStartTimeout = std::chrono::seconds(10);
    std::atomic<bool> firstHold{false};

    // 音频线程:循环 lease()/归还(只读 implPtr_ 原子裸指针)。不放断言宏,理由见 publish() 上方。
    std::thread audio([&] {
        u64 granted = 0;
        while (!stop.load(std::memory_order_acquire))
        {
            attemptPhase.fetch_add(1, std::memory_order_seq_cst); // 奇:进入 lease()
            std::atomic_thread_fence(std::memory_order_seq_cst);
            auto lease = handle.lease();
            attemptPhase.fetch_add(1, std::memory_order_seq_cst); // 偶:lease() 已返回
            if (lease)
            {
                if (++granted % kHoldEvery == 0)
                {
                    // 持有租约跨过宽限期届满(期间 attemptPhase 为偶,消息线程照常推进)。
                    const u64 start = messageTicks.load(std::memory_order_acquire);
                    firstHold.store(true, std::memory_order_release); // 在 start 之后:起点已取到
                    while (messageTicks.load(std::memory_order_acquire) < start + kHoldTicks &&
                           !stop.load(std::memory_order_acquire))
                    {
                        std::this_thread::yield();
                    }
                    if (messageTicks.load(std::memory_order_acquire) >= start + kHoldTicks)
                    {
                        ++heldAcrossGrace;
                    }
                }
                if (lease.base() == nullptr)
                {
                    ++nullBaseLeases;
                }
                ++leases;
            }
        }
    });

    // 消息线程:循环 release() + 重新发布新映射(写 implPtr_ 原子 + impl_ shared_ptr 成员)。
    std::thread message([&] {
        const auto deadline = std::chrono::steady_clock::now() + kStartTimeout;
        while (!firstHold.load(std::memory_order_acquire))
        {
            if (std::chrono::steady_clock::now() >= deadline)
            {
                stop.store(true, std::memory_order_release);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        u64 nowMs = 0;
        for (int i = 0; i < 3000; ++i)
        {
            nowMs += 100; // 推进虚拟时间,宽限期(500ms)周期性届满
            if (!handle.release(nowMs))
            {
                pending.push_back(std::move(handle)); // 租约在途/宽限期未满 → 入 pending 保活
            }
            handle = publish(); // 重新发布
            if (createFailures.load() != 0 || initFailures.load() != 0)
            {
                break; // 发布失败:不再往下跑,由 join 后的主线程断言报红
            }
            for (auto it = pending.begin(); it != pending.end();)
            {
                if (it->release(nowMs))
                {
                    it = pending.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            // [B 线 M04] 静默点(理由见 audio 线程上方):本拍的摘指针 / 重发布都在这道 fence 之前。
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const u64 phase = attemptPhase.load(std::memory_order_seq_cst);
            if ((phase & 1u) != 0u)
            {
                while (attemptPhase.load(std::memory_order_acquire) == phase)
                {
                    std::this_thread::yield();
                }
            }
            messageTicks.fetch_add(1, std::memory_order_release);
        }
        stop.store(true, std::memory_order_release);
    });

    audio.join();
    message.join();

    REQUIRE(createFailures.load() == 0); // 消息线程上每次重新发布都映射成功
    REQUIRE(initFailures.load() == 0); // 且头部初始化成功
    REQUIRE(nullBaseLeases.load() == 0); // 发出去的租约基址从不为空
    REQUIRE(leases.load() > 0); // 音频线程确实租约过
    CHECK(heldAcrossGrace.load() > 0); // [B 线 M04] 确有租约被持有跨过宽限期届满(否则上一条没测到这一面)
    // 收尾:宽限期是 500ms,release 需两拍(首次记录宽限期起始,次拍届满解映射)。
    const u64 finalNowMs = 1000000000;
    for (auto& h : pending)
    {
        h.release(finalNowMs);
        REQUIRE(h.release(finalNowMs + scvb::SegmentHandle::kReleaseGraceMs));
    }
    REQUIRE_FALSE(handle.release(finalNowMs)); // 首次:宽限期起始
    REQUIRE(handle.release(finalNowMs + scvb::SegmentHandle::kReleaseGraceMs)); // 届满
    REQUIRE_FALSE(handle.valid());
}

// ---------------------------------------------------------------------------
// PR#38 复审【重要】2:命令环 seq 由共享 write_pos 派生(多 channel / 生产者重启)
// ---------------------------------------------------------------------------

TEST_CASE("命令环多 channel 交织各环独立", "[ipc][lifecycle][cmdring]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::CtrlPlane producer(backend, 1);
    REQUIRE(producer.open() == scvb::InitResult::kOk);
    // 每环 10 条(容量 16,不溢出),两环各自独立。
    for (u32 i = 0; i < 10; ++i)
    {
        REQUIRE(producer.enqueue(3, scvb::CtrlOp::kSetPriority, i * 2));
        REQUIRE(producer.enqueue(5, scvb::CtrlOp::kSetPriority, i * 2 + 1));
    }

    scvb::CtrlPlane consumer(backend, 1);
    REQUIRE(consumer.open() == scvb::InitResult::kOk);
    scvb::CtrlRecord rec;
    for (u32 i = 0; i < 10; ++i)
    {
        REQUIRE(consumer.dequeue(3, rec));
        REQUIRE(rec.seq.load() == i + 1);
        REQUIRE(rec.value.load() == i * 2);
        REQUIRE(consumer.dequeue(5, rec));
        REQUIRE(rec.seq.load() == i + 1);
        REQUIRE(rec.value.load() == i * 2 + 1);
    }
    REQUIRE_FALSE(consumer.dequeue(3, rec)); // 两环各自独立耗尽
    REQUIRE_FALSE(consumer.dequeue(5, rec));
}

TEST_CASE("命令环生产者重启 seq 由 write_pos 派生不卡死", "[ipc][lifecycle][cmdring]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    {
        scvb::CtrlPlane p1(backend, 1);
        REQUIRE(p1.open() == scvb::InitResult::kOk);
        for (u32 i = 0; i < 5; ++i)
        {
            REQUIRE(p1.enqueue(3, scvb::CtrlOp::kSetPriority, i));
        }
    } // p1 销毁(模拟崩溃)

    {
        scvb::CtrlPlane p2(backend, 1); // 同 backend 同 group 重建
        REQUIRE(p2.open() == scvb::InitResult::kOk);
        for (u32 i = 5; i < 10; ++i)
        {
            REQUIRE(p2.enqueue(3, scvb::CtrlOp::kSetPriority, i));
        }
    }

    scvb::CtrlPlane consumer(backend, 1);
    REQUIRE(consumer.open() == scvb::InitResult::kOk);
    scvb::CtrlRecord rec;
    u32 count = 0;
    while (consumer.dequeue(3, rec))
    {
        REQUIRE(rec.seq.load() == count + 1); // seq = write_pos+1,重启后续用,不中断
        REQUIRE(rec.value.load() == count);
        ++count;
    }
    REQUIRE(count == 10);
}

// ---------------------------------------------------------------------------
// PR#38 复审【重要】3:幽灵槽(kSlotClaimed+pid==0 超宽限期接管)
// ---------------------------------------------------------------------------

TEST_CASE("幽灵槽接管 claimInput(kSlotClaimed+pid==0 超宽限期)", "[ipc][lifecycle][takeover]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* slot = a.inputSlot(3);
    slot->state.store(kSlotClaimed, std::memory_order_release);
    slot->pid = 0;
    slot->heartbeat_ms.store(0, std::memory_order_relaxed); // 幽灵槽(claim 者 CAS 后、fill 前崩溃)

    const bool holderAlive = false;
    scvb::Registry b(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);

    // 首见(宽限期内)→ kConflict。
    REQUIRE(b.claimInput(3, 1002, 48000, 512, kT0) == scvb::Registry::ClaimResult::kConflict);
    // 虚拟时钟前进 > kClaimGhostGraceMs → 接管成功且槽恢复。
    REQUIRE(b.claimInput(3, 1002, 48000, 512, kT0 + scvb::kClaimGhostGraceMs + 1) ==
            scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(slot->state.load() == kSlotActive);
    REQUIRE(slot->pid == 1002);
}

TEST_CASE("幽灵槽接管 claimOutput(kSlotClaimed+pid==0 超宽限期)", "[ipc][lifecycle][takeover]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* oslot = a.outputSlot();
    oslot->state.store(kSlotClaimed, std::memory_order_release);
    oslot->pid = 0;
    oslot->heartbeat_ms.store(0, std::memory_order_relaxed);

    const bool holderAlive = false;
    scvb::Registry b(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);

    REQUIRE(b.claimOutput(2002, kT0) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(b.claimOutput(2002, kT0 + scvb::kClaimGhostGraceMs + 1) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(oslot->state.load() == kSlotActive);
    REQUIRE(oslot->pid == 2002);
}

TEST_CASE("幽灵槽双实例并发接管 CAS(1→0) 恰好一个胜者", "[ipc][lifecycle][takeover]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    auto* slot = a.inputSlot(3);
    slot->state.store(kSlotClaimed, std::memory_order_release);
    slot->pid = 0;
    slot->heartbeat_ms.store(0, std::memory_order_relaxed); // 幽灵槽

    const bool holderAlive = false;
    scvb::Registry b(backend, 1, [&](u32) { return holderAlive; });
    scvb::Registry c(backend, 1, [&](u32) { return holderAlive; });
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(c.open() == scvb::Registry::ClaimResult::kClaimed);

    // 两个实例先在 kT0 观测幽灵(首见记 nowMs,返回 kConflict)。
    REQUIRE(b.claimInput(3, 1002, 48000, 512, kT0) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(c.claimInput(3, 1003, 48000, 512, kT0) == scvb::Registry::ClaimResult::kConflict);

    // 虚拟时钟都过宽限期,同一 nowMs 各自 claimInput → 恰好一个 kClaimed(CAS 1→0 排他)。
    const u64 t1 = kT0 + scvb::kClaimGhostGraceMs + 1;
    const auto rb = b.claimInput(3, 1002, 48000, 512, t1);
    const auto rc = c.claimInput(3, 1003, 48000, 512, t1);
    const bool rbwon = (rb == scvb::Registry::ClaimResult::kClaimed);
    const bool rcwon = (rc == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(rbwon != rcwon); // 恰好一个胜者
    const bool atLeastOne = rbwon || rcwon;
    REQUIRE(atLeastOne);

    // 槽最终 Active、属主唯一。
    REQUIRE(slot->state.load() == kSlotActive);
    REQUIRE(slot->pid == static_cast<u32>(rbwon ? 1002 : 1003));
}

// ---------------------------------------------------------------------------
// PR#38 复审【顺带补齐】4b/4c/4d
// ---------------------------------------------------------------------------

TEST_CASE("claimOutput 接管判定四格(J10 双条件)", "[ipc][lifecycle][takeover]")
{
    SECTION("4900ms × pid 存活 → 不接管")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool alive = true;
        scvb::Registry second(backend, 1, [&](u32) { return alive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimOutput(2002, kT0 + 4900) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.outputSlot()->pid == 2001);
    }
    SECTION("4900ms × pid 已死 → 不接管(未过 5000ms)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool alive = false;
        scvb::Registry second(backend, 1, [&](u32) { return alive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimOutput(2002, kT0 + 4900) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.outputSlot()->pid == 2001);
    }
    SECTION("5100ms × pid 存活 → 不接管(探活是第二必要条件)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool alive = true;
        scvb::Registry second(backend, 1, [&](u32) { return alive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(second.claimOutput(2002, kT0 + 5100) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(first.outputSlot()->pid == 2001);
    }
    SECTION("5100ms × pid 已死 → 接管且唯一胜者")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry first(backend, 1);
        REQUIRE(first.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(first.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        const bool alive = false;
        scvb::Registry second(backend, 1, [&](u32) { return alive; });
        scvb::Registry third(backend, 1, [&](u32) { return alive; });
        REQUIRE(second.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(third.open() == scvb::Registry::ClaimResult::kClaimed);
        const auto r2 = second.claimOutput(2002, kT0 + 5100);
        const auto r3 = third.claimOutput(2003, kT0 + 5100);
        const bool r2won = (r2 == scvb::Registry::ClaimResult::kClaimed);
        const bool r3won = (r3 == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(r2won != r3won); // 恰好一个胜者
        const bool atLeastOne = r2won || r3won;
        REQUIRE(atLeastOne);
    }
}

// [SL-210] 本用例此前把「同 pid 的**另一个** Registry 也拿到 kClaimed」写成了期望,等于把缺陷
// 钉成了契约:真实 DAW 里同一宿主进程的两个 Output 实例 pid 相同,于是同组同 bus 挂第二个
// Output 时两个实例都成了 kActive 主实例(都替换总线、都写 viz/广播、都打印自动化)。
// 「同 pid 重认领不清 mask」这条意图针对的是**同一个实例**重新 prepare(采样率切换),
// 因此下面改用同一个 Registry 对象来验证 —— 那才是它原本要保护的场景。
// 对照:claimInput 早在 v10 就废掉了「同 pid 刷新接管」(见 Registry.cpp 内注:复制轨道带来的
// 同 channel 复制体会抢走原实例的槽),Output 侧只是一直没跟上同一条纪律。
TEST_CASE("同一实例重认领不清 mask / 同 pid 另一实例与异 pid 均 O3", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
    a.setConnectedMaskBit(3);
    a.bumpConfigSeq();
    REQUIRE(a.connectedMask() == (1u << 2));
    REQUIRE(a.configSeq() == 1);

    // 同一实例重认领(采样率切换):只刷新 pid/心跳,不清 mask、不清 config_seq。
    REQUIRE(a.claimOutput(2001, kT0 + 100) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.connectedMask() == (1u << 2));
    REQUIRE(a.configSeq() == 1);

    // 同 pid 的另一个实例(同一 DAW 里挂的第二个 Output)→ kConflict,退观察者。
    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b.claimOutput(2001, kT0 + 200) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(a.connectedMask() == (1u << 2)); // 主实例的拓扑判定未被打掉
    REQUIRE(a.configSeq() == 1);

    // 异 pid 活跃 → kConflict(只读观察 O3 机制)。
    scvb::Registry c(backend, 1);
    REQUIRE(c.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(c.claimOutput(2002, kT0 + 300) == scvb::Registry::ClaimResult::kConflict);
    REQUIRE(a.outputSlot()->pid == 2001);

    // 非属主 release 是空操作:同 pid 的 b 一析构就把主实例的 slot 释放掉的话,
    // 主实例会在毫不知情的情况下失去 slot(旧 releaseOutput 只比 pid)。
    b.releaseOutput(2001);
    REQUIRE(a.outputSlot()->state.load() == scvb::kSlotActive);
    REQUIRE(a.outputSlot()->pid == 2001);
}

// [SL-210] 属主位必须在 release 成功时**就地清掉**,否则 SL-210 在「主实例被 releaseResources
// → 同 pid 兄弟接管 → 主实例重新 prepare」这条相邻时序里原样复发(#127 两个审查 bot 同时指出)。
// OutputSession::releaseSlot() 是 registry_.releaseOutput() 直调,绕开了会清位的
// releaseOwnedSlot() —— 所以清位必须落在 releaseOutput 自己身上。
TEST_CASE("[SL-210] release 后属主位失效:同 pid 兄弟接管后原主实例不得反抢", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);

    {
        scvb::Registry a(backend, 1);
        REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(a.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(a.ownsOutput());

        // 宿主对 A 调 releaseResources() → OutputSession::releaseSlot() → releaseOutput 直调
        // (**不经** releaseOwnedSlot)。属主位必须就地失效。
        a.releaseOutput(2001);
        REQUIRE(a.outputSlot()->state.load() == scvb::kSlotFree);
        REQUIRE_FALSE(a.ownsOutput());

        // 同 pid 的兄弟实例 B(同一 DAW 里的第二个 Output)接管空槽。
        REQUIRE(b.claimOutput(2001, kT0 + 100) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(b.outputSlot()->state.load() == scvb::kSlotActive);

        // A 重新 prepare:属主位已失效 → 必须是 kConflict(退观察者),不得反抢 B 的 slot。
        REQUIRE(a.claimOutput(2001, kT0 + 200) == scvb::Registry::ClaimResult::kConflict);
        REQUIRE(b.outputSlot()->state.load() == scvb::kSlotActive);
    } // A 析构走 releaseOwnedSlot:陈旧属主位的第二条复发路径,同样不得释放 B 的 slot

    REQUIRE(b.outputSlot()->state.load() == scvb::kSlotActive);
    REQUIRE(b.outputSlot()->pid == 2001);
}

// 反向:属主自己释放后槽仍空时,重新认领必须照常成功(清属主位不能把正当续期一起挡死)。
TEST_CASE("[SL-210] 反向:release 后槽仍空,同实例重新认领照常成功", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimOutput(2001, kT0) == scvb::Registry::ClaimResult::kClaimed);
    a.releaseOutput(2001);
    REQUIRE(a.outputSlot()->state.load() == scvb::kSlotFree);

    // 无人抢占 → 走 kSlotFree 分支重新认领。
    REQUIRE(a.claimOutput(2001, kT0 + 100) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.outputSlot()->state.load() == scvb::kSlotActive);
    REQUIRE(a.outputSlot()->pid == 2001);
}

TEST_CASE("updateOwnedInputSlot 非属主调用为空操作", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);

    // 非属主(pid 1002):不刷新。
    a.updateOwnedInputSlot(3, 1002, 44100, 1024);
    REQUIRE(a.inputSlot(3)->sample_rate == 48000);
    REQUIRE(a.inputSlot(3)->max_block == 512);

    // 属主(pid 1001):刷新。
    a.updateOwnedInputSlot(3, 1001, 44100, 1024);
    REQUIRE(a.inputSlot(3)->sample_rate == 44100);
    REQUIRE(a.inputSlot(3)->max_block == 1024);
}

// ===========================================================================
// [SL-481] Input 侧属主位 —— SL-210 在 Output 侧修掉的那个洞的另一半。
// 四条用例逐条对应 SL-210 的 Output 四条,只把「同 pid 的第二个 Output」换成
// 「同 DAW 里的兄弟 Input 实例」(pid 同样来自 GetCurrentProcessId,恒等)。
// ===========================================================================

// 对应 SL-210 的「非属主 release 是空操作」。删掉 releaseInput 的 `ownedChannel_ == channel`
// 前置 → 本用例当场红(兄弟实例把属主的 slot 释放成 Free)。
TEST_CASE("[SL-481] 非属主 releaseInput 是空操作:同 pid 兄弟不得释放属主的 slot", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242; // 同一个 DAW 进程:所有 Input 实例共享这一个 pid

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimInput(3, kHostPid, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);

    // 兄弟 B:什么都没认领过。只比 pid 的话 `s.pid == pid` 恒真 → 会把 A 的 ch3 释放掉。
    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    b.releaseInput(3, kHostPid);
    CHECK(a.inputSlot(3)->state.load() == kSlotActive);
    CHECK(a.inputSlot(3)->pid == kHostPid);

    // 兄弟 C:持有**别的** channel。前置必须比到「同一个 channel」,不能只判「持有点什么」。
    scvb::Registry c(backend, 1);
    REQUIRE(c.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(c.claimInput(7, kHostPid, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    c.releaseInput(3, kHostPid);
    CHECK(a.inputSlot(3)->state.load() == kSlotActive);
    CHECK(c.inputSlot(7)->state.load() == kSlotActive); // C 自己的槽也没被误伤
}

// 对应 SL-210 的「release 后属主位失效」。删掉 releaseInput 里清属主位那两行 → 本用例当场红
// (`a.ownedInputChannel() == 0` 与析构后 B 的 slot 仍活跃这两处都会红)。
TEST_CASE("[SL-481] release 成功即清属主位:兄弟接管后 changeGroup/析构不得释放兄弟的 slot", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242;

    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);

    {
        scvb::Registry a(backend, 1);
        REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(a.claimInput(3, kHostPid, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(a.ownedInputChannel() == 3);

        // 宿主对 A 调 releaseResources() → InputSession::releaseSlot() → releaseInput 直调
        // (**不经** releaseOwnedSlot)。属主位必须就地失效。
        a.releaseInput(3, kHostPid);
        REQUIRE(a.inputSlot(3)->state.load() == kSlotFree);
        CHECK(a.ownedInputChannel() == 0);
        CHECK(a.ownedPid() == 0);

        // 兄弟 B(同 DAW 的另一个 Input,可能是复制轨道)认领同一个空槽。
        REQUIRE(b.claimInput(3, kHostPid, 48000, 512, kT0 + 100) == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(b.inputSlot(3)->state.load() == kSlotActive);
    } // 复发路径一:A 析构走 releaseOwnedSlot,拿着陈旧属主位去释放

    CHECK(b.inputSlot(3)->state.load() == kSlotActive);
    CHECK(b.inputSlot(3)->pid == kHostPid);

    // 复发路径二:A 不析构而是改组 —— changeGroup 第一件事也是 releaseOwnedSlot。
    // 单开一个 channel 走,免得两条路径挤在同一个槽上互相掩盖。
    scvb::Registry a2(backend, 1);
    REQUIRE(a2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a2.claimInput(9, kHostPid, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    a2.releaseInput(9, kHostPid);
    REQUIRE(a2.inputSlot(9)->state.load() == kSlotFree);
    // 用一个新的 Registry 实例接管:一个 Registry 只记一个 ownedChannel_,拿 b 去认领 ch9
    // 会把它自己的 ch3 属主位顶掉,那会把两条路径搅在一起。
    scvb::Registry b2(backend, 1);
    REQUIRE(b2.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b2.claimInput(9, kHostPid, 48000, 512, kT0 + 200) == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a2.changeGroup(2) == scvb::Registry::ClaimResult::kClaimed);
    CHECK(b2.inputSlot(9)->state.load() == kSlotActive);
    CHECK(b2.inputSlot(9)->pid == kHostPid);
}

// 反向:属主自己释放后槽仍空时,重新认领必须照常成功(清属主位不能把正当续期一起挡死)。
TEST_CASE("[SL-481] 反向:releaseInput 后槽仍空,同实例重新认领照常成功", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimInput(3, 1001, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);
    a.releaseInput(3, 1001);
    REQUIRE(a.inputSlot(3)->state.load() == kSlotFree);

    // 无人抢占 → 走 kSlotFree 分支重新认领。
    REQUIRE(a.claimInput(3, 1001, 48000, 512, kT0 + 100) == scvb::Registry::ClaimResult::kClaimed);
    CHECK(a.inputSlot(3)->state.load() == kSlotActive);
    CHECK(a.ownedInputChannel() == 3);
    CHECK(a.inputSlot(3)->pid == 1001);
}

// [SL-481 回扫] 同一族的第三处:updateOwnedInputSlot 名字里写着 Owned,判据却只比 pid。
// 上面那条老用例只试了**异 pid**,而真实 DAW 里兄弟实例 pid 恒等 —— 正是这个盲点。
// 可达性:修完 SL-481 后没有找到生产上可达的路径(同 pid 陈旧接管要求 pid 探活失败,活着的
// DAW 进程里不成立),这道前置是纵深防御;见 Registry.cpp 里 updateOwnedInputSlot 的注释。
// 删掉 updateOwnedInputSlot 的 `ownedChannel_ == channel` 前置 → 本用例当场红。
TEST_CASE("[SL-481] updateOwnedInputSlot:同 pid 兄弟调用也是空操作", "[ipc][lifecycle]")
{
    scvb::SegmentBackendInProcess::resetAll();
    scvb::SegmentBackendInProcess backend;

    constexpr u32 kHostPid = 4242;

    scvb::Registry a(backend, 1);
    REQUIRE(a.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(a.claimInput(3, kHostPid, 48000, 512, kT0) == scvb::Registry::ClaimResult::kClaimed);

    // 兄弟 B 持有别的 channel,拿着自己的几何去刷 A 的槽。
    scvb::Registry b(backend, 1);
    REQUIRE(b.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(b.claimInput(7, kHostPid, 44100, 1024, kT0) == scvb::Registry::ClaimResult::kClaimed);
    b.updateOwnedInputSlot(3, kHostPid, 44100, 1024);
    CHECK(a.inputSlot(3)->sample_rate == 48000);
    CHECK(a.inputSlot(3)->max_block == 512);

    // 反向:真属主 A 自己刷新照常生效(前置不能把正当路径挡死)。
    a.updateOwnedInputSlot(3, kHostPid, 96000, 256);
    CHECK(a.inputSlot(3)->sample_rate == 96000);
    CHECK(a.inputSlot(3)->max_block == 256);
}

// ---------------------------------------------------------------------------
// [KI-6] 停摆看门狗 hold 掩码(修 H5)
//
// 上面「停摆看门狗四格」只钉了**动作**序列(kClearMask / kReacquireBit),没钉「清完之后谁也不许
// 再置位」—— 而 H5 正是缺这一条:执行方每拍按在线判据重新置位,看门狗只清掉一拍。这里钉 hold:
// 停摆期间(不止触发那一拍)全部 15 轨闩住;恢复后按停摆快照逐轨释放,每 ≥200ms 一轨、channel 升序。
// 执行方的模拟:kClearMask → 清 mask;kReacquireBit → 置那一轨(OutputSession 里是下一拍
// evaluateChannels 按在线判据置,这里直接置,只为让「在线轨的写头在推进」这个停摆判据有东西可看)。
// ---------------------------------------------------------------------------

namespace
{
constexpr u32 kKi6AllChannels = (1u << kMaxChannels) - 1u;

constexpr u32 ki6Bit(u32 ch)
{
    return 1u << (ch - 1);
}
} // namespace

TEST_CASE("[KI-6] watchdog hold: latched for the whole stall, released lane by lane after recovery",
          "[ipc][lifecycle][watchdog][KI6]")
{
    SECTION("停摆期间每一拍 hold 都是全部 15 轨;恢复后只闩停摆快照里还没轮到的轨")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(2);
        out.setConnectedMaskBit(5);
        out.setConnectedMaskBit(9); // 在线轨 2、5、9(不连续:钉「按快照升序」而不是「按 1..N」)

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 2 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone); // init
        CHECK(cp.watchdogHoldMask() == 0u); // 未停摆:不闩
        wh = 100;
        REQUIRE(cp.tickWatchdog(600).action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask(); // 执行器清 mask
        CHECK(cp.watchdogTripped());
        CHECK(cp.watchdogHoldMask() == kKi6AllChannels);

        // 停调持续 6.4 s(Input 照写):hold 一直全置 —— 不是只闩触发那一拍(H5)。
        int notLatched = 0;
        int actions = 0;
        for (u64 t = 640; t <= 7000; t += 40)
        {
            wh += 100;
            if (cp.tickWatchdog(t).action != scvb::WatchdogAction::kNone)
            {
                ++actions;
            }
            if (cp.watchdogHoldMask() != kKi6AllChannels)
            {
                ++notLatched;
            }
        }
        CHECK(notLatched == 0);
        CHECK(actions == 0);

        // 恢复:当拍释放快照里最小号那一轨(2);快照之外的轨(例:1、3)不再闩。
        block = 1;
        wh += 100;
        const auto r1 = cp.tickWatchdog(7040);
        REQUIRE(r1.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r1.channel == 2);
        CHECK_FALSE(cp.watchdogTripped());
        CHECK(cp.watchdogHoldMask() == (ki6Bit(5) | ki6Bit(9)));
        out.setConnectedMaskBit(2);

        // 释放间隔内(< 200ms):hold 不变。
        for (u64 t = 7080; t < 7240; t += 40)
        {
            ++block;
            wh += 100;
            CHECK(cp.tickWatchdog(t).action == scvb::WatchdogAction::kNone);
            CHECK(cp.watchdogHoldMask() == (ki6Bit(5) | ki6Bit(9)));
        }
        ++block;
        wh += 100;
        const auto r2 = cp.tickWatchdog(7240);
        REQUIRE(r2.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r2.channel == 5);
        CHECK(cp.watchdogHoldMask() == ki6Bit(9));
        out.setConnectedMaskBit(5);

        for (u64 t = 7280; t < 7440; t += 40)
        {
            ++block;
            wh += 100;
            CHECK(cp.tickWatchdog(t).action == scvb::WatchdogAction::kNone);
            CHECK(cp.watchdogHoldMask() == ki6Bit(9));
        }
        ++block;
        wh += 100;
        const auto r3 = cp.tickWatchdog(7440);
        REQUIRE(r3.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r3.channel == 9);
        CHECK(cp.watchdogHoldMask() == 0u);
        out.setConnectedMaskBit(9);

        ++block;
        wh += 100;
        CHECK(cp.tickWatchdog(7640).action == scvb::WatchdogAction::kNone); // 序列结束
        CHECK(cp.watchdogHoldMask() == 0u);
    }

    SECTION("让位序列没走完又停摆:还没轮到的轨并进新快照,下次恢复照样逐轨接回")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        for (u32 ch = 1; ch <= 5; ++ch)
        {
            out.setConnectedMaskBit(ch); // 在线轨 1..5
        }

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        wh = 100;
        REQUIRE(cp.tickWatchdog(600).action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask();

        // 恢复一块就又停(Output 被叫回一下又被停掉):700 放 1,900 放 2,1100 放 3。
        block = 1;
        auto r = cp.tickWatchdog(700);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r.channel == 1);
        out.setConnectedMaskBit(1);
        wh += 100;
        r = cp.tickWatchdog(900);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r.channel == 2);
        out.setConnectedMaskBit(2);
        wh += 100;
        r = cp.tickWatchdog(1100);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r.channel == 3);
        out.setConnectedMaskBit(3);
        CHECK(cp.watchdogHoldMask() == (ki6Bit(4) | ki6Bit(5)));

        // 1200:blockCounter 自 700 起没动(500ms)且在线轨 1 的写头在推进 → 再次停摆。
        wh += 100;
        r = cp.tickWatchdog(1200);
        REQUIRE(r.action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask();
        CHECK(cp.watchdogHoldMask() == kKi6AllChannels);

        // 再恢复:快照 = 当时在线的 1..3 ∪ 还没轮到的 4、5 —— 五轨逐轨接回,4、5 不能被当成「本来不在线」放掉。
        block = 2;
        r = cp.tickWatchdog(1400);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r.channel == 1);
        CHECK(cp.watchdogHoldMask() == (ki6Bit(2) | ki6Bit(3) | ki6Bit(4) | ki6Bit(5)));
        u32 expect = 2;
        for (u64 t = 1600; t <= 2200; t += 200)
        {
            ++block;
            r = cp.tickWatchdog(t);
            REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
            CHECK(r.channel == expect);
            ++expect;
        }
        CHECK(cp.watchdogHoldMask() == 0u);
    }

    SECTION("让位途中 Output 又停住、写头也停(走带停):停住满 0.5s 起暂停放轨,Output 回来接着放")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        for (u32 ch = 1; ch <= 5; ++ch)
        {
            out.setConnectedMaskBit(ch);
        }

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        wh = 100;
        REQUIRE(cp.tickWatchdog(600).action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask();

        // 700 恢复一块(放 1),之后 Output 与写头都不动(走带停住、宿主也不再调 Output)。
        block = 1;
        auto r = cp.tickWatchdog(700);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(r.channel == 1);
        r = cp.tickWatchdog(900); // 停住 200ms(< 0.5s):照放
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r.channel == 2);
        r = cp.tickWatchdog(1100); // 停住 400ms:照放
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r.channel == 3);

        // 1300 起停住 ≥ 0.5s:该放 4 了,但不放;写头也没动 ⇒ 不是停摆,也不清 —— hold 原样闩着 4、5。
        int released = 0;
        for (u64 t = 1300; t <= 3000; t += 100)
        {
            if (cp.tickWatchdog(t).action != scvb::WatchdogAction::kNone)
            {
                ++released;
            }
        }
        CHECK(released == 0);
        CHECK_FALSE(cp.watchdogTripped());
        CHECK(cp.watchdogHoldMask() == (ki6Bit(4) | ki6Bit(5)));

        // Output 回来:接着放 4,再 ≥200ms 放 5。
        block = 2;
        r = cp.tickWatchdog(3040);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r.channel == 4);
        CHECK(cp.watchdogHoldMask() == ki6Bit(5));
        block = 3;
        CHECK(cp.tickWatchdog(3140).action == scvb::WatchdogAction::kNone);
        block = 4;
        r = cp.tickWatchdog(3240);
        REQUIRE(r.action == scvb::WatchdogAction::kReacquireBit);
        CHECK(r.channel == 5);
        CHECK(cp.watchdogHoldMask() == 0u);
    }

    SECTION("让位途中 Output 又停调,而在写的只剩还被闩着的轨:照样判停摆(被闩的轨也算停摆证据)")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        for (u32 ch = 1; ch <= 5; ++ch)
        {
            out.setConnectedMaskBit(ch);
        }

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        u64 block = 0;
        u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 5 ? wh : 0; }); // 只有 5 在写
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });

        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        wh = 100;
        REQUIRE(cp.tickWatchdog(600).action == scvb::WatchdogAction::kClearMask);
        out.clearConnectedMask();

        // 700 恢复一块后又停调;放出去的 1、2、3 都不健康(执行方没给它们置位 ⇒ mask 一直是空的)。
        block = 1;
        REQUIRE(cp.tickWatchdog(700).action == scvb::WatchdogAction::kReacquireBit);
        wh += 100;
        REQUIRE(cp.tickWatchdog(900).action == scvb::WatchdogAction::kReacquireBit);
        wh += 100;
        REQUIRE(cp.tickWatchdog(1100).action == scvb::WatchdogAction::kReacquireBit);
        REQUIRE(out.connectedMask() == 0u);
        REQUIRE(cp.watchdogHoldMask() == (ki6Bit(4) | ki6Bit(5)));

        // 1200:Output 停住 0.5s,mask 里一条都没有,但还被闩着的 5 在写 ⇒ 判停摆,4、5 并进新快照。
        wh += 100;
        const auto r = cp.tickWatchdog(1200);
        CHECK(r.action == scvb::WatchdogAction::kClearMask);
        CHECK(cp.watchdogTripped());
        CHECK(cp.watchdogHoldMask() == kKi6AllChannels);
    }

    SECTION("工程整体停止播放(写头也停)不闩;未注入源时 hold 恒 0")
    {
        scvb::SegmentBackendInProcess::resetAll();
        scvb::SegmentBackendInProcess backend;
        scvb::Registry out(backend, 1);
        REQUIRE(out.open() == scvb::Registry::ClaimResult::kClaimed);
        REQUIRE(out.claimOutput(2001, 0) == scvb::Registry::ClaimResult::kClaimed);
        out.setConnectedMaskBit(1);

        scvb::CtrlPlane bare(backend, 1);
        REQUIRE(bare.open() == scvb::InitResult::kOk);
        CHECK(bare.tickWatchdog(5000).action == scvb::WatchdogAction::kNone);
        CHECK(bare.watchdogHoldMask() == 0u);

        scvb::CtrlPlane cp(backend, 1);
        REQUIRE(cp.open() == scvb::InitResult::kOk);
        const u64 block = 0;
        const u64 wh = 0;
        cp.setBlockCounterSource([&] { return block; });
        cp.setWriteHeadSource([&](u32 ch) { return ch == 1 ? wh : 0; });
        cp.setConnectedMaskSource([&] { return out.connectedMask(); });
        REQUIRE(cp.tickWatchdog(0).action == scvb::WatchdogAction::kNone);
        for (u64 t = 40; t <= 3000; t += 40)
        {
            CHECK(cp.tickWatchdog(t).action == scvb::WatchdogAction::kNone);
        }
        CHECK(cp.watchdogHoldMask() == 0u);
        CHECK_FALSE(cp.watchdogTripped());
    }
}
