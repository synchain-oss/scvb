// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// OutputSession —— Output 实例的 IPC 会话(claim/接管/心跳/attach 环/per-channel 判定/改组,01 §4.2)。
// JUCE-free,可离线单测(用 SegmentBackendInProcess 模拟多实例;跨进程真实行为归 T07b)。
//
// 状态机:O0/O1 未映射/abi 不符(总线直通)、O2 ACTIVE(claim 本组 OutputSlot,读本组环混音)、
// O3 OBSERVER(同组 OutputSlot 已被占用 → 总线直通,25Hz 重试 claim/接管)。改组(J66)=
// 释放旧组 OutputSlot → Unmap 旧组段 → 新组 claim。
//
// per-channel 子状态(§4.2,[M] 25Hz 评估):CH_OFFLINE / CH_SR_MISMATCH / CH_SUSPENDED /
// CH_MISALIGNED / CH_ONLINE。CH_ONLINE 才置 connected_mask 位。[#459] 实时下 CH_MISALIGNED 本身只是告警(横幅),
// 不再让轨掉线:缺口之后又读到了的轨照旧在线,只缺读不到的那几块;缺口之后持续读不到的轨(见 kMisalignExcludeConfirmMs)
// 才掉线。注入经 [J32] 延迟 ——
// 置位后等该轨 muted 确认位或延迟 ≥200ms(先到者)才置 injectMask 位([A] 按 injectMask 混音;
// 走带刚起、[M] 还没看到的那几块 [A] 自己看 muted 确认位,见 noteBlockTransport;[M] 已经置位、这一组都静音了的,
// [A] 当块就接上,不等 [M] 的下一拍,见 mutedHandoff)。
// 停摆看门狗的 hold 掩码(KI-6,CtrlPlane::watchdogHoldMask)里的轨一律不算 CH_ONLINE:不置位、不注入。
// 离线渲染不看 hold:跳闸只清位,[A] 接着读、读到就置位(#473,IPC_CONTRACT §4 [J95①] 注)。
// [A-8] E2「挂起 ≠ 掉线」:走带在跑时,CH_SUSPENDED(写头冻结)不再让轨掉线 —— 其余在线条件
// (槽活跃 ∧ 心跳新鲜 ∧ 采样率一致 ∧ 已绑定 ∧ 没被判持续读不到 ∧ 不在 hold 里)都成立就保留 connected_mask 位与
// inject 位;走带停住时仍按 500ms 规则掉线。保持在线的挂起轨另报进 stalledMask(),[A] 据此判「注入轨
// 是否全部停滞」(U3(b)-ii:全部停滞时总线回到原声,见 OutputProcessor::renderSpan)。
//
// 所有段操作只发生在持 lifecycleMutex 的消息线程([M] 或宿主生命周期回调);音频线程只经
// mixSource() / realtimeInjectMask() / offlineInjectMask() 拿裸指针做原子读写。

#include <array>
#include <atomic>
#include <cstdint>
#include <vector>

#include "analysis/FeatureFingerprint.h"
#include "analysis/FrameStore.h"
#include "diag/StreamLog.h" // PlayStartScene
#include "ipc/CtrlPlane.h"
#include "ipc/FeatRing.h"
#include "ipc/ISegmentBackend.h"
#include "ipc/Registry.h"
#include "output/ShmRingMixSource.h"

namespace scvb::output
{

// [J66] group_id 默认 1(UI 显示 A)。
inline constexpr u32 kOutputDefaultGroup = 1;
// [J32] 新 channel 上线的注入延迟(置 connected_mask 位后 ≥200ms 再注入,或等 muted 确认位)。
inline constexpr u64 kInjectDelayMs = 200;
// [01 §4.2] 失准发作窗:[M] 看到新缺口之后这么久之内都算失准(CH_MISALIGNED),横幅(misalignCountRecent)按它归零。
// 实时下被判持续读不到而掉线的轨(见下一条),到这个窗走完才重新在线(mask 位恢复)。
inline constexpr u64 kMisalignRecoverMs = 1000;
// [#459] 实时下失准(横幅)≠ 掉线。缺口之后又读到了的轨照旧在注入集里、照旧置 connected_mask 位,只缺读不到的那几块
// (「缺口→该轨该块静音」)。要清位、退出注入集(H3、接线错误那种持续读不到),须自 [M] 看到「缺口之后一块都没读到」
// 起满这么久仍一块都没读到,而且这时读方还在计缺口([M] 在满这么久的那一拍或之后又看到新缺口)。那一拍及之后
// 没再看到新缺口的 —— 写方停着、换代交接,这类读失败读方不计缺口 —— 不是持续读不到,之前多计了几笔都不算。判据按
// [M] 的拍走,差最多一拍。
// 取 200 ms:与 kInjectDelayMs、[A-6] 宽限的下限同量级,覆盖 ≥4 拍、44.1 kHz/4096 下约 2 块。两笔缺口的间隔比 [M] 的拍
// 长(块很大,或宿主一次连着调用好几块)时,移出要等到 200 ms 之后的下一笔缺口。离线不用(离线下失准的轨本来就不退出
// 读取)。
inline constexpr u64 kMisalignExcludeConfirmMs = 200;
// [A-6] 失准恢复的正向在场判据的兜底:一轨在注入集里连续这么久、Output 一次都没读过它(面板关了这一轨 /
// Output 没被调用),「读到过数据」无从谈起,恢复退回旧判据(见 OutputSession::positivePresence)。
inline constexpr u64 kUnreadInjectedFallbackMs = 1000;
// [01 §4.2] write_head 停滞判定(CH_SUSPENDED 软启发式)。
inline constexpr u64 kSuspendStallMs = 500;

// 心跳年龄「无数据」哨兵(契约 §2.3 heartbeatAgeMs:slotState=0 / 从未心跳时发此值)。
inline constexpr u32 kHeartbeatAgeUnknown = 0xFFFFFFFFu;

// per-channel 连接实况(契约 §2.3 scvb.conn 的数据面;[M] 只读本组 registry 的 InputSlot)。
struct ChannelConnInfo
{
    u32 slotState = 0; // 逐字照 ipc §1:0=空闲 1=已声明 2=活跃
    u32 heartbeatAgeMs = kHeartbeatAgeUnknown; // 哨兵 = 无数据
    bool capturing = false; // InputSlot.flags bit0(kFlagCapturing)
    bool srMismatch = false; // 该轨 Input 采样率 ≠ 本 Output 采样率(ipc §5,该轨禁用)
    // 该轨 Input 报的采样率(InputSlot.sample_rate;0 = 未知/槽空闲)。只为 `scvb.error{srMismatch}`
    // 的 `detail.inputSr`(契约 §5.1)而带出来,`scvb.conn` 载荷不发它(§2.3 字段集不变)。
    u32 inputSampleRate = 0;
    // CH_SUSPENDED:写方停在那儿(宿主在无信号段挂起 Input / 用户 bypass / 轨未激活)。
    // 与 misalign **是两件事**,必须分开呈现 —— 见 misalignCountRecent 的头注。
    bool suspended = false;
};

// [SL-367] 「这一轨算不算已连接」—— **UI 呈现口径**的唯一 C++ 真源。
//
// 判据逐字 = 契约 §2.3 的 `slotState === 2 ∧ heartbeatFresh`,而 `heartbeatFresh` 是
// `heartbeatAgeMs <= kStaleDisplayMs` 的派生布尔(哨兵 0xFFFFFFFF 自然为 false)。
//
// 为什么要单拎出来:这条判据此前在仓里有**三份手抄件** —— `OutputEditor` 的桥面
// `heartbeatFresh`、`web/output/tab-master.js` 的 `connectedChannels`、以及 SL-361 给
// VizPublisher 加连接闸时抄的第三份 —— **三份之间没有任何门禁对拍**,谁改了一份另外两份
// 不会红。C++ 这两处改调本函数之后,漂移面收成「C++ 一份 ↔ web 一份」,与既有的桥面镜像同档。
//
// ⚠ 名字里的 **ForDisplay** 是有意的:**本函数**是给人看的口径,**不是**接管判据 ——
// 接管走 `kTakeoverMs=5000` **且** pid 存活探测([J10] 双阈值)。别拿它去决定写方归属。
//
// 但别把这句读成「`kStaleDisplayMs` 只驱动显示」——那比事实宽半格:同一个阈值另有一处
// **功能性**消费面,IPC_CONTRACT §J12 的「健康 Output 判定」(`InputSession::outputOnline`:
// `OutputSlot.state == kSlotActive ∧ 心跳新鲜`),它驱动的是 Input 侧**直通↔静音仲裁**。
// 准确的说法是:**在 `ChannelConnInfo` 这个结构体上**,这个阈值只驱动显示。
// 两处形状同构、作用对象不同(`OutputSlot` vs `ChannelConnInfo`),**不要互相搬**。
// 前半:契约 §2.3 的 `heartbeatFresh` 字段本身(桥面**只发这一半**,字段形状不变)。
inline bool isHeartbeatFreshForDisplay(const ChannelConnInfo& info) noexcept
{
    return info.heartbeatAgeMs <= kStaleDisplayMs;
}

// 两半合起来才是「已连接」——与 web 侧 `connectedChannels` 的 `slotState === 2 ∧
// heartbeatFresh` 逐条对位。C++ 侧凡是要「已连接」的地方调这个,别再自己拼两个字面量。
inline bool isConnectedForDisplay(const ChannelConnInfo& info) noexcept
{
    return info.slotState == kSlotActive && isHeartbeatFreshForDisplay(info);
}

// 心跳年龄换算(纯函数,可离线断言):空闲槽 / 从未心跳 → 哨兵;时钟倒退 → 0;
// 溢出钳到「哨兵-1」,免得真实的超长年龄被误读成「无数据」。
inline u32 heartbeatAgeMsOf(u32 slotState, u64 heartbeatMs, u64 nowMs) noexcept
{
    if (slotState == kSlotFree || heartbeatMs == 0)
    {
        return kHeartbeatAgeUnknown;
    }
    if (nowMs <= heartbeatMs)
    {
        return 0;
    }
    const u64 age = nowMs - heartbeatMs;
    return age >= static_cast<u64>(kHeartbeatAgeUnknown) ? (kHeartbeatAgeUnknown - 1u) : static_cast<u32>(age);
}

// Output 实例的 claim 态(01 §4.2)。
enum class OutputClaimState
{
    kActive, // O2:占据 OutputSlot,读环混音
    kObserver, // O3:同组 OutputSlot 已被占用(只读观察,总线直通)
    kAbiMismatch, // O1:registry/ctrl abi 不符(拒连,J40)
    kUnavailable // O0:段未打开/映射失败
};

class OutputSession
{
public:
    OutputSession(ISegmentBackend& backend, u32 pid);
    ~OutputSession();

    OutputSession(const OutputSession&) = delete;
    OutputSession& operator=(const OutputSession&) = delete;

    // prepare(消息线程/生命周期回调,持 lifecycleMutex):映射 registry + ctrl、claim OutputSlot、
    // attach 活跃 channel 的 audio 环。返回 claim 态。
    OutputClaimState prepare(u32 sampleRate, u32 maxBlock, u64 nowMs);

    // [M] 4Hz 心跳(kActive 才写)。
    void heartbeat(u64 nowMs);

    // [M] 25Hz 主循环:attach 缺失环 → per-channel 判定 → connected_mask/injectMask → 停摆看门狗
    // → ctrl 全局小节刷新(250ms)→ 命令环消费 → 延迟释放回收;O3 时重试 claim。
    void tick(u64 nowMs);

    // [M] 延迟释放回收(registry + ctrl + audio 段句柄)。
    void reap(u64 nowMs);
    std::size_t pendingReleaseCount() const { return registry_.pendingReleaseCount() + pendingSegments_.size(); }

    // 改组(J66):释放旧组 OutputSlot → Unmap 旧组段 → 换新组 → 重走 claim。返回新组 claim 态。
    OutputClaimState changeGroup(u32 newGroup, u32 sampleRate, u32 maxBlock, u64 nowMs);

    // 释放(析构/releaseResources,消息线程):释放 slot + Unmap 段。
    void release(u64 nowMs);

    // 音频线程访问([A])。channel ∈ [1,15];非法返回未绑定源。
    ShmRingMixSource& mixSource(u32 channel);
    const ShmRingMixSource& mixSource(u32 channel) const;
    u32 injectMask() const noexcept { return injectMask_.load(std::memory_order_acquire); }
    // [A] 每块开头调一次(旁路路径也调):看走带是不是刚起。t0 < 0 = 这一块没有时间线。判据见 OutputSession.cpp
    // 的实现注释。
    void noteBlockTransport(bool playing, int64_t t0) noexcept;
    // [A] 实时这一块该读哪些轨(inject):[M] 发布的 injectMask,加上走带刚起、[M] 还没看到时的起播判定,再加上
    // [M] 已经置位、全部静音了的那一组(mutedHandoff)。
    // 起播判定再和 [M] 最新的可达判定求交:改组、看门狗清位当拍就生效,不用等 [A] 下一个判定。
    // startOnly = 其中只由 [A] 带进来、[M] 还没放行的轨。两样从同一次读算出来:分两次读的话,中间 [M] 发布了新的
    // injectMask,两处判断用的就不是同一刻的状态。一块里要用到两样的,取一次快照。
    // injectMask 最后读:[M] 在读的中间放行了这些轨的话,它们就不再算 startOnly。
    // handoff = startOnly 里由 mutedHandoff 带进来的那些(起播判定也通过的不算):总线上还听得见原声时,只靠它们不换总线
    // (见 OutputProcessor::renderSpan)。
    // early = startOnly 里由 noteEarlyStart 带进来的那些:Input 可能还直通,总线上有原声是正常的,不算 handoff。
    // earlyTaken() 之前它们只是候选,要整组都读到才算数(renderSpan 管);这时别的路径也带进了轨,或者有一条刚被判不可达,
    // 整组就不作数。
    struct RealtimeInject
    {
        u32 inject;
        u32 startOnly;
        u32 handoff;
        u32 early;
    };
    RealtimeInject realtimeInject() const noexcept
    {
        const u32 start = startReachable();
        const u32 handoff = mutedHandoff();
        const u32 reachableEarly = earlyMask_ & reachableMask_.load(std::memory_order_acquire);
        const u32 published = injectMask();
        const bool whole = (published | start | handoff) == 0 && reachableEarly == earlyMask_;
        const u32 early = earlyTaken_ || whole ? reachableEarly : 0;
        return {published | start | handoff | early, (start | handoff | early) & ~published,
                handoff & ~start & ~early & ~published, early & ~published};
    }
    u32 realtimeInjectMask() const noexcept { return realtimeInject().inject; }
    u32 startOnlyMask() const noexcept { return realtimeInject().startOnly; }

    // [A] 起播时先接:停着超过 5 秒滞回之后 Input 都在直通,走带一起要等 [M] 置位、Input 静音才接上,这段是原声
    // (KI-21;宿主渲染比实时快又不报离线的话按倍速放大,LUNA 离线导出约 0.8 s)。Output 整条替换总线,Input 直通的原声不会
    // 和混音叠加,所以只要能确认环里这一块就是写方这一次起播刚写的,就不用等。判据见 OutputSession.cpp 的实现注释。
    // 每块开头、noteBlockTransport 之后调一次(旁路路径也调)。
    struct EarlyStartBlock
    {
        bool playing = false;
        bool haveTime = false;
        int64_t t0 = 0;
        int total = 0; // 宿主这一块的长度
        int span = 0; // 其中第一段(超长块分段渲染)
        u32 enabled = 0; // 面板开着的轨
    };
    void noteEarlyStart(const EarlyStartBlock& b) noexcept;
    bool earlyTaken() const noexcept { return earlyTaken_; }
    // 这一块是这次起播的第一块。
    bool earlyFirstBlock() const noexcept { return earlyFirstBlock_; }
    // 整组这一块都读到了,换总线。从这里起它们和已经放行的轨一样混,直到 [M] 逐轨放行。
    void takeEarlyStart() noexcept { earlyTaken_ = earlyMask_ != 0; }
    // 这次起播不再先接(别的路径已经带进了轨,或者先接的都放行了),读方的先接窗口一并关掉。
    void dropEarlyStart() noexcept;
    // 这一块没能先接的第一条原因(diag::earlyWhyCode;0 = 没有不满足的)。
    u32 earlyWhy() const noexcept { return earlyWhy_; }
    // [A] 起播那一刻的现场,只给诊断行(diag/StreamLog.h 的 play-start),不参与判定。装了日志才调,每块一次:
    // started = 这一块是一次新的起播,这时才填 out;别的块只记下各轨的代,起播时好看出写方换没换代。
    void sampleStartScene(bool started, int64_t t0, diag::PlayStartScene& out) noexcept;
    // [A] 离线导出这一块该读哪些轨。判据与时机见 OutputSession.cpp 的实现注释。实时路径不调它。
    u32 offlineInjectMask() noexcept;
    // [A] 离线:这些轨这一块确实读到了,置 connected_mask 位,Input 下一块跟着静音。从没读到过的轨不置:它还直通。
    void offlineConfirmInjected(u32 mask) noexcept;
    // [A-8] 保持在线的挂起轨(写头冻结 ≥ kSuspendStallMs,但按 E2 规则仍在线;bit{N-1})。只含在线轨,
    // 与 injectMask 同一次评估里发布。[A] 用它判「注入轨是否全部停滞」(U3(b)-ii),不用它决定读不读环。
    // ⚠ 它与 injectMask 是**两个**原子量,不是同一次快照:[A] 可能读到跨过一次 [M] 更新的旧新组合,最坏让「全部停滞」
    // 早或晚成立一段(回原声还另要「本段没有注入轨读到数据 ∧ 总线听得见」)。只能当启发式判据用,别拿它做更强的判断。
    u32 stalledMask() const noexcept { return stalledMask_.load(std::memory_order_acquire); }

    // 状态访问。
    // 走带是否在跑([M] 每拍由 OutputProcessor 从 playhead 快照喂进来)。
    // 只用于停流判定:走带停住时所有 Input 的写头本来就该冻着,那不是故障。
    // [A-8] 同时是 E2 保持在线的守卫:只有走带在跑时写头冻结才不掉线;停住时沿用 500ms 规则。
    void setTransportPlaying(bool on) noexcept { transportPlaying_ = on; }
    // Output 此刻的时间线位置(同上,< 0 = 没有)。起播判定用它看 Input 停着时是不是在重写这个位置。
    void setTransportPosition(int64_t samples) noexcept { transportPosition_ = samples; }
    void setCaptureEnabled(bool on) noexcept { captureEnabled_.store(on ? 1u : 0u, std::memory_order_relaxed); }
    void setOutputEnabled(bool on) noexcept { outputEnabled_.store(on ? 1u : 0u, std::memory_order_relaxed); }
    bool captureEnabled() const noexcept { return captureEnabled_.load(std::memory_order_relaxed) != 0; }
    bool outputEnabled() const noexcept { return outputEnabled_.load(std::memory_order_relaxed) != 0; }
    void setGroupId(u32 g) noexcept { groupId_ = (g >= 1 && g <= kMaxGroups) ? g : kOutputDefaultGroup; }
    u32 groupId() const noexcept { return groupId_; }
    u32 pid() const noexcept { return pid_; }
    u32 sampleRate() const noexcept { return sampleRate_; }
    OutputClaimState state() const noexcept { return state_.load(std::memory_order_acquire); }

    // [M] 桥面 scvb.conn 数据面(契约 §2.3):直接读本组 registry 的 InputSlot 实况。
    // 与 evaluateChannels 的在线判定同源(同一 InputSlot 字段),但**不做**失准/停摆折算 ——
    // 那两项 UI 侧另有 misalignCount 与自己的口径,conn 只报「槽/心跳/采集/采样率」四件事。
    // channel ∈ [1,15];非法或 registry 未映射 → 全默认(slotState=0 + 哨兵年龄)。
    ChannelConnInfo channelConn(u32 channel, u64 nowMs) const;
    // 本组 RegistryHeader.generation(契约 §2.3 顶层 generation;覆盖式重初始化 +1)。
    u32 registryGeneration() const { return registry_.generation(); }

    // [M] 发布配置广播区(Output→Input 只读镜像,契约 §4.3 / ADR-004)。值变化才调用。
    void publishConfigBroadcast(const CtrlBroadcastSnapshot& s) { ctrl_.writeBroadcast(s); }

    // [M] 取走某轨经命令环收到的远程优先级(§3.4 remoteSetPriority)。返回 false = 该轨无待应用值;
    // 返回 true 后该值被清空(取走即消费,不重复应用)。命令在 tick() 的 consumeCommands 里入队。
    bool takeRemotePriority(u32 channel, u32& valueOut);

    // [M] [J150] 读某轨 Input 经 ctrl 段轨道名区带来的 DAW 轨道名(UTF-8,非空)。三道门全过才返回 true:
    //   ① 该轨此刻「已连接」—— 与 UI 连接灯同一判据 `isConnectedForDisplay(channelConn(...))`;
    //      掉线的轨不采信任何名字(调用方因此「保留最后一次的名字」,见 IPC_CONTRACT §4 轨道名区);
    //   ② 条目归属:条目里的 owner_heartbeat_ms == 该 slot 此刻的 heartbeat_ms —— 离开的 Input 留下的
    //      旧条目在新主人第一次写心跳后即失配;
    //   ③ 条目可读(写过、没撕裂、严格 UTF-8)且非空(空串 = 宿主没给轨道名)。
    // 任何一道不过 → false,调用方本拍什么都不做。
    bool readOwnedTrackName(u32 channel, u64 nowMs, std::string& out) const;

    // ---- 特征拉取(04 §3.3;采集覆盖的数据面)----------------------------------------
    // Input 每块把特征写进本组 feat 段,Output [M] 25Hz 增量拉进 FrameStore —— 这条读侧此前
    // 完全没接线(FeatPuller/FrameStore 只在 tests/ 里出现),于是 Output 永远拿不到覆盖数据,
    // 「已分析区域共 0 段」且分析按钮恒置灰(T37 三轮 A 族 L-6)。
    //
    // 特征权威存储(04 §3.1):按 channel 独立分页量化存储 + coverage 记账。桥面覆盖率读它。
    const analysis::FrameStore& frameStore() const noexcept { return frameStore_; }
    analysis::FrameStore& frameStore() noexcept { return frameStore_; }
    // 特征 hop 时长(ms):秒 ↔ hop 换算的唯一真源(桥面按它折算范围与覆盖率)。
    static constexpr u32 featHopMs() noexcept { return kFeatHopMs; }

    // ---- 上游改动的过期检测(04 §4.5 fingerprint watchdog)--------------------------
    // 该轨「上游音频与已采集特征不一致」= 桥面 §2.8 channels[].stale。只提示,不自动失效、
    // 不阻断任何操作。数据来自 Input [M] 经命令环上报的 kFpReport(consumeCommands 消费)。
    bool channelStale(u32 channel) const { return fpWatch_.stale(channel); }
    // 诊断/测试:该轨已比对 tile 数与已定谳失配 tile 数。
    u32 fpTilesChecked(u32 channel) const { return fpWatch_.tilesChecked(channel); }
    u32 fpTilesMismatched(u32 channel) const { return fpWatch_.tilesMismatched(channel); }
    // 重采集/清除覆盖后清账(打洞/整轨作废处调用):旧的失配定谳不该跨过一次重采集。
    void resetChannelStale(u32 channel) { fpWatch_.resetChannel(channel); }

    // [SL-254 / J95①] 宿主宣告的离线(非实时)渲染态。由 ScvbOutputAudioProcessor 从
    // `isNonRealtime()` 同步下来;为真时交接不走 [M] 的墙钟:[A] 自己判定、读到就注入、读到才让 Input 静音,
    // Output 读到的那一块整块替换总线,Input 在它自己的下一块静音(offlineInjectMask / offlineConfirmInjected)。
    // 理由与禁止「仅样本闸」的实测见宪法 ADR.md [J32→ADR-002] J95① 补注,交接的现行说法见 IPC_CONTRACT §4。
    // [M] 和 [A] 都可能调(宿主可以在 prepare 之后才切离线标志):只动原子量,不分配。
    void setNonRealtime(bool on) noexcept
    {
        nonRealtime_.store(on, std::memory_order_relaxed);
        for (auto& source : sources_)
        {
            source.setLeadUnbounded(on);
        }
    }
    bool nonRealtime() const noexcept { return nonRealtime_.load(std::memory_order_relaxed); }

    // [M] 布防的**时间维**(契约 §1 setCaptureEnabled:ON = 对 {enabled 轨} × {global.range} 布防)。
    // 落到 ChannelFrames::setGate —— 写入口按 hop ∈ gate 判,范围外静默丢弃、不记账。
    // 不设这道门的话特征按整条时间线累计,内嵌特征的 8MB 预算会先于功能问题暴露。
    // follow 档传全域即可(follow 的语义就是不限范围)。
    void setFeatureGate(analysis::HopRange gate) noexcept { featureGate_ = gate; }

    // [M] 布防的**轨维**([J87] 04 §4.2 ①「落在选区外或未勾选轨的 hop 一律丢弃不记账,
    // 时间维与轨维同为硬约束」)。0 = 不限轨(常态:轨维在 Input 侧按广播区 enabled 位布防);
    // 非 0 = 局部重采集布防期的选中轨掩码,只有这些轨会被拉取记账。
    // 未选中轨**不是**跳过不动:pullTick 会拿空 gate 把它们的读游标推到写头(排空但不写),
    // 否则撤防后那段积压会被补拉进来,把选区外的既有特征覆盖掉 —— 正是本卡要守住的性质。
    void setFeatureTrackMask(u32 mask) noexcept { featureTrackMask_ = mask & 0x7FFFu; }
    u32 featureTrackMask() const noexcept { return featureTrackMask_; }

    // [SL-240] 布防重采集期 = 用户明说「这段素材要换」⇒ 写特征时同时作废旧 VAD 判决。
    // 与 setFeatureGate 同一条下发通道(pullFeatures 每拍逐轨应用)。常态 false:
    // 采集开着又放一遍同一段音频不是换素材,判决不该被抹掉(见 ChannelFrames::write)。
    void setFeatureVadInvalidate(bool on) noexcept { featureVadInvalidate_ = on; }
    bool featureVadInvalidate() const noexcept { return featureVadInvalidate_; }

    // [M] 立刻按**当前**门控补拉一次(不等下一拍 25Hz tick)。
    // 唯一用途:布防生效**之前**把积压清干净(见 armRecapture)。未选中轨在布防期走 drainOnly,
    // 游标直接跳到写头 —— 若布防那一刻读方本来就落后(离线快速渲染会),那段**布防前**就该
    // 记账的积压会被一起丢掉,而它属于「选区外既有特征」,不该少(PR #131 评审 pr-agent)。
    // 先按旧门控补拉、再换门控,这条缝就没了。
    //
    // 边界(评审建议⑥):这一发同样受 pullIncremental 的 kMaxBurstHops(每轨每拍 256 hop
    // ≈2.56s)约束。正常交互下布防时消息线程活着、积压 ≤256 hop,一发就清干净;只有
    // 「消息线程被阻塞 >2.56s 之后紧接着布防」这种边界才可能残留,那时残余仍会被 drainOnly
    // 丢掉。要彻底,得改成循环补拉到追上写头 —— 但那会在 [M] 上引入一个无界循环,
    // 代价比它挡的边界大,故留在这里如实登记,不做。
    void flushFeaturePull() { pullFeatures(); }

    // [M] 聚合用([J09] 全局小节 / 看门狗)。gapCount 是**进程寿命累计值**(ctrl 全局小节与诊断用)。
    u32 gapCount(u32 channel) const;

    // [M] 桥面 scvb.conn.misalignCount 的数据面:**本次失准发作**内的缺口数 —— 该轨连续
    // kMisalignRecoverMs 无新缺口(evaluateChannels 判定 !misaligned)、数据在推进,且 [A-6] 自最近一笔缺口
    // 以来确实读到过数据(正向在场,positivePresence)即归零。累计值不适合直接上桥:
    // 它只增不减,起播抖一次就把「路由失准」横幅永久钉住,恢复健康也撤不下来(T37 三轮 A 族)。
    u32 misalignCountRecent(u32 channel) const;
    // [A-6] 该轨读方成功读出的块数(ShmRingMixSource::readOkCount,进程寿命累计;测试 / 诊断用)。
    // 失准恢复要求自上一笔缺口以来读成功过(ShmRingMixSource::readOkSinceLastGap,正向在场),见 positivePresence。
    u32 readOkCount(u32 channel) const;
    u64 writeHead(u32 channel) const;
    u64 epoch(u32 channel) const;

    // [A] 停摆看门狗存活计数([J52]):processBlock 首行 fetch_add。
    void bumpBlockCounter() noexcept { blockCounter_.fetch_add(1, std::memory_order_relaxed); }

    // 时间线健康前置(§4.2 [J51]):[M] 判定连续无时间线 ≥0.5s → 清空 mask(Inputs 走 J12 直通)。
    void forceClearMask() noexcept;
    void forceSetConnectedMaskBit(u32 channel);

private:
    OutputClaimState openAndClaim(u64 nowMs);
    void attachAudioRings();
    // [SL-486] 已绑定 channel 的几何快照对账:段头几何被 Input 侧原地改写过(mono⇄stereo /
    // 采样率重配置)时在 [M] 线程用同一 header/data 重绑,否则读侧一直用旧 stride 解码。
    void refreshAudioGeometry(std::size_t idx);
    void attachFeatRings(); // 只读 attach 本组 feat 段并绑 FeatPuller(与 attachAudioRings 同构)
    void pullFeatures(); // [M] 25Hz 增量拉取 → frameStore_(只拉在线轨)
    void releaseSegments();
    void releaseHandle(SegmentHandle& handle);
    void releaseSlot();
    void resetChannelTracking() noexcept;
    void evaluateChannels(u64 nowMs);
    // [A-6] 失准恢复的正向在场判据(evaluateChannels 每拍每轨调一次;wasInjected = 上一拍发布的 injectMask 里有它)。
    bool positivePresence(std::size_t idx, bool wasInjected, u64 nowMs) noexcept;
    // [A] 第一块的判定,见 offlineInjectMask。
    u32 offlineStartVerdict(const InputSlot* inputs) const noexcept;
    // [M] 占槽成功后把本实例的 OutputSlot / InputSlot 表发布给 [A](offlineInjectMask 用);release / changeGroup 时清空。
    void noteClaimedForOffline() noexcept;
    // [A] 走带刚起时这一块就能接上哪些轨(见 noteBlockTransport)。
    u32 realtimeStartVerdict(int64_t t0) const noexcept;
    u32 startReachable() const noexcept
    {
        return startMask_.load(std::memory_order_relaxed) & reachableMask_.load(std::memory_order_acquire);
    }
    // [A] [M] 已经置了 connected 位、这一组又全部静音了:这一块就能读的轨。判据见 OutputSession.cpp。
    u32 mutedHandoff() const noexcept;
    // [A] 某一块开头看到的各轨的代。ring = 当时的绑定(空 = 没绑上):绑定换过就不是同一条环的代,不能比。绑定对象由
    // sources_ 保活到进程结束,地址不会复用,只比指针、不解引用。
    struct EarlyEpochs
    {
        bool valid = false;
        int64_t t0 = 0;
        std::array<const AudioRingBinding*, kMaxChannels> ring{};
        std::array<u64, kMaxChannels> epoch{};
        std::array<int64_t, kMaxChannels> head{}; // 写头
        u32 aligned = 0; // 写头正好在这一块块尾的轨:读写两边的位置对得齐
        u32 settled = 0; // 写方在这一块的换代已经看到了、也写完了(或者这一块它本来就不换代)的轨,才能当基线
    };
    u32 earlyStartVerdict(const EarlyStartBlock& b, const EarlyEpochs& now) noexcept;
    void refreshGlobalInfo(u64 nowMs);
    void consumeCommands(u64 nowMs);

    ISegmentBackend& backend_;
    u32 pid_;
    u32 groupId_ = kOutputDefaultGroup;
    u32 sampleRate_ = 0;
    u32 maxBlock_ = 0;
    // claim 态([M] 写 / [A] 经 state() acquire-load;processBlock 据此判 observer)。
    std::atomic<OutputClaimState> state_{OutputClaimState::kUnavailable};
    static_assert(decltype(state_)::is_always_lock_free, "OutputSession::state_ 必须 lock-free(§8 实时线程纪律)");

    Registry registry_;
    CtrlPlane ctrl_;
    std::array<ShmRingMixSource, kMaxChannels> sources_{}; // index = channel-1
    std::array<SegmentHandle, kMaxChannels> audioHandles_{};
    std::vector<SegmentHandle> pendingSegments_;

    // 特征读侧([M] 独占;音频线程不触):feat 段只读映射 + 增量拉取游标 + 权威存储。
    std::array<SegmentHandle, kMaxChannels> featHandles_{};
    std::array<bool, kMaxChannels> featBound_{};
    FeatPuller featPuller_;
    analysis::FrameStore frameStore_;
    // fingerprint watchdog 的比对账本([M] 独占;基线现算自 frameStore_,不占持久化字段)。
    analysis::FingerprintWatch fpWatch_{kMaxChannels};
    std::atomic<bool> nonRealtime_{false}; // [SL-254] 宿主离线渲染态([M] 写 / [M] 读)
    // 布防时间维(§1 setCaptureEnabled);默认全域 = 不门控。
    analysis::HopRange featureGate_{0, std::numeric_limits<u64>::max()};
    // 布防轨维([J87] 04 §4.2);默认 0 = 不限轨。
    u32 featureTrackMask_ = 0;
    bool featureVadInvalidate_ = false; // [SL-240] 见 setFeatureVadInvalidate()

    // [A] 只读的注入掩码(bit{N-1} = channel N 可注入混音);[M] 25Hz 写。
    std::atomic<u32> injectMask_{0};
    // [A-8] 保持在线的挂起轨(见 stalledMask());[M] 25Hz 写,与 injectMask_ 同拍。
    std::atomic<u32> stalledMask_{0};
    // 离线路径读哪些轨(见 offlineInjectMask)。0 = 这次 prepare 之后还没判过,由 [A] 在第一块自己判;
    // 判过之后恒带 kOfflineJudged:[A] 判的那一次,或者 Output 跑起来之后 [M] 每拍发布的那一份。
    static constexpr u32 kOfflineJudged = 1u << 31;
    std::atomic<u32> offlineReadyMask_{0};
    // [M] 上一拍判定为可达的轨(不看走带,也不看挂起);带 kOfflineJudged = 这次 prepare 之后判过。起播判定用。
    std::atomic<u32> reachableMask_{0};
    // [M] 上一拍走带在跑,injectMask_ 已经按「在跑」发布过。起播判定到这里就交还给 injectMask_。
    std::atomic<u32> tickSawPlaying_{0};
    // [M] 上一拍看到的:走带停着,这些轨的写头正好领先 Output 停的位置不到一块(或者上一拍是这样、这一拍写方已经
    // 从这里起播先走了,见 evaluateChannels)。在 reachableMask_ 之前发布。
    // 停的位置和这份轨掩码装在同一个原子量里,[A] 一次读出来的两样一定是 [M] 同一拍的。分开存的话,停着时挪了位置
    // 那一拍 [A] 可能拿到新位置配旧位置的证据。高 48 位 = 位置 + 1(0 = 没有位置),低 16 位 = 轨掩码。
    static_assert(kMaxChannels <= 16);
    static_assert(std::atomic<u64>::is_always_lock_free);
    std::atomic<u64> stoppedAt_{0};
    // 位置到 2^47(384 kHz 下十一年多)就当没有证据:起播判定照旧等 [M],写方先走一步的那条也不留。
    static constexpr u64 packStoppedAt(int64_t pos, u32 mask) noexcept
    {
        return pos < 0 || pos >= (int64_t{1} << 47) ? 0 : (static_cast<u64>(pos + 1) << 16) | (mask & 0xFFFFu);
    }
    static constexpr int64_t stoppedAtPos(u64 packed) noexcept { return static_cast<int64_t>(packed >> 16) - 1; }
    static constexpr u32 stoppedAtMask(u64 packed) noexcept { return static_cast<u32>(packed & 0xFFFFu); }
    // [A] 读写;[M] 只在 prepare 里清(setStateInformation 会在音频运行时走到 prepare,所以是原子量)。清和 [A] 撞了也无妨:
    // prepare 先清了 reachableMask_,[M] 判过之前 startReachable 都是 0。
    std::atomic<bool> blockWasPlaying_{false};
    std::atomic<u32> startMask_{0};
    bool startWindowOpen_ = false; // 只有 [A]:mixSource 的起播窗口现在开着
    std::array<u64, kMaxChannels> sceneEpoch_{}; // 只有 [A]:sampleStartScene 上一块看到的代
    // 起播时先接(noteEarlyStart)。下面全部只有 [A] 碰;[M] 要让它们作废(prepare / changeGroup / release)只加 startGen_,
    // [A] 每块开头看一眼,变了就自己清:setStateInformation 会在音频运行时走到 prepare,两边不能写同一个量。
    std::atomic<u32> startGen_{0};
    static_assert(std::atomic<u32>::is_always_lock_free);
    u32 earlyGen_ = 0;
    bool earlyRunning_ = false; // 上一块在跑
    bool earlyMoved_ = false; // 上一块没在跑,位置却挪了
    bool earlyHasPos_ = false;
    int64_t earlyLast_ = 0; // 上一块的位置与它的尾
    int64_t earlyNext_ = 0;
    EarlyEpochs earlySeen_; // 上一块看到的
    EarlyEpochs earlyBeforeMove_; // 上一块挪了位置时,挪之前那一块看到的
    EarlyEpochs earlyBase_; // 这次起播的基线,起播时定格
    int64_t earlyRunT0_ = 0;
    bool earlyRunOpen_ = false;
    bool earlyFirstBlock_ = false;
    bool earlyTaken_ = false;
    u32 earlyMask_ = 0;
    u32 earlyWindows_ = 0; // 读方的先接窗口开着的轨
    u32 earlyLate_ = 0; // 这一次起播里见过「写方还没换代」的轨:它比 Output 起得晚
    u32 earlyWhy_ = 0;
    // [A] 第一块判定用:这次 prepare 的时刻(音频线程没有时钟,心跳新鲜度按它算)与采样率。
    std::atomic<u64> preparedAtMs_{0};
    std::atomic<u32> preparedSampleRate_{0};
    // 本实例已占用的 OutputSlot 与同一段里的 InputSlot 表,给音频线程用(Registry 的访问器不是给 [A] 调的)。
    // [M] 发布,未占用时为空。旧映射有 500ms 宽限期,音频线程块内用完不跨块持有。
    std::atomic<OutputSlot*> claimedSlot_{nullptr};
    std::atomic<InputSlot*> claimedInputSlots_{nullptr};
    static_assert(decltype(claimedSlot_)::is_always_lock_free && decltype(claimedInputSlots_)::is_always_lock_free,
                  "离线路径的槽指针必须 lock-free(§8)");
    // 最近一次 prepare 时的 blockCounter_:相等 = 这次 prepare 之后 Output 一块都还没跑。
    // prepare 写,evaluateChannels 读,两边都在 [M]:和 sampleRate_ 同一口径(REAPER 开始渲染时也在主线程调 prepare,实测)。
    u64 blockCounterAtPrepare_ = 0;
    // [A] fetch_add 的存活计数;[M] 读(停摆看门狗)。
    std::atomic<u64> blockCounter_{0};

    // 配置态([M] 写 / [A] 或全局小节读)。
    std::atomic<u32> captureEnabled_{0};
    // 本类自己的缺省。插件里的初值不看它:ScvbOutputAudioProcessor 构造时按自己的 outputEnabled_ 同步一次
    // ([J169] 新插实例为关)。
    std::atomic<u32> outputEnabled_{1};

    // [M] per-channel 状态。
    std::array<bool, kMaxChannels> onlinePrev_{};
    std::array<bool, kMaxChannels> hbStalePrevTick_{}; // 离线:上一拍这一轨心跳已陈旧,见 evaluateChannels
    // 最近一拍实时判定的时刻,见 evaluateChannels 的 offlineFrom。
    u64 lastRealtimeTickMs_ = 0;
    std::array<u64, kMaxChannels> onlineSinceMs_{};
    std::array<u64, kMaxChannels> misalignedSinceMs_{};
    std::array<u32, kMaxChannels> lastGapCount_{};
    // 本次失准发作的起算点:恢复健康(!misaligned)时对齐到当前累计值,于是
    // misalignCountRecent = gapCount - baseline 归零。
    std::array<u32, kMaxChannels> misalignBaseline_{};
    // [#459] 实时「缺口之后持续读不到」的确认(判据见 kMisalignExcludeConfirmMs 与 evaluateChannels)。
    // [M] 独占,同 onlinePrev_。unreadMarked_ = 本轨此刻「失准 ∧ 自最近一笔缺口以来一块都没读到」,已起算;
    // 起算那一拍的时刻与 readOkCount 记在后面两个数组里。起算之后读到过一块(readOkCount 变了)
    // 就作废、重新起算。
    std::array<bool, kMaxChannels> unreadMarked_{};
    std::array<u64, kMaxChannels> unreadSinceMs_{};
    std::array<u32, kMaxChannels> unreadOkAtMark_{};
    // 已判持续读不到、退出注入集:闩到失准窗走完(!misaligned,不等横幅归零)。退出之后 [A] 通常不再读它(上一段
    // 没读到,没有淡出可续);只有 [M] 判定与发布之间 [A] 恰好读到一块时才进「释放中」、再读 80 ms,闩住是防那几块读到了
    // 让它下一拍就回来(否则 connected_mask 抖一拍、混音淡出又淡入)。
    std::array<bool, kMaxChannels> excludedLatched_{};
    // [A-6] 正向在场的兜底(见 positivePresence):上一拍的 readAttemptCount;本轨「在注入集里、读方一次都没被调用」
    // 这段从何时起(被读了 / 不在注入集里就重新起算)。「自最近一笔缺口以来读到过」由读方自己记(readOkSinceLastGap)。
    std::array<u32, kMaxChannels> lastReadAttempts_{};
    std::array<u64, kMaxChannels> unreadInjectedSinceMs_{};
    std::array<u64, kMaxChannels> lastWriteHead_{};
    std::array<u64, kMaxChannels> lastWriteHeadChangeMs_{};
    // 停流(CH_SUSPENDED)独立成一条上桥状态(ChannelConnInfo::suspended),**不并进失准计数**。
    // 写头冻结不再由 ShmRingMixSource 计缺口(那会让静音段的 500ms 判定窗每块都记一笔,
    // 就是 v5 实测 P1-7 的「偶发短暂失准」);但持续停流仍必须对用户可见 —— scvb.conn 里
    // 除 misalignCount 外没有第二个「这条轨没在出数据」的位。于是改成:短停(<500ms)零信号,
    // 一旦坐实挂起就记一笔并在挂起期间持续刷新发作时刻,警告不会因「不再有新缺口」自行到期。
    // 上一拍看到的「写头停滞造成的失败读」笔数。停流要记账,除写头冻结外还必须**确有失败读** ——
    // 否则走带一停(所有轨的写头都冻住,而 Output 照常读到已写区、一次都不失败)就会
    // 全 15 轨同时报停流。
    std::array<u32, kMaxChannels> lastStallFail_{};
    // 本段写头停滞期内是否出现过饿读(写头一推进即作废)。见 .cpp 里的跨拍留存说明。
    std::array<bool, kMaxChannels> starvingSeen_{};
    // 停流发作是否已开场。开场要「写头冻结 + 确有饿读」两个条件同时成立;**维持**只要写头
    // 还冻着即可 —— 一旦本轨因停流退出注入集,read() 就不再被调用,饿读自然停止增长,
    // 再要求它就等于让警告在故障持续期间自己到期(v4 实测 P0-2 的假恢复正是这个形状)。
    std::array<bool, kMaxChannels> stallEpisode_{};
    bool transportPlaying_ = false;
    int64_t transportPosition_ = -1;

    u64 lastGlobalInfoMs_ = 0;

    // [M] 命令环派发结果:Input 远程改优先级的待应用值(§3.4)。桥层每拍 takeRemotePriority 取走
    // 并落 Output 的 runtime state —— 配置真源在 Output(ADR-004),session 只做投递,不自己存配置。
    std::array<u32, kMaxChannels> pendingPriority_{};
    std::array<bool, kMaxChannels> hasPendingPriority_{};
};

} // namespace scvb::output
