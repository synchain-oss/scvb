// SPDX-License-Identifier: GPL-3.0-or-later
#include "output/OutputSession.h"

#include <algorithm>
#include <limits>

namespace scvb::output
{

namespace
{
std::wstring audioFullName(u32 group, u32 channel)
{
    return L"Local\\" + segmentLogicalName(group, SegmentKind::kAudio, channel);
}

std::wstring featFullName(u32 group, u32 channel)
{
    return L"Local\\" + segmentLogicalName(group, SegmentKind::kFeat, channel);
}

// 文件级空源:音频线程经 mixSource(非法 channel)访问时,不经过 magic-static 守卫(实时线程禁锁)。
ShmRingMixSource gEmptyMixSource;
} // namespace

OutputSession::OutputSession(ISegmentBackend& backend, u32 pid)
    : backend_(backend), pid_(pid), registry_(backend, groupId_), ctrl_(backend, groupId_)
{
}

OutputSession::~OutputSession()
{
    releaseSlot();
    releaseSegments();
}

OutputClaimState OutputSession::prepare(u32 sampleRate, u32 maxBlock, u64 nowMs)
{
    sampleRate_ = sampleRate;
    maxBlock_ = maxBlock;
    startGen_.fetch_add(1, std::memory_order_release); // 先接的旧状态由 [A] 自己清,见 noteEarlyStart
    blockCounterAtPrepare_ = blockCounter_.load(std::memory_order_relaxed);
    offlineReadyMask_.store(0, std::memory_order_release);
    reachableMask_.store(0, std::memory_order_release);
    blockWasPlaying_.store(false, std::memory_order_relaxed);
    startMask_.store(0, std::memory_order_relaxed);
    preparedAtMs_.store(nowMs, std::memory_order_release);
    preparedSampleRate_.store(sampleRate, std::memory_order_release);
    const OutputClaimState st = openAndClaim(nowMs);
    // 离线这一轮 connected 位只由读到数据的块置。没有 release 的重新 prepare 不走 claim 里的清零,上一轮的位要在这里清:
    // 留着的话 Input 第一块就静音,而这个 Output 可能根本读不到它。
    if (nonRealtime() && st == OutputClaimState::kActive)
    {
        registry_.clearConnectedMask();
    }
    return st;
}

void OutputSession::heartbeat(u64 nowMs)
{
    if (state_.load(std::memory_order_relaxed) == OutputClaimState::kActive)
    {
        registry_.heartbeatOutput(nowMs);
    }
}

OutputClaimState OutputSession::openAndClaim(u64 nowMs)
{
    // 确保 registry 映射到本实例 group_id 所属组(setGroupId 可在首次 prepare 前改组)。
    if (registry_.group() != groupId_)
    {
        const auto gr = registry_.changeGroup(groupId_);
        if (gr == Registry::ClaimResult::kAbiMismatch)
        {
            state_.store(OutputClaimState::kAbiMismatch, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
        if (gr != Registry::ClaimResult::kClaimed)
        {
            state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
    }
    else if (!registry_.isOpen())
    {
        const auto r = registry_.open();
        if (r == Registry::ClaimResult::kAbiMismatch)
        {
            state_.store(OutputClaimState::kAbiMismatch, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
        if (r != Registry::ClaimResult::kClaimed)
        {
            state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
    }

    // ctrl 段:Output 主实例写广播/全局小节、消费命令环(owner 角色)。
    if (ctrl_.group() != groupId_)
    {
        const auto cr = ctrl_.changeGroup(groupId_);
        if (cr == InitResult::kAbiMismatch)
        {
            state_.store(OutputClaimState::kAbiMismatch, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
        if (cr != InitResult::kOk)
        {
            state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
    }
    else if (!ctrl_.isOpen())
    {
        const auto cr = ctrl_.open();
        if (cr == InitResult::kAbiMismatch)
        {
            state_.store(OutputClaimState::kAbiMismatch, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
        if (cr != InitResult::kOk)
        {
            state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
            return state_.load(std::memory_order_relaxed);
        }
    }

    // 停摆看门狗注入源(blockCounter / write_head / connected_mask)。
    ctrl_.setBlockCounterSource([this] { return blockCounter_.load(std::memory_order_relaxed); });
    ctrl_.setWriteHeadSource([this](u32 ch) { return writeHead(ch); });
    ctrl_.setConnectedMaskSource([this] { return registry_.connectedMask(); });

    const auto cr = registry_.claimOutput(pid_, nowMs);
    if (cr == Registry::ClaimResult::kConflict)
    {
        state_.store(OutputClaimState::kObserver, std::memory_order_release);
        stalledMask_.store(0, std::memory_order_release);
        injectMask_.store(0, std::memory_order_release);
        return state_.load(std::memory_order_relaxed);
    }
    if (cr != Registry::ClaimResult::kClaimed)
    {
        state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
        return state_.load(std::memory_order_relaxed);
    }
    state_.store(OutputClaimState::kActive, std::memory_order_release);
    noteClaimedForOffline();
    attachAudioRings();
    return state_.load(std::memory_order_relaxed);
}

void OutputSession::attachAudioRings()
{
    // 幂等:只 attach 尚未绑定且 slot 活跃的 channel(attach 失败由 [M] 25Hz 重试)。
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        const std::size_t idx = static_cast<std::size_t>(ch - 1);
        if (sources_[idx].bound())
        {
            refreshAudioGeometry(idx); // [SL-486] 已绑定 ≠ 快照还对,见函数注释
            continue;
        }
        if (audioHandles_[idx].valid())
        {
            continue; // 句柄在途(宽限期),不重复 attach
        }
        InputSlot* slot = registry_.inputSlot(ch);
        const bool slotActive = slot != nullptr && slot->state.load(std::memory_order_acquire) == kSlotActive;
        if (!slotActive)
        {
            continue;
        }

        // 只读 attach(01 §4.0):openExisting + initHeader(allowOverwrite=false),严禁写。
        SegmentView av;
        if (backend_.openExisting(audioFullName(groupId_, ch), av) != InitResult::kOk)
        {
            continue;
        }
        auto* ah = static_cast<AudioRingHeader*>(av.base);
        const auto ir = backend_.initHeader(av, &ah->magic, &ah->abi, nullptr, sizeof(AudioRingHeader),
                                            /*initData=*/{}, /*allowOverwrite=*/false);
        if (ir != InitResult::kOk)
        {
            backend_.unmap(av);
            continue;
        }
        float* adata = reinterpret_cast<float*>(ah + 1);
        audioHandles_[idx] = SegmentHandle(std::move(av), &backend_);
        sources_[idx].bind(ah, adata);
    }
}

void OutputSession::refreshAudioGeometry(std::size_t idx)
{
    // [SL-486](SL-482 的 Output 侧镜像)读侧几何快照必须跟着段头几何走。
    // Input 侧的 rebuildAudioGeometry / createSegments 会**原地改写**共享段头的
    // sample_rate/channels(J57 允许的合法操作,用户在 DAW 里把一条轨 mono⇄stereo 就会发生),
    // 而 attachAudioRings 从前对「已 bound」的 channel 一律跳过、全仓唯一 unbind 的
    // releaseSegments 只在改组/release/析构时调 —— Output 插件自己不会随 Input 重新 prepare
    // 跟着重绑。于是 ShmRingMixSource 的 stride 一直用 bind 那一刻的旧 channels 解码新几何的
    // 数据:用户听到的是真实的音频撕裂(升/降八度的噪音),不只是 ST 角标显示错;要恢复得重载
    // Output 插件。InputSlot 里没有 channels 字段,evaluateChannels 的 srMatch 天生够不到这一维。
    //
    // 重绑在 [M] 线程做是安全的:ShmRingMixSource::bind 是「不可变快照 + release-store」发布,
    // 旧绑定由 owned_ 保活到进程结束,音频线程 read() 每块 acquire 一次、靠**绑定指针变化**
    // 自己重置代际状态 —— 音频线程仍然只按快照寻址、从不按段头几何寻址(几何纪律未被放宽;[A-5] 起
    // 音频线程每块按值比对段头 channels、不一致整块不读,只比对不寻址,见 ShmRingMixSource::read)。
    const AudioRingBinding* b = sources_[idx].acquire();
    if (b == nullptr || !b->bound || b->header == nullptr || b->data == nullptr)
    {
        return;
    }
    // 段头几何是三个 plain u32(非原子)。这里是 [M] 线程按值比对,不是音频线程回读:
    // 理论上能读到 Input 正写到一半的撕裂组合(新 sr + 旧 channels)。该窗无害且自愈 ——
    // 段恒按 stereo 容量创建、ring_frames 恒为 kDefaultRingFrames,所以 channels 读成 2 也不
    // 越界(mono 只用前半);下一拍 25Hz(≤40ms)再比一次就纠正。相比修前的「错到 Output
    // 卸载为止」是严格收敛。
    // 离线下只有采样率变了不重绑:宿主按别的采样率导出时 Output 先 prepare,绑到的是 Input 还没改的旧值。
    // 读方按 channels 和 ring_frames 寻址,采样率只影响宽限长短;这时重绑会丢掉已经下好的锚,而 Input 已经静音了。
    if ((b->header->sample_rate == b->geo.sampleRate || nonRealtime()) && b->header->channels == b->geo.channels &&
        b->header->ring_frames == b->geo.ringFrames)
    {
        return; // 快照仍与段头一致:不重绑(重绑会往 owned_ 里再压一份,只在真变了时才做)
    }
    sources_[idx].bind(b->header, b->data);
}

void OutputSession::attachFeatRings()
{
    // 与 attachAudioRings 同构的只读 attach:openExisting + initHeader(allowOverwrite=false)。
    // 幂等,失败由 [M] 25Hz 重试。特征段与音频段同生命周期(InputSession 一起建/一起放)。
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        const std::size_t idx = static_cast<std::size_t>(ch - 1);
        if (featBound_[idx] || featHandles_[idx].valid())
        {
            continue;
        }
        InputSlot* slot = registry_.inputSlot(ch);
        if (slot == nullptr || slot->state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue;
        }

        SegmentView fv;
        if (backend_.openExisting(featFullName(groupId_, ch), fv) != InitResult::kOk)
        {
            continue;
        }
        auto* fh = static_cast<FeatHeader*>(fv.base);
        const auto ir = backend_.initHeader(fv, &fh->magic, &fh->abi, nullptr, sizeof(FeatHeader),
                                            /*initData=*/{}, /*allowOverwrite=*/false);
        if (ir != InitResult::kOk)
        {
            backend_.unmap(fv);
            continue;
        }

        // 几何快照纪律(04 §3 / FeatRing.h 头注):capacity 在 attach 时读一次进绑定,
        // 此后只用快照做索引模数,绝不回读段头。
        const u32 capacity = fh->capacity_hops;
        if (capacity == 0)
        {
            backend_.unmap(fv);
            continue; // 写方尚未初始化几何:下一拍重试
        }
        const FeatFrame* fdata = reinterpret_cast<const FeatFrame*>(fh + 1);
        featHandles_[idx] = SegmentHandle(std::move(fv), &backend_);
        featPuller_.bind(ch, fh, fdata, capacity);
        featBound_[idx] = true;
    }
}

void OutputSession::pullFeatures()
{
    // ChannelFrames 默认 readOnly=true(写入口静默丢弃、不记账)。采集开关就是那把闸:
    // 开 → 允许记账;关 → 回只读,已采集的覆盖保留不动(ADR-007 采集 OFF 只读语义)。
    // 不开闸的话拉取会一路成功却什么都没写进去,覆盖率恒 0。
    const bool capturing = captureEnabled_.load(std::memory_order_relaxed) != 0;
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        auto& frames = frameStore_.channel(ch);
        frames.setReadOnly(!capturing);
        // 布防时间维(§1 setCaptureEnabled):范围外的 hop 静默丢弃、不记账。
        frames.setGate(featureGate_);
        // [SL-240] 与门控同一拍下发:只有布防重采集期才让写入顺手作废旧 VAD 判决。
        frames.setVadInvalidateOnWrite(featureVadInvalidate_);
    }
    if (!capturing)
    {
        return; // 采集 OFF:Input 也不写 feat 段,连拉都省了
    }

    // timeGate 与写入口的 gate 同一个范围(pullIncremental 也据它裁剪);selectedMask 常态为 0 =
    // 不限轨(轨维在 Input 侧按广播区的 enabled 位布防,不重复门控),局部重采集布防期换成选中轨
    // 掩码([J87] 04 §4.2 ①:时间维与轨维同为硬约束);activeMask = 本组 connected_mask,
    // 只拉在线轨(04 §3.3)。
    // [SL-485] 拉取前先记下哪些轨是空的(无覆盖)—— 采集采样率只在「空轨第一次落账」时记,理由见下。
    u32 emptyBefore = 0;
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        if (frameStore_.channel(ch).coverage().empty())
        {
            emptyBefore |= (1u << (ch - 1));
        }
    }
    const u32 refreshed = featPuller_.pullTick(frameStore_, featureGate_, featureTrackMask_, registry_.connectedMask());

    // 04 §4.5:哪条轨拉到了新特征,哪条轨的旧失配定谳就作废 —— 基线正在被改写,拿它得出的
    // 结论不再成立。这是「⚠ 提示 → 用户重采集 → 提示撤下」闭环里唯一走得通的一跳:重采集
    // 期间采集是 ON 的,而采集 ON 期间 Input 一条 fp_report 都不发,自愈路径此时是断的。
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        if ((refreshed & (1u << (ch - 1))) != 0)
        {
            fpWatch_.resetChannel(ch);
            // [SL-485] 采集采样率只在这条轨**原本是空的**时记成当前值。与上面 fingerprint 的
            // 「拉到新特征即作废」不同:那是软提示,这是硬失效 —— 采集率是整轨一个标量,而这一拍
            // 只改写了拉到的那几个 hop。非空轨上重采一段(布防选区,或采集开着只播了几秒)就把
            // 整轨记成当前值的话,⚠ 撤下而没重采的部分照旧按旧采样率漂移 8.8%,正是本卡要根除的
            // 静默漂移。所以撤下 ⚠ 的路径是:清除这条轨的采集数据(轨变空)→ 在当前采样率下重采。
            if (sampleRate_ > 0 && (emptyBefore & (1u << (ch - 1))) != 0)
            {
                frameStore_.channel(ch).setSampleRate(static_cast<double>(sampleRate_));
            }
        }
    }
}

void OutputSession::evaluateChannels(u64 nowMs)
{
    // [KI-6] 停摆看门狗的 hold:被闩住的轨本拍不上线 —— connected_mask 不置位、不注入(online 与 inject
    // 同一个闸,inject 只在 online 分支里算)。修前 tick() 先在这里按在线判据把位置回去、再让看门狗清,
    // 看门狗进入 tripped 后每拍直接返回,于是 mask 只空一拍、下一拍又被置回(H5):Input 的 5s 滞回永远
    // 等不满,宿主停调 Output 期间人声一直无声。被闩期间走 else 分支清 onlinePrev_,所以 hold 释放后
    // 这一轨按「新上线」重走 [J32] 握手(等 muted 确认位或 200ms 才注入)—— 这就是 §4.3-b 让位协议的
    // 「重新静音 + 注入」;CtrlPlane 每 ≥200ms 只放一轨,所以各轨是逐轨接回的。
    //
    // 例外(只在恢复后的让位序列里,停摆期间一律闩):这一轨的 Input 此刻仍报 muted 确认位 —— 停调短于
    // 约 5.5s,它还没等满滞回、没切直通。让位要防的是「直通原声 + 注入混音」叠在一起,而它现在没有原声,
    // 当拍接回不会叠加;排队只会让它白白多静音 (k−1)×200ms(15 轨时末轨约 2.8s)。已经切直通的轨
    // (muted 位已清)照旧排队、逐轨接回。
    // ⚠ 残留上限(PR #379 第 2 轮评审):muted 位是 Input 的 [M] 按**目标档**近似发布的,切直通的同一拍就清
    // (InputProcessor::timerCallback),与这里不同步。停调长度恰好 ≈5.5s、Input 切直通与 Output 恢复落在
    // 同一两拍里时,这里可能读到旧的 muted=1 当拍放行注入、下一拍读到 0 又闩回去 —— ≤1~2 拍(40~80ms)的
    // 「原声 + 混音」叠加加一次 connected 位抖动,之后照常排队接回;量级在 J32 的 200ms 窗之内。另:被放行的
    // 轨仍在 CtrlPlane 的让位序列里占一个 200ms 的位,快照里 muted 轨与直通轨混在一起时直通轨要白等这些位 ——
    // 各轨 Input 同一拍看到位被清、通常同时切换,混合形态基本只出现在上面那个边界上。
    const u32 hold = ctrl_.watchdogHoldMask();
    const bool tripped = ctrl_.watchdogTripped();
    u32 inject = 0;
    u32 stalled = 0;
    u32 ready = 0;
    u32 reachableNow = 0;
    u32 stoppedAtNow = 0;
    const u64 stoppedAtPrevPacked = stoppedAt_.load(std::memory_order_relaxed);
    const u32 stoppedAtPrev = stoppedAtMask(stoppedAtPrevPacked);
    const int64_t stoppedAtPosPrev = stoppedAtPos(stoppedAtPrevPacked);
    u32 withdraw = 0;
    const bool offline = nonRealtime();
    if (!offline)
    {
        lastRealtimeTickMs_ = nowMs;
    }
    // 离线这一轮从什么时候算起,分辨导出之前就没了的 Input 用(见下面 readable)。宿主可以不重新 prepare 就切离线,那时
    // prepare 可能是很久以前的事。不能拿离线的第一拍来算:主线程停够 2 秒之后的那一拍,活着的 Input 心跳也是陈旧的。
    const u64 offlineFrom = std::max(preparedAtMs_.load(std::memory_order_relaxed), lastRealtimeTickMs_);
    // 这次 prepare 之后 Output 还没跑过:离线判定留给 [A] 的第一块。这之间的一拍可能落在 Input 重新 prepare 之前,
    // 那时槽不活跃不代表它不在了。
    const bool outputNotRunYet = blockCounter_.load(std::memory_order_relaxed) == blockCounterAtPrepare_;
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        const std::size_t idx = static_cast<std::size_t>(ch - 1);
        InputSlot* slot = registry_.inputSlot(ch);
        const bool slotActive = slot != nullptr && slot->state.load(std::memory_order_acquire) == kSlotActive;
        const bool hbFresh =
            slot != nullptr && !isStaleDisplay(slot->heartbeat_ms.load(std::memory_order_acquire), nowMs);
        // 离线下心跳陈旧只撤 connected 位,不影响读不读这一轨(导出之前就没了的 Input 除外,见下面 readable)。
        // 撤位也要连续两拍才算:心跳只靠 Input 的 [M] 定时器刷,主线程被 prepare 链或别的插件占住 2 秒之后,这一拍可能
        // 排在 Input 的定时器前面,这不是 Input 没了的证据(两拍都排在前面也可能,#473)。实时路径一拍就算,不变。
        const bool hbGone = !hbFresh && (!offline || hbStalePrevTick_[idx]);
        hbStalePrevTick_[idx] = !hbFresh;
        const bool srMatch = slot != nullptr && slot->sample_rate == sampleRate_;
        const bool bound = sources_[idx].bound();

        // CH_SUSPENDED:write_head 完全停滞 ≥0.5s ∧ 心跳新鲜(宿主跳过该轨处理)。
        // dataAdvancing:该轨最近确有新帧写入 —— 恢复判定要用它,见下。
        // **判定必须排在失准判定之前**:停流要先定下来,它自己就是一条上桥的状态(suspended)。
        bool suspended = false;
        bool dataAdvancing = false;
        if (hbFresh && bound)
        {
            const u64 wh = sources_[idx].writeHead();
            if (!transportPlaying_ && transportPosition_ >= 0)
            {
                const u64 pos = static_cast<u64>(transportPosition_);
                // 宿主按下播放之后、Output 跑到第一块播放块之前,写方已经从这里先算出去一段:REAPER 主轨上的 Output
                // 实测比各轨晚 8–10 ms,这一拍约五分之一的机会落在中间。这时写头离开了停着的位置,Output 却还停着,
                // 上一拍的证据说的仍是这次起播之前,位置没变、写头往前走了,就留着。从别处起播的那一块 Output 的位置
                // 对不上,起播判定照样不接。
                const bool atPos = wh > pos && wh - pos <= maxBlock_;
                const bool ranAhead = wh > pos + maxBlock_ && stoppedAtPosPrev == transportPosition_ &&
                                      (stoppedAtPrev & (1u << (ch - 1))) != 0;
                if (atPos || ranAhead)
                {
                    stoppedAtNow |= (1u << (ch - 1));
                }
            }
            if (wh != lastWriteHead_[idx])
            {
                lastWriteHead_[idx] = wh;
                lastWriteHeadChangeMs_[idx] = nowMs;
                starvingSeen_[idx] = false; // 写头一动,上一段停滞期的饿读证据作废
            }
            else if (nowMs - lastWriteHeadChangeMs_[idx] >= kSuspendStallMs)
            {
                suspended = true;
            }
            dataAdvancing = (nowMs - lastWriteHeadChangeMs_[idx]) < kSuspendStallMs;
        }

        // 停流记账:坐实挂起才记,且**一次挂起只记一笔**。
        // 短停(宿主在 -inf 段挂起 Input 又很快恢复)整个落在 500ms 判定窗内,永远走不到这里 ——
        // 那正是 P1-7 要消掉的误报。持续挂起则每拍刷新发作时刻:本轨退出注入集后 read() 不再被
        // 调用、缺口自然停止增长,只看「无新缺口」会把持续断流判成恢复(v4 实测 P0-2 假恢复)。
        // 开场条件之二:本拍确实有「写头没推到」的饿读。走带停止 / 宿主没在给块时写头同样
        // 冻结,但那时要么读得到数据、要么根本没在读 —— 一笔饿读都不会有,不该报。
        // [A-8] 走带在跑时挂起轨保持在注入集里,read() 每块照调、饿读持续增长,开场判据照旧成立。
        const u32 sf = sources_[idx].stallFailCount();
        if (sf != lastStallFail_[idx])
        {
            starvingSeen_[idx] = true;
        }
        lastStallFail_[idx] = sf;
        // 证据要**跨拍留存**,不能只看「本拍有没有饿读」:挂起坐实的同一拍本轨就退出注入集、
        // read() 随即停调,而 25Hz 的拍与音频块并不对齐 —— 只看本拍的话,挂起恰好落在
        // 「本拍没跑到块」的那一拍上就永远开不了场(实测约一半概率)。

        if (!suspended || !transportPlaying_)
        {
            stallEpisode_[idx] = false; // 写头恢复推进 / 走带停了 → 发作结束
        }
        else if (starvingSeen_[idx])
        {
            stallEpisode_[idx] = true; // 坐实挂起:上桥成 ChannelConnInfo::suspended
        }
        // 注意这里**不再**去刷 misalignedSinceMs_:停流有了自己的位,不必再借失准的灯来亮。

        // 失准判定:gapCount 增长 → 记失准时刻(近 1s 内视为 CH_MISALIGNED;实时下它只管告警,掉线另判,见下面 excluded)。
        const u32 gc = sources_[idx].gapCount();
        if (gc != lastGapCount_[idx])
        {
            misalignedSinceMs_[idx] = nowMs;
            lastGapCount_[idx] = gc;
        }
        // [A-6] 正向在场:自最近一笔缺口以来这一轨确实读出过数据(见 positivePresence)。每拍每轨都要调(它顺带
        // 维护「在注入集里却没被读」的计时),所以单列一行,不放进下面恢复判定的短路里。
        // injectMask_ 此刻还是上一拍发布的值(本拍的在循环之后才写)。
        const bool present =
            positivePresence(idx, (injectMask_.load(std::memory_order_relaxed) & (1u << (ch - 1))) != 0, nowMs);
        // [J95①] 恢复窗是墙钟量,离线下会按倍速放大:导出开头一笔瞬时缺口就能让一轨掉出去几十秒。
        // 所以离线只认读方自己的证据:缺口之后已经读到了,就不算失准。一直读不到的轨照旧算(H3、接线错误)。
        const bool misaligned =
            (nowMs - misalignedSinceMs_[idx]) < kMisalignRecoverMs && (!offline || !sources_[idx].readOkSinceLastGap());

        // [#459] 实时:失准(横幅)与掉线分开。失准窗是按 [M] 看到缺口的那一拍起算的 1 s,修前它直接决定在线 —— 循环回跳
        // 或播放中定位时偶发一块读不到,下一块明明读到了,这一轨也被踢出混音整整 1 s(REAPER anticipative FX 实测)。
        // 现在只有「缺口之后持续读不到」才掉线,三条同时成立:
        //   ① 自 [M] 看到「失准 ∧ 缺口之后一块都没读到」那一拍起算,已满 kMisalignExcludeConfirmMs;
        //   ② 起算以来 readOkCount 没变:读到过一块就重新起算(读一块缺一块的轨不是持续读不到);
        //   ③ 满 kMisalignExcludeConfirmMs 的那一拍或之后,[M] 又看到 gapCount 涨:读方这时还在判「写方在推进却读不到」。
        //      只看①②的话,一笔缺口之后接着一段读方有意不计的读失败(换代交接、写方停着)也会被当成持续读不到踢出去,
        //      循环回跳本身就可能是这个形状;只看「起算以来又涨过」也不够 —— 停下之前可能还多计了几笔。
        //      H3、接线错误每个推进的块都计缺口:块长不超过一拍时就在满 200 ms 那一拍踢出。
        //      misalignedSinceMs_ 就是 [M] 最近一次看到缺口增长的时刻,①③合成下面一个比较。加法写在右边:离线切回实时后
        //      它可能早于起算点,相减会下溢。
        // 判了就闩到失准窗走完(!misaligned:[M] 连续 kMisalignRecoverMs 没看到新缺口;不等横幅归零 —— 那还要正向在场,
        // 见下面恢复判定,被移出的轨不读、不可能在场):退出注入集之后 [A] 通常不再读它(上一段没读到,
        // 没有淡出可续);[M] 判定与发布之间 [A] 恰好读到一块时会进「释放中」、再读 80 ms,那几块读到了也不让它下一拍就
        // 回来。闩开之后照旧在线、照旧注入,与修前「1 s 窗走完放回」相同;还读不到就等读方再计缺口、再确认一次。
        // 没掉线的失准轨照旧置位、照旧注入,读不到的块由 [A] 静音(hasData 假),读回来的那一块短淡入接回(renderSpan)。
        // 离线恒不排除:离线下失准的轨本来就不退出读取(见下面 reachable 与 withdraw)。
        bool excluded = false;
        if (!offline)
        {
            const ShmRingMixSource& src = sources_[idx];
            const u32 okNow = src.readOkCount();
            const bool unreadSinceGap = misaligned && !src.readOkSinceLastGap();
            if (!misaligned)
            {
                excludedLatched_[idx] = false;
            }
            if (!unreadSinceGap || (unreadMarked_[idx] && okNow != unreadOkAtMark_[idx]))
            {
                unreadMarked_[idx] = false; // 失准窗走完 / 缺口之后读到过 / 起算之后读到过一块:作废
            }
            if (unreadSinceGap && !unreadMarked_[idx])
            {
                unreadMarked_[idx] = true;
                unreadSinceMs_[idx] = nowMs;
                unreadOkAtMark_[idx] = okNow;
            }
            if (unreadMarked_[idx] && misalignedSinceMs_[idx] >= unreadSinceMs_[idx] + kMisalignExcludeConfirmMs)
            {
                excludedLatched_[idx] = true;
            }
            excluded = excludedLatched_[idx];
        }
        else
        {
            unreadMarked_[idx] = false;
            excludedLatched_[idx] = false;
        }

        // 恢复判定:必须「该轨数据真的在推进」,**不能只看「不再产生新缺口」**。
        // 反例(v4 实测 B3 假恢复):把 Input bypass 掉 → write_head 停滞 → 本轨转 suspended → 缺口不再增长
        // (走带停住时它掉线、退出 injectMask,read() 根本不再被调;[A-8] 起走带在跑时它保持在线、照读,
        // 但写头不动的失败读只记 stallFail、不计缺口 —— 两条路上缺口都不长)。
        // 只看「无新缺口」会把这种**持续断流的静默**判成恢复,横幅在实际仍无声时撤下。
        // 所以恢复要同时满足:槽活跃 + 心跳新鲜 + 采样率一致 + 已绑定 + 未挂起 + 有新帧写入。
        const bool dataHealthy = slotActive && hbFresh && srMatch && bound && !suspended && dataAdvancing;
        if (!misaligned && dataHealthy && present)
        {
            // 本次失准发作结束 → 上桥的 misalignCount 归零,「路由失准」横幅与逐行 ⚠ 随之撤下
            // (进程累计值仍留在 gapCount 供 ctrl 全局小节/诊断)。
            // [A-6] 还要求正向在场(present):写方在推进(dataAdvancing)不等于读方读得到。H3(读方一直领先写头,
            // 见 ShmRingMixSource 头注「持续读不到」)里本轨被判持续读不到、踢出注入集(#459 起在告警之后再确认
            // kMisalignExcludeConfirmMs,见上面 excluded),read() 不再被调、缺口停止增长,1s 后「无新缺口 ∧ 数据在推进」
            // 照样成立 —— 不加这一条横幅会在实际仍无声时撤下,本轨回到注入集、宽限走完再亮,以约 1s 的周期闪
            // (P0-2 的同族假恢复)。
            misalignBaseline_[idx] = gc;
        }

        const bool inHold = (hold & (1u << (ch - 1))) != 0;
        const bool inputStillMuted = slot != nullptr && (slot->flags.load(std::memory_order_acquire) & kFlagMuted) != 0;
        // 离线不闩:逐轨接回按墙钟 200 ms 一轨,导出里就是第 k 轨缺 (k-1)×200 ms×倍速 —— 总线已经被先接回的轨替换了,
        // 没接回的轨就没了(J95①:时间窗只属于实时)。Output 没被调用时 [A] 不读也不置位,Input 照样回直通。
        const bool held = !offline && inHold && (tripped || !inputStillMuted);
        // [A-8] E2「挂起 ≠ 掉线」(设计稿 §3.6,用户裁定 U3(a)):走带在跑时写头冻结(宿主在静音段 / 无 region 处
        // 暂停调用 Input,或用户旁路它)**不再让轨掉线** —— 其余条件(槽活跃 ∧ 心跳新鲜 ∧ 采样率一致 ∧ 已绑定 ∧
        // 没被判持续读不到 ∧ 不在 hold 里)全都成立就照旧置 connected_mask 位、照旧注入。
        // 修前写头冻结 500ms 即掉线、退出注入集,Input 那边随之转「不健康」:下一句开头先要等 [M] 发现写头动了
        // (≤40ms)、重新置位、再走 80ms 淡入(实测句首丢 85–150ms),停得比 5.5s 长时 Input 已切直通,句首还先出
        // 一段未平衡原声(E2-a);离线导出里这些墙钟量按倍速放大(E2-b)。保持在线之后,写方一恢复,读方同一块就读到。
        // · 走带停住时(transportPlaying_ 为假)沿用 500ms 规则掉线 —— 停走带期间所有写头本来就冻着,这条规则
        //   决定的是起播时的接回方式,Cubase / REAPER 停走带的行为不变(LS-15 钉住)。离线导出走同一条规则。
        // · 只看走带、不看 Output 自己被没被调用:Output 与 Input 一起被停调(整链停调、Output 的 playhead 快照停在
        //   「在跑」)时看门狗不会触发(没有在写的写头),这里保持在线,恢复无缝;Output 被停调而 Input 在写,
        //   由看门狗的 hold 闩住(上面 held,本条服从它:被闩的轨不因挂起被保持在线)。两者互为镜像。
        // · 心跳陈旧照旧掉线(hbFresh;离线下掉的一般只是 connected 位,读不读见下面 readable);
        //   缺口之后持续读不到的轨照旧掉线(¬excluded,#459),失准恢复判据(dataHealthy;
        //   [A-6] 起另要求正向在场,见上)不因挂起放宽。写头停着的读失败不计缺口(被套圈的除外),
        //   所以缺口之后随即挂起的轨不会被判掉线,挂起前后多计的那几笔不算数,只要 [M] 在满
        //   kMisalignExcludeConfirmMs 的那一拍及之后没再看到新缺口。
        // · 「挂起」照常上桥(stallEpisode_ → ChannelConnInfo::suspended,中性提示);Input 面板在宿主挂起期间
        //   仍显示「已连接」(用户裁定 U3(c))。
        // · 宿主因总线输入静音而停调 Output(H2)仍走 KI-6 路径,本条不涉及。
        // 离线下写头冻着不说明走带停了:这一拍读到的走带态可能还是渲染开始之前的。
        const bool keepThroughStall = transportPlaying_ || offline;
        // 离线下失准的轨不退出读取:能不能回来看读方下一块读不读得到,读不到它的 Input 就一直直通(下面清位)。
        // 实时下只有被判持续读不到的轨退出(excluded,#459;离线恒为假)。
        const bool reachable = slotActive && !hbGone && srMatch && bound && !held && !excluded;
        if (reachable)
        {
            reachableNow |= (1u << (ch - 1));
        }
        const bool online = reachable && (!suspended || keepThroughStall);
        // [#473] 离线读哪些轨只看读方的前提:槽活跃、采样率一致、已绑定。心跳陈旧说的是主线程的调度,不是数据没了:
        // Input 看到 connected 位时是静音着往环里写的,宿主让它先跑出去的那几块只有 Output 读了才有声音。撤了读取,文件里
        // 先是一段静音,再是一段没处理的原声。导出中途真没了的 Input 写头不动,读方自己读不到。
        // 导出之前就没了、槽又没释放的(进程崩了)不算:它环里还留着上次放的声音,照旧两拍退出。心跳早在 offlineFrom 就已经
        // 陈旧、之后也没刷新过的就是它,算法同 offlineStartVerdict。
        // 实时路径不变,读的就是在线的轨。
        const u64 hb = slot != nullptr ? slot->heartbeat_ms.load(std::memory_order_acquire) : 0;
        const bool aliveAtStart = hb >= offlineFrom ? hb != 0 : !isStaleDisplay(hb, offlineFrom);
        const bool readable = offline ? slotActive && srMatch && bound && (!hbGone || aliveAtStart) : online;
        if (readable)
        {
            ready |= (1u << (ch - 1));
        }
        if (online)
        {
            if (suspended)
            {
                stalled |= (1u << (ch - 1)); // 保持在线的挂起轨([A] 判「注入轨全部停滞」用,U3(b)-ii)
            }
            // 离线下置位在 [A] 读到数据之后(offlineConfirmInjected);这里只负责撤。
            if (!offline)
            {
                registry_.setConnectedMaskBit(ch);
            }
            else if (misaligned)
            {
                withdraw |= (1u << (ch - 1));
            }
            if (!onlinePrev_[idx])
            {
                onlineSinceMs_[idx] = nowMs; // 上线时刻(注入延迟起点)
            }
            onlinePrev_[idx] = true;

            // [J32] 注入延迟:等该轨 muted 确认位或延迟 ≥200ms(先到者)才开始注入。
            //
            // [SL-254 / J95①] **非实时(离线渲染)不走这道延迟** —— 它是墙钟量,而离线的音频
            // 时间线跑在墙钟前面 N 倍,同一个窗口会吃掉 N 倍样本(实测 122x 下前段静音 4.69s)。
            // 非实时下这一轨从第一块起就读,Input 在 Output 读到它之后的下一块静音(offlineConfirmInjected)。
            // Output 整块替换总线,所以既不静音也不叠加;只有接在 Input 之后的发送能听到这几块原声。
            // 实时路径不走这条(200ms / muted 确认位 / 80ms ramp 全保留;走带刚起的那几块见 noteBlockTransport)。
            //
            // 这里定下的 inject 在离线路径上只给诊断与 [A-6] 的在场判定用:音频线程读的是 offlineInjectMask(),
            // 交接不等这一拍,见它的实现注释。
            const u32 flags = slot->flags.load(std::memory_order_acquire);
            const bool muted = (flags & kFlagMuted) != 0;
            if (offline || muted || (nowMs - onlineSinceMs_[idx] >= kInjectDelayMs))
            {
                inject |= (1u << (ch - 1));
            }
        }
        else
        {
            if (offline)
            {
                withdraw |= (1u << (ch - 1));
            }
            else
            {
                registry_.clearConnectedMaskBit(ch);
            }
            onlinePrev_[idx] = false;
        }
    }
    stalledMask_.store(stalled, std::memory_order_release);
    injectMask_.store(inject, std::memory_order_release);
    stoppedAt_.store(packStoppedAt(transportPosition_, stoppedAtNow), std::memory_order_relaxed);
    reachableMask_.store(kOfflineJudged | reachableNow, std::memory_order_release);
    tickSawPlaying_.store(transportPlaying_ ? 1u : 0u, std::memory_order_release); // 排在 injectMask_ 之后
    if (!outputNotRunYet)
    {
        offlineReadyMask_.store(kOfflineJudged | ready, std::memory_order_release);
    }
    // 先发布、后清位:[A] 拿旧判定补位时,offlineConfirmInjected 回头复核能看见新判定,自己把位撤掉。还留在判定里的轨
    // (心跳陈旧、失准)这里也清位,[A] 下一次读到再置回来。
    for (u32 ch = 1; withdraw != 0 && ch <= kMaxChannels; ++ch)
    {
        if ((withdraw & (1u << (ch - 1))) != 0)
        {
            registry_.clearConnectedMaskBit(ch);
        }
    }
}

void OutputSession::noteBlockTransport(bool playing, int64_t t0) noexcept
{
    // 宿主按下播放时可以一口气先算掉几十块:REAPER 的预先处理实测 0.5 ms 内跑完前 0.2 s。[M] 最快下一拍才看到走带在跑,
    // 而停走带不满 5 s 时 Input 还在滞回里静音,这段就成了全零:按一次播放开头少约 0.27 s,一层、两层工程都一样。
    // J32 要的确认已经在段里了(Input 的 muted 位),缺的只是有人早点看它。所以走带刚起的第一块,[A] 自己看一眼;
    // [M] 看到走带在跑之后交还给 injectMask_,它的判据不变。
    // muted 只在上升沿看一次。Input 恰好在这几十毫秒里走到 5 秒滞回的终点切回直通时,下一拍 [M] 才交还,这期间混音和原声
    // 有不到一拍的重叠,总线交叉正把原声往下带,和 evaluateChannels 那段残留同一量级。
    // 离线不走这里:交接归 offlineInjectMask,实时路径留下的判定不能带进来。
    u32 start = startMask_.load(std::memory_order_relaxed);
    if (nonRealtime_.load(std::memory_order_relaxed))
    {
        start = 0;
    }
    else if (playing && !blockWasPlaying_.load(std::memory_order_relaxed))
    {
        start = realtimeStartVerdict(t0);
    }
    else if (!playing || tickSawPlaying_.load(std::memory_order_acquire) != 0)
    {
        start = 0;
    }
    startMask_.store(start, std::memory_order_relaxed);
    blockWasPlaying_.store(playing, std::memory_order_relaxed);
    // 读方的起播窗口跟着开关:判定通过的轨才开,交还给 [M] 就关。
    if ((start != 0) != startWindowOpen_)
    {
        startWindowOpen_ = start != 0;
        for (u32 i = 0; i < kMaxChannels; ++i)
        {
            sources_[i].setStartWindow((start & (1u << i)) != 0);
        }
    }
}

u32 OutputSession::realtimeStartVerdict(int64_t t0) const noexcept
{
    // 全有或全无。Output 一读就整条替换总线,这时还直通的 Input 的声音会没了,判不了的轨也一样:
    // 这种情况照旧等 [M]。可达性是 [M] 上一拍判的(心跳要时钟,音频线程取不到);还没判过就不接。
    // 读方这时要放宽下锚,段里又没有写方这一代的起点,所以另外要两条证据,确认 Input 就是从这里起写的:Output 从它停着的
    // 位置起播;每条 Input 停着时都在重写这个位置。缺一条就可能把环槽里的旧内容当数据读出来(起播时间戳不一致、
    // Input 被旁路、这个位置宿主不调用它),这几种情况照旧等 [M]。刚定位还不到一拍就按播放也走这条路。
    const InputSlot* inputs = claimedInputSlots_.load(std::memory_order_acquire);
    if (inputs == nullptr || claimedSlot_.load(std::memory_order_acquire) == nullptr)
    {
        return 0;
    }
    // 位置和停着时的证据一次读出,是 [M] 同一拍的。可达性可能比它们早一拍([M] 刚好在两次读之间跑完下一拍):
    // 两拍的可达判定都是真的判定,不是旧位置的证据;交出去之后每块还要和 [M] 最新的可达判定再求交(startReachable)。
    const u32 reachable = reachableMask_.load(std::memory_order_acquire);
    const u64 stoppedAtPacked = stoppedAt_.load(std::memory_order_relaxed);
    if ((reachable & kOfflineJudged) == 0 || t0 < 0 || t0 != stoppedAtPos(stoppedAtPacked))
    {
        return 0;
    }
    const u32 stoppedAt = stoppedAtMask(stoppedAtPacked);
    u32 verdict = 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const InputSlot& slot = inputs[i];
        if (slot.state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue;
        }
        if ((reachable & stoppedAt & (1u << i)) == 0 || (slot.flags.load(std::memory_order_acquire) & kFlagMuted) == 0)
        {
            return 0;
        }
        verdict |= (1u << i);
    }
    return verdict;
}

u32 OutputSession::mutedHandoff() const noexcept
{
    // J32 的顺序是「先置 connected 位,等 Input 的 muted 确认位,再注入」。确认位在段里,[M] 却要到下一拍才看:Input 的
    // 80 ms 淡出走完、[M] 还没来的那一段,总线是全零。按实时放最多一拍,[M] 卡住多久就多长(KI-22);宿主渲染比实时快、
    // 又不报离线的话,再按倍速放大(#457)。所以 [M] 置位之后,由 [A] 每块自己看确认位。
    //  · 只看 [M] 判可达、而且已经置了位的轨。走带停满 500 ms 位就清了,起播时 [M] 看过之前这里是 0,读不到停着时
    //    留在环里的旧内容,也不碰起播窗口。被看门狗闩住、采样率不符、判了持续读不到的轨,两样都没有。
    //  · 全有或全无。Output 一读就整条替换总线,有一条还没静音,就照旧等 [M](200 ms 兜底也在那边)。走带在跑时,可达而
    //    还没置位的轨也要等:[M] 这一拍还没轮到它,它的原声可能还在总线上。停着时不等:写头冻着的轨 [M] 本来就不置位。
    //  · 已经放行的轨不受影响,这里只加不减。
    if (nonRealtime_.load(std::memory_order_relaxed))
    {
        return 0; // 离线的交接归 offlineInjectMask
    }
    const OutputSlot* slot = claimedSlot_.load(std::memory_order_acquire);
    const InputSlot* inputs = claimedInputSlots_.load(std::memory_order_acquire);
    if (slot == nullptr || inputs == nullptr)
    {
        return 0;
    }
    const u32 reachable = reachableMask_.load(std::memory_order_acquire) & ~kOfflineJudged;
    const u32 connected = slot->connected_mask.load(std::memory_order_acquire) & reachable;
    if ((connected & ~injectMask_.load(std::memory_order_acquire)) == 0)
    {
        return 0; // 稳态走这里:都放行了,不去逐轨看
    }
    const u32 mustBeMuted = blockWasPlaying_.load(std::memory_order_relaxed) ? reachable : connected;
    u32 ready = 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const u32 bit = 1u << i;
        if ((mustBeMuted & bit) == 0 || inputs[i].state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue; // 槽已释放的不算在内,也不读
        }
        if ((inputs[i].flags.load(std::memory_order_acquire) & kFlagMuted) == 0)
        {
            return 0;
        }
        ready |= bit;
    }
    return ready & connected;
}

void OutputSession::noteEarlyStart(const EarlyStartBlock& b) noexcept
{
    // 一次起播 = 在跑(宿主报在播,或者没报但时间线一块接一块往前走,口径同 diag::PlayStartProbe),而且上一块没在跑,或者
    // 这一块的位置不接着上一块。这一次里只要有别的路径带进过轨(起播判定、mutedHandoff、[M] 已放行),就不再先接:稳态、
    // 播放中循环 / 定位 / 插轨、看门狗逐轨接回都有已放行的轨,走不到下面的判定,读方也不碰。
    // 证据是换代:写方时间线一跳就 epoch+1 再写。起播之前 Output 最后跑过的那一块看到的代定格成基线,现在的代和它不同、
    // 写头又盖过这一块,环里这一块就是写方这次起播写的 —— 停着时写的、上次播放留下的,代都和基线一样。没写数据的换代
    // (几何改写、离线清环)都先把写头归 0,盖不过这一块。
    // 宿主没报在播时,时间线跳到新位置的那一块还看不出在跑,下一块接着走了才算起播。写方在跳的那一块就换了代,所以基线要
    // 取跳之前的;报在播的宿主先挪一块再播也一样。停着没挪过、直接从下一块位置接着走的,写方不换代,证不了,照旧等 [M]。
    // 写方已经跑在前面的宿主(REAPER 的预先处理)基线可能就取到了新的代,或者写头领先太多,同样照旧等 [M]。
    //
    // 证据只说「写方换代之后写过」,没说从哪一帧起写,所以还要看基线那一块两边对不对得齐(写头正好在块尾):对得齐才认平时
    // 写头超出块尾多少,对不齐一律只认一块。宿主按延迟补偿给 Output 的位置比 Input 早 d 个样本时,平时就超出 d,按它放行
    // 的话开头 d 个样本是环里的旧内容。
    // 换代本身也要落在基线之前。位置刚跳到基线那一块、Output 又排在 Input 前面跑的宿主,Output 看到的还是旧的代,Input
    // 随后才换代、写下停着时的那一块;拿它当基线,那一块就会被当成这次起播写的。所以基线那一块写方该换代的话,要已经看到
    // 它换了、写头也到了块尾;不该换代的话,要确实没换(Input 重新 prepare 也会换)。不满足就当没有基线。
    // 只能看出 Output 自己位置跳了的那一块。Output 先跑的宿主上,Input 在 Output
    // 位置没跳时自己换代(停着时用同样的参数重新
    // prepare;平时领先一块、只停一块就原处再播),基线照样作数,开头一块可能是停着时写的。
    const u32 gen = startGen_.load(std::memory_order_acquire);
    const bool offline = nonRealtime_.load(std::memory_order_relaxed);
    if (gen != earlyGen_ || offline)
    {
        earlyGen_ = gen;
        dropEarlyStart();
        earlyRunning_ = false;
        earlyMoved_ = false;
        earlyHasPos_ = false;
        earlySeen_.valid = false;
    }
    if (offline)
    {
        earlyWhy_ = diag::earlyWhyCode(diag::EarlyWhy::kOffline);
        return; // 离线的交接归 offlineInjectMask
    }

    const bool continues = b.haveTime && earlyHasPos_ && b.t0 == earlyNext_;
    const bool running = b.playing || continues;
    // 写方在这一块该不该换代,口径同 InputProcessor:位置不接着,而且在播或者和上一块不在同一个位置。作废之后的第一块不知
    // 道上一块在哪,按该换代算。
    const bool jumps = b.haveTime && !continues && (b.playing || !earlyHasPos_ || b.t0 != earlyLast_);

    EarlyEpochs now;
    now.valid = true;
    now.t0 = b.t0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const AudioRingBinding* const ring = sources_[i].acquire();
        if (ring == nullptr || !ring->bound || ring->header == nullptr)
        {
            continue;
        }
        now.ring[i] = ring;
        // 先代后写头:中间写方换了代的话,代是旧的,下面就按「还没换」算。
        now.epoch[i] = ring->header->epoch.load(std::memory_order_acquire);
        now.head[i] = static_cast<int64_t>(ring->header->write_head_samples.load(std::memory_order_acquire));
        const bool bumped = !earlySeen_.valid || earlySeen_.ring[i] != ring || earlySeen_.epoch[i] != now.epoch[i];
        const bool aligned = b.haveTime && now.head[i] == b.t0 + b.total;
        now.aligned |= aligned ? 1u << i : 0u;
        now.settled |= (aligned ? bumped || !jumps : !bumped && !jumps) ? 1u << i : 0u;
    }

    earlyFirstBlock_ = false;
    if (!running)
    {
        dropEarlyStart();
    }
    else if ((!earlyRunning_ || !continues) && !earlyTaken_)
    {
        // 已经接上、[M] 还没全放行时位置又跳了,不重新判:和稳态一样由读方自己处理,免得接上了又退回原声。
        dropEarlyStart();
        earlyRunOpen_ = true;
        earlyFirstBlock_ = true;
        earlyRunT0_ = b.t0;
        earlyBase_ = continues && earlyMoved_ ? earlyBeforeMove_ : earlySeen_;
    }

    if (earlyTaken_)
    {
        // 逐轨交还:[M] 放行哪一轨,哪一轨就从这里去掉、关掉窗口,这一代按新接上算。[M] 看到走带在跑的那一拍 Input 还没
        // 静音,它一轨都不会放行,那时整组清掉的话,Input 一静音就是全零。
        const u32 published = injectMask_.load(std::memory_order_acquire);
        for (u32 i = 0; i < kMaxChannels; ++i)
        {
            if ((earlyMask_ & published & (1u << i)) != 0)
            {
                sources_[i].setEarlyStart(false, false);
            }
        }
        earlyMask_ &= ~published;
        earlyWindows_ &= ~published;
        if (earlyMask_ == 0)
        {
            dropEarlyStart();
        }
    }
    else if (earlyRunOpen_)
    {
        if ((injectMask_.load(std::memory_order_acquire) | startReachable() | mutedHandoff()) != 0)
        {
            dropEarlyStart();
            earlyWhy_ = diag::earlyWhyCode(diag::EarlyWhy::kOther);
        }
        else
        {
            // 有一条这一块不满足就整组先不读,下一块再看。窗口开过的不关:一次起播里关了再开没有意义。
            earlyMask_ = earlyStartVerdict(b, now);
        }
    }

    earlyMoved_ = !running && b.haveTime && earlyHasPos_ && b.t0 != earlyLast_;
    if (earlyMoved_)
    {
        earlyBeforeMove_ = earlySeen_;
    }
    earlySeen_ = now;
    earlyRunning_ = running;
    earlyHasPos_ = b.haveTime;
    earlyLast_ = b.t0;
    earlyNext_ = b.t0 + b.total;
}

void OutputSession::dropEarlyStart() noexcept
{
    for (u32 i = 0; earlyWindows_ != 0 && i < kMaxChannels; ++i)
    {
        if ((earlyWindows_ & (1u << i)) != 0)
        {
            sources_[i].setEarlyStart(false, false);
            earlyWindows_ &= ~(1u << i);
        }
    }
    earlyMask_ = 0;
    earlyLate_ = 0;
    earlyTaken_ = false;
    earlyRunOpen_ = false;
    earlyWhy_ = 0;
}

u32 OutputSession::earlyStartVerdict(const EarlyStartBlock& b, const EarlyEpochs& now) noexcept
{
    // 全有或全无,理由同 realtimeStartVerdict:Output 一接上就整条替换总线,有一条在用的 Input 判不了,它的声音就没了。
    // 面板关着的轨也要判:它的 Input 照样直通,总线换掉之后它没声是对的,但它要是没证据,说明这次起播和别的轨不一致。
    using diag::EarlyWhy;
    const auto fail = [this](EarlyWhy why, u32 channel) noexcept {
        earlyWhy_ = diag::earlyWhyCode(why, channel);
        return u32{0};
    };
    const InputSlot* inputs = claimedInputSlots_.load(std::memory_order_acquire);
    if (inputs == nullptr || claimedSlot_.load(std::memory_order_acquire) == nullptr)
    {
        return fail(EarlyWhy::kNoSlot, 0);
    }
    if (!b.haveTime || b.t0 < 0)
    {
        return fail(EarlyWhy::kNoTime, 0);
    }
    if (!earlyBase_.valid)
    {
        return fail(EarlyWhy::kNoBase, 0);
    }
    // 先把每一轨都看一遍再判:下面碰到第一条不满足的就返回了。
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        if (now.ring[i] != nullptr && now.ring[i] == earlyBase_.ring[i] && now.epoch[i] == earlyBase_.epoch[i])
        {
            earlyLate_ |= 1u << i;
        }
    }
    const u32 reachable = reachableMask_.load(std::memory_order_acquire);
    if ((reachable & kOfflineJudged) == 0)
    {
        return fail(EarlyWhy::kUnjudged, 0);
    }
    const u32 sampleRate = preparedSampleRate_.load(std::memory_order_acquire);
    u32 verdict = 0;
    u32 blockOnly = 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const InputSlot& slot = inputs[i];
        if (slot.state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue;
        }
        const u32 bit = 1u << i;
        if ((reachable & bit) == 0)
        {
            return fail(EarlyWhy::kReach, i + 1);
        }
        // 可达是 [M] 上一拍判的,绑定、采样率、布局在这之后还可能变,这里再看一眼。
        if (now.ring[i] == nullptr)
        {
            return fail(EarlyWhy::kUnbound, i + 1);
        }
        const u32 inputRate = *static_cast<const volatile u32*>(&slot.sample_rate); // 口径同 offlineStartVerdict
        if (inputRate != sampleRate)
        {
            return fail(EarlyWhy::kRate, i + 1);
        }
        if (!sources_[i].layoutCurrent())
        {
            return fail(EarlyWhy::kLayout, i + 1);
        }
        if (earlyBase_.ring[i] != now.ring[i])
        {
            return fail(EarlyWhy::kNoBase, i + 1);
        }
        const u64 advanced = now.epoch[i] - earlyBase_.epoch[i];
        if (advanced == 0)
        {
            return fail(EarlyWhy::kStale, i + 1);
        }
        if ((earlyBase_.settled & bit) == 0)
        {
            // 不接都一样,只是说得更准:此刻已经领先超过一块的,多半是两边的位置本来就对不齐,不是基线来得太早。
            return fail(now.head[i] - b.t0 > b.total ? EarlyWhy::kOffset : EarlyWhy::kNoBase, i + 1);
        }
        verdict |= bit;
        // 停着时两边对不齐,只认一块的领先(见 noteEarlyStart)。下面两种也只认一块,都说明写方这一代可能比 Output
        // 起得晚,中间 那段环里是旧的:
        //  · 代加多了。写方从它停着的位置后面起播,一次加 2(InputProcessor);别的起法加 1。Output 自己也往后起播时加 2 是
        //    同一件事,Output 从停着的位置起、写方却加 2,就是漏了开头一段;再多就是起播之后位置又跳过。
        //  · 这次起播里前几块还没换代(静音段宿主晚一点才调用它)。
        const u64 expected = earlyRunT0_ > earlyBase_.t0 ? 2 : 1;
        if ((earlyBase_.aligned & bit) == 0 || advanced > expected || (earlyLate_ & bit) != 0)
        {
            blockOnly |= bit;
        }
    }
    if ((verdict & b.enabled) == 0)
    {
        return fail(verdict == 0 ? EarlyWhy::kNoInput : EarlyWhy::kAllOff, 0);
    }
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        if ((verdict & b.enabled & (1u << i)) == 0)
        {
            continue;
        }
        const bool oneBlock = (blockOnly & (1u << i)) != 0;
        const auto head = sources_[i].earlyHead(b.t0, b.span, b.t0 + b.total, oneBlock);
        if (head == ShmRingMixSource::EarlyHead::kBehind)
        {
            return fail(EarlyWhy::kBehind, i + 1);
        }
        if (head == ShmRingMixSource::EarlyHead::kAhead)
        {
            return fail(oneBlock ? EarlyWhy::kOffset : EarlyWhy::kAhead, i + 1);
        }
        // 换了代、写头却还停在起播之前的位置:写方的第一笔还没发布(读写真并发的宿主上才看得见),算还没写到。正好在这一块
        // 块尾的例外:从停着的位置起播,写完了就是这个样子。只认一块的不例外:停着时写头不在块尾,现在在,是 Output 自己走到
        // 了那里(Input 的块比 Output 长),写头再动就越过块尾、锚被撤掉,接上又断一个 Input 块。放在领先判定之后:两边对不
        // 齐的宿主从停着的位置起播,写头也不动,那要报对不齐。
        if (now.head[i] == earlyBase_.head[i] && (oneBlock || now.head[i] != b.t0 + b.total))
        {
            return fail(EarlyWhy::kBehind, i + 1);
        }
    }
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        if ((verdict & (1u << i)) != 0)
        {
            sources_[i].setEarlyStart(true, (blockOnly & (1u << i)) != 0, earlyBase_.head[i]);
        }
    }
    earlyWindows_ |= verdict;
    earlyWhy_ = 0;
    return verdict;
}

void OutputSession::sampleStartScene(bool started, int64_t t0, diag::PlayStartScene& out) noexcept
{
    using Scene = diag::PlayStartScene;
    const InputSlot* inputs = started ? claimedInputSlots_.load(std::memory_order_acquire) : nullptr;
    if (started)
    {
        const OutputSlot* slot = claimedSlot_.load(std::memory_order_acquire);
        const u64 stoppedAt = stoppedAt_.load(std::memory_order_relaxed);
        out[Scene::kAt] = t0;
        out[Scene::kParked] = stoppedAtPos(stoppedAt);
        out[Scene::kStopped] = stoppedAtMask(stoppedAt);
        out[Scene::kReachable] = reachableMask_.load(std::memory_order_acquire) & ~kOfflineJudged;
        out[Scene::kConnected] = slot != nullptr ? slot->connected_mask.load(std::memory_order_acquire) : 0u;
    }
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const std::int64_t bit = std::int64_t{1} << i;
        const u64 epoch = sources_[i].epoch();
        const bool fresh = epoch != sceneEpoch_[i];
        sceneEpoch_[i] = epoch;
        if (inputs == nullptr || inputs[i].state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue;
        }
        out[Scene::kActive] |= bit;
        out[Scene::kMuted] |= (inputs[i].flags.load(std::memory_order_acquire) & kFlagMuted) != 0 ? bit : 0;
        if (!sources_[i].bound())
        {
            continue;
        }
        out[Scene::kFresh] |= fresh ? bit : 0;
        const std::int64_t lead = static_cast<std::int64_t>(sources_[i].writeHead()) - t0;
        const bool first = out[Scene::kBound] == 0;
        out[Scene::kLeadMin] = first ? lead : std::min(out[Scene::kLeadMin], lead);
        out[Scene::kLeadMax] = first ? lead : std::max(out[Scene::kLeadMax], lead);
        out[Scene::kBound] |= bit;
    }
}

void OutputSession::noteClaimedForOffline() noexcept
{
    claimedInputSlots_.store(registry_.inputSlot(1), std::memory_order_release);
    claimedSlot_.store(registry_.outputSlot(), std::memory_order_release);
}

u32 OutputSession::offlineStartVerdict(const InputSlot* inputs) const noexcept
{
    // 第一块时所有上游 Input 都 prepare 完、跑过了,这是最早也是最准的判定时机。健康前提一条不少(J95①):
    // 槽活跃、心跳不陈旧、采样率一致、读方绑得上且几何没变。心跳按这次 prepare 的时刻算:音频线程没有时钟;
    // 比 prepare 还新的(prepare 之后才重新占槽的 Input)当然算新鲜。
    // 全有或全无:Output 一注入就整条替换总线,有一条活着的 Input 这里判不了(Input 先全部 release、Output 又先于它
    // 重新 prepare,读方还没绑上;几何刚变)却照样注入其余轨的话,它的声音就没了。留在原声等 [M] 第一拍,不丢东西。
    const u64 preparedAt = preparedAtMs_.load(std::memory_order_acquire);
    const u32 sampleRate = preparedSampleRate_.load(std::memory_order_acquire);
    u32 verdict = 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        const InputSlot& slot = inputs[i];
        if (slot.state.load(std::memory_order_acquire) != kSlotActive)
        {
            continue;
        }
        const u64 hb = slot.heartbeat_ms.load(std::memory_order_acquire);
        const bool hbFresh = hb >= preparedAt ? hb != 0 : !isStaleDisplay(hb, preparedAt);
        // sample_rate 是段里的 plain u32(布局冻结),volatile 读一次,防止编译器拆开或重读,和 layoutCurrent 同一口径。
        const u32 inputRate = *static_cast<const volatile u32*>(&slot.sample_rate);
        if (!hbFresh || inputRate != sampleRate || !sources_[i].layoutCurrent())
        {
            return 0;
        }
        verdict |= (1u << i);
    }
    return verdict;
}

u32 OutputSession::offlineInjectMask() noexcept
{
    // [J95①] 离线的交接点不能等 [M]:evaluateChannels 按墙钟 25Hz 跑,音频却跑在墙钟前面 N 倍,等它第一拍就是
    // 导出开头留一段没平衡的原声(REAPER 实测从窗口导出 0.25–3.8s,命令行导出约 3s),长度还随机器快慢变。嵌套时
    // 每个 Output 各等各的,一处切换就是一个台阶。也不能靠「上一拍的判定」:命令行导出之前一拍都没跑过。
    // 所以第一块由 [A] 自己判(offlineStartVerdict),之后交回 [M] 每拍发布的判定,这一轮 [M] 的第一拍不影响音频。
    //  · 第一块 Input 已经跑完(总线依赖它),它还直通;Output 整块替换总线,这份直通被盖掉,既不叠加也不缺。
    //  · Input 的静音位读到数据才置(offlineConfirmInjected),所以 Output 一直读不到时它照旧直通。
    //  · 判定之后这里只再按槽逐块核一次:Input 中途退场不等下一拍。
    const InputSlot* inputs = claimedInputSlots_.load(std::memory_order_acquire);
    if (inputs == nullptr || claimedSlot_.load(std::memory_order_acquire) == nullptr)
    {
        return 0;
    }
    u32 judged = offlineReadyMask_.load(std::memory_order_acquire);
    if ((judged & kOfflineJudged) == 0)
    {
        const u32 verdict = kOfflineJudged | offlineStartVerdict(inputs);
        // [M] 抢先发布了就用 [M] 的(CAS 失败时 judged 就是它)。
        judged = offlineReadyMask_.compare_exchange_strong(judged, verdict, std::memory_order_acq_rel,
                                                           std::memory_order_acquire)
                     ? verdict
                     : judged;
    }
    u32 live = 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        if ((judged & (1u << i)) != 0 && inputs[i].state.load(std::memory_order_acquire) == kSlotActive)
        {
            live |= (1u << i);
        }
    }
    return live;
}

void OutputSession::offlineConfirmInjected(u32 mask) noexcept
{
    OutputSlot* slot = claimedSlot_.load(std::memory_order_acquire);
    if (slot == nullptr || mask == 0 || (slot->connected_mask.load(std::memory_order_acquire) & mask) == mask)
    {
        return;
    }
    slot->connected_mask.fetch_or(mask, std::memory_order_acq_rel);
    // [M] 可能刚把这一轨撤出判定(先发布判定、后清位):拿旧判定补上的位自己撤掉,否则要多静音一拍。
    const u32 judged = offlineReadyMask_.load(std::memory_order_acquire);
    if ((judged & kOfflineJudged) != 0 && (mask & ~judged) != 0)
    {
        slot->connected_mask.fetch_and(~(mask & ~judged), std::memory_order_acq_rel);
    }
}

void OutputSession::refreshGlobalInfo(u64 nowMs)
{
    if (nowMs - lastGlobalInfoMs_ < 250)
    {
        return; // 每 250ms 刷新一次([J09])
    }
    lastGlobalInfoMs_ = nowMs;

    OutputGlobalInfoSnapshot s;
    s.capture_enabled = captureEnabled_.load(std::memory_order_relaxed);
    s.output_sample_rate = sampleRate_;
    s.flags = outputEnabled_.load(std::memory_order_relaxed) ? kOutputEnabled : 0;
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        s.gap_count[i] = sources_[i].gapCount();
        s.overlap_count[i] = 0; // v1:重叠取时间线正确者(后写覆盖先写),不计数(§5.3)
        s.epoch_summary[i] = sources_[i].epoch();
    }
    ctrl_.refreshGlobalInfo(s);
}

void OutputSession::consumeCommands(u64 /*nowMs*/)
{
    // 消费命令环(排空,防满环丢最旧)+ op 派发。
    // 此前这个循环体是空的 —— 记录被 dequeue 出来就丢掉,于是 Input 侧的 remoteSetPriority
    // 一路走到这里进 /dev/null,优先级怎么调都不生效(T37 三轮 C 族)。
    CtrlRecord rec;
    for (u32 ch = 1; ch <= kMaxChannels; ++ch)
    {
        const std::size_t idx = static_cast<std::size_t>(ch - 1);
        while (ctrl_.dequeue(ch, rec))
        {
            switch (static_cast<CtrlOp>(rec.op.load()))
            {
            case CtrlOp::kSetPriority:
                // 同一拍收到多条只留最后一条(值语义,不是增量);越界钳到 0..10。
                pendingPriority_[idx] = rec.value > 10u ? 10u : static_cast<u32>(rec.value);
                hasPendingPriority_[idx] = true;
                break;
            case CtrlOp::kFpReport:
                // 上游改动的过期检测(04 §4.5):拿本轨已存特征重算该 tile 的基线指纹,与上报值比对。
                // 此前这里只排空不消费 —— 于是「用户在 Input 前面插了 EQ 并改了参数」这件事,
                // Output 侧一个字都看不见(SL-177 用户实测)。滞回与比例门槛全在 FingerprintWatch。
                fpWatch_.onReport(ch, rec.value, frameStore_.channel(ch));
                break;
            case CtrlOp::kNone:
            default:
                // 未知 op:读方安全忽略(§4.0 前向兼容纪律),不报错不中断排空。
                break;
            }
        }
    }
}

bool OutputSession::takeRemotePriority(u32 channel, u32& valueOut)
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return false;
    }
    const std::size_t idx = static_cast<std::size_t>(channel - 1);
    if (!hasPendingPriority_[idx])
    {
        return false;
    }
    valueOut = pendingPriority_[idx];
    hasPendingPriority_[idx] = false; // 取走即消费
    return true;
}

void OutputSession::tick(u64 nowMs)
{
    if (state_.load(std::memory_order_relaxed) == OutputClaimState::kObserver)
    {
        // O3:25Hz 重试 claim / 接管(主实例卸载或心跳陈旧 + pid 探活失败)。
        const auto cr = registry_.claimOutput(pid_, nowMs);
        if (cr == Registry::ClaimResult::kClaimed)
        {
            state_.store(OutputClaimState::kActive, std::memory_order_release);
            noteClaimedForOffline();
            attachAudioRings();
        }
        else if (cr == Registry::ClaimResult::kAbiMismatch)
        {
            state_.store(OutputClaimState::kAbiMismatch, std::memory_order_release);
        }
        // PR#53 缺陷2:observer 分支也要 reap —— changeGroup 改到被占 group 时压入 pendingReleases_/
        // pendingSegments_ 的句柄须在宽限期届满后回收,否则反复改组积累共享内存映射直到插件销毁。
        reap(nowMs);
        return; // observer:不写 registry/ctrl、不消费 cmd、不注入(§4.2 O3)
    }

    if (state_.load(std::memory_order_relaxed) != OutputClaimState::kActive)
    {
        return;
    }

    attachAudioRings();
    attachFeatRings();
    evaluateChannels(nowMs);
    pullFeatures(); // 在 evaluateChannels 之后:activeMask 用本拍刚算出的 connected_mask

    // 停摆看门狗(§4.2 [J52]):自身 blockCounter 停滞 + 在线轨 write_head 推进 → 清 mask。
    // 清是当拍做(evaluateChannels 本拍已按在线判据置过位);此后由 hold 闩住,见 evaluateChannels 头注。
    const WatchdogResult wr = ctrl_.tickWatchdog(nowMs);
    if (wr.action == WatchdogAction::kClearMask)
    {
        // 先发布、后清位,同 evaluateChannels。
        // [#473] 离线只清位,判定留着:跳闸之前 Input 静音着写进环里的那几块,Output 恢复时要接着读。
        if (!nonRealtime())
        {
            offlineReadyMask_.store(kOfflineJudged, std::memory_order_release);
        }
        reachableMask_.store(kOfflineJudged, std::memory_order_release);
        registry_.clearConnectedMask();
        stalledMask_.store(0, std::memory_order_release);
        injectMask_.store(0, std::memory_order_release);
    }
    else if (nonRealtime() && ctrl_.watchdogTripped())
    {
        // 跳闸时还没跑完的那一块可能随后才补位,判定又留着,它自己不会撤回去。宿主从此不再调 Output 的话,Input 就一直
        // 静音着。所以 Output 又跑起来之前每拍都清;它跑过之后的第一拍,看门狗已经复位,不走这里。
        registry_.clearConnectedMask();
    }
    // kReacquireBit:CtrlPlane 已放开这一轨的 hold。这里**不**直接置位 —— 置位只有 evaluateChannels 一个
    // 口子:下一拍它按与其它上线同一套判据置位(停摆期间掉线的轨不会被硬置一拍),并重走 [J32] 握手。

    refreshGlobalInfo(nowMs);
    consumeCommands(nowMs);
    reap(nowMs);
}

OutputClaimState OutputSession::changeGroup(u32 newGroup, u32 sampleRate, u32 maxBlock, u64 nowMs)
{
    // 释放旧组 OutputSlot → Unmap 旧组段。
    startGen_.fetch_add(1, std::memory_order_release);
    claimedSlot_.store(nullptr, std::memory_order_release);
    claimedInputSlots_.store(nullptr, std::memory_order_release);
    offlineReadyMask_.store(0, std::memory_order_release); // 这张判定是旧组的
    reachableMask_.store(0, std::memory_order_release);
    preparedAtMs_.store(nowMs, std::memory_order_release);
    preparedSampleRate_.store(sampleRate, std::memory_order_release);
    releaseSlot();
    releaseSegments();
    resetChannelTracking(); // PR#53 第5轮:释放旧组后重置 per-channel 跟踪(旧组时序不得污染新组判定)
    // 特征真身按 channel 索引存、**没有 group 维度**:不清的话新组的 ch3 会继承旧组 ch3 的
    // CoverageMap,pullFeatures 再把新组特征并进同一张表(覆盖率与「已分析区域」都会算错)。
    // 只在**改组**清;release(同组 releaseResources/重新 prepare)不清 —— 那不该丢已采集的数据。
    frameStore_.reset();
    fpWatch_.reset(); // 基线随特征一起作废,失配定谳不得跨组留存(04 §4.5)
    stalledMask_.store(0, std::memory_order_release);
    injectMask_.store(0, std::memory_order_release);
    state_.store(OutputClaimState::kUnavailable, std::memory_order_release);

    groupId_ = (newGroup >= 1 && newGroup <= kMaxGroups) ? newGroup : kOutputDefaultGroup;
    sampleRate_ = sampleRate;
    maxBlock_ = maxBlock;

    // 换新组 registry + ctrl + 重走 claim(01 §4.2 改组转移)。
    const OutputClaimState st = openAndClaim(nowMs);
    // 音频线程不拿锁:正在跑的那一块可能拿旧组的槽判过一次,这里再清一遍。比这还晚落地的只能等下一拍 [M] 盖掉。
    offlineReadyMask_.store(0, std::memory_order_release);
    return st;
}

void OutputSession::release(u64 nowMs)
{
    startGen_.fetch_add(1, std::memory_order_release);
    claimedSlot_.store(nullptr, std::memory_order_release);
    claimedInputSlots_.store(nullptr, std::memory_order_release);
    reachableMask_.store(0, std::memory_order_release);
    releaseSlot();
    releaseSegments();
    resetChannelTracking();
    // [KI-6] 停用期间 tick 不跑看门狗、基线冻在停用前:不清的话重新 prepare 后首拍(宿主首块还没来)会把整段
    // 停用时长算成停摆,误触发并闩住全部轨。停摆中则照旧闩着(见 CtrlPlane::resetWatchdogUnlessTripped)。
    ctrl_.resetWatchdogUnlessTripped();
    stalledMask_.store(0, std::memory_order_release);
    injectMask_.store(0, std::memory_order_release);
    state_.store(OutputClaimState::kUnavailable, std::memory_order_release);
    reap(nowMs);
}

void OutputSession::reap(u64 nowMs)
{
    registry_.reapPendingReleases(nowMs);
    ctrl_.reapPendingReleases(nowMs);
    for (auto it = pendingSegments_.begin(); it != pendingSegments_.end();)
    {
        if (it->release(nowMs))
        {
            it = pendingSegments_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

ShmRingMixSource& OutputSession::mixSource(u32 channel)
{
    return (channel >= 1 && channel <= kMaxChannels) ? sources_[static_cast<std::size_t>(channel - 1)]
                                                     : gEmptyMixSource;
}

const ShmRingMixSource& OutputSession::mixSource(u32 channel) const
{
    return (channel >= 1 && channel <= kMaxChannels) ? sources_[static_cast<std::size_t>(channel - 1)]
                                                     : gEmptyMixSource;
}

ChannelConnInfo OutputSession::channelConn(u32 channel, u64 nowMs) const
{
    ChannelConnInfo info;
    const InputSlot* slot = registry_.inputSlot(channel);
    if (slot == nullptr)
    {
        return info; // registry 未映射 / channel 非法 → 空闲 + 无数据哨兵
    }
    info.slotState = slot->state.load(std::memory_order_acquire);
    info.heartbeatAgeMs = heartbeatAgeMsOf(info.slotState, slot->heartbeat_ms.load(std::memory_order_acquire), nowMs);
    info.capturing = (slot->flags.load(std::memory_order_acquire) & kFlagCapturing) != 0;
    // 采样率只在槽活跃且两端都已 prepare 时才有可比性(0 = 未知,不报不一致)。
    const u32 slotSr = slot->sample_rate;
    info.inputSampleRate = slotSr;
    info.srMismatch = info.slotState == kSlotActive && slotSr != 0 && sampleRate_ != 0 && slotSr != sampleRate_;
    // 停流态直接取发作标志(evaluateChannels 每拍维护):写方停着 = 挂起,不是失准。
    info.suspended = stallEpisode_[static_cast<std::size_t>(channel - 1)];
    return info;
}

bool OutputSession::readOwnedTrackName(u32 channel, u64 nowMs, std::string& out) const
{
    // ① 已连接(与 UI 连接灯同一判据;channel 非法 / registry 未映射时 channelConn 回全默认 ⇒ 不过)。
    if (!isConnectedForDisplay(channelConn(channel, nowMs)))
    {
        return false;
    }
    const InputSlot* slot = registry_.inputSlot(channel);
    if (slot == nullptr)
    {
        return false;
    }
    // ② 归属。先读 slot 心跳、后读条目:Input 在两次读之间恰好写了新心跳并重写条目时,两边对不上
    //    ⇒ 本拍放弃,下一拍即一致(Input 每拍都重写条目,心跳 4Hz 才变一次)。
    const u64 heartbeat = slot->heartbeat_ms.load(std::memory_order_acquire);
    u64 owner = 0;
    std::string name;
    if (!ctrl_.readTrackName(channel, owner, name))
    {
        return false;
    }
    if (owner != heartbeat)
    {
        return false;
    }
    // ③ 空串 = 宿主没给轨道名:不算「有名字」。
    if (name.empty())
    {
        return false;
    }
    out = std::move(name);
    return true;
}

u32 OutputSession::gapCount(u32 channel) const
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return 0;
    }
    return sources_[static_cast<std::size_t>(channel - 1)].gapCount();
}

u32 OutputSession::misalignCountRecent(u32 channel) const
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return 0;
    }
    const std::size_t idx = static_cast<std::size_t>(channel - 1);
    const u32 gc = sources_[idx].gapCount();
    const u32 base = misalignBaseline_[idx];
    // **只数真失准**(走带在推进、时间线上真的缺了数据 = 写方套圈)。
    //
    // 停流(写头停着)已由 ChannelConnInfo::suspended 独立承载,不再并进这个数 ——
    // 「宿主在无信号段挂起 Input」与「用户 bypass 了 Input」在 Output 侧的**每一个可观察量
    // 上完全相同**(心跳都在、写头都冻、都有饿读),没有任何信号能把它们分开;而它们与
    // 「读方跟丢了」是**性质不同**的两件事。前两版把三者塞进同一个位,于是每换一次口径就
    // 顾此失彼:v4 修「bypass 期间不得假恢复」→ v5 静音段闪失准 → v5 修短停 → v5.1 长静音仍报。
    // 一个位表达不了两件事(统筹裁定:丙案)。分开之后:
    //   · suspended  → UI 中性提示(「乐句间隙 / 挂起中」,灰蓝系,不是 ⚠);
    //   · misalignCount → 真失准的红色警报。
    // 「不得假恢复」这条保证不受影响:它的落点一直是 injectMask(数据没在推进的轨不进总线),
    // 而 suspended 现在把这件事**明确说出来**,比从前靠一个失准计数暗示要准确。
    return gc > base ? gc - base : 0; // baseline 只会落后于 gc;防守式取饱和差
}

bool OutputSession::positivePresence(std::size_t idx, bool wasInjected, u64 nowMs) noexcept
{
    // [A-6] 失准恢复的正向在场判据(设计稿 §3.4):自最近一笔缺口以来,读方确实从这一轨读出过数据。
    // 「从最近一笔缺口」而不是「从发作开始」:发作期间读成功过几块、随后又持续读不到(H3 那一形)时,
    // 早先那几块不能替后来的读不到作证。由读方自己在计缺口 / 读成功的同一处维护(readOkSinceLastGap),
    // 精确到块 —— 缺口之后同一拍里紧接着读到的那一块也算,所以普通的瞬时失准撤下时机与修前相同。
    const ShmRingMixSource& src = sources_[idx];
    const u32 tries = src.readAttemptCount();
    if (!wasInjected || tries != lastReadAttempts_[idx])
    {
        unreadInjectedSinceMs_[idx] = nowMs; // 被读了 / 本来就不在注入集里:「在注入集里却没被读」重新起算
    }
    lastReadAttempts_[idx] = tries;
    if (src.readOkSinceLastGap())
    {
        return true;
    }
    // 兜底:本轨在注入集里待满 kUnreadInjectedFallbackMs、读方一次都没被调用 —— Output 根本没在读它(面板上关了
    // 这一轨,混音时被启用位挡掉;或宿主没在调 Output),「读到过数据」无从谈起,退回旧判据(无新缺口 ∧ 数据在推进),
    // 免得一条用户自己关掉的轨把失准横幅永久钉住。H3 不会走到这里:它在注入集里的每一块都在被读(只是读不到)。
    return nowMs - unreadInjectedSinceMs_[idx] >= kUnreadInjectedFallbackMs;
}

u32 OutputSession::readOkCount(u32 channel) const
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return 0;
    }
    return sources_[static_cast<std::size_t>(channel - 1)].readOkCount();
}

u64 OutputSession::writeHead(u32 channel) const
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return 0;
    }
    return sources_[static_cast<std::size_t>(channel - 1)].writeHead();
}

u64 OutputSession::epoch(u32 channel) const
{
    if (channel < 1 || channel > kMaxChannels)
    {
        return 0;
    }
    return sources_[static_cast<std::size_t>(channel - 1)].epoch();
}

void OutputSession::forceClearMask() noexcept
{
    offlineReadyMask_.store(kOfflineJudged, std::memory_order_release); // 先发布、后清位,同 evaluateChannels
    reachableMask_.store(kOfflineJudged, std::memory_order_release);
    registry_.clearConnectedMask();
    stalledMask_.store(0, std::memory_order_release);
    injectMask_.store(0, std::memory_order_release);
}

void OutputSession::forceSetConnectedMaskBit(u32 channel)
{
    registry_.setConnectedMaskBit(channel);
}

void OutputSession::releaseSegments()
{
    for (u32 i = 0; i < kMaxChannels; ++i)
    {
        sources_[i].unbind();
        releaseHandle(audioHandles_[i]);
        // 特征侧同步解绑:featPuller_ 持的是段内裸指针,句柄一放就不能再拉。
        featBound_[i] = false;
        releaseHandle(featHandles_[i]);
    }
    featPuller_.reset();
    // frameStore_ 不清:改组/重绑不该丢已采集的特征真身(它是 Output 侧的持久化权威,
    // 04 §3.1)。真要清由桥面的 clearCoverage 走打洞路径。
}

void OutputSession::releaseHandle(SegmentHandle& handle)
{
    if (!handle.valid())
    {
        return;
    }
    if (!handle.release(steadyNowMs()))
    {
        pendingSegments_.push_back(std::move(handle));
    }
}

void OutputSession::resetChannelTracking() noexcept
{
    // 释放旧组/段后清零 per-channel 跟踪,防止旧组时序污染新组判定:onlinePrev_ 残留 true 会跳过
    // [J32] 200ms 注入延迟(切换瞬间立即注入);陈旧 lastWriteHeadChangeMs_ 可能误触 kSuspendStallMs 提前挂起。
    onlinePrev_.fill(false);
    onlineSinceMs_.fill(0);
    hbStalePrevTick_.fill(false);
    misalignedSinceMs_.fill(0);
    lastWriteHead_.fill(0);
    lastWriteHeadChangeMs_.fill(0);
    // lastGapCount_/misalignBaseline_ 对齐到**当前**累计值而不是 0:gapCount_ 是 ShmRingMixSource
    // 的进程寿命计数器,改组/重绑都不清零。填 0 会让下一拍 gc != lastGapCount_ 恒成立,
    // 把新组第一拍直接判成失准。
    for (std::size_t i = 0; i < kMaxChannels; ++i)
    {
        const u32 gc = sources_[i].gapCount();
        lastGapCount_[i] = gc;
        misalignBaseline_[i] = gc;
        lastStallFail_[i] = sources_[i].stallFailCount();
        lastReadAttempts_[i] = sources_[i].readAttemptCount(); // [A-6] 同理:读方计数也是进程寿命的
    }
    unreadInjectedSinceMs_.fill(0); // 调用方随后都把 injectMask 清零:下一拍按「不在注入集里」从那一拍重新起算
    unreadMarked_.fill(false); // [#459] 持续读不到的确认与闩:旧组 / 上一轮的证据不带进来
    excludedLatched_.fill(false);
    stallEpisode_.fill(false);
    starvingSeen_.fill(false);
}

void OutputSession::releaseSlot()
{
    if (state_.load(std::memory_order_relaxed) == OutputClaimState::kActive)
    {
        registry_.releaseOutput(pid_);
    }
}

} // namespace scvb::output
