// SPDX-License-Identifier: GPL-3.0-or-later
#include "MonitorProcessor.h"

// SCVB_MONITOR_HEADLESS:离线单测(scvb_monitor_tests)专用 —— 不实例化 WebView2 编辑器。
// 与 tests/CMakeLists.txt 把 WebViewHost.cpp / PlatformWebViewRuntime.cpp 排除在单测之外
// 同源(真 WebView2 由 gate 8 的真机 GUI pluginval 验)。生产构建从不定义本宏。
#if !SCVB_MONITOR_HEADLESS
#include "MonitorEditor.h"
#include "PlatformLog.h" // [B 线 M07] createPluginFilter 里装平台文件日志
#endif

#include "UiDefaultsStore.h" // [rc-misc c] 语言/缩放的系统级全局默认(与 Output/Input 共用一份存储)
#include "ipc/GroupProbe.h"
#include "state/InputStateCodec.h"

namespace
{
constexpr int kGroupIdMax = 8; // [J66] 1..8(A-H)
constexpr int kUiScaleMinPercent = 50;
constexpr int kUiScaleMaxPercent = 200;
constexpr std::uint64_t kGroupsProbeIntervalMs = 1000; // 1Hz 跨组探测(J70)
// 段**不存在**时的 attach 重试节流。这一条与读帧无关(读帧由定时器每拍做),
// 它挡的是「Output 还没起来」时每拍一次 open+unmap —— 4Hz 重试足够,自愈延迟无人感知。
constexpr std::uint64_t kVizAttachRetryMs = 250;
// [M] 轮询频率(SL-192)。发布器升到 **30Hz**(闸门 kPublishIntervalMs = 25ms + 60Hz 驱动,
// 每两拍一帧 = 33.3ms;**不是 33ms 闸门** —— 那个值被本卡的抖动用例否掉了,见 VizPublisher.h)之后,
// 读方采样率跟着走。曾经这里与发布器同为 4Hz,注释写着「与发布器同频,不多不少」——
// 那句话漏了一件事:两个同频时钟**互不同步**。同频异相的采样会周期性地把某一帧整个跳过
// (读到的还是上一帧),于是 UI 实得的更新率并不是发布率,而是在它上下漂。
//
// **60Hz = 2× 发布率**:任何一帧最迟 16.7ms 内被读到,再不会整帧跳过。
// 代价是 `VizPlane::read()` 跑到 60Hz —— 实测 p50 **3.80 µs**/次
// (`tests/core/test_viz_publish_cost.cpp`),即 **0.023% 一颗核**,跑在 [M] 上,买得值。
constexpr int kVizPollHz = 60;

// [B 线 M07b] viz-rate 日志行里的段状态名(与编辑器 scvb.state 的 viz 字段同一组词)。
const char* vizStateLogName(ScvbMonitorAudioProcessor::VizState s) noexcept
{
    switch (s)
    {
    case ScvbMonitorAudioProcessor::VizState::kOnline:
        return "online";
    case ScvbMonitorAudioProcessor::VizState::kAbiMismatch:
        return "abiMismatch";
    case ScvbMonitorAudioProcessor::VizState::kOffline:
    default:
        return "offline";
    }
}
} // namespace

ScvbMonitorAudioProcessor::ScvbMonitorAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
                               .withInput("Input", juce::AudioChannelSet::stereo(), true)
                               .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      vizPlane_(backend_, 1u), viz_(std::make_unique<scvb::VizSnapshot>())
{
    setLatencySamples(0); // 纯直通:不报任何 latency
    // 参数面:一个都不建。Output 的 123 冻结参数与本插件无关(J75:Monitor 0 自动化参数)。
    jassert(getParameters().isEmpty());

    // [rc-misc c] 系统级全局默认(与 Output/Input 同口径「工程 > 全局默认」:带 state 的工程会在
    // setStateInformation 里覆盖回去)。此前 Monitor 不读它,新实例恒中文、恒 100%。
    // 落盘值不可信也不会越界:langGlobal() 只放行 {zh,en,fr},缩放的 setter 自带夹取。
    followGlobalUiLanguage();
    if (const int defaultScale = scvb::uidefaults::uiScalePercentMonitor(); defaultScale > 0)
        setUiScalePercent(defaultScale);
}

ScvbMonitorAudioProcessor::~ScvbMonitorAudioProcessor()
{
    stopTimer();
}

void ScvbMonitorAudioProcessor::prepareToPlay(double sampleRate, int /*samplesPerBlock*/)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    sampleRate_ = sampleRate > 0.0 ? sampleRate : 48000.0;
    // 只读监视器:不分配音频缓冲、不建段、不 claim。attach 交给 [M] 定时器(段可能还没建起来)。
    // 这里只把段指向当前组(setStateInformation 可能已经改过 groupId_)。
    vizPlane_.setGroupReadOnly(static_cast<scvb::u32>(groupId_));
    vizState_ = VizState::kOffline;
    vizFresh_ = false;
    sawVizFrame_ = false;
    lastVizChangeMs_ = 0;
    lastAttachTryMs_ = 0;
    vizRate_.restart(); // [B 线 M07b] 音频流(重)起:上一段的残窗作废,停表期间不算进拍距
    startTimerHz(kVizPollHz);
}

void ScvbMonitorAudioProcessor::releaseResources()
{
    stopTimer(); // 先停表:此后不再有 [M] 读,锁内只剩解映射
    const juce::ScopedLock lock(lifecycleMutex_);
    vizPlane_.release();
    vizState_ = VizState::kOffline;
    vizFresh_ = false;
    sawVizFrame_ = false;
}

bool ScvbMonitorAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    // 直通插件:mono 或 stereo,进出必须一致(与 Input 同款宽松口径)。
    const auto& out = layouts.getMainOutputChannelSet();
    if (out != juce::AudioChannelSet::mono() && out != juce::AudioChannelSet::stereo())
    {
        return false;
    }
    return out == layouts.getMainInputChannelSet();
}

void ScvbMonitorAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& /*midiMessages*/)
{
    // 音频直通铁律:**一个样本都不动**,输出与输入逐样本按位相等(T42 旁路口径)。
    //
    // 这里刻意什么都不做 —— 不清 buffer、不写增益、不 copy。JUCE 的 in-place buffer 已经就是
    // 宿主的输入;任何写操作(哪怕 ×1.0f)都可能因浮点路径改变位模式,破坏 nulltest 的按位相等。
    //
    // 也绝不在此触碰任何共享段:viz 段的读取一律在 [M] 定时器([J75] RT 零写入/零读取铁律)。
    // 声道数不匹配的情形已被 isBusesLayoutSupported 挡在外面,无需补清尾部声道。
    juce::ignoreUnused(buffer);

    // 唯一的例外动作:把宿主 transport 快照发布给 [M](进程内 SPSC seqlock,**不是共享内存**)。
    // 零分配、零锁、不碰 buffer —— 逐样本按位相等不受影响(nulltest 用例覆盖)。
    // 为什么不用 viz 段里的 playhead:那份跟着发布节拍走,而竖线要的是本地时钟外推;
    // Monitor 与 Output 同处一个宿主,看到的是同一条 transport,直接读最准也最跟手。
    publishPlayhead();
}

void ScvbMonitorAudioProcessor::publishPlayhead()
{
    scvb::engine::PlayheadPod pod;
    pod.sampleRate = sampleRate_;
    if (juce::AudioPlayHead* ph = getPlayHead())
    {
        if (const auto p = ph->getPosition(); p.hasValue())
        {
            pod.timeSamples = p->getTimeInSamples().hasValue() ? *p->getTimeInSamples() : -1;
            if (p->getIsPlaying())
            {
                pod.flags |= scvb::engine::kPlayheadIsPlaying;
            }
            if (p->getIsLooping())
            {
                pod.flags |= scvb::engine::kPlayheadIsLooping;
            }
            if (const auto bpm = p->getBpm(); bpm.hasValue())
            {
                pod.bpm = *bpm;
                pod.flags |= scvb::engine::kPlayheadTempoValid;
            }
            if (const auto loop = p->getLoopPoints(); loop.hasValue())
            {
                pod.loopStartPpq = loop->ppqStart;
                pod.loopEndPpq = loop->ppqEnd;
                pod.flags |= scvb::engine::kPlayheadCycleValid;
            }
        }
    }
    playheadShot_.publish(pod);
}

scvb::engine::PlayheadPod ScvbMonitorAudioProcessor::playheadSnapshot() const
{
    scvb::engine::PlayheadPod pod;
    playheadShot_.read(pod); // 撕裂读返回全零 pod;调用方按 timeSamples < 0 过滤
    return pod;
}

void ScvbMonitorAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages)
{
    // bypass 与非 bypass 对本插件完全等价(两条路径都是纯直通)。
    processBlock(buffer, midiMessages);
}

juce::AudioProcessorEditor* ScvbMonitorAudioProcessor::createEditor()
{
    followGlobalUiLanguage(); // 必须在构造编辑器之前:首帧 seed 的语言在那里取
#if SCVB_MONITOR_HEADLESS
    return nullptr;
#else
    return new scvb::monitor::MonitorEditor(*this);
#endif
}

void ScvbMonitorAudioProcessor::setCurrentProgram(int /*index*/) {}

const juce::String ScvbMonitorAudioProcessor::getProgramName(int /*index*/)
{
    return {};
}

void ScvbMonitorAudioProcessor::changeProgramName(int /*index*/, const juce::String& /*newName*/) {}

// ---------------------------------------------------------------------------
// state(非自动化;复用 Input 的 CFGS payload 布局,state schema 零新增)
// ---------------------------------------------------------------------------

void ScvbMonitorAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    const juce::String langToSave = resolveUiLanguage(); // 会读文件,放在锁外
    const juce::ScopedLock lock(lifecycleMutex_);
    // 复用 scvb::state::InputState 的 payload 布局(channel_id / group_id / ui{scale,language})——
    // Monitor 不认领任何 channel,channelId 恒 0 且不参与语义。这样既不新增 state schema,
    // 也不触碰 docs/STATE_SCHEMA.md 本体(见 docs/contract-changes/20260825-monitor-target.md)。
    scvb::state::InputState s;
    s.channelId = 0;
    s.groupId = static_cast<scvb::u32>(groupId_);
    s.uiScale = static_cast<scvb::u32>(uiScalePercent_);
    s.uiLanguage = (uiLanguagePinned_ ? uiLanguage_ : langToSave).toStdString();

    std::vector<std::uint8_t> payload;
    if (!scvb::state::encodeInputState(s, payload))
    {
        return;
    }
    scvb::state::StateChunks chunks;
    chunks.abi = scvb::state::kCurrentAbi;
    chunks.set(scvb::state::kFourccCfgs, std::move(payload));
    std::vector<std::uint8_t> blob;
    if (!scvb::state::encodeContainer(chunks, blob))
    {
        return;
    }
    destData.append(blob.data(), blob.size());
}

void ScvbMonitorAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    if (data == nullptr || sizeInBytes <= 0)
    {
        return;
    }
    scvb::state::StateChunks chunks;
    if (scvb::state::decodeContainer(static_cast<const std::uint8_t*>(data), static_cast<std::size_t>(sizeInBytes),
                                     chunks) != scvb::state::DecodeStatus::Ok)
    {
        return; // 不可信字节:解码失败 → 拒载(不崩溃、不半填充)
    }
    // 宿主可从任意线程恢复 state;下面写 groupId_/uiScale/uiLanguage_,而 [M] 同时在读它们。
    const juce::ScopedLock lock(lifecycleMutex_);
    // 高版本 abi:拒载(CLAUDE.md §7.3)。Monitor 是只读观察器,state 只影响「看哪一组」,
    // 无需 preservedOriginal 回写 —— 丢的只是一个视图偏好,不是用户数据。
    if (scvb::state::decideInputStateAbi(chunks.abi) == scvb::state::InputStateAbiDecision::RejectNewer)
    {
        DBG("SCVB Monitor: state abi " << chunks.abi << " > current " << scvb::state::kCurrentAbi
                                       << "; refusing load (upgrade required)");
        return;
    }

    const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
    if (cfg == nullptr)
    {
        return;
    }
    scvb::state::InputState s;
    if (!scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), s))
    {
        return; // 范围校验失败 → 拒载
    }
    // setObservedGroup 自己取锁(juce::CriticalSection 可重入,与 Output 同款)。
    setObservedGroup(static_cast<int>(s.groupId));
    setUiScalePercent(static_cast<int>(s.uiScale));
    // 归一化到 {zh,en,fr}(§1.30):codec 只限长度不限取值 —— 工程里塞了别的串会原样进
    // WebView 首帧 seed。与 setUiLanguage() 同一条路,免得两个入口口径不同。
    setUiLanguage(juce::String::fromUTF8(s.uiLanguage.c_str(), static_cast<int>(s.uiLanguage.size())));
}

// ---------------------------------------------------------------------------
// [M] 桥入口
// ---------------------------------------------------------------------------

bool ScvbMonitorAudioProcessor::setObservedGroup(int groupId)
{
    groupId = juce::jlimit(1, kGroupIdMax, groupId);
    const juce::ScopedLock lock(lifecycleMutex_);
    if (groupId == groupId_)
    {
        return false;
    }
    groupId_ = groupId;
    // 只读换段:释放旧组句柄 + 指向新组,**不在这里 attach** —— 新组的 Output 可能还没上线,
    // attach 由 [M] 定时器重试(段不存在时 4Hz 节流)。绝不用 changeGroup():那是写方路径,会把「新组无写方」变成建段。
    vizPlane_.setGroupReadOnly(static_cast<scvb::u32>(groupId));
    vizState_ = VizState::kOffline;
    vizFresh_ = false;
    sawVizFrame_ = false;
    lastVizPublishMs_ = 0;
    lastVizChangeMs_ = 0;
    lastAttachTryMs_ = 0;
    *viz_ = scvb::VizSnapshot{}; // 清空上一组的车道,避免换组瞬间画出别人的曲线
    vizRate_.restart(); // [B 线 M07b] 一窗只算一个组:换组前的残窗作废(日志行里的 group 才不会张冠李戴)
    return true;
}

void ScvbMonitorAudioProcessor::setUiScalePercent(int percent)
{
    uiScalePercent_ = juce::jlimit(kUiScaleMinPercent, kUiScaleMaxPercent, percent);
}

void ScvbMonitorAudioProcessor::setUiLanguage(const juce::String& lang)
{
    // 自己归一化,不假设调用方做过(§1.30:未知 code 回退 zh)。桥入口已经 normalize 过一次,
    // 但 setStateInformation 那条路的字节来自工程文件 —— 不可信。
    // 这里不调 scvb::bridge::normalizeLang:那会把 BridgeBase.cpp 拖进离线单测目标
    // (scvb_monitor_tests 只编 MonitorProcessor.cpp 与 UiDefaultsStore.cpp),口径三行写死更省。
    const juce::ScopedLock lock(lifecycleMutex_); // 语言与「已定」这一位要一起变;可重入(恢复 state 时已持锁)
    uiLanguage_ = (lang == "en" || lang == "fr") ? lang : juce::String("zh");
    uiLanguagePinned_ = true;
}

juce::String ScvbMonitorAudioProcessor::resolveUiLanguage() const
{
    {
        const juce::ScopedLock lock(lifecycleMutex_);
        if (uiLanguagePinned_)
        {
            return uiLanguage_; // 已定的实例不读文件:宿主可能频繁取 state
        }
    }
    const juce::String globalLang = scvb::uidefaults::langGlobal(); // 读文件,放在锁外
    const juce::ScopedLock lock(lifecycleMutex_); // 与 setStateInformation(可能来自任意线程)串行
    return uiLanguagePinned_ || globalLang.isEmpty() ? uiLanguage_ : globalLang;
}

void ScvbMonitorAudioProcessor::followGlobalUiLanguage()
{
    const juce::String lang = resolveUiLanguage();
    const juce::ScopedLock lock(lifecycleMutex_);
    if (!uiLanguagePinned_)
    {
        uiLanguage_ = lang;
    }
}

// ---------------------------------------------------------------------------
// [M] 60Hz 定时器(SL-192;发布器 30Hz):viz attach/读 + 1Hz 跨组探测
// ---------------------------------------------------------------------------

void ScvbMonitorAudioProcessor::timerCallback()
{
    tickMessageThread(scvb::steadyNowMs());
}

void ScvbMonitorAudioProcessor::tickMessageThread(std::uint64_t now)
{
    // [B 线 M07b] 编辑器在不在:取锁之前读(getActiveEditor 自己取 JUCE 的 activeEditorLock),
    // 不在 lifecycleMutex_ 里再套一把别的锁。只进日志行。
    const bool editorOpen = getActiveEditor() != nullptr;
    const juce::ScopedLock lock(lifecycleMutex_);
    vizRate_.onTick(now); // [B 线 M07b] 定时器这一拍本身(看它有没有被拉长 / 合并)
    refreshViz(now);

    if (now - lastGroupsProbeMs_ >= kGroupsProbeIntervalMs)
    {
        lastGroupsProbeMs_ = now;
        // [J70] 只读探测各组 registry(FILE_MAP_READ);本组也探测 —— Monitor 从不打开本组 registry。
        groupsOnline_ = scvb::probeGroupsOnline(backend_, static_cast<scvb::u32>(groupId_), now,
                                                /*includeOwnGroup=*/true);
    }

    // [B 线 M07b] 每约 10 s 收一窗;装了平台文件日志(mac)时写一行 viz-rate。段状态与编辑器在不在
    // 都取收窗这一刻的(push 为 0 时据 editor=off 分辨「没开窗」与「开着却推不出去」)。
    vizRate_.closeIfDue(now, groupId_, vizStateLogName(vizState_), editorOpen);
}

void ScvbMonitorAudioProcessor::noteVizPushed(std::uint64_t nowMs)
{
    // 调用方(MonitorEditor::emitTick)已持 lifecycleLock();这里再取一次是可重入的同一把锁,
    // 让本入口不依赖调用方的这条前提(与 setObservedGroup 同款)。
    const juce::ScopedLock lock(lifecycleMutex_);
    vizRate_.onPush(nowMs);
}

void ScvbMonitorAudioProcessor::refreshViz(std::uint64_t nowMs)
{
    // ① 已 attach 但帧陈旧:写方要么只是停摆、要么进程已经没了。**分辨这两者只有一个办法 ——
    // 松开自己的映射再探一次**。命名段的存活是引用计数的:只要 Monitor 自己还抱着映射,
    // 段就不会消失,于是「写方进程退出」永远看不出来,UI 会一直显示一份僵尸数据。
    // 松手后:段真没了 → attach 失败 → 空态;写方还在(只是没发新帧)→ attach 成功 → 维持在线但陈旧。
    // 注意**不重置** sawVizFrame_/lastVizPublishMs_ —— 重新读到同一个 publish_ms 不算新帧,
    // 否则每次探测都会把自己「刷新」一遍,永远判不出陈旧。
    if (vizPlane_.isOpen() && sawVizFrame_ && !vizFresh_ && nowMs - lastStaleProbeMs_ >= kVizStaleMs)
    {
        lastStaleProbeMs_ = nowMs;
        vizPlane_.release();
        lastAttachTryMs_ = 0; // 同一拍内立刻重试
    }

    if (!vizPlane_.isOpen())
    {
        if (nowMs - lastAttachTryMs_ < kVizAttachRetryMs)
        {
            return;
        }
        lastAttachTryMs_ = nowMs;
        switch (vizPlane_.attachReadOnly())
        {
        case scvb::InitResult::kOk:
            vizState_ = VizState::kOnline;
            break;
        case scvb::InitResult::kAbiMismatch:
            // 拒连(J40):绝不半兼容读。下一拍仍会重试 —— 对端升级后自愈,而 attach 失败的
            // 每一拍只是一次 open+unmap,不映射、不读段内容,代价可忽略。
            vizState_ = VizState::kAbiMismatch;
            vizFresh_ = false;
            return;
        case scvb::InitResult::kFailed:
        default:
            vizState_ = VizState::kOffline; // 段不存在 = Output 未在该组上线:空态,下拍再试
            vizFresh_ = false;
            return;
        }
    }

    // 一致性读;撕裂(连续 8 次)则沿用上帧,不清空、不闪烁。
    vizRate_.onPoll(nowMs); // [B 线 M07b] 真的去读了一次段(上面 attach 不上的早退拍子不算)
    if (vizPlane_.read(*viz_))
    {
        // 首帧必算「有新帧」:publish_ms 完全可以合法地是 0(写方用的是自己的时钟基准),
        // 光比 publish_ms 会把首帧当成「没动过」,于是永远判陈旧。
        if (!sawVizFrame_ || viz_->publishMs != lastVizPublishMs_)
        {
            sawVizFrame_ = true;
            lastVizPublishMs_ = viz_->publishMs;
            lastVizChangeMs_ = nowMs;
            vizRate_.onFresh(nowMs); // [B 线 M07b] 读到新帧(与判陈旧用的是同一个判据)
        }
    }
    vizFresh_ = sawVizFrame_ && (nowMs - lastVizChangeMs_) < kVizStaleMs;
}

// ---------------------------------------------------------------------------

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
#if !SCVB_MONITOR_HEADLESS
    // [B 线 M07] 平台文件日志 + IPC 诊断 sink(mac:~/Library/Logs/Synchain/SCVB/monitor.log;Windows 空操作)。
    // 落点理由同 InputPluginEntry.cpp:早于本二进制里任何一个 Processor 的构造;每个二进制只装一次。
    // 离线单测(SCVB_MONITOR_HEADLESS)不编 PlatformLog.cpp,与它不编 MonitorEditor 同一条线。
    scvb::platformlog::install("monitor", JucePlugin_VersionString);
#endif
    return new ScvbMonitorAudioProcessor();
}
