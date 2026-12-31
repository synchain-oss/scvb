// SPDX-License-Identifier: GPL-3.0-or-later
#include "OutputProcessor.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "AnalyzeScopeMath.h" // [SL-242] 范围 → hop 窗的向内取整(纯函数,scvb_tests 直接断言)
#include "BridgeBase.h" // Min/MaxUiScale(缩放档位边界的单一真源,§1.28)
#include "HostId.h" // [J150] 桥面 §1.1 `host` 的取值口径
#include "OutputUiState.h"
#include "SegmentEditService.h"
#include "UiDefaultsStore.h"
#include "analysis/HopMath.h" // [SL-262] 采样点→hop 的唯一换算口径(与分析入口共用)
#include "analysis/LoudnessMode.h" // [SL-252] parseLoudnessMode:字符串→档位的唯一真源
#include "analysis/WaveValleys.h" // [J145] §1.27 valleys[]:吸附谷点
#include "engine/FreezeBits.h" // freeze 位解码的唯一口径(与 DspArbiter 共用,#106 复审建议⑥)
#include "ipc/GroupProbe.h" // [B 线 M03] 跨组只读探测(经后端抽象;取代只限 Win32 的 RegistryProbe)
#include "output/MixMath.h"
#include "state/FeaturesSnapshot.h" // [SL-226] FrameStore ↔ FEAT 搬运
#include "state/SidecarStore.h" // [SL-226] >8MB 转外部文件(ADR-007 阈值 + 04 §5.3 回滞)
#include "state/StateMigration.h"

namespace
{
constexpr int kGroupIdMax = 8; // [J66] 1..8
constexpr int kVersionMax = 2; // [J59] 1..2
constexpr int kTimelineInvalidTicks = 12; // 25Hz × 0.5s(§4.2 连续无效判定)
// [#459] 一轨读不到、计了缺口之后,读回来的第一块从 0 走这么长的去咔嗒淡入(见 renderSpan / gapRampMask_)。
// 它不是段间过渡,不用 ADR-010 的 80 ms:那段淡入会落在每次受影响的循环开头,平均要吃掉约 40 ms 的有效电平;
// 这里只为把「整幅接回」那一下台阶抹掉。5 ms 是常见的剪辑去咔嗒长度(48 kHz 下 240 个样本),短到听不出电平变化,
// 又比单个样本的台阶长得多;常见块长(≥ 256)下在读回来的那一块之内就走完。
constexpr double kGapDeClickSeconds = 0.005;
// [SL-545] 插件自己写它的地方要标来源(leadOrigin_);ParamID 冻结(docs/PARAMETERS.md index 2)。
constexpr const char* kLeadSelectId = "lead_select";

// [J146] runtime state → 分析参数的换算,**唯一一份**:`startAnalysis`(松手档与「点分析」)与
// 拖动档预览 `previewVadSegmentation` 都从这里取。预览要回答的是「松手后那一趟会怎么判」,
// 两边各写一份换算就是第二把尺子 —— 下面那条单位对位一旦只改一边,预览就会和结果对不上。
//
// 单位换算(**两侧不是同一个量**,直接透传会让 VAD 一段都切不出来):
//   · state 的 analysis.vad.threshold_db 是**绝对**静音门限,UI 档位 −60..−10 dB、默认 −38;
//   · VadParams::thresholdDb 是**自适应基准之下的深度**(T_on = A − thresholdDb),默认 30。
// 以两侧各自的默认值为锚做线性对位:depth = kVadUiRefDb − ui,取 kVadUiRef = −8 使
// ui=−38 恰好落回 depth=30。方向也对:ui 越低(越想收更轻的声)→ depth 越大 → 门限越低。
// 直接把 −45 当 depth 用会得到 T_on = A + 45 —— 门限**高过**基准,任何素材都过不去,
// 于是分析跑完却零段(v4 实测 P0-1 的次生现象)。
scvb::analysis::VadParams analysisVadParamsOf(const OutputRuntimeState& rt)
{
    constexpr float kVadUiRefDb = -8.0f;
    scvb::analysis::VadParams v;
    v.thresholdDb = juce::jlimit(1.0f, 80.0f, kVadUiRefDb - rt.vadThresholdDb);
    v.hysteresisDb = rt.vadHysteresisDb;
    v.hangoverMs = rt.vadHangoverMs;
    v.paddingPreMs = rt.vadPaddingPreMs;
    v.paddingPostMs = rt.vadPaddingPostMs;
    v.minSegmentMs = rt.segmentationMinSegmentMs;
    return v;
}

scvb::analysis::SegmentationParams analysisSegParamsOf(const OutputRuntimeState& rt)
{
    scvb::analysis::SegmentationParams sp;
    sp.minSegmentMs = static_cast<double>(rt.segmentationMinSegmentMs);
    sp.sensitivity = static_cast<double>(rt.segmentationSensitivity);
    return sp;
}

// [J150] 测试注入的宿主类型(nullopt = 按真实宿主判定)。只由 setHostTypeForTesting 写,
// 单测线程;与下面 sidecarTestBaseDirRef 同款。
std::optional<juce::PluginHostType::HostType>& hostTypeTestOverrideRef()
{
    static std::optional<juce::PluginHostType::HostType> type;
    return type;
}
} // namespace

void ScvbOutputAudioProcessor::setHostTypeForTesting(std::optional<juce::PluginHostType::HostType> type)
{
    hostTypeTestOverrideRef() = type;
}

ScvbOutputAudioProcessor::ScvbOutputAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
                               .withInput("Input", juce::AudioChannelSet::stereo(), true)
                               .withOutput("Output", juce::AudioChannelSet::stereo(), true)),
      session_(backend_, scvb::currentProcessId()),
      vizPublisher_(backend_, 1u), // [T44] 组号随 setGroupId/prepareToPlay 校正
      apvts(*this, nullptr, "PARAMETERS", createParameterLayout())
{
    setLatencySamples(0); // ADR-002:Output 不报额外 latency(对齐靠时间线,不靠 PDC)

    // [#459] 缺口之后的去咔嗒增益平时恒 1。LinearSmoother 缺省是 0,而这一路只在缺口之后才设目标:
    // 不在这里置 1 的话,prepareToPlay 之前被调用的混音路径会把每一轨乘成 0。
    for (auto& d : gapDeClick_)
    {
        d.setCurrentAndTargetValue(1.0f);
    }

    // [J169 / SL-568] 输出开关有两份:打印器三态求值读 outputEnabled_,音频线程的 DSP 权威读
    // session_.outputEnabled()。OutputSession 自己的成员缺省是开(核心类的缺省,本卡不动),新插实例的
    // 初值以 outputEnabled_ 为准 —— 不同步的话界面显示「跟随宿主」,总线却按引擎曲线出声。
    session_.setOutputEnabled(outputEnabled_);

    // 缩放的系统级全局默认(§1.29「保持」落盘的那一档);工程 state 若带 CFGS 会在
    // setStateInformation 里覆盖它 —— 工程 > 全局默认。0 = 从未「保持」过,沿用出厂档(kFactoryUiScalePercent)。
    // 构造期读一次本地小文件(几百字节 XML)是刻意的:此值必须在宿主取首个编辑器尺寸
    // 之前就位,而构造发生在宿主的加载线程、不在音频线程,毛刺风险已评估为可接受。
    if (const int defaultScale = scvb::uidefaults::uiScalePercent(); defaultScale > 0)
    {
        uiScale_ = defaultScale;
    }
    // 语言的系统级全局默认(§1.30 setLang 落盘的那一个);同样是「工程 > 全局默认」——
    // 带 CFGS 的工程会在 setStateInformation 里覆盖回去。新加载的实例靠这一行拿回用户选过的
    // 语言,否则「选过」的全局位只会把语言卡挡掉、界面照样是英文(v5 实测 P1-6)。
    followGlobalUiLanguage();

    // [SL-215] 会话 GUID 在构造期就生成:它是 sidecar 文件名隔离的根基,而设置页的存储状态行
    // 在用户还没保存过工程时就要显示它 —— 留空(或此前那串写死的全零)会让这一行恒是废话。
    // 工程里存过合法值的话,setStateInformation 会覆盖掉这个新生成的值(工程 > 新生成),
    // 与相邻的 uiScale_ / uiLanguage_「工程 > 全局默认」同一条口径。
    // 生成器用 juce::Uuid().toDashedString(),与 STATE_SCHEMA §4.3 点名的口径逐字一致。
    // §4.3 写的「首次 getStateInformation() 时自生成」说的是**生成时机**;这里提前到构造期,
    // 只为让设置页在首次存盘前也有真值可显示 —— 落盘格式(36 字符 dashed UUID)与「永久随
    // state」的语义都不变,工程里存过的值仍然压过它。
    sessionGuid_ = juce::Uuid().toDashedString();

    // [J150] 宿主标识:构造期判定一次(PluginHostType 按宿主可执行文件名识别,不在音频线程)。
    // 测试注入见 setHostTypeForTesting;生产路径恒走 juce::PluginHostType().type。
    hostId_ = scvb::output::hostIdOf(hostTypeTestOverrideRef().value_or(juce::PluginHostType().type));

    handles_ = scvb::params::collectParamHandles(apvts);
    printer_.setShot(&playheadShot_);
    printer_.installHostEchoShield(apvts);
    apvts.addParameterListener(kLeadSelectId, &leadOriginListener_); // [SL-545 / J143b] 析构时摘

    // CRVS 段真身默认版本名([J05]:空值回落 V{n};加载 CRVS 时会被覆盖)。
    crvsData_.versions[0].meta.name = "V1";
    crvsData_.versions[1].meta.name = "V2";
}

ScvbOutputAudioProcessor::~ScvbOutputAudioProcessor()
{
    apvts.removeParameterListener(kLeadSelectId, &leadOriginListener_); // [SL-545] 构造期挂的
    stopTimer();
    vizTimer_.reset(); // [SL-192] viz 独立定时器:先拆,免得析构过程中还有一拍打进来
    panPreviewTimer_.reset(); // [J157] 同上:它的回调要取 lifecycleMutex_、碰 authority_
    // 顺序不可倒:先 cancelAnalysis() 把工作线程 signal + join 掉 —— join 返回即保证 run() 已经
    // 结束,此后不会再有人调 triggerAsyncUpdate();再 cancelPendingUpdate() 撤掉可能已经入队的
    // 那一次派发。两步做完,消息队列里不可能再有指向本对象的回调。
    //
    // 反例(修复前):run() 末尾裸 callAsync 捕获 &owner_,而析构不取消分析 —— 用户在分析跑着时
    // 把插件从轨上删掉,消息一旦入队就一定会被派发,于是 finishAnalysis 打在已析构对象上
    // (里面还要取 lifecycleMutex_、写 crvsData_)= 宿主崩溃。
    cancelAnalysis();
    // cancelAnalysis() 自 v5.3 起**只 signal 不 join**(消息线程不能被 join 堵住,见
    // retiredJobs_ 头注)。析构是唯一必须真的等到线程停的地方 —— 上面那段「join 返回即保证
    // run() 已结束」的推理**全靠这一步**,少了它就退回 R5 那个 use-after-free。
    // 这里阻塞是对的:拆机时刻,而且 run() 看到 threadShouldExit 会很快返回。
    joinRetiredJobs();
    cancelPendingUpdate();

    const juce::ScopedLock lock(lifecycleMutex_);
    session_.release(scvb::steadyNowMs());
}

juce::AudioProcessorValueTreeState::ParameterLayout ScvbOutputAudioProcessor::createParameterLayout()
{
    // T15:123 参数冻结布局(params-v0 v2.2 §一 / J59 / J65)。
    return scvb::params::makeOutputLayout();
}

void ScvbOutputAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    const juce::ScopedLock lock(lifecycleMutex_);

    // [SL-254 / J95①] 离线渲染态在**这里也同步一次**(tick 首那次仍保留,两处都要)。
    // 宿主 bounce 的典型序列是 setNonRealtime(true) → prepareToPlay → 首块:只在 tick 首取的话,
    // Input 侧 isNonRealtime() 是**逐块**即时生效、Output 侧要等下一拍 [M],中间那段里 Input 已按
    // mask 硬切静音而 Output 还在走 200ms 墙钟闸 —— 又是一段全零窗,且同样按离线倍速放大。
    // 在 prepare 补一次正好卡在首块之前把这个不对称窗口收掉;tick 首那次负责运行期切换。
    session_.setNonRealtime(isNonRealtime());

    sampleRate_.store(sampleRate > 0.0 ? sampleRate : 48000.0, std::memory_order_relaxed); // 原子写(PR#55 第9轮)
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    preparedMaxBlock_ = samplesPerBlock > 0 ? samplesPerBlock : 512;
    accumL_.assign(static_cast<std::size_t>(preparedMaxBlock_), 0.0f);
    accumR_.assign(static_cast<std::size_t>(preparedMaxBlock_), 0.0f);
    for (auto& tb : trackBuf_)
    {
        tb.assign(static_cast<std::size_t>(2) * static_cast<std::size_t>(preparedMaxBlock_), 0.0f);
    }

    handles_ = scvb::params::collectParamHandles(apvts);

    const auto now = scvb::steadyNowMs();
    session_.prepare(static_cast<scvb::u32>(sr), static_cast<scvb::u32>(preparedMaxBlock_), now);
    publishEnabledMask(); // 命令行导出在第一块之前一拍 [M] 都不跑,工程里关掉的轨也不能进第一块
    authority_.prepare(sr, handles_);
    busXfade_.prepare(sr);
    busXfade_.resetToPassthrough();

    // 平滑器:ms_balance g_M/g_S 与全局 width 10ms;per-channel 注入 fade 80ms(§5.2 过渡语义)。
    gMSmoother_.reset(sr, 0.010);
    gSSmoother_.reset(sr, 0.010);
    globalWidthSmoother_.reset(sr, 0.010);
    for (auto& f : channelFade_)
    {
        f.reset(sr, 0.080);
    }
    // [#459] 缺口之后的去咔嗒淡入:音频流重起,上一轮「下一块要从 0 接回」的记账与进行到一半的淡入都作废。
    gapRampMask_ = 0;
    for (auto& d : gapDeClick_)
    {
        d.reset(sr, kGapDeClickSeconds);
        d.setCurrentAndTargetValue(1.0f);
    }
    // [SL-488] 重新 prepare = 音频流重起,上一轮「刚混进过」的记账作废。不能指望 prepare 后首段
    // 必走早退:本类 25Hz Timer 从不停,首块之前 [M] 可能已重新 claim 并把 inject 填回来;而
    // channelFade_.reset() 只换档、不改当前值 —— 两者凑齐,一条 release 期间被关掉的轨会被当成
    // 释放中读环、响 80ms。连调两次 prepareToPlay(中间不 release)时 inject 不被清,同样靠这一行挡。
    releasableMask_ = 0;
    stalledRawLatched_ = false; // [A-8] 音频流重起:上一轮「全部停滞、已回原声」的闩不延续
    busTargetMix_ = false; // 和 busXfade_ 一起回到直通端
    lastBusSilent_ = false;

    // 打印器接线(C8 setShot 已在构造完成;此处重绑车道 + 启打印 Timer,见 startPrinting)。
    rebindVersion();
    printer_.startPrinting();

    lastT0Out_ = std::numeric_limits<int64_t>::lowest();
    expectedNextOut_ = std::numeric_limits<int64_t>::lowest();
    prepared_ = true;
    playStart_.restart(); // 导出前重新 prepare、中间没有停走带的块,之后第一块也算一次起播
    if (scvb::diag::PlayStartProbe::Snapshot shot; playStart_.read(shot))
    {
        playStartLog_.prepared(scvb::steadyNowMs(), shot.run);
    }
    logStream("prepare");

    // [T44/J75] viz 段**不在这里建**。建/释放一律交给 [M] 每拍按 claim 态裁决(syncVizSegment)——
    // 理由见 R1:同组第二个 Output 是 kObserver([J66]「同组内只读观察」),它若也建段并 4Hz 写,
    // 两个写方会同时推同一个 seqlock,读方拿到的帧可以是两次发布的拼接(seq 偶数、内容却撕裂),
    // 而且**看起来完全正常**。此处只把段指向当前组。
    vizPublisher_.setGroup(static_cast<scvb::u32>(groupId_));

    startTimerHz(25);
    // [SL-192] viz 发布走**独立定时器**(为什么独立、为什么 60Hz:见 OutputProcessor.h 的 vizTimer_ 注释)。
    // 惰性建、可重入:prepareToPlay 会被反复调用,已在跑就只是重设周期。
    if (vizTimer_ == nullptr)
    {
        vizTimer_ = std::make_unique<juce::TimedCallback>([this] {
            const auto now = scvb::steadyNowMs();
            const juce::ScopedLock lock(lifecycleMutex_);
            publishVizFrame(now);
            // [B 线 M07b] 实得速率:本拍记一次 tick;发布器的累计计数这一拍涨了才记 publish(闸门挡掉的拍子、
            // 本实例不是 viz 写方的拍子都不算)。`now` 是取锁前采的 = 定时器真正打进来的时刻。
            vizRate_.onBeat(now, vizPublisher_.publishCount(), vizPublisher_.isOpen(), groupId_);
        });
    }
    vizRate_.restart(); // [B 线 M07b] 音频流(重)起:上一段的残窗作废,停表期间不算进拍距(持着 lifecycleMutex_)
    vizTimer_->startTimer(scvb::output::VizPublisher::kPublishTimerRequestMs);
}

void ScvbOutputAudioProcessor::releaseResources()
{
    // [SL-192] 先停 viz 定时器再取锁:它的回调自己要取 lifecycleMutex_,而 stopTimer() 会等
    // 正在执行的那一拍跑完 —— 顺序倒过来就是「持锁等一个要拿同一把锁的回调」= 自死锁。
    if (vizTimer_ != nullptr)
    {
        vizTimer_->stopTimer();
    }
    // [SL-489] 先停打印 Timer、再(锁内)闭合 gesture。只闭不停的话,播放头快照只在 processBlock 里
    // 发布、停用后冻在最后一次 playing 的那一帧,打印器的三道防护(非 Print / 非 playing /
    // 无时间线)对这份冻结快照一道都不开火 —— 下一拍 tick 就把刚闭合的 gesture 重新打开,
    // 宿主 Write/Touch 档下车道被卡住的值占着,且 gesture 永不闭合。prepareToPlay 的
    // startPrinting 是对称的恢复点。**本类自己的 25Hz Timer 不停**:心跳与 owner.lock 续租挂在上面。
    // 停 Timer 与上面的 viz 定时器同样放在锁外(SL-192 的顺序):打印 tick 今天不取 lifecycleMutex_,
    // 但别让「不死锁」依赖这条没人盯的前提。
    // ⚠ 上面「冻在最后一次 playing 的那一帧」是 [SL-527] 之前的形态:现在锁内会补发一帧清掉
    // playing 位的快照,打印器「非 playing」那道防护本身就会开火。于是 gesture 不重开这件事
    // 有两层各自兜得住 —— SL-489 那格 host 用例删掉其中任一层都仍绿,分辨不出单层失效。
    // 两层都留:这一层不依赖快照内容,那一层还管着 mode / UI phase 等别的读者。
    printer_.stopPrinting();
    const juce::ScopedLock lock(lifecycleMutex_);
    logStream("release"); // 排在采样率清零之前
    session_.release(scvb::steadyNowMs());
    vizPublisher_.release(); // [T44] viz 段与主链路同生命周期
    printer_.endAllGestures();
    // [SL-527] 播放头快照只在 processBlock 里发布,停用后冻在最后一帧 —— playing 位仍真。
    // 25Hz tick 照常据此求 mode,可一直停在 Print ⇒ setVersionActive / copyVersion 的 PRINT 闸
    // ([SL-484])拒切拒复制,web 侧按 playhead.isPlaying 判的 phase 也把版本按钮灰着,直到下次
    // prepareToPlay 之后的首块。这里补发一帧只清 playing 位的快照(其余字段取自上一帧),让
    // 所有读者(mode 求值、停流记账、recapture 边沿、editor 的 playhead / captureProgress)
    // 同时看到「停」。写方前提:宿主不让 releaseResources 与 processBlock 并发(prepareToPlay
    // 改写 lastT0Out_ / 累加缓冲靠的是同一条前提),所以这里不会与音频线程的 publish 交错。
    // ⚠「取自上一帧」只在这次读没撕裂时成立:撕裂时 playheadSnapshot() 回的是默认值 pod
    // (timeSamples=-1、flags=0),发出去的是「停 + 无位置 + 无循环区」,方向仍是停。
    // 按上面的前提这里读不到撕裂。
    {
        scvb::engine::PlayheadPod stopped = playheadSnapshot();
        stopped.flags &= ~static_cast<std::uint32_t>(scvb::engine::kPlayheadIsPlaying);
        playheadShot_.publish(stopped);
    }
    prepared_ = false;
    sampleRate_.store(
        0.0, std::memory_order_relaxed); // 复位:isPrepared()/sr 守卫在 release 后回到「未 prepare」(PR#55 第10轮缺陷1)
    // [SL-478] 单块时间线标志只在 processBlock 里刷新。宿主先丢时间线、再停音频引擎的话,
    // 它会冻在 0,hostTimelineMissing() 跟着冻在 true,而那时 §1.2/§1.3 一直拒绝(采集打不开,
    // 输出开关两向都拨不动;[SL-509] 起关采集不再受它挡)。
    // 这里只复位这个 atomic,由定时器下一拍在消息线程上撤掉 timelineMissing_
    // (releaseResources 不保证在消息线程,那个 bool 是 [M] 独占,不在这里直接写)。
    timelineValid_.store(1, std::memory_order_relaxed);
}

void ScvbOutputAudioProcessor::logStream(const char* event)
{
    loggedNonRealtime_ = isNonRealtime();
    scvb::diag::StreamLine line;
    line.role = "output";
    line.event = event;
    line.group = groupId_;
    line.nonRealtime = loggedNonRealtime_;
    line.sampleRate = sampleRate_.load(std::memory_order_relaxed);
    line.block = preparedMaxBlock_;
    scvb::diag::reportStream(logTag_, line);
}

void ScvbOutputAudioProcessor::tickStreamLog(std::uint64_t nowMs)
{
    if (isNonRealtime() != loggedNonRealtime_)
    {
        logStream("nrt-change"); // 宿主没有重新 prepare 就切了离线标志
    }
    if (scvb::diag::vizRateSink() == nullptr)
    {
        return;
    }
    scvb::diag::PlayStartProbe::Snapshot shot;
    std::string line;
    if (playStart_.read(shot) &&
        playStartLog_.onTick(nowMs, shot, logTag_, sampleRate_.load(std::memory_order_relaxed), line))
    {
        scvb::diag::reportVizRate(line);
    }
}

void ScvbOutputAudioProcessor::rebindVersion()
{
    authority_.setVersionActive(versionActive_);
    rebuildAllCurves(); // 由 CRVS 段真身重建曲线 + 打印器重取活动版本曲线(T29)
    printer_.bindVersion(versionActive_, handles_);
}

bool ScvbOutputAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    // ADR-003:Output 总线固定 stereo(读 15 环求和后替换总线)。
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo() &&
           layouts.getMainInputChannelSet() == juce::AudioChannelSet::stereo();
}

float ScvbOutputAudioProcessor::readGlobalWidth() const noexcept
{
    return handles_.rawWidth != nullptr ? handles_.rawWidth->load(std::memory_order_relaxed) : 100.0f;
}

float ScvbOutputAudioProcessor::readMsBalance() const noexcept
{
    return handles_.rawMsBalance != nullptr ? handles_.rawMsBalance->load(std::memory_order_relaxed) : 0.0f;
}

void ScvbOutputAudioProcessor::beginPlayStartBlock(bool haveTime, int64_t t0, int total, bool playing) noexcept
{
    const bool advancing = haveTime && t0 >= 0 && t0 == expectedNextOut_;
    scvb::diag::PlayStartScene scene;
    if (scvb::diag::vizRateSink() != nullptr)
    {
        session_.sampleStartScene(playStart_.startsRun(playing, advancing), haveTime ? t0 : -1, scene);
    }
    playStart_.beginBlock(playing, advancing, isNonRealtime(), total, scene);
}

void ScvbOutputAudioProcessor::trackPodEpoch(bool haveTime, int64_t t0, int total, bool playing) noexcept
{
    // pod epoch(§5.2 步骤 2;停走带静止 t0 不变不算跳变)。
    if (haveTime && t0 >= 0)
    {
        if (t0 != expectedNextOut_ && (playing || t0 != lastT0Out_))
        {
            ++podEpoch_;
        }
        lastT0Out_ = t0;
        // [SL-487] 按宿主给的整块长推进 —— 取夹取后的 n 的话,超长块之后下一块的 t0 恒对不上,
        // 每块都会被误判成时间线跳变(epoch 连跳 ⇒ 打印器每块 endAllGestures)。
        expectedNextOut_ = t0 + total;
    }
}

void ScvbOutputAudioProcessor::publishPlayhead(const juce::AudioPlayHead::PositionInfo& pos, bool haveTime,
                                               bool playing, bool bypassed)
{
    scvb::engine::PlayheadPod pod;
    pod.sampleRate = sampleRate_.load(std::memory_order_relaxed); // 原子读(PR#55 第9轮)
    pod.epoch = podEpoch_;
    pod.timeSamples = haveTime ? *pos.getTimeInSamples() : -1;
    if (playing)
    {
        pod.flags |= scvb::engine::kPlayheadIsPlaying;
    }
    if (pos.getIsLooping())
    {
        pod.flags |= scvb::engine::kPlayheadIsLooping;
    }
    if (bypassed)
    {
        pod.flags |= scvb::engine::kPlayheadHostBypassed;
    }
    if (const auto ppq = pos.getPpqPosition(); ppq.hasValue())
    {
        pod.ppq = *ppq;
        pod.flags |= scvb::engine::kPlayheadMusicValid;
    }
    if (const auto bpm = pos.getBpm(); bpm.hasValue())
    {
        pod.bpm = *bpm;
        pod.flags |= scvb::engine::kPlayheadTempoValid;
    }
    // [J147] 拍号:Tab1 手动范围按小节显示要它(契约 §2.6 `timeSigNum`/`timeSigDen`)。
    // 只拷两个 int,零分配;合理域的判定留给 [M] 侧的 hostTempoOf(PlayheadShot.h)。
    if (const auto sig = pos.getTimeSignature(); sig.hasValue())
    {
        pod.timeSigNum = sig->numerator;
        pod.timeSigDen = sig->denominator;
        pod.flags |= scvb::engine::kPlayheadTimeSigValid;
    }
    if (const auto loop = pos.getLoopPoints(); loop.hasValue())
    {
        pod.loopStartPpq = loop->ppqStart;
        pod.loopEndPpq = loop->ppqEnd;
        pod.flags |= scvb::engine::kPlayheadCycleValid;
    }
    playheadShot_.publish(pod);
}

void ScvbOutputAudioProcessor::publishSilentMeters() noexcept
{
    // 直通/观察/无注入轨:没有「本轨电平」这回事 —— 发全零,液柱落回地板。
    // 不发的话 seqlock 会停在上一块的值,电平表冻在最后一次有声的高度。
    meterShot_.publish(scvb::output::MeterPod{});
}

void ScvbOutputAudioProcessor::publishMeters(const std::array<bool, 15>& hasData, const std::array<scvb::u32, 15>& nch,
                                             const std::array<float, 15>& trackGain, const float* busL,
                                             const float* busR, int n) noexcept
{
    // [A] 零分配零锁:pod 是栈上 POD,只做乘加/取绝对值/一次 sqrt,不碰 log10(留给 [M])。
    scvb::output::MeterPod pod;

    for (int ch = 0; ch < 15; ++ch)
    {
        const std::size_t idx = static_cast<std::size_t>(ch);
        if (!hasData[idx])
        {
            continue; // 该轨本块无可读数据 → 保持 0(地板)
        }
        const float* buf = trackBuf_[idx].data();
        const int stride = nch[idx] == 2 ? 2 : 1;
        const int count = n * stride;

        float peak = 0.0f;
        float sumSq = 0.0f;
        for (int i = 0; i < count; ++i)
        {
            const float s = buf[i];
            const float a = std::fabs(s);
            if (a > peak)
            {
                peak = a;
            }
            sumSq += s * s;
        }

        const float g = trackGain[idx];
        pod.trackPeak[idx] = peak * g;
        pod.trackRms[idx] = std::sqrt(sumSq / static_cast<float>(count)) * g;
    }

    if (busL != nullptr && busR != nullptr)
    {
        const float* bus[2] = {busL, busR};
        for (int c = 0; c < 2; ++c)
        {
            float peak = 0.0f;
            float sumSq = 0.0f;
            for (int i = 0; i < n; ++i)
            {
                const float s = bus[c][i];
                const float a = std::fabs(s);
                if (a > peak)
                {
                    peak = a;
                }
                sumSq += s * s;
            }
            pod.busPeak[c] = peak;
            pod.busRms[c] = std::sqrt(sumSq / static_cast<float>(n));
        }
    }

    meterShot_.publish(pod);
}

double ScvbOutputAudioProcessor::featHopSeconds()
{
    return static_cast<double>(scvb::output::OutputSession::featHopMs()) / 1000.0;
}

double ScvbOutputAudioProcessor::segmentLoudnessLufs(int channel, std::int64_t t0Samples, std::int64_t t1Samples) const
{
    if (channel < 1 || channel > 15 || !(t1Samples > t0Samples))
    {
        return scvb::analysis::lufsFromMeanKw(0.0); // −120 替身,与流水线静音档同值
    }

    const juce::ScopedLock lock(lifecycleMutex_);

    // 采样点 → hop,**整型除法**,与 `AnalysisPipeline` 的 `t / hopSamples` 逐字同款。
    // [SL-262] 此前走的是秒→hop 的浮点除法(`s / 0.01`),段边界恰落 hop 边界时约 4.9%
    // 会截断到 k−1(实测 1..200000 个边界里 9721 次),把段尾最后一个 hop 排除出窗口。
    // 采样率取**本类自己的 `sampleRate_`**(prepare 时写的原子),**不是** JUCE 的
    // `getSampleRate()` —— 后者由宿主的 `setRateAndBufferSizeDetails` 设置,直接调
    // `prepareToPlay` 的离线 harness 里恒为 0,会让这里恒早退回 −120(SL-263 的 host 用例
    // 当场逮到:覆盖区间明明有数据却拿到静音替身)。`sampleRate_` 是本仓既有的单一真源
    // (`isPrepared()` 也读它)。
    // [SL-262] 换算走 `analysis/HopMath.h` 的共用纯函数 —— 与 `AnalysisPipeline` 同一份口径,
    // 且 `scvb_tests` 能直接把 hop 边界钉死(本函数挂在 processor 上,core 单测够不着)。
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    const auto win = scvb::analysis::hopWindowFromSamples(t0Samples, t1Samples, featHopSeconds(), sr);
    if (!win.valid)
    {
        return scvb::analysis::lufsFromMeanKw(0.0); // 未 prepare / 空窗 / 倒序窗
    }
    const std::uint64_t first = win.first;
    const std::uint64_t last = win.last;
    if (last <= first)
    {
        return scvb::analysis::lufsFromMeanKw(0.0);
    }

    const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(channel));
    double acc = 0.0;
    // **先与覆盖区求交,不要逐 hop 试探**(#168 复审【重要】):`for (hop) if (!hasHop) continue`
    // 的迭代数恒等于**跨度**、与实际有多少数据无关,且每 hop 两次 std::map 查找。本仓这一形态
    // 已经栽过两次并留了判例:`waveformTile`(本文件 427-437,「宿主消息泵被占住,UI 整体冻死」)
    // 与 `FrameStore::setVadPosteriorRange`(FrameStore.h 130-140,「1h×15 轨 ≈ 1080 万次查找」)。
    // 本函数的调用点是 `buildSegmentsPayload` 的**每段一次**,全量 emit ≈ 时间线总 hop × 轨数
    // (20min×15 轨 ≈ 180 万次迭代),且全程持 lifecycleMutex_、跑在 web-message 回调里,
    // 而 25Hz tick 正在抢同一把锁 —— 与 SL-226 注释记的那次同一量级。
    // `intersect` 的产物按定义就是「有数据的 hop」,连 hasHop 那趟 lower_bound 一并省掉。
    // **分母仍用整跨度**:未覆盖 hop 计静音(0),与 startAnalysis 装特征时逐字同口径,数值不变。
    for (const auto& cr : frames.coverage().intersect(scvb::analysis::HopRange{first, last}))
    {
        for (std::uint64_t hop = cr.begin; hop < cr.end; ++hop)
        {
            acc += static_cast<double>(frames.kwMs(hop));
        }
    }
    const double meanKw = acc / static_cast<double>(last - first);
    return scvb::analysis::lufsFromMeanKw(meanKw);
}

ScvbOutputAudioProcessor::CoverageInfo ScvbOutputAudioProcessor::coverageOf(int channel, double startS, double endS)
{
    CoverageInfo info;
    if (channel < 1 || channel > 15 || !(endS > startS))
    {
        return info;
    }

    const juce::ScopedLock lock(lifecycleMutex_);

    // 秒 → hop:hop 时长是 feat 段的几何常量(kFeatHopMs=10ms),不是采样率派生量。
    const double hopS = featHopSeconds();
    const auto toHop = [hopS](double s) {
        const double h = s / hopS;
        return h <= 0.0 ? std::uint64_t{0} : static_cast<std::uint64_t>(h);
    };
    const scvb::analysis::HopRange range{toHop(startS), toHop(endS)};
    if (range.end <= range.begin)
    {
        return info;
    }

    const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(channel));
    const std::uint64_t covered = frames.coveredHops(range);
    const std::uint64_t total = range.end - range.begin;

    info.pct = static_cast<float>(100.0 * static_cast<double>(covered) / static_cast<double>(total));
    info.coveredS = static_cast<double>(covered) * hopS;
    info.ranges = frames.coverage().intersect(range);
    return info;
}

std::vector<ScvbOutputAudioProcessor::CaptureProgressTrack>
ScvbOutputAudioProcessor::captureProgressFrame(CaptureProgressBaseline& baseline, bool forceFull)
{
    std::vector<CaptureProgressTrack> frame;

    // §2.7:周期帧只在播放中发;[J152] 两个例外帧不看走带。
    // 数据源 = FrameStore 的 coverage 记账(Input 写 feat 段 → OutputSession 25Hz 增量拉取 → CoverageMap)。
    // 只读观察实例(O3)覆盖率恒 0 且**这是有意的**:OutputSession::tick 对 observer 早退,
    // 不 attach feat 段也不 pullFeatures —— 采集与分析的真源归本组那个 kActive 的主 Output,
    // 观察实例不该另存一份特征真身,也不该跟主实例抢着拉同一批 hop。
    const scvb::engine::PlayheadPod pod = playheadSnapshot();
    const bool playing = (pod.flags & scvb::engine::kPlayheadIsPlaying) != 0;
    if (!playing && !forceFull)
    {
        return frame;
    }

    const double sr = sampleRate();
    const double playheadS = (pod.timeSamples >= 0 && sr > 0.0) ? static_cast<double>(pod.timeSamples) / sr : 0.0;
    // 已采集末端只有「停着」那一支用得上(见 captureProgressWindow),播放中不必扫全轨。
    const double extentS = playing ? 0.0 : capturedExtentSeconds();
    const auto window = scvb::output::captureProgressWindow(playing, runtime_.rangeMode, runtime_.rangeStartS,
                                                            runtime_.rangeEndS, playheadS, extentS);
    if (!window.valid() && !forceFull)
    {
        return frame; // 周期帧:时间线还没走出一个 hop,没有可报的覆盖
    }
    // 例外帧在窗口为空时照发:coverageOf 对空窗口回 0% / 无区间,15 轨各报一个 0。

    for (int t = 0; t < 15; ++t)
    {
        const int ch = t + 1;
        const auto info = coverageOf(ch, window.startS, window.endS);
        const std::size_t idx = static_cast<std::size_t>(t);

        // added = 本帧相对上一帧**新增**的覆盖区间(§2.7「增量」)。用 CoverageMap 自己的
        // add/punch 做差集:全量并进去,再把上一帧已报过的打洞打掉,剩下的就是新增。
        scvb::analysis::CoverageMap added;
        for (const auto& r : info.ranges)
            added.add(r);
        for (const auto& r : baseline.ranges[idx])
            added.punch(r);

        const bool pctChanged = !juce::approximatelyEqual(info.pct, baseline.pct[idx]);
        if (!forceFull && added.empty() && !pctChanged)
        {
            continue; // 周期帧:仅包含本帧有变化的轨(§2.7);例外帧 15 轨全带
        }
        baseline.ranges[idx] = info.ranges;
        baseline.pct[idx] = info.pct;

        CaptureProgressTrack track;
        track.ch = ch;
        track.added = added.ranges();
        track.pct = info.pct;
        frame.push_back(std::move(track));
    }
    return frame;
}

ScvbOutputAudioProcessor::WaveformTile ScvbOutputAudioProcessor::waveformOf(int channel, double startS, double endS,
                                                                            int cols)
{
    WaveformTile tile;
    if (cols < 1)
    {
        return tile;
    }
    // 先按「整列未覆盖」铺满哨兵:任何提前返回都得是一张形状合法的瓦片,
    // 否则 §1.27 的回包过不了 JS 侧 isTileShape,泳道会整块 clearRect 成纯黑。
    tile.minDb.assign(static_cast<std::size_t>(cols), -160.0);
    tile.maxDb.assign(static_cast<std::size_t>(cols), -160.0);
    tile.vad.assign(static_cast<std::size_t>(cols), 0);
    tile.covered.assign(static_cast<std::size_t>(cols), 0);
    if (channel < 1 || channel > 15 || !(endS > startS))
    {
        return tile;
    }

    const juce::ScopedLock lock(lifecycleMutex_);

    const double hopS = featHopSeconds();
    const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(channel));
    const double colS = (endS - startS) / static_cast<double>(cols);
    // [J146] vad 列在拖动档预览期间读**覆盖层**(当前参数下的即时重判决),其余时候读 vadP ——
    // 见 `vadPreviewQAt`。修改序号取一次:本函数持锁,循环里特征不会变。
    const int track = channel - 1;
    const std::uint64_t featSeq = frames.mutationSeq();

    for (int i = 0; i < cols; ++i)
    {
        const double c0 = startS + colS * static_cast<double>(i);
        const double c1 = c0 + colS;
        const auto toHop = [hopS](double s) {
            const double h = s / hopS;
            return h <= 0.0 ? std::uint64_t{0} : static_cast<std::uint64_t>(h);
        };
        std::uint64_t h0 = toHop(c0);
        // 列窄于一个 hop(放大到 10ms 以下)时 h1==h0,整列会判成空 —— 至少取一个 hop,
        // 否则越放大波形越消失。
        std::uint64_t h1 = std::max(toHop(c1), h0 + 1);

        double mx = -160.0;
        double mn = 160.0;
        bool any = false;
        bool voiced = false;

        // **先与覆盖区求交,再对残余限步长** —— 这两道是 P0-A 卡死的止血点。
        //
        // 原写法是 `for (h = h0; h < h1; ++h) if (!hasHop(h)) continue;`:内外两层加起来的
        // 迭代总数恒等于 **(endS−startS)/hop,与 cols 无关**。真机转储里前端把一个被污染的
        // 工程时长(2^40 采样 ÷ 48k = 22,906,492 秒)当 endS 发进来,单次调用要空转
        // **22.9 亿次**、每次还调一趟 coversFully 做 lower_bound,而全程持 lifecycleMutex_
        // 且跑在 WebView2 的 web-message 回调里 —— 宿主消息泵被占住,UI 整体冻死。
        // 那次现场里真正有数据的只有 2475 个 hop,**99.99989% 的迭代是纯空转**。
        //
        // 求交之后代价与「实际有多少数据」同阶;再按 kMaxHopsPerCol 限步长,单列代价封顶。
        // 概览块(512 列跨全曲)本来就是缩略图,抽样对观感无损。
        const auto covered = frames.coverage().intersect(scvb::analysis::HopRange{h0, h1});
        std::uint64_t coveredHops = 0;
        for (const auto& cr : covered)
        {
            coveredHops += cr.end - cr.begin;
        }
        const std::uint64_t stride =
            coveredHops > kMaxHopsPerCol ? (coveredHops + kMaxHopsPerCol - 1) / kMaxHopsPerCol : 1;
        for (const auto& cr : covered)
        {
            // 求交的产物按定义就是「有数据的 hop」,不必再 hasHop 一次(那正是原实现里
            // 每次空转都要付的那笔 lower_bound)。
            for (std::uint64_t h = cr.begin; h < cr.end; h += stride)
            {
                any = true;
                mx = std::max(mx, static_cast<double>(frames.peakDbq(h)) / 100.0);
                mn = std::min(mn, static_cast<double>(frames.kwDbq(h)) / 100.0);
                if (vadPreviewQAt(track, h, featSeq, frames.vadP(h)) > 127)
                {
                    voiced = true;
                }
            }
        }
        if (!any)
        {
            continue; // 保持 covered=0 + 哨兵:泳道画斜纹
        }
        const auto k = static_cast<std::size_t>(i);
        tile.covered[k] = 1;
        tile.maxDb[k] = mx;
        // 包络下沿不得高过上沿(全静音列两者都会压在地板上)。
        tile.minDb[k] = std::min(mn, mx);
        tile.vad[k] = voiced ? 1 : 0;
    }

    // [J145] 吸附谷点(§1.27 `valleys[]`)。同一把锁里算:谷点与包络必须来自同一刻的 FrameStore,
    // 否则两者可能一个是采集前、一个是采集后。代价与已覆盖 hop 数同阶并有上限
    // (`kSnapValleyMaxScanHops`),与请求跨度无关 —— 上面 P0-A 那段注释的同一条纪律。
    // 门槛与分析同源:`startAnalysis` 装配 `cfg.segmentation.sensitivity` 用的也是这一个值。
    scvb::analysis::SegmentationParams sp;
    sp.sensitivity = static_cast<double>(runtime_.segmentationSensitivity);
    tile.valleys = scvb::analysis::snapValleysSeconds(frames, startS, endS, hopS, sp, static_cast<std::size_t>(cols));
    return tile;
}

juce::var ScvbOutputAudioProcessor::waveformResponse(const WaveformTile& tile)
{
    // 列数 = 瓦片自己的列数:waveformOf 一进门就把四列按 cols 铺满(提前返回的也是满长哨兵),
    // 四列恒等长 —— 与原先编辑器里 `for (i < cols)` 直接下标的写法同一个前提。
    const std::size_t cols = tile.minDb.size();
    juce::Array<juce::var> minDb;
    juce::Array<juce::var> maxDb;
    juce::Array<juce::var> vad;
    juce::Array<juce::var> covered;
    juce::Array<juce::var> stale;
    juce::Array<juce::var> passId;
    for (std::size_t k = 0; k < cols; ++k)
    {
        minDb.add(tile.minDb[k]);
        maxDb.add(tile.maxDb[k]);
        vad.add(tile.vad[k]);
        covered.add(tile.covered[k]);
        // stale/passId:重分析代际标记归 T33 的段表面,波形瓦片本身不带代际(恒 0)。
        // [J145] passId 这一版仍恒 0(没做):FrameStore 只记「覆盖了哪些 hop」,不记「哪一轮采的」,
        // 要填它得先给覆盖记账加采集轮次 —— 那是存储面的改动,不是这里一行的事。契约 §9.3 附注
        // 本就允许首版回退常量(「值填充不触发契约变更」)。
        stale.add(0);
        passId.add(0);
    }
    // [J145] 吸附谷点(§1.27):此前回包里这一项是一个**从不填**的空数组,tab-wave 的 snapBoundary
    // 读的就是它 ⇒ tooltip 许诺的「拖动时吸附到能量谷」在真机上从没发生过(mock 一直给谷点,
    // 所以 web 侧的冒烟一直是绿的)。
    juce::Array<juce::var> valleys;
    for (const double v : tile.valleys)
    {
        valleys.add(v);
    }

    auto* o = new juce::DynamicObject();
    o->setProperty("minDb", minDb);
    o->setProperty("maxDb", maxDb);
    o->setProperty("vad", vad);
    o->setProperty("covered", covered);
    o->setProperty("stale", stale);
    o->setProperty("passId", passId);
    o->setProperty("valleys", valleys);
    return juce::var(o);
}

double ScvbOutputAudioProcessor::capturedExtentSeconds()
{
    // [SL-399 R7] 这里自己取 `lifecycleMutex_`,而 `startAnalysis` / `tickResegmentDebounce`
    // 都是**持锁**调它的 —— `juce::CriticalSection` 可重入,所以不死锁。这一句是显式记账
    // (与 `tickResegmentDebounce` 头注那条同款):哪天把它换成非重入的锁,这两处会死锁。
    const juce::ScopedLock lock(lifecycleMutex_);
    const double hopS = featHopSeconds();
    std::uint64_t lastHop = 0;
    for (int t = 0; t < 15; ++t)
    {
        const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        for (const auto& r : frames.coverage().ranges())
        {
            lastHop = std::max(lastHop, r.end);
        }
    }
    return static_cast<double>(lastHop) * hopS;
}

double ScvbOutputAudioProcessor::clearCoverage(std::uint16_t tracksMask, double startS, double endS)
{
    if (tracksMask == 0 || !(endS > startS))
    {
        return 0.0;
    }

    const juce::ScopedLock lock(lifecycleMutex_);

    const double hopS = featHopSeconds();
    const auto toHop = [hopS](double s) {
        const double h = s / hopS;
        return h <= 0.0 ? std::uint64_t{0} : static_cast<std::uint64_t>(h);
    };
    const scvb::analysis::HopRange range{toHop(startS), toHop(endS)};
    if (range.end <= range.begin)
    {
        return 0.0;
    }

    double clearedS = 0.0;
    for (int t = 0; t < 15; ++t)
    {
        if ((tracksMask & (1u << t)) == 0)
        {
            continue;
        }
        auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        // 先量出实际会被清掉的量,再打洞 —— 打完就问不出来了。
        clearedS += static_cast<double>(frames.coveredHops(range)) * hopS;
        frames.invalidate(range);
        // 打洞即作废基线(04 §4.5):被清掉的那些 tile 从此没有基线可比,而**已定谳的失配**
        // 也不该活过一次「用户主动清除并准备重采」的动作 —— 否则重采完了 ⚠ 还挂着,
        // 用户只能靠重开工程把它甩掉。
        session_.resetChannelStale(static_cast<scvb::u32>(t + 1));
    }
    return clearedS;
}

scvb::output::MeterPod ScvbOutputAudioProcessor::meterSnapshot() const
{
    scvb::output::MeterPod pod{};
    // 撕裂读返回全零 pod(= 静音一帧),下一 25Hz tick 重读自愈 —— 与 playheadSnapshot 同口径。
    meterShot_.read(pod);
    return pod;
}

void ScvbOutputAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& /*midiMessages*/)
{
    const juce::ScopedNoDenormals noDenormals;
    syncNonRealtimeFlag();

    // [SL-487] 宿主块长可以超过 prepare 时预告的上限(离线 bounce 放大块长、或播放中超发)。
    // 内部缓冲(accum/trackBuf)按 preparedMaxBlock_ 定长,所以**按它分段把整块处理完**。
    // 此前是 `n = jmin(numSamples, preparedMaxBlock_)` 夹取后只处理前 n 个样本 —— buffer 是
    // 就地处理,尾段原样留着宿主传入的干信号,导出成「每块前 N 个湿、其余干」的拼接。
    // 夹取本身(research/01 §2.3,Bridge #169 教训)仍在:每段不超过缓冲定长。
    const int total = buffer.getNumSamples();
    if (total <= 0 || preparedMaxBlock_ <= 0)
    {
        return;
    }

    session_.bumpBlockCounter(); // [J52] 存活计数 → [M] 停摆看门狗(§4.2)

    // 时间线定位(§5.2 步骤 2)。
    bool playing = false;
    bool haveT0 = false;
    int64_t t0 = 0;
    juce::AudioPlayHead::PositionInfo pos = juce::AudioPlayHead::PositionInfo{};
    if (juce::AudioPlayHead* ph = getPlayHead())
    {
        const juce::Optional<juce::AudioPlayHead::PositionInfo> p = ph->getPosition();
        if (p.hasValue())
        {
            pos = *p;
            playing = pos.getIsPlaying();
            if (const juce::Optional<int64_t> ts = pos.getTimeInSamples(); ts.hasValue())
            {
                t0 = *ts;
                haveT0 = true;
            }
        }
    }

    beginPlayStartBlock(haveT0, t0, total, playing);
    trackPodEpoch(haveT0, t0, total, playing);
    session_.noteBlockTransport(playing, haveT0 ? t0 : -1);
    noteEarlyStart(playing, haveT0, t0, total);
    readerBlockEnd_ = t0 + total; // [A-5] 超长块按段读时,读环要知道这一宿主块写方写到哪(IMixSource::read)
    publishPlayhead(pos, haveT0, playing, /*bypassed=*/false);

    // [SL-216 / J136] 记下这一块的 lead_select —— 分析据此知道「这段时间谁是主唱」。
    // 只在走带播放且时间线有效时记:停住时宿主给的是定位点上的值,不代表那段时间被「经过」过。
    // 取值口径与 DspArbiter::readLeadSelect 同(截断取整 + 夹到 0..15),听到的与记下的是同一个数。
    // [SL-545 / J143b] 连同来源一起记(宿主写的才算自动化,见 leadOrigin_)。先读值后读来源:插件写的那一侧
    // 先预置来源、后落值(LeadWriteOrigin::ScopedPluginWrite),这样最坏读到的是 (旧值, 插件) 而不是
    // (新值, 宿主)。值用 acquire 读,与 JUCE 落值那一笔(APVTS 的 raw atomic,seq_cst store)配对,
    // 读到新值就一定看得见它之前的预置。宿主那一路的监听器就在本线程、本次 process 里先于 processBlock
    // 跑完,两个量同步到位。
    if (playing && haveT0 && t0 >= 0)
    {
        const int lead = handles_.rawLeadSelect != nullptr
                             ? std::clamp(static_cast<int>(handles_.rawLeadSelect->load(std::memory_order_acquire)), 0,
                                          scvb::analysis::kLeadMaxValue)
                             : 0;
        leadRecorder_.record(t0, t0 + total, lead, leadOrigin_.byHost());
    }

    for (int offset = 0; offset < total; offset += preparedMaxBlock_)
    {
        const int n = juce::jmin(preparedMaxBlock_, total - offset);
        renderSpan(buffer, offset, n, haveT0, t0 + offset);
    }
    noteBusOutput(buffer);
    playStart_.endBlock(total);
}

namespace
{
// [A-8] U3(b)-ii「注入轨全部停滞 → 总线回到原声」的总线输入静音门限(约 −100 dBFS)。宿主给无 region / 被挂起的
// 轨送的是数字静音,装了 Input 的轨把总线交给 Output 后自己也是静音 —— 它前面那些插件的噪声底一并被它静音掉
// (Input 装在人声轨插件链最后一格),dither 一般加在母线输出而不在人声总线的输入里。所以总线输入里高于这个门限的,
// 只会是旁路出来的原声或没装 Input 的声源。门限取得低,是为了不把很轻的旁路原声(乐句尾音、气声)当成静音吞掉;
// 低于它的「原声」听不出来,不回原声也听不出差别。
constexpr float kStalledBusAudibleFloor = 1.0e-5f;

// 本段总线输入(stereo,isBusesLayoutSupported 钉死两声道)里有没有高于静音门限的样本。只读、定长循环,不分配。
bool busInputAudible(const float* const* in, int n) noexcept
{
    for (int c = 0; c < 2; ++c)
    {
        for (int i = 0; i < n; ++i)
        {
            if (std::abs(in[c][i]) > kStalledBusAudibleFloor)
            {
                return true;
            }
        }
    }
    return false;
}
} // namespace

void ScvbOutputAudioProcessor::noteEarlyStart(bool playing, bool haveTime, int64_t t0, int total) noexcept
{
    scvb::output::OutputSession::EarlyStartBlock b;
    b.playing = playing;
    b.haveTime = haveTime;
    b.t0 = t0;
    b.total = total;
    b.span = juce::jmin(preparedMaxBlock_, total);
    b.enabled = enabledMask_.load(std::memory_order_acquire);
    session_.noteEarlyStart(b);
    playStart_.noteEarlyWhy(session_.earlyWhy());
}

void ScvbOutputAudioProcessor::noteBusOutput(const juce::AudioBuffer<float>& buffer) noexcept
{
    const float* const out[2] = {buffer.getReadPointer(0), buffer.getReadPointer(1)};
    lastBusSilent_ = !busInputAudible(out, buffer.getNumSamples());
}

ScvbOutputAudioProcessor::EarlyRead ScvbOutputAudioProcessor::readEarlyGroup(scvb::u32 mask, int n, int64_t t0) noexcept
{
    // 全有或全无:Input 还直通着,Output 一接上就整条替换总线,差一条它的声音就没了。读失败在读方那边不计(先接窗口开着)。
    EarlyRead r;
    for (int ch = 1; ch <= 15; ++ch)
    {
        const scvb::u32 bit = 1u << (ch - 1);
        if ((mask & bit) == 0)
        {
            continue;
        }
        r.tried |= bit;
        if (!session_.mixSource(static_cast<scvb::u32>(ch))
                 .read(t0, trackBuf_[static_cast<std::size_t>(ch - 1)].data(), n, podEpoch_, readerBlockEnd_))
        {
            playStart_.noteEarlyWhy(
                scvb::diag::earlyWhyCode(scvb::diag::EarlyWhy::kRead, static_cast<std::uint32_t>(ch)));
            return r;
        }
        r.ok |= bit;
    }
    r.complete = r.ok != 0;
    return r;
}

void ScvbOutputAudioProcessor::renderBus(float* const* out, const float* const* in, const float* const* mix, int n,
                                         bool targetMix) noexcept
{
    // [J95①] 宪法:「时间窗与 ramp 全部只对实时路径有效」。离线下 Input 同块静音,总线交叉若还走 80ms,
    // 交接点上总线输入已是零、混音只露出 sin(θ) 那一份,导出文件里就是一个从零淡入的坑。
    // 所有目标变化一视同仁(有意):[A-8] 回原声、[SL-521] 最后一条轨关掉在离线下也是同块到位。
    // 这两种情况下总线两端都不是同一份信号,硬切可能有台阶,但离线渲染中途很少出现,不值得再分一条路径。
    if (isNonRealtime())
    {
        busXfade_.snapTo(targetMix);
    }
    busXfade_.render(out, in, mix, n, targetMix);
    busTargetMix_ = targetMix;
}

void ScvbOutputAudioProcessor::renderSpan(juce::AudioBuffer<float>& buffer, int offset, int n, bool haveT0, int64_t t0)
{
    // [SL-488] 上一段真混进了哪些轨:取出即清。只有走到混音路径末尾才重写(见 releasableMask_
    // 头注),下面任何一条早退都让它归零。
    const scvb::u32 releasablePrev = releasableMask_;
    releasableMask_ = 0;

    // 本段的读/写指针(buffer 就地处理:输入输出同内存,逐样本先读后写)。
    // isBusesLayoutSupported 钉死了 stereo in/out,两个声道恒在。
    const float* in[2] = {buffer.getReadPointer(0, offset), buffer.getReadPointer(1, offset)};
    float* out[2] = {buffer.getWritePointer(0, offset), buffer.getWritePointer(1, offset)};

    const bool noTimeline = !haveT0;
    const bool negT0 = haveT0 && t0 < 0;
    const bool observer = session_.state() != scvb::output::OutputClaimState::kActive;

    if (observer || noTimeline || negT0)
    {
        // 只读/无时间线/负 t0:总线直通(不混音不读环)。
        if (noTimeline)
        {
            timelineInvalidBlocks_.fetch_add(1, std::memory_order_relaxed); // 仅「无时间线」计入(§4.2)
            timelineValid_.store(0, std::memory_order_relaxed);
        }
        else
        {
            timelineInvalidBlocks_.store(0, std::memory_order_relaxed);
            timelineValid_.store(1, std::memory_order_relaxed); // 负 t0 是有效时间线([J51])
        }
        const float* lastMix[2] = {accumL_.data(), accumR_.data()};
        renderBus(out, in, lastMix, n, /*targetMix=*/false);
        publishSilentMeters();
        stalledRawLatched_ = false; // [A-8] 总线已在回直通,「全部停滞」那一段不再延续
        return;
    }

    timelineInvalidBlocks_.store(0, std::memory_order_relaxed);
    timelineValid_.store(1, std::memory_order_relaxed);

    // 与轨启用位求交:关掉的轨整轨不进混音(§1.15;DAW_COMPATIBILITY §「设备停用」把面板轨道
    // 开关定为 A/B 的推荐手段 —— 那就必须真的听得出来)。
    const bool offline = isNonRealtime();
    const scvb::u32 enabled = enabledMask_.load(std::memory_order_acquire);
    // 这一块的 inject 和下面的 startNoData 从同一份快照算。
    scvb::output::OutputSession::RealtimeInject realtime = session_.realtimeInject();
    // 起播时先接:候选的那一组先整组读一遍,都读到了才算数;差一条就当没有这回事,总线保持原声,下一段再看。
    // 读到的结果留着给下面用,同一段不读第二遍。
    EarlyRead early;
    bool snap = false; // 起播第一块、前面没有声音:直接到位,不走过渡(见下面 early.complete 那一段)
    if (!offline && !session_.earlyTaken() && realtime.early != 0)
    {
        early = readEarlyGroup(realtime.early & enabled, n, t0);
        if (early.complete)
        {
            snap = offset == 0 && session_.earlyFirstBlock() && lastBusSilent_;
            session_.takeEarlyStart();
            playStart_.noteEarlyTaken(offset, snap);
        }
        else
        {
            realtime = {}; // 候选算数时别的路径一条轨都没带进来
        }
    }
    else if (!offline && realtime.early == 0 && realtime.inject != 0)
    {
        session_.dropEarlyStart(); // 块首判定之后 [M] 刚放行了:这一段就按已放行的读
    }
    const scvb::u32 eligible = offline ? session_.offlineInjectMask() : realtime.inject;
    const scvb::u32 inject = eligible & enabled;

    // [SL-488] 释放中 = 上一段真混进过、这一段已不在 inject、fade 还没落到 0 的轨。
    // inject 快照同时决定「读不读环」和「fade 目标设成几」:此前刚离开 inject 的轨当段起就不再
    // 读环、hasData 恒假,混音循环整轨跳过 —— 80ms 淡出平滑器在空转,没乘在任何样本上,
    // 面板关轨 = 块边界上硬切一刀。现在读环按「inject 或释放中」放行,fade 目标仍按 inject
    // (释放中的轨目标 = 0),混音判据不变(仍是 hasData)。读失败 ⇒ hasData 假 ⇒ 退化为硬切,
    // 与修前同形(掉线那半本来就读不到数据,淡出救不回来)。
    // [#459] 读失败而且计了缺口的轨,实时下不再因此被踢出注入集(OutputSession::evaluateChannels 的 excluded),
    // 它读回来的那一块不能整幅接回:从 0 走 kGapDeClickSeconds 的短淡入(gapRampMask_ / gapDeClick_)。
    // 缺口开头那一刀仍是硬切(数据本来就没有,上一块已经输出了)。
    scvb::u32 releasing = releasablePrev & ~inject;
    for (int ch = 0; ch < 15; ++ch)
    {
        if ((releasing & (1u << ch)) != 0 && channelFade_[static_cast<std::size_t>(ch)].getCurrentValue() <= 0.0f)
        {
            releasing &= ~(1u << ch); // 淡出已走完:不再读它的环
        }
    }

    if (inject == 0 && releasing == 0)
    {
        // 无注入轨、也没有正在淡出的轨(全部离线/注入延迟中/全被关掉且淡出已走完):
        // 总线直通,经同一 busXfade 状态机(无硬切)。
        // [SL-521] 这一段的自有混音**就是静音**(没有任何轨贡献),交叉的混音侧必须给 0。
        // 此前传的是 accum —— 上一段混音的样本:总线交叉要走 80ms(多个块),每块都把同一段
        // 旧样本按递减增益重放一遍,听起来是一小段重复/咔嗒。清零只写本段的 n 个样本,不分配。
        std::fill(accumL_.begin(), accumL_.begin() + n, 0.0f);
        std::fill(accumR_.begin(), accumR_.begin() + n, 0.0f);
        const float* silentMix[2] = {accumL_.data(), accumR_.data()};
        // 离线下这组的轨全被面板关掉时直接给静音(面板关轨的稳态就是这一轨没声):这一块 Input 还直通,走总线会漏出来。
        if (offline)
        {
            session_.offlineConfirmInjected(eligible);
        }
        renderBus(out, in, silentMix, n, /*targetMix=*/offline && eligible != 0);
        publishSilentMeters();
        stalledRawLatched_ = false; // [A-8] 同上
        return;
    }

    if (early.complete)
    {
        // 先接的这一段。起播第一块、前面没有声音(snap):全部直接到位,第 0 个样本就对。
        // 否则走 80 ms 总线等功率交叉,逐轨从 0 一起淡入(上一段还在混的轨接着现在的值),和平时接上同一个形状。总线上的
        // 原声和混音相同时两者叠乘是 cosθ + (2θ/π)·sinθ,最多高出 0.65 dB、不会凹;逐轨直接置 1 的话会高出 3 dB。
        // 混音此刻还听不见的话,声像、音量、宽度、M/S 也同块到位:总线直通期间它们停在上一次播放的值上,不能从那里滑过来。
        if (snap || releasablePrev == 0)
        {
            authority_.snapNextBlock();
            globalWidthSmoother_.setCurrentAndTargetValue(readGlobalWidth());
            const float t = readMsBalance() / 100.0f;
            gMSmoother_.setCurrentAndTargetValue(1.0f - std::max(t, 0.0f));
            gSSmoother_.setCurrentAndTargetValue(1.0f - std::max(-t, 0.0f));
        }
        for (int ch = 0; ch < 15; ++ch)
        {
            const scvb::u32 bit = 1u << ch;
            if ((inject & bit) != 0 && (snap || (releasablePrev & bit) == 0))
            {
                channelFade_[static_cast<std::size_t>(ch)].setCurrentAndTargetValue(snap ? 1.0f : 0.0f);
                gapDeClick_[static_cast<std::size_t>(ch)].setCurrentAndTargetValue(1.0f);
                gapRampMask_ &= ~bit; // 上一次播放留下的缺口和这次接上无关
            }
        }
        if (snap)
        {
            busXfade_.snapTo(true);
        }
    }

    // 仲裁 + arm 平滑(整 block 用同一份快照;engineAuthority = output_enabled)。
    const double tSec = static_cast<double>(t0) / sampleRate_.load(std::memory_order_relaxed); // 原子读(PR#55 第9轮)
    const auto blockTargets = authority_.processBlock(session_.outputEnabled(), tSec);

    // 电平表用的每轨线性增益:取本块起点的仲裁目标(逐样本平滑的差异在电平表上不可见)。
    std::array<float, 15> meterGain{};
    for (int ch = 0; ch < 15; ++ch)
    {
        meterGain[static_cast<std::size_t>(ch)] =
            scvb::output::dbToLinear(blockTargets[static_cast<std::size_t>(ch)].volDb);
    }

    // [SL-521] 最后一条轨关掉时 inject == 0 但仍有释放中的轨:照走下面的混音路径,让它的
    // 80ms 逐轨淡出乘在真样本上(与多轨时关掉一轨同一条路径,SL-488),同时总线交叉的目标改为
    // 直通 —— 交叉的混音侧是本段真实的淡出混音,而不是上一段的旧样本。两个增益(逐轨 fade 与
    // 总线交叉的混音侧)同一段起步、各走 80ms,是叠乘的:该轨实际落得比单条 80ms 快,仍在 80ms 内到 0。
    const scvb::u32 live = inject | releasing;

    // [#459] 离线不走去咔嗒淡入(ramp 只属于实时),记账与进行到一半的淡入一律作废,增益恒 1。
    if (offline)
    {
        gapRampMask_ = 0;
        for (auto& d : gapDeClick_)
        {
            d.setCurrentAndTargetValue(1.0f);
        }
    }

    // 读 live channel 的环(covered/换代/套圈判定在 ShmRingMixSource::read)。
    std::array<bool, 15> hasData{};
    std::array<scvb::u32, 15> nch{};
    scvb::u32 readOkMask = 0;
    for (int ch = 1; ch <= 15; ++ch)
    {
        const scvb::u32 bit = 1u << (ch - 1);
        if ((live & bit) == 0)
        {
            continue;
        }
        auto& src = session_.mixSource(static_cast<scvb::u32>(ch));
        if (!src.bound())
        {
            continue;
        }
        const scvb::u32 gapsBefore = src.gapCount(); // 本线程写的计数,relaxed 读即可
        // 先接的那一组这一段已经读过了(readEarlyGroup)。
        if ((early.tried & bit) != 0
                ? (early.ok & bit) != 0
                : src.read(t0, trackBuf_[static_cast<std::size_t>(ch - 1)].data(), n, podEpoch_, readerBlockEnd_))
        {
            hasData[static_cast<std::size_t>(ch - 1)] = true;
            nch[static_cast<std::size_t>(ch - 1)] = src.channels();
            releasableMask_ |= bit; // [SL-488] 本段真混进母线 ⇒ 下一段若离开 inject 可续读淡出
            readOkMask |= bit;
            if ((gapRampMask_ & bit) != 0)
            {
                // [#459] 缺口之后第一次读到:这一块从 0 起走短淡入,读到即清。
                gapRampMask_ &= ~bit;
                auto& d = gapDeClick_[static_cast<std::size_t>(ch - 1)];
                d.setCurrentAndTargetValue(0.0f);
                d.setTargetValue(1.0f);
            }
        }
        else if (!offline && src.gapCount() != gapsBefore)
        {
            // [#459] 这一块读不到而且计了缺口:读回来那一块要从 0 接回。之后不计缺口的读失败(换代交接、写方停着)
            // 不清它,一直留到真读到为止;只是写方停着的失败(没计缺口)不置它,写方一恢复照旧整幅同块接回(A-8)。
            gapRampMask_ |= bit;
        }
    }
    if (offline)
    {
        session_.offlineConfirmInjected(readOkMask | (eligible & ~enabled)); // 面板关着的轨没东西要读,照样静音
    }

    // arm 平滑器:per-channel 注入 fade(上线/下线 80ms)+ 全局 width + ms_balance g_M/g_S(10ms)。
    // [J95①] 上线/下线的 ramp 只对实时路径有效:离线下 Input 是同块硬切,这边同块到位,交接点才不留坑。
    // inject 里含 enabledMask_,所以面板开关轨在离线下也是同块到位,不走 SL-488 的 80ms 淡出(有意):
    // 渲染中途很少有人去点面板,为它把交接沿和面板沿分开不值得。
    for (int ch = 0; ch < 15; ++ch)
    {
        const float target = (inject & (1u << ch)) != 0 ? 1.0f : 0.0f;
        auto& fade = channelFade_[static_cast<std::size_t>(ch)];
        if (offline)
        {
            fade.setCurrentAndTargetValue(target);
        }
        else
        {
            fade.setTargetValue(target);
        }
    }
    const float ms = readMsBalance();
    const float tms = ms / 100.0f;
    if (offline)
    {
        // 平滑也是实时路径的东西(J95①):命令行导出之前一块都没混过,不跳过去的话开头 10 ms 宽度和 M/S 是错的。
        globalWidthSmoother_.setCurrentAndTargetValue(readGlobalWidth());
        gMSmoother_.setCurrentAndTargetValue(1.0f - std::max(tms, 0.0f));
        gSSmoother_.setCurrentAndTargetValue(1.0f - std::max(-tms, 0.0f));
    }
    else
    {
        globalWidthSmoother_.setTargetValue(readGlobalWidth());
        gMSmoother_.setTargetValue(1.0f - std::max(tms, 0.0f));
        gSSmoother_.setTargetValue(1.0f - std::max(-tms, 0.0f));
    }

    // 逐样本:取值(平滑)→ gain/pan(mono equal-power / stereo dual-pan+width)→ 求和 → ms_balance。
    for (int i = 0; i < n; ++i)
    {
        const auto tv = authority_.nextSample();
        // [SL-442] 本样本的 G 查表视图(含换表 30ms 交叉淡入)。必须在 nextSample 之后取 ——
        // 它推进淡入计数器,取早了会拿到上一个样本的权重。
        const auto panCurve = authority_.arbiter().panCurveXfade();
        const float gw = globalWidthSmoother_.getNextValue();
        const float gM = gMSmoother_.getNextValue();
        const float gS = gSSmoother_.getNextValue();

        float l = 0.0f;
        float r = 0.0f;
        for (int ch = 0; ch < 15; ++ch)
        {
            const float chFade = channelFade_[static_cast<std::size_t>(ch)].getNextValue();
            if (!hasData[static_cast<std::size_t>(ch)])
            {
                continue;
            }
            // [#459] 缺口之后的去咔嗒淡入只在真混进去的样本上推进;平时恒 1,乘上去逐位不变。
            const float fade = chFade * gapDeClick_[static_cast<std::size_t>(ch)].getNextValue();
            const auto& t = tv[static_cast<std::size_t>(ch)];
            if (nch[static_cast<std::size_t>(ch)] == 1)
            {
                scvb::output::mixMonoSample(trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(i)], t.pan,
                                            t.volDb, gw, fade, panCurve, l, r);
            }
            else
            {
                scvb::output::mixStereoSample(
                    trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(2 * i)],
                    trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(2 * i + 1)], t.pan, t.volDb,
                    t.width, gw, fade, panCurve, l, r);
            }
        }
        scvb::output::applyMsGains(gM, gS, l, r); // 总线级 M/S 音量比(求和之后、替换之前,[J58])
        accumL_[static_cast<std::size_t>(i)] = l;
        accumR_[static_cast<std::size_t>(i)] = r;
    }

    // [A-8] U3(b)-ii:注入轨**全部**停滞时总线回到原声。E2 起走带在跑时写头冻结的轨不掉线、照旧在 inject 里
    // (OutputSession::evaluateChannels),于是「单独旁路唯一一条 Input」时 inject 不再清空 —— 不处理的话 Output
    // 会一直用一份空混音替换总线,旁路出来的原声被吃掉(修前是 500ms 后掉线、总线回直通)。判据:
    //   · inject 里每一条都在 [M] 报的 stalledMask 里(写头冻结 ≥ 500ms 但按 E2 保持在线),且本段没有一条注入轨读到
    //     数据 —— 写方一恢复,读到数据的那一段就回到混音,不等 [M] 下一拍;
    //   · 多轨时只要有一条注入轨不在停滞,照常替换:停滞轨只是读不到、退出混音(与修前多轨旁路一轨同形)。
    // 回原声只在总线输入**听得见**时才做,且一旦做了就闩到本段停滞结束:总线输入是数字静音时(宿主在静音段挂起
    // Input / 无 region —— E2 本来要修的那一类),原声就是静音,Output 输出的空混音与它逐样本相同;此时若照样把
    // 交叉拨回直通,写方恢复时得再走一遍 80ms 交叉回混音,句首又被淡入吃掉一截(LS-12 单轨格)。闩住是为了让
    // 旁路期间乐句之间的静音不把交叉来回拨。进出都经 busXfade(80ms 等功率,ADR-010),没有硬切路径。
    // 释放中的轨(releasing:已离开 inject、只剩 80ms 淡出)有意不计入 injectHasData:它不再是注入轨;此时交叉回直通
    // 与它的逐轨淡出叠乘,与 [SL-521]「最后一条轨关掉」同形,仍在 80ms 内落到 0。
    // 边界(「总线听得见」只是「旁路」的近似):总线上还接着没装 Input 的声源时,所有注入轨一起被挂起也会回原声,
    // 写方恢复时照样要走 80ms 交叉回混音 —— 与修前相同,见 docs/contract-changes/20261011-a8-suspend-not-offline.md。
    bool injectHasData = false;
    for (int ch = 0; ch < 15; ++ch)
    {
        injectHasData = injectHasData || ((inject & (1u << ch)) != 0 && hasData[static_cast<std::size_t>(ch)]);
    }
    const bool allStalled = inject != 0 && (inject & ~session_.stalledMask()) == 0 && !injectHasData;
    // [A] 先带进来、[M] 还没放行的轨一条都还没读到时,先不往混音走:混音是空的,Input 全在静音,走过去什么也得不到;
    // 总线上要是有原声(没接 Input 的声源),这段交叉还会把它的句首吃掉。读到第一块再走。
    const bool startNoData = (inject & ~realtime.startOnly) == 0 && !injectHasData;
    // 这一组只有 [A] 自己看 muted 位带进来的轨时,总线上还听得见原声(Input 还在淡出,或者有没接 Input 的声源)就先不换,
    // 等它静下来,或者等 [M] 放行。要补的只是「Input 静音了、[M] 还没来」那段全零。门限和下面 [A-8] 用同一个。
    // 已经换过去的不退回来:中途总线上又有别的声音,也接着用混音。
    const bool handoffRaw = (inject & ~realtime.handoff) == 0 && !busTargetMix_ && !offline && busInputAudible(in, n);
    if (!allStalled)
    {
        stalledRawLatched_ = false;
    }
    else if (!stalledRawLatched_ && busInputAudible(in, n))
    {
        stalledRawLatched_ = true;
    }

    // 替换总线(ADR-002):稳态=完全替换;进出瞬间经 busXfade 等功率交叉(§5.2 过渡语义)。
    // [SL-521] 目标按 inject:只剩释放中的轨(最后一条轨刚关掉)时交叉回直通。
    // [A-8] 注入轨全部停滞且总线输入听得见时同样交叉回直通(见上)。
    // 离线下一条注入轨都没读到数据时同样回直通:Input 这一块没写(被旁路、宿主没调它),它的声音还在总线输入上。
    const float* mix[2] = {accumL_.data(), accumR_.data()};
    const bool targetMix = inject != 0 && !(allStalled && stalledRawLatched_) && !(offline && !injectHasData) &&
                           !startNoData && !handoffRaw;
    const bool wasMix = busTargetMix_;
    renderBus(out, in, mix, n, targetMix);
    if (wasMix && inject != 0 && startNoData)
    {
        busTargetMix_ = true; // 已经换过去、只是这一块整组没读到:读回来就接着换,不因为总线上有别的声音重新等
    }
    playStart_.noteMix(offset, targetMix, injectHasData);

    // 电平发布(§2.5):轨道取 post-gain/pre-pan,总线取求和后的 accum。
    publishMeters(hasData, nch, meterGain, accumL_.data(), accumR_.data(), n);
}

void ScvbOutputAudioProcessor::syncNonRealtimeFlag() noexcept
{
    // 宿主可以在 prepare 之后才切离线标志(JUCE 的 VST3 / AU 外壳都允许)。renderSpan 逐块读这个标志,session 这一侧
    // 要跟它同块,不能等下一拍 [M]:导出的前几十块里读方已经走离线路径,下锚规则还是实时的,就是一段一段的空洞。
    const bool offline = isNonRealtime();
    if (offline != session_.nonRealtime())
    {
        session_.setNonRealtime(offline);
    }
}

void ScvbOutputAudioProcessor::renderBypassedUnity(juce::AudioBuffer<float>& buffer, int offset, int n, int64_t t0)
{
    // §5.4:按时间线读 15 环做 unity 求和(mono 居中复制到 L/R、stereo L→L/R→R;不 gain/pan/width)。
    // PR#53 I1:无注入轨或无可读源 → 直通(不改 buffer),绝不把总线替换成静音。
    // PR#53 复审:早退发生在清零之前 —— 无数据时不清 accum,保留 lastMix 供后续「混音→直通」等功率交叉。
    const bool offline = isNonRealtime();
    const scvb::u32 enabled = enabledMask_.load(std::memory_order_acquire);
    const auto realtime = session_.realtimeInject();
    // 起播时先接:判定同 renderSpan。没凑齐就直接返回、保持原声(这条路没有交叉,差一条轨就是硬切掉它)。
    EarlyRead early;
    bool earlyMissing = false;
    if (!offline && !session_.earlyTaken() && realtime.early != 0)
    {
        early = readEarlyGroup(realtime.early & enabled, n, t0);
        earlyMissing = !early.complete;
        if (early.complete)
        {
            session_.takeEarlyStart();
            playStart_.noteEarlyTaken(offset, /*snap=*/true); // 这条路没有过渡
        }
    }
    else if (!offline && realtime.early == 0 && realtime.inject != 0)
    {
        session_.dropEarlyStart();
    }
    const scvb::u32 eligible = offline ? session_.offlineInjectMask() : (earlyMissing ? 0u : realtime.inject);
    const scvb::u32 inject = eligible & enabled;
    if (inject == 0)
    {
        if (offline)
        {
            session_.offlineConfirmInjected(eligible);
        }
        bypassHasData_.fill(false); // 早退也要清:否则收尾的 publishMeters 会拿上一块的 hasData
        if (offline && eligible != 0)
        {
            // 这一组的轨全被面板关了,稳态是没声。Input 这几块还直通,不清的话开头漏一段原声,同 renderSpan。
            for (int c = 0; c < buffer.getNumChannels(); ++c)
            {
                buffer.clear(c, offset, n);
            }
        }
        return; // 总线上只挂 Output / 尚无 Input / 全被关掉:直通
    }

    // 第一遍:读注入源到 trackBuf_,只判定「是否有可读数据」,不触碰 accum。
    // hasData/srcCh 落成员:processBlockBypassed 收尾时要拿它们上报电平(I5)。
    std::array<bool, 15>& hasData = bypassHasData_;
    std::array<scvb::u32, 15>& srcCh = bypassChannels_;
    hasData.fill(false);
    srcCh.fill(0);
    bool anyData = false;
    scvb::u32 readOkMask = 0;
    for (int ch = 1; ch <= 15; ++ch)
    {
        if ((inject & (1u << (ch - 1))) == 0)
        {
            continue;
        }
        auto& src = session_.mixSource(static_cast<scvb::u32>(ch));
        if (!src.bound())
        {
            continue;
        }
        if ((early.tried & (1u << (ch - 1))) == 0 &&
            !src.read(t0, trackBuf_[static_cast<std::size_t>(ch - 1)].data(), n, podEpoch_, readerBlockEnd_))
        {
            continue; // 缺口 → 该轨该块静音(失准计数已在 read 内)
        }
        // [#459] 旁路是 unity 求和、不走淡入(§5.4):这里读到了,「缺口之后要从 0 接回」的记账与进行到一半的淡入一并作废,
        // 免得退出旁路之后的第一块凭一笔早就过去的缺口再淡入一次。
        gapRampMask_ &= ~(1u << (ch - 1));
        gapDeClick_[static_cast<std::size_t>(ch - 1)].setCurrentAndTargetValue(1.0f);
        hasData[static_cast<std::size_t>(ch - 1)] = true;
        srcCh[static_cast<std::size_t>(ch - 1)] = src.channels();
        anyData = true;
        readOkMask |= (1u << (ch - 1));
    }
    if (offline)
    {
        session_.offlineConfirmInjected(readOkMask | (eligible & ~enabled));
    }

    playStart_.noteMix(offset, anyData, anyData);
    if (!anyData)
    {
        return; // 有注入轨但均无可读数据(缺口):直通,不清 accum(保留 lastMix)
    }

    // 确认有数据才清零并求和。
    std::fill(accumL_.begin(), accumL_.begin() + n, 0.0f);
    std::fill(accumR_.begin(), accumR_.begin() + n, 0.0f);
    for (int ch = 0; ch < 15; ++ch)
    {
        if (!hasData[static_cast<std::size_t>(ch)])
        {
            continue;
        }
        const scvb::u32 chCount = srcCh[static_cast<std::size_t>(ch)];
        for (int i = 0; i < n; ++i)
        {
            if (chCount == 1)
            {
                const float s = trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(i)];
                accumL_[static_cast<std::size_t>(i)] += s;
                accumR_[static_cast<std::size_t>(i)] += s;
            }
            else
            {
                accumL_[static_cast<std::size_t>(i)] +=
                    trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(2 * i)];
                accumR_[static_cast<std::size_t>(i)] +=
                    trackBuf_[static_cast<std::size_t>(ch)][static_cast<std::size_t>(2 * i + 1)];
            }
        }
    }

    auto* outL = buffer.getWritePointer(0, offset);
    auto* outR = buffer.getWritePointer(1, offset);
    for (int i = 0; i < n; ++i)
    {
        outL[i] = accumL_[static_cast<std::size_t>(i)];
        outR[i] = accumR_[static_cast<std::size_t>(i)];
    }
}

void ScvbOutputAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer,
                                                    juce::MidiBuffer& /*midiMessages*/)
{
    const juce::ScopedNoDenormals noDenormals;
    syncNonRealtimeFlag();
    // [SL-487] 与 processBlock 同口径:按 preparedMaxBlock_ 分段把整块处理完,不只处理前 n 个样本。
    const int total = buffer.getNumSamples();
    if (total <= 0 || preparedMaxBlock_ <= 0)
    {
        return;
    }
    session_.bumpBlockCounter(); // [J52] 存活计数 → [M] 停摆看门狗(§4.2);bypass 期间同样推进
    // [SL-488] bypass 期间不推进逐轨 fade,「上一段真混进过」的记账在这里作废(同 renderSpan 的早退)。
    releasableMask_ = 0;

    int64_t t0 = 0;
    bool haveTime = false;
    bool playing = false;
    juce::AudioPlayHead::PositionInfo pos = juce::AudioPlayHead::PositionInfo{};
    if (juce::AudioPlayHead* ph = getPlayHead())
    {
        const juce::Optional<juce::AudioPlayHead::PositionInfo> p = ph->getPosition();
        if (p.hasValue())
        {
            pos = *p;
            playing = pos.getIsPlaying();
            if (const juce::Optional<int64_t> ts = pos.getTimeInSamples(); ts.hasValue())
            {
                t0 = *ts;
                haveTime = true;
            }
        }
    }
    // 旁路也要发布播放头:不发的话快照冻在旁路前那一刻,停走带之后打印器还以为在跑,gesture 一直开着。
    beginPlayStartBlock(haveTime, t0, total, playing);
    trackPodEpoch(haveTime, t0, total, playing);
    session_.noteBlockTransport(playing, haveTime ? t0 : -1);
    noteEarlyStart(playing, haveTime, t0, total);
    publishPlayhead(pos, haveTime, playing, /*bypassed=*/true);
    if (!haveTime || t0 < 0)
    {
        publishSilentMeters(); // 与 processBlock 三条早退同口径:不发就冻在最后一次有声的高度
        noteBusOutput(buffer);
        playStart_.endBlock(total);
        return; // 无时间线:直通(不替换)
    }
    readerBlockEnd_ = t0 + total; // [A-5] 同 processBlock
    // 宿主 bypass 期间同样要更新电平表 —— 否则液柱冻在 bypass 前那一刻。
    // renderBypassedUnity 是 unity 求和(不 gain/pan/width),故每轨增益按 1.0 报。
    std::array<float, 15> unityGain{};
    unityGain.fill(1.0f);
    for (int offset = 0; offset < total; offset += preparedMaxBlock_)
    {
        const int n = juce::jmin(preparedMaxBlock_, total - offset);
        renderBypassedUnity(buffer, offset, n, t0 + offset);
        publishMeters(bypassHasData_, bypassChannels_, unityGain, accumL_.data(), accumR_.data(), n);
    }
    noteBusOutput(buffer);
    playStart_.endBlock(total);
}

void ScvbOutputAudioProcessor::publishEnabledMask() noexcept
{
    std::uint32_t mask = 0;
    for (int t = 0; t < 15; ++t)
    {
        if (runtime_.channels[static_cast<std::size_t>(t)].enabled)
        {
            mask |= (1u << t);
        }
    }
    enabledMask_.store(mask, std::memory_order_release);
}

void ScvbOutputAudioProcessor::timerCallback()
{
    const auto now = scvb::steadyNowMs();
    const juce::ScopedLock lock(lifecycleMutex_);

    // [SL-254 / J95①] 把宿主宣告的离线渲染态同步给 session —— 它决定 evaluateChannels 里
    // 要不要走 [J32] 那道 **墙钟** 200ms 注入延迟。放在 tick 首而不是 prepareToPlay:宿主
    // 可能在 prepare 之后才 setNonRealtime(true)(JUCE 允许运行期切换),只在 prepare 里取
    // 会漏掉那一路,而漏掉的表现恰好就是本卡要修的前段静音。
    // [A] 可能在这中间切了标志、同步过了(syncNonRealtimeFlag):再看一眼,别把它盖回旧值。
    // 这只是把窗口缩小,关不掉:复核和第二次写之间仍有窗口。最终以 [A] 块首的 syncNonRealtimeFlag 为准,错的值活不过一块。
    const bool offlineNow = isNonRealtime();
    session_.setNonRealtime(offlineNow);
    if (isNonRealtime() != offlineNow)
    {
        session_.setNonRealtime(!offlineNow);
    }

    // 4Hz 心跳(250ms 折半在 25Hz 定时器内)。
    if (now - lastHeartbeatMs_ >= scvb::kHeartbeatIntervalMs)
    {
        lastHeartbeatMs_ = now;
        session_.heartbeat(now);
    }

    // [SL-233] owner.lock 续租(10s 分频;STATE_SCHEMA §4.3)。与上面那个 4Hz 心跳**不是一回事**:
    // 那个走共享内存 registry 给同组插件看,这个写磁盘上的 owner.lock 给别的进程看。
    tickOwnerLockRefresh(now);

    // 停流判定要知道走带在不在跑:走带停住时所有 Input 的写头本来就该冻着,那不是故障。
    // 读撕裂(写者正在写)时沿用上一拍,不把「没读到」当成「走带停了」。
    scvb::engine::PlayheadPod playhead{};
    if (playheadShot_.read(playhead))
    {
        session_.setTransportPlaying((playhead.flags & scvb::engine::kPlayheadIsPlaying) != 0);
        session_.setTransportPosition(playhead.timeSamples);
    }
    session_.tick(now);
    tickStreamLog(now);
    reapRetiredJobs(); // 退休分析作业的非阻塞回收(见 retiredJobs_ 头注)
    leadRecorder_.drainInto(leadTimeline_); // [SL-216] 音频线程记下的 lead_select 块并入时间线

    // 时间线健康前置(§4.2 [J51]):连续无时间线 ≥0.5s → 清 mask(Inputs 走 J12 直通)。
    if (timelineValid_.load(std::memory_order_relaxed) == 0)
    {
        if (++timelineInvalidTicks_ >= kTimelineInvalidTicks)
        {
            session_.forceClearMask();
            timelineInvalidTicks_ = kTimelineInvalidTicks; // 钳住计数(只防溢出;条件持续期间上面的清 mask 每拍照调)
            timelineMissing_ = true; // [SL-478] 上桥:scvb.error{noTimeline} + 两把开关/布防的拒绝分支
            // [J51] 诊断:上报连续无时间线期间累计的无效块数(timelineInvalidBlocks_ 接线落点)。
            DBG("SCVB Output: timeline invalid ≥0.5s, clearing inject mask ("
                << timelineInvalidBlocks_.load(std::memory_order_relaxed) << " invalid blocks)");
        }
    }
    else
    {
        timelineInvalidTicks_ = 0;
        timelineMissing_ = false; // [SL-478] 恢复即清(与清 mask 那一侧同款,不去抖)
    }

    // 打印器模式(03 §2.2 三态)。此前这里写死 Armed —— 当时的行注「T24 无分析曲线,
    // Armed 与 Print 等效」在**有**分析曲线之后就不成立了:AutomationPrinter 只在 **Print**
    // 态写宿主参数(非 Print 一律 endAllGestures + return),而且还要求 m_hasRange。
    // 两个前提在生产代码里**一个都没有人满足过**:setAnalyzedRange 与 stepAuthority 的
    // 调用方数都是 0。于是分析出多好的曲线,自动化面都恒零写入 —— 这正是 v5 实测 P0-1
    // 的另一半「自动化零写入」。
    //
    // 这里按 §2.2 的三个条件直接求值(而不是引 10 行事件状态机):
    //   FOLLOW —— 输出开关 OFF,宿主参数是权威;
    //   ARMED  —— 引擎权威,但 transport 停 / 播放头在已分析区间外 → 零 gesture 零写入;
    //   PRINT  —— 引擎权威 ∧ 正在播 ∧ 播放头在区间内 → 打印。
    // 离开 PRINT 的所有路径由 setMode 内部统一 endAllGestures(§3.3),故三态直接切是安全的。
    {
        // 已分析区间 = 活动版本里所有段的时间跨度并集的外包络(§4.1「未设置区间 → 零打印」)。
        // 段表变了才重算:crvsRevision 是 CRVS 的唯一修订号。
        const std::uint32_t rev = curvesRevision_.load(std::memory_order_acquire);
        if (rev != lastPrintRangeRevision_)
        {
            lastPrintRangeRevision_ = rev;
            const double sr = sampleRate_.load(std::memory_order_relaxed);
            double lo = 0.0;
            double hi = 0.0;
            bool any = false;
            if (sr > 0.0)
            {
                const auto& version = crvsData_.versions[static_cast<std::size_t>(versionActive_ - 1)];
                for (const auto& track : version.tracks)
                {
                    for (const auto& sg : track.segments)
                    {
                        const double t0 = static_cast<double>(sg.t0) / sr;
                        const double t1 = static_cast<double>(sg.t1) / sr;
                        lo = any ? std::min(lo, t0) : t0;
                        hi = any ? std::max(hi, t1) : t1;
                        any = true;
                    }
                }
            }
            printRangeValid_ = any && hi > lo;
            printRangeStartS_ = lo;
            printRangeEndS_ = hi;
            if (printRangeValid_)
            {
                printer_.setAnalyzedRange(lo, hi);
            }
        }

        const auto shot = playheadSnapshot();
        const bool playing = (shot.flags & scvb::engine::kPlayheadIsPlaying) != 0;
        const double tSec = shot.sampleRate > 0.0 ? static_cast<double>(shot.timeSamples) / shot.sampleRate : -1.0;
        // 段包络之外没有东西可写;用户选了范围时,范围之外也不写(契约 §1.3)。
        // DAW 循环档直接看这一拍的循环区:runtime_ 里那份只有编辑器开着时才跟着走,窗口关着时挪了循环区,那份就过时了。
        // 宿主这一拍给不出循环区或 bpm(改 tempo、拖循环区的那一瞬)时沿用这里上次读到的;一次都没读到过才用 runtime_
        // 那份。
        double hostLoopStartS = 0.0;
        double hostLoopEndS = 0.0;
        if (scvb::output::hostLoopSeconds(shot, hostLoopStartS, hostLoopEndS))
        {
            lastHostLoopValid_ = true;
            lastHostLoopStartS_ = hostLoopStartS;
            lastHostLoopEndS_ = hostLoopEndS;
        }
        const bool useHostLoop = runtime_.rangeMode == 1 && lastHostLoopValid_;
        const double userStartS = useHostLoop ? lastHostLoopStartS_ : runtime_.rangeStartS;
        const double userEndS = useHostLoop ? lastHostLoopEndS_ : runtime_.rangeEndS;
        const bool inRange = printRangeValid_ && tSec >= printRangeStartS_ && tSec <= printRangeEndS_ &&
                             scvb::output::playheadInUserRange(runtime_.rangeMode, userStartS, userEndS, tSec);
        // 只读观察实例不写(硬约束 6);被宿主旁路的实例也不写:旁路 = 停止调音。kUnavailable / kAbiMismatch 同样不写:
        // 没有段就没有引擎数据。
        const bool mayWrite = session_.state() == scvb::output::OutputClaimState::kActive &&
                              (shot.flags & scvb::engine::kPlayheadHostBypassed) == 0;

        scvb::engine::AuthorityMode mode = scvb::engine::AuthorityMode::Follow;
        if (outputEnabled_)
        {
            // 写入守卫未确认 ⇒ 行为止于 ARMED(契约 §1.3 / §1.34):零 gesture、零写入;DSP 仍由
            // 引擎驱动(authority_.processBlock 读的是 session_.outputEnabled(),不看守卫),试听不受影响。
            // 两种来由(加载守卫 / [J166] 首次开输出)走的是**这同一行**判据,不分来由。
            const bool guardPending = printGuardPending();
            mode = (playing && inRange && mayWrite && !guardPending) ? scvb::engine::AuthorityMode::Print
                                                                     : scvb::engine::AuthorityMode::Armed;
        }
        printer_.setMode(mode);
    }

    // [SL-255] 松手档 300ms 防抖到点 → 起流水线。
    //
    // ⚠ **必须排在上面那段三态求值之后**([SL-255] 复审②):到点复检读的是
    // `printer_.mode()`,而那个值就是上一段刚 setMode 进去的。排在前面的话,复检看到的
    // 是**上一拍**的 mode —— 用户在防抖窗内按下播放、到点恰落在 mode 还没更新的那一拍,
    // 重分段就会在 PRINT 态下改写段表并 rebuildAllCurves(),正是 §1.18「抑制条件**只有**
    // PRINT 态或分析进行中」要防的那一格。窗口只有一拍(40ms),但它是可证伪的竞态。
    tickResegmentDebounce(now);
    // [J146] 拖动档预览的空闲结束(排在防抖之后:这一拍刚起飞的重分段已把 analysisRunning 置真,
    // 不会被误判成「没人接手」)。
    // [J146 复审②] 合并下来的那一次(自适应占空比)在这里按最新参数补算;editor 的 emitTick 随后发出。
    tickVadPreviewPending();
    tickVadPreviewExpiry(now);

    // 轨启用位(§1.15):推给打印器的车道闸(enabled=false 整轨不 begin、不写,03 §3.2),
    // 并落成 [A] 每块读的位图(混音时整轨不注入)。此前两处都没接 —— setTrackEnabled 实现完整
    // 且有单测,却**没有任何生产调用点**,于是开关一拧,音频与自动化都毫无反应(v4 实测 P1-5)。
    for (int t = 0; t < 15; ++t)
    {
        printer_.setTrackEnabled(t, runtime_.channels[static_cast<std::size_t>(t)].enabled);
    }
    publishEnabledMask();

    tickRecapture();

    // Input 远程改的优先级先落 state(§3.4),再把整个配置镜像推给广播区(§4.3)。
    // 顺序不能倒:倒过来这一拍的远程改动要等下一拍才广播出去,Input 的乐观值会先回滚再跳回。
    // 三个都要跑(不能靠 || 短路):优先级、检测值、[J150] 轨道名各自独立地弄脏配置。
    const bool prioChanged = applyRemotePriorities();
    const bool srcChanged = refreshSourceChannels();
    const bool nameChanged = applyTrackNames(now);
    if (prioChanged || srcChanged || nameChanged)
    {
        ++runtime_.configSeq;
    }
    publishConfigBroadcast();

    // [T44/J75] viz 段的**建/释放**仍留在主 tick 上:它是 claim 生命周期的事,与帧率无关,
    // 25Hz 已经绰绰有余。**发帧本身已移到独立的 60Hz `vizTimer_`**(SL-192)——
    // 25Hz 的 tick 驱动不出 30Hz 的发布率。两者都在消息线程、都持同一把锁,无竞争;
    // `publishVizFrame` 自己会先判 `isOpen()`,即使本拍 sync 还没跑到也安全。
    syncVizSegment();
}

void ScvbOutputAudioProcessor::syncVizSegment()
{
    // viz 段的唯一写方 = **本组 claim 到 OutputSlot 的那一个** Output([J66] 同组内只读观察)。
    // claim 态会在运行中翻转(接管 / 让位 / 改组 / 段不可用),所以这条判定必须**每拍**做,
    // 不能只在 prepareToPlay 做一次 —— 否则「启动时是 observer、后来接管成功」的实例永远不发布,
    // 而「启动时 active、后来让位」的实例会与新主实例一起写同一个 seqlock。
    const bool shouldWrite = prepared_ && session_.state() == scvb::output::OutputClaimState::kActive;
    if (shouldWrite && !vizPublisher_.isOpen())
    {
        vizPublisher_.open(); // 失败(权限/内存)不影响主链路 —— Monitor 看到空态即可,下拍再试
    }
    else if (!shouldWrite && vizPublisher_.isOpen())
    {
        vizPublisher_.release(); // 让位 / 改组 / 未 prepare:立刻松手,不留第二个写方
    }
}

// [SL-535] 口径说明(#292 复审):判据是「显示口径」—— 槽位活跃 **且** 心跳在 `kStaleDisplayMs`
// (2 s)内。所以除了真断开(Input 释放槽位,用户场景走的是这一半),**宿主消息线程卡住 >2 s**
// (载工程、模态框)之后紧接着的那次分析,也会把心跳陈旧的轨当成未连接、不计入 —— 与界面此刻
// 显示「未连接」一致,是有意同口径,不是接管判据(接管走 5000 ms + pid 探测)。
// 另:`previewAnalysis` 与 `startAnalysis` 各自采一次时钟,两侧是「同一判据、不同时刻」,
// 其间连接态变了会出现「预览能跑、真跑被拒」这种时间采样固有的窗口,后果只是落回拒绝态。
std::uint16_t ScvbOutputAudioProcessor::connectedForDisplayMask(std::uint64_t nowMs) const
{
    static_assert(scvb::engine::kNumTracks <= 16, "connectedForDisplayMask packs tracks into a u16");
    std::uint16_t mask = 0;
    for (int ch = 0; ch < scvb::engine::kNumTracks; ++ch)
    {
        if (scvb::output::isConnectedForDisplay(session_.channelConn(static_cast<scvb::u32>(ch + 1), nowMs)))
        {
            mask = static_cast<std::uint16_t>(mask | (1u << ch));
        }
    }
    return mask;
}

void ScvbOutputAudioProcessor::publishVizFrame(std::uint64_t nowMs)
{
    // 调用方已持 lifecycleMutex_(timerCallback):可直接读 crvsData_,免去 crvsSnapshot() 的深拷贝。
    // 双保险:syncVizSegment 已按 claim 态裁决过,这里再判一次。
    if (!vizPublisher_.isOpen())
    {
        return;
    }
    // 发布闸门**前置**:下面要采 15 个轨名(每个一次 toStdString 堆分配)+ 曲线指针,
    // 而 tick() 只在 kPublishIntervalMs 边界真的用得上 —— 60Hz 驱动全采是白烧消息线程
    // (实测:这段采集 p50 0.2-0.3us,见 tests/core/test_viz_publish_cost.cpp)。
    if (!vizPublisher_.due(nowMs))
    {
        return;
    }

    scvb::output::VizPublishInput in;
    in.crvs = &crvsData_;
    in.curves = authority_.activeCurves();
    in.versionActive = static_cast<scvb::u32>(versionActive_);
    // 车道重算的判据取**求值曲线**修订号:段编辑不换整表、不动 crvsRevision_,但车道确实变了。
    in.crvsRevision = curvesRevision_.load(std::memory_order_acquire);
    in.sampleRate = sampleRate_.load(std::memory_order_relaxed);
    in.playhead = playheadSnapshot();
    // [SL-363] 「写入自动化」开关进读回链:输出 OFF = 跟随宿主,该显示的是参数面而不是曲线段值。
    // 与 `tab-master.js` renderDist 里的 `outputOn` 同一个量(state 的 `global.output_enabled`)。
    in.outputEnabled = outputEnabled_;

    const int v = juce::jlimit(1, kVersionMax, versionActive_);
    // [SL-362] 全局「最大角度」的参数当前值 —— Monitor 的分布图要它才能与 Output 同款缩放
    // (两页共用 distGeometry,有效 pan = 名义 pan × globalWidth/100)。取法与 rawTrkW 同款:
    // 句柄未就绪 → NaN → 段内留哨兵 → 读方回落 100。**全局参数不分版本**,故不带 [v-1]。
    in.globalWidthPct = handles_.rawWidth != nullptr ? handles_.rawWidth->load(std::memory_order_relaxed)
                                                     : std::numeric_limits<float>::quiet_NaN();
    // [SL-361 复审第 1 轮] 已连接轨掩码 —— 发布器只对这些轨做参数回落,否则会把 15 条
    // enabled 轨全喂给 Monitor(理由见 VizPublishInput::connectedMask 那段)。
    // [SL-367] 判据走 `isConnectedForDisplay`,与桥面 `buildConnPayload` 的 `heartbeatFresh`
    // **共用同一个函数**(前者比后者多一个 `slotState == kSlotActive`),不再各拼一份字面量。
    //
    // ⚠ [SL-367] **这里不调 `connSnapshot()`** —— 本函数的调用方(`vizTimer_` 的 lambda)
    // **已经持着 `lifecycleMutex_`**,而 `connSnapshot()` 自己还要再取一次同一把锁。
    // `juce::CriticalSection` 可重入,所以那样写今天也不死锁;但那是全仓第一处嵌套取它,
    // 等于把安全建立在「这把锁恰好可重入」上 —— 哪天有人换成非递归的 `std::mutex`,
    // 这里就直接死锁在**消息线程**上 = 宿主 UI 冻结,而且没有任何门禁会拦。
    // 既然已经在锁内,直接读 `session_.channelConn(...)`(那正是 `connSnapshot()` 在锁内做的),
    // 取锁次数回到一次。**钉住理由,而不是钉住风险。**
    {
        // ⚠ 时钟**重新采**,不用形参 `nowMs`:后者是 `vizTimer_` 的 lambda 在**取锁之前**采的
        // (`:161-163`),拿它算心跳年龄会把「等 `lifecycleMutex_` 的时长」算进去 ——
        // `releaseResources` / `setStateInformation` 都持这把锁做慢活,那时一轨会被误判成失联。
        // `connSnapshot()` 的口径也是「取锁前采样」,但它那次采样发生在**已持锁之后**,
        // 对 conn 判据而言是新鲜值;这里在锁内重采,与它等价。
        // 所以本函数里两个时间基准是**有意的**:`due(nowMs)` 用形参(发布节拍要的是进入这一拍
        // 的时刻),conn 判据用下面调用处在锁内重采的那个值。**别顺手「简化」成一个。**
        // [SL-535] 逐轨判定收进 `connectedForDisplayMask`(分析的参与面读同一份)。
        in.connectedMask = connectedForDisplayMask(scvb::steadyNowMs());
    }
    // [N1] metaRevision **只哈希轨名**。width 走帧头段、每帧都刷,与 writeLanes 无关 ——
    // 把它掺进来会让「width 被自动化」变成 needLanes 恒真,每秒 15360 次曲线求值。
    // FNV-1a 64 位:碰撞概率可忽略,不再靠时间兜底兜住碰撞(见 kLaneRefreshMaxMs)。
    std::uint64_t meta = 1469598103934665603ull ^ static_cast<std::uint64_t>(v);
    const auto fnv = [&meta](unsigned char byte) { meta = (meta ^ byte) * 1099511628211ull; };
    for (int ch = 0; ch < 15; ++ch)
    {
        const auto& c = runtime_.channels[static_cast<std::size_t>(ch)];
        if (c.enabled)
        {
            in.enabledMask |= (1u << ch);
        }
        if (c.sourceChannels == 2)
        {
            in.stereoMask |= (1u << ch);
        }
        if (c.leadLock)
        {
            in.leadMask |= (1u << ch);
        }
        auto& label = in.label[static_cast<std::size_t>(ch)];
        label = c.label.toStdString();
        // 每轨 width:活动版本的参数 raw atomic(engineering 0..100)。句柄未就绪 → NaN → 段内哨兵。
        const auto* raw = handles_.rawTrkW[v - 1][ch];
        in.widthPct[static_cast<std::size_t>(ch)] =
            raw != nullptr ? raw->load(std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
        // [SL-361] 每轨 pan / vol 的参数当前值,同法取活动版本的 raw atomic。
        // 发布器在读回链说「回落参数面」的那些档拿它 —— 不给的话那两个值留哨兵,
        // Monitor 整根不画(用户 v5.6.7 实测 Output 10 根 / Monitor 7 根)。
        const auto* rawP = handles_.rawPan[v - 1][ch];
        const auto* rawV = handles_.rawVol[v - 1][ch];
        in.panParam[static_cast<std::size_t>(ch)] =
            rawP != nullptr ? rawP->load(std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
        in.volDbParam[static_cast<std::size_t>(ch)] =
            rawV != nullptr ? rawV->load(std::memory_order_relaxed) : std::numeric_limits<float>::quiet_NaN();
        // [SL-363] 每轨 freeze 的参数原值:冻结维度的权威是参数面而不是曲线([J85]),
        // 发布器要拿它才判得出「这一维该显示段值还是参数值」。句柄未就绪填 0 = 未冻结
        // (`freezeBitsOf` 对 NaN 也解成 0,两种填法同结果;这里取 0 与 JS 侧的 `num(v, 0)` 同形)。
        const auto* rawF = handles_.rawFrz[v - 1][ch];
        in.freezeParam[static_cast<std::size_t>(ch)] = rawF != nullptr ? rawF->load(std::memory_order_relaxed) : 0.0f;
        for (const char byte : label)
        {
            fnv(static_cast<unsigned char>(byte));
        }
        fnv(0); // 分隔符:防「AB|C」与「A|BC」哈希相同
    }
    // 64 位哈希折成 32 位存进 metaRevision(只用于相等比较,折叠不降低碰撞抗性到可担忧的程度)。
    in.metaRevision = static_cast<scvb::u32>(meta ^ (meta >> 32));
    vizPublisher_.tick(nowMs, in);
}

bool ScvbOutputAudioProcessor::refreshSourceChannels()
{
    // §1.15 的 source_channels 是**检测值**,真源在 Input:它在 prepareToPlay 把 1|2 写进音频环
    // 段头([J57] AudioRingHeader.channels),Output 绑定时已把它快照进 ShmRingMixSource。
    // 此前没有任何生产代码把它搬进 runtime state,于是这一格恒为 0「未检测」,而 J60 的默认
    // 推导写的是 `sourceChannels == 1`(mono 才参与自动 pan)—— 0 落进 else 分支,**全 15 轨
    // 一律 participate=false**。指派层把不参与的轨按「保持现值」处理(AutoAssign.cpp:241),
    // 现值即参数面的 0,于是分析跑完每轨 pan 都是 0:段照出、轨照数、声像分布图与泳道全居中
    // (v5 实测 P0-1)。这里把检测值接上;而按声道推导默认档这件事本身已在 [J83] 废止 ——
    // 现在检测值只服务 ST 角标 / 张开线 / viz stereoMask,不再决定 participate
    // (participatesInAutoPan() 未显式设置一律 true)。
    bool changed = false;
    for (int t = 0; t < 15; ++t)
    {
        const auto detected = session_.mixSource(static_cast<scvb::u32>(t + 1)).channels();
        if (detected != 1u && detected != 2u)
        {
            continue; // 未绑定 / 段头非法:保留上一次的检测值,不把已知信息退回「未检测」
        }
        auto& channel = runtime_.channels[static_cast<std::size_t>(t)];
        const int next = static_cast<int>(detected);
        if (channel.sourceChannels != next)
        {
            channel.sourceChannels = next;
            changed = true;
        }
    }
    return changed;
}

bool ScvbOutputAudioProcessor::applyRemotePriorities()
{
    bool changed = false;
    for (int ch = 1; ch <= 15; ++ch)
    {
        scvb::u32 value = 0;
        if (!session_.takeRemotePriority(static_cast<scvb::u32>(ch), value))
        {
            continue;
        }
        auto& channel = runtime_.channels[static_cast<std::size_t>(ch - 1)];
        const int next = juce::jlimit(0, 10, static_cast<int>(value));
        if (channel.priority != next)
        {
            channel.priority = next;
            changed = true;
        }
    }
    return changed;
}

bool ScvbOutputAudioProcessor::applyTrackNames(scvb::u64 nowMs)
{
    // [J150] 04 §7 步 2:「轨道名自动填入 label」。只读观察实例不改配置(本组真源是 kActive 那一个)。
    if (session_.state() != scvb::output::OutputClaimState::kActive)
    {
        return false;
    }
    bool changed = false;
    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        auto& c = runtime_.channels[static_cast<std::size_t>(t)];
        if (!c.labelFollowsTrackName())
        {
            continue; // 用户亲手起的名字:不跟随 DAW 轨道名
        }
        std::string name;
        if (!session_.readOwnedTrackName(static_cast<scvb::u32>(t + 1), nowMs, name))
        {
            // 掉线 / 条目不归现任 Input / 宿主没给名字:什么都不做 —— label 停在最后一次的轨道名上
            // (Input 断开后「保留最后的名字」就是这一行的效果,不是另写的逻辑)。
            continue;
        }
        // 与桥面 setChannelConfig 同一上限:24 码点(JUCE String 在 UTF-8 构建下按码点截,
        // 与 `OutputEditor::handleSetChannelConfig` 的 `substring(0, 24)` 同口径)。
        const juce::String next = juce::String::fromUTF8(name.data(), static_cast<int>(name.size()))
                                      .substring(0, static_cast<int>(scvb::state::kOutputChannelLabelMaxChars));
        c.autoLabel = next; // 先记「自动填的是什么」:label 与它相等 ⇔ 仍跟随轨道名
        if (next != c.label)
        {
            c.label = next;
            changed = true;
        }
    }
    return changed;
}

void ScvbOutputAudioProcessor::publishConfigBroadcast()
{
    // 只读观察实例不得写广播区:本组真源是那个 kActive 的 Output,两个实例抢写会让 Input
    // 在两份配置之间抖动。
    if (session_.state() != scvb::output::OutputClaimState::kActive)
    {
        return;
    }
    // 换组后必写一次:ctrl 段换了一张,新组广播区是全零,旧组的 config_seq 不能用来短路。
    if (runtime_.configSeq == lastBroadcastConfigSeq_ && groupId_ == lastBroadcastGroup_)
    {
        return; // 配置未变且同组:不写(广播区是低频面,不做每拍空转)
    }
    lastBroadcastConfigSeq_ = runtime_.configSeq;
    lastBroadcastGroup_ = groupId_;

    scvb::CtrlBroadcastSnapshot s;
    // +1:广播区的 0 保留给「本组没有 Output 在广播」。不偏移的话 Output 首次上线时 seq 恰为 0,
    // 与「无广播」撞值,Input 的 config_seq 变化门会把首帧真配置吞掉。
    s.config_seq = runtime_.configSeq + 1u;
    s.lead_select = handles_.rawLeadSelect != nullptr
                        ? static_cast<scvb::u32>(juce::jlimit(
                              0, 15, juce::roundToInt(handles_.rawLeadSelect->load(std::memory_order_relaxed))))
                        : 0u;

    for (int t = 0; t < 15; ++t)
    {
        const auto& c = runtime_.channels[static_cast<std::size_t>(t)];
        auto& dst = s.channels[t];
        dst.priority = static_cast<scvb::u32>(juce::jlimit(0, 10, c.priority));
        dst.pair_id = static_cast<scvb::u32>(juce::jlimit(0, 7, c.pairId));
        dst.source_channels = static_cast<scvb::u32>(c.sourceChannels);

        // [J83]:未显式设置一律 true(与 buildStateSubtree 同口径,真源 = participatesInAutoPan())。
        const bool participate = c.participatesInAutoPan();
        scvb::u32 flags = 0;
        if (c.enabled)
            flags |= scvb::kCfgFlagEnabled;
        if (c.leadLock)
            flags |= scvb::kCfgFlagLeadLock;
        if (c.leadVolExempt)
            flags |= scvb::kCfgFlagLeadVolExempt;
        if (participate)
            flags |= scvb::kCfgFlagParticipateAutoPan;
        dst.flags = flags;

        // freeze 是当前激活版本的自动化参数(J65 同一参数承载 pan/vol 两位)。
        const auto* frz = handles_.rawFrz[static_cast<std::size_t>(versionActive_ - 1)][static_cast<std::size_t>(t)];
        dst.freeze = frz != nullptr
                         ? static_cast<scvb::u32>(scvb::engine::freezeBitsOf(frz->load(std::memory_order_relaxed)))
                         : 0u;

        // label:UTF-8 按字节截断到最后一个完整序列边界,绝不切出半个码点(Input 侧直接当
        // C 字符串显示,半个码点会渲染成乱码方块)。
        const juce::String label = c.label;
        const char* utf8 = label.toRawUTF8();
        std::size_t len = std::strlen(utf8);
        if (len >= scvb::kCtrlLabelBytes)
        {
            len = scvb::kCtrlLabelBytes - 1;
            // 回退到序列头:UTF-8 后续字节形如 10xxxxxx。
            while (len > 0 && (static_cast<unsigned char>(utf8[len]) & 0xC0u) == 0x80u)
            {
                --len;
            }
        }
        std::memcpy(s.labels[t], utf8, len);
        s.labels[t][len] = '\0';
    }

    session_.publishConfigBroadcast(s);
}

void ScvbOutputAudioProcessor::setCurrentProgram(int /*index*/) {}

const juce::String ScvbOutputAudioProcessor::getProgramName(int /*index*/)
{
    return {};
}

void ScvbOutputAudioProcessor::changeProgramName(int /*index*/, const juce::String& /*newName*/) {}

void ScvbOutputAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    const juce::String langToSave = resolveUiLanguage(); // 会读文件,放在锁外
    const juce::ScopedLock lock(lifecycleMutex_);

    // PR#53 R1:拒载更高 abi 后原样回写宿主原始字节(preservedOriginal 语义,Input PR#51 重要#2 同款),
    // 绝不把高版本 blob 覆盖成当前版数据。
    if (stateAbiMismatch_ && !preservedStateBlob_.empty())
    {
        destData.append(preservedStateBlob_.data(), preservedStateBlob_.size());
        return;
    }

    // 从上次成功加载的容器重建:原位替换 PRMS/CFGS,其余 chunk(FEAT/CRVS/未知 fourcc)原样回写(T19)。
    scvb::state::StateChunks chunks = loadedChunks_;
    chunks.abi = scvb::state::kCurrentAbi;

    // [SL-226] FEAT:采集特征(泳道波形的唯一数据源)。此前**从来没人写过这一节** ——
    // 段表走 CRVS 照常往返,波形却只活在内存里,于是重开工程「分段还在、波形全没」。
    //
    // 顺序要紧:它必须排在下面的 PRMS 之前。转 sidecar 时 copy-on-write 可能换掉
    // sessionGuid_(别的活实例正占着同一份外部特征),而**GUID 是随 PRMS 落盘的** ——
    // 先写 PRMS 就会把旧 GUID 存进工程,下次开工程按旧 GUID 去找,找到的是别人那份或者空。
    writeFeaturesChunk(chunks);

    // PRMS:123 参数(ValueTree XML 二进制,host 自动化面)+ ui 首启已读位 + ui.active_tab。
    // 这几位挂在 PRMS 的根节点属性上而不是 CFGS 尾部 —— STATE_SCHEMA §三 的 chunk 表把 guide_seen /
    // tour_seen / lang_chosen / active_tab 连同 session_guid 只登记在 PRMS 名下(ui.scale / ui.language
    // 只登记在 CFGS 名下,[J183] 起 PRMS 那一行不再列它们);同 abi 内 ValueTree 两个方向都容忍属性增删,
    // 不用动 abi、不用写迁移函数。
    // 见 OutputUiState.h 头注(那里另记了 CFGS 尾扩口径自 [J69/U24] 起的变化,以及跨 abi 整块
    // 拒载是 PRMS/CFGS 共同处境、论证不了字段该放哪一节)。
    auto state = apvts.copyState();
    scvb::output::writeUiFlags(state, {runtime_.guideSeen.load(std::memory_order_relaxed),
                                       runtime_.tourSeen.load(std::memory_order_relaxed),
                                       runtime_.langChosen.load(std::memory_order_relaxed)});
    // [J148] §1.31「重开面板恢复上次 tab」的落盘那一半。存的是**此刻**的 tab —— 桥入口只改内存,
    // 真正写进工程只发生在宿主来取 state 的这一刻,所以用户来回切 tab 不会产生任何落盘动作。
    scvb::output::writeActiveTab(state, runtime_.activeTab.load(std::memory_order_relaxed));
    scvb::output::writeSessionGuid(state, sessionGuid_); // [SL-215] 会话 GUID 随 PRMS 落盘
    // [J150] channels[].auto_label 随 PRMS 落盘(理由见 OutputUiState.h 那组函数的头注):每轨原样记内存里的
    // autoLabel,载入后「label 是否跟随轨道名」的推导与存盘前逐轨相同。每次整条覆写,不留上一份工程的残值
    // (replaceState 会把载入的属性原样带进 APVTS 状态树)。
    {
        std::array<juce::String, scvb::engine::kNumTracks> autoLabels;
        for (std::size_t t = 0; t < autoLabels.size(); ++t)
        {
            autoLabels[t] = runtime_.channels[t].autoLabel;
        }
        scvb::output::writeAutoLabels(state, autoLabels);
    }
    std::unique_ptr<juce::XmlElement> xml(state.createXml());
    juce::MemoryBlock paramsBlock;
    copyXmlToBinary(*xml, paramsBlock);
    const auto* pdata = static_cast<const std::uint8_t*>(paramsBlock.getData());
    chunks.set(scvb::state::kFourccPrms, std::vector<std::uint8_t>(pdata, pdata + paramsBlock.getSize()));

    // CFGS:Output 配置(group_id / 采集 / 输出 / 版本 / ui,[J66] 最小 T24 子集)。
    scvb::state::OutputState s;
    s.groupId = static_cast<scvb::u32>(groupId_);
    // [J91] 采集态**恒写 0,不随工程走** —— 采集是一次「录制动作」,不是工程设置。
    //
    // 沿革:[SL-225](#146)曾把这里改成「存用户自己选的那个值,排除布防临时替他开的那一下」。
    // 那一版只堵住了**一种**让重开后采集莫名开着的来源;用户自己开着采集保存、或打开一份 v5.6
    // 期间已被污染的旧工程,重开后照样是 ON。而采集 ON 期间 Input **一条 fp_report 都不发**
    // (FeatRing::accumulateFp 的 `if (capturing) return;`),于是 04 §4.5 的上游改动 ⚠ 对用户
    // 而言**根本不存在,且查不出原因** —— SL-239 用户实测两轮都栽在这里。
    //
    // 所以口径整个换掉:不再区分「谁开的」,**一个字都不存**;加载侧一律恢复成关
    // (见 setStateInformation)。没有哪个 DAW 会把「录音已布防且正在滚动」存进工程再替你恢复。
    // 顺带把 v5.6 期间被污染的旧工程一并救回来 —— 它们再打开就是正常的,用户不用做任何事。
    //
    // 字段**保留在 CFGS 布局里、不删不挪**,本条没有为它升 abi(当时是 2;此后别的字段把它升到了今天的
    // 值,见 StateCodec.h 的 kCurrentAbi):老工程照常解码;同 abi 的构建读到新工程里的 0,也只是
    // 「用户存前把采集关了」,两个方向都无异常。abi 更低的构建对新工程整块拒载,与本字段无关。
    // 契约:docs/STATE_SCHEMA.md §三 CFGS 与 [J91] 一条;docs/SCVB_CONTRACT.md §1.2。
    //
    // ⚠ `recaptureAutoEnabledCapture` 这本账**仍然要留着** —— 它现在只服务于 §1.23 裁定③ 的
    // 「撤防恢复布防前原值」,与持久化再无关系。删了它撤防就恢复不回去。
    s.captureEnabled = 0u;
    s.outputEnabled = outputEnabled_ ? 1u : 0u;
    s.versionActive = static_cast<scvb::u32>(versionActive_);
    s.uiScale = static_cast<scvb::u32>(uiScale_);
    s.uiLanguage = (uiLanguagePinned_ ? uiLanguage_ : langToSave).toStdString();
    // [J69/U24] analysis 配置落盘(T35 #62 评审遗留):loudness_mode / center_slot_policy。
    s.loudnessMode = runtime_.loudnessMode.toStdString();
    s.centerSlotPolicy = runtime_.centerSlotPolicy.toStdString();
    // [SL-279] 「上次全量分析所用」那一份也落盘 —— stale 派生式的另一半。
    s.appliedLoudnessMode = runtime_.appliedLoudnessMode.toStdString();
    s.appliedCenterSlotPolicy = runtime_.appliedCenterSlotPolicy.toStdString();
    // [SL-411] analysis.segmentation 三项随工程落盘 —— 规格 02 §0.3 与 STATE_SCHEMA §一 一直把它们
    // 列在 state 里,而此前只有 `runtime_` 这一份内存真身:重开工程一律回默认 120/50/valley,
    // 用户拖到 1000ms 存盘再打开,滑杆又跳回 120 —— 而**分析确实按 120 跑**,所以「我设的值没生效」
    // 与「我的设置没被记住」在界面上长得一模一样(SL-411 用户实测)。
    // 三项都是**纯配置**,与采集态([J91])不同:没有任何理由不随工程走。
    s.segmentationMode = runtime_.segmentationMode.toStdString();
    s.segmentationSensitivity = runtime_.segmentationSensitivity;
    s.segmentationMinSegmentMs = static_cast<std::uint32_t>(runtime_.segmentationMinSegmentMs);
    // [SL-416] analysis.vad 五字段 + analysis.transition_ramp_ms 随工程落盘 —— 02 §0.3 与
    // STATE_SCHEMA §一 一直把它们列在 state 里,而此前只有 `runtime_` 这一份内存真身:
    // A24 实测「MIN SEG 回来了,但 THRESHOLD / HYSTERESIS / HOLD / PAD PRE / PAD POST 全部回默认」。
    // 六项都是**纯配置**,与采集态([J91])不同:没有任何理由不随工程走。
    // `transitionRampMs` 在 runtime_ 里是 float(§1.20 的 UI 也是连续刻度),落盘按规格值域窄化成 u32。
    // ⚠ **窄化不是无损的**(第 1 轮复审④,原文写「桥面已令它落在整数值上,窄化无损」,不成立):
    // 桥面 `handleSetTransitionRamp` 只做 `specClamp`(`isfinite` + double 域夹取),**不取整** ——
    // 入参 `140.5` 会让 `runtime_.transitionRampMs == 140.5f`,下面这行 `static_cast<std::uint32_t>` 是
    // **向零截断** ⇒ 存盘写 140、重开读回 140.0f。今天生产路径碰不到,只因唯一的调用方是 web 滑杆,
    // 而它的 `valueAt` 恰好用了 `Math.round`(`web/output/tab-master.js`)—— 那是**调用方的巧合,
    // 不是桥面的保证**:预设加载 / Input 远端同步 / 脚本化调用下发小数时,会在存盘那一刻静默掉小数位
    // (正是本卡在修的那类「我设的值没被记住」的微缩版)。要让它真的无损,得在这里先 `juce::roundToInt`
    // (与 web 的 `Math.round` 同口径)—— 本卡未改语义,只把注释改成实情。
    s.vadThresholdDb = runtime_.vadThresholdDb;
    s.vadHysteresisDb = runtime_.vadHysteresisDb;
    s.vadHangoverMs = static_cast<std::uint32_t>(runtime_.vadHangoverMs);
    s.vadPaddingPreMs = static_cast<std::uint32_t>(runtime_.vadPaddingPreMs);
    s.vadPaddingPostMs = static_cast<std::uint32_t>(runtime_.vadPaddingPostMs);
    s.transitionRampMs = static_cast<std::uint32_t>(runtime_.transitionRampMs);
    // [SL-472] channels[15] 七项随工程落盘 —— STATE_SCHEMA §一 一直把它们列在 state 里,而此前只有
    // `runtime_.channels` 这一份内存真身:J113 用户实测「命名 / 配对 / 优先级 / 主唱锁定存盘重开全回默认」。
    // `source_channels` 不写(每拍由 refreshSourceChannels 从音频环段头重测)。participate 按三态写,
    // 「用户从没动过」与「用户选了参与」分开存(理由见 OutputStateCodec.h 那组常量的注释)。
    // 锁纪律([SL-472 R1]):本函数持 lifecycleMutex_ 读。`label` 是 juce::String,跨线程竞争是
    // use-after-free 而不是脏读,所以**所有**读写方都持同一把锁:setStateInformation(本文件)、桥面写入
    // 走 `bridgeApplyChannelConfig`、25Hz 读取走 `channelsSnapshot`(理由见 OutputProcessor.h 那两个口的注释)。
    static_assert(scvb::state::kOutputChannelCount == static_cast<std::size_t>(scvb::engine::kNumTracks),
                  "CFGS channels 档的轨数必须与 runtime_.channels 一致");
    for (std::size_t t = 0; t < scvb::state::kOutputChannelCount; ++t)
    {
        const auto& src = runtime_.channels[t];
        auto& dst = s.channels[t];
        dst.enabled = src.enabled;
        dst.label = src.label.toStdString(); // UTF-8;超长由 codec 在码点边界截断
        dst.participateAutoPan = !src.participateAutoPanSet ? scvb::state::kOutputParticipateUnset
                                 : src.participateAutoPan   ? scvb::state::kOutputParticipateTrue
                                                            : scvb::state::kOutputParticipateFalse;
        dst.priority = static_cast<std::uint32_t>(src.priority);
        dst.leadLock = src.leadLock;
        dst.leadVolExempt = src.leadVolExempt;
        dst.pairId = static_cast<std::uint32_t>(src.pairId);
    }
    s.unknownTail = preservedCfgsTail_; // 未来小版本追加字段原样回写(防静默丢字段)
    std::vector<std::uint8_t> cfg;
    if (!scvb::state::encodeOutputState(s, cfg))
    {
        return;
    }
    chunks.set(scvb::state::kFourccCfgs, std::move(cfg));

    // [J75] T43:ui.master_chart_mode 独立 UICF chunk(恒写 4 字节 u32,0=distribution | 1=trajectory)。
    std::vector<std::uint8_t> uicf;
    const std::uint32_t chartMode = (masterChartMode_ == "trajectory") ? scvb::state::kMasterChartModeTrajectory
                                                                       : scvb::state::kMasterChartModeDistribution;
    if (!scvb::state::encodeUiConfig(chartMode, uicf))
    {
        return;
    }
    chunks.set(scvb::state::kFourccUiConfig, std::move(uicf));

    // [SL-216] LEAD:lead_select 时间线记录。它是分析的**输入**(与 FEAT 同类),不随工程走的话
    // 重开工程再分析,主唱就从分析里消失了 —— 与重开前那次分析的结果不一致。
    //   · 读到过更高 minor 的块 → 原样回写那份字节(本构建不认识,不能拿内存里的记录覆盖);
    //   · 有记录 → 编码写入;没有 → 不写这一块(旧工程与「从没播过」逐字节同形)。
    if (leadChunkNewer_)
    {
        chunks.set(scvb::state::kFourccLead, preservedLeadChunk_);
    }
    else
    {
        leadRecorder_.drainInto(leadTimeline_);
        if (leadTimeline_.empty())
        {
            chunks.remove(scvb::state::kFourccLead);
        }
        else
        {
            std::vector<std::uint8_t> lead;
            scvb::analysis::encodeLeadChunk(leadTimeline_.runs(), lead);
            chunks.set(scvb::state::kFourccLead, std::move(lead));
        }
    }

    // CRVS:段真身(版本名/段表/pan_curve)从 live crvsData_ 编码(T29;覆盖 loadedChunks_ 的旧 CRVS)。
    // [SL-524][J122] 例外:上次载入拒收了 CRVS、且 live 表自那以后没变过 ⇒ 原样写回拒收的原始字节,
    // 不拿保留下来的旧表(新开实例 = 空表)去覆盖它。判据与理由见 crvsPreserved_ 的声明处。
    std::vector<std::uint8_t> crvs;
    const bool crvsEncoded = scvb::state::encodeCrvs(crvsData_, crvs);
    bool liftCrvsPreserve = false;
    if (crvsPreserved_ && (!crvsEncoded || crvs == crvsAtRejectEncoded_))
    {
        chunks.set(scvb::state::kFourccCrvs, preservedCrvsChunk_);
    }
    else
    {
        // 用户改过段表/版本:从这一次起写新表。保留态等容器编码成功、确实写出去之后再解除。
        liftCrvsPreserve = crvsPreserved_;
        if (crvsEncoded)
            chunks.set(scvb::state::kFourccCrvs, std::move(crvs));
        // 编码失败且不在保留态:沿用 loadedChunks_ 里那份 CRVS(与本卡之前同一行为)。
    }

    std::vector<std::uint8_t> blob;
    if (!scvb::state::encodeContainer(chunks, blob))
    {
        return;
    }
    if (liftCrvsPreserve)
    {
        crvsPreserved_ = false; // 解除后不再恢复
        preservedCrvsChunk_.clear();
        crvsAtRejectEncoded_.clear();
        // [SL-218 #307 复审] 横幅⑪ 那句「原数据会原样保留」从这一刻起不再成立 ⇒ 撤下。与保留态同一时机:
        // 容器编码成功、新表确实写出去之后(编码失败什么都没写出,原数据仍在,横幅照旧成立)。
        // 只在 CRVS 位是「rejected」时清:那正是保留态对应的那一支。CRVS 位是「missing」
        // (之后又载了一份只带 PRMS 的预设)时,那条横幅说的是那份预设,不归这里管。
        if ((stateNotRestoredMask_.load(std::memory_order_acquire) & scvb::output::kNotRestoredCrvsRejected) != 0)
            stateNotRestoredMask_.store(0, std::memory_order_release);
    }
    destData.append(blob.data(), blob.size());
}

namespace
{
// [SL-233] 测试注入的 sidecar 根目录(空 = 用默认位置)。只由 setSidecarBaseDirForTesting 写,
// 消息线程/单测线程;与 uidefaults 的 testDirRef 同款(那处的理由逐条适用)。
std::filesystem::path& sidecarTestBaseDirRef()
{
    static std::filesystem::path dir;
    return dir;
}
} // namespace

void ScvbOutputAudioProcessor::setSidecarBaseDirForTesting(const std::filesystem::path& dir)
{
    sidecarTestBaseDirRef() = dir;
}

std::filesystem::path ScvbOutputAudioProcessor::sidecarBaseDir()
{
    if (const std::filesystem::path& testDir = sidecarTestBaseDirRef(); !testDir.empty())
    {
        return testDir; // 仅测试注入;生产恒空
    }
    // 与 UiDefaultsStore 同根(STATE_SCHEMA §4.3):Windows = %APPDATA%\Synchain\SCVB(逐字不变);
    // macOS = ~/Library/Application Support/Synchain/SCVB。JUCE 的 userApplicationDataDirectory 在 mac 上
    // 是 ~/Library,要多拼一层 Application Support 才落到冻结文档写的位置,也才与 UiDefaultsStore 的
    // osxLibrarySubFolder 同根(B 线 M03)。
    // 注意这里**只接现行 appdata 机制** —— 存储位置的 UI 与策略归 T47([J84] 已裁),不在本卡。
    juce::File appData = juce::File::getSpecialLocation(juce::File::userApplicationDataDirectory);
#if JUCE_MAC
    appData = appData.getChildFile("Application Support");
#endif
    appData = appData.getChildFile("Synchain").getChildFile("SCVB");
    return std::filesystem::path(appData.getFullPathName().toStdString());
}

bool ScvbOutputAudioProcessor::tickOwnerLockRefresh(std::uint64_t nowMs)
{
    // [SL-233] STATE_SCHEMA §4.3:「owner.lock 每 10s 由消息线程刷新;判活 = pid 存在 ∧ 心跳 < 30s」。
    // 此前全仓没有任何周期刷新点 —— writeOwnerLock 只在保存工程与 CoW 两处被调,于是**开着工程
    // 不保存**的实例在上次保存 30s 后就被判死:后开的第二个实例读到死锁,不走 copy-on-write 而
    // 直接共享同一份 sidecar,正是 CoW 要防的那一幕(OutputProcessor 内那条「T40 遗留」注释说的就是它)。
    // 注意这**不是** IPC registry 那个 250ms 心跳(session_.heartbeat,共享内存里的活性位);
    // 两者同名不同物:一个证明「本实例还在跑」给同组插件看,一个证明「这份外部特征还有主」给别的进程看。
    if (!featuresSidecar_)
    {
        return false; // 特征没外置 → 没有 sidecar 可续租(契约里这条刷新只属 sidecar 模式)
    }
    if (featRefUnresolved_)
    {
        // 引用节解不开(文件缺失 / sha256 不符)时 featuresSidecar_ 同样是 true,但那份 sidecar
        // 我们**明确拒绝认下**;此时 sessionGuid_ 指向的锁不是我们的租约,续它等于认领一份
        // 自己都没验过的外部特征。与本文件两条删除路径「他人活锁不删 + 引用没解开过也不删」
        // 的两道闸同口径 —— 少一关就是缺口(PR #154 复审【建议】2)。
        return false;
    }
    // 首拍立刻刷一次(让「加载完工程 / 刚存完盘」马上续上租约),之后才按 10s 分频。
    // 不能靠 lastOwnerLockRefreshMs_ 初值 0 来表达「首拍就跑」:steadyNowMs() 是开机以来的
    // 毫秒数,宿主在开机 10s 内被拉起时 now-0 还不到一个周期,首刷会被推迟(PR #154 复审【建议】1)。
    if (ownerLockRefreshPrimed_ &&
        nowMs - lastOwnerLockRefreshMs_ < static_cast<std::uint64_t>(scvb::state::kOwnerLockRefreshIntervalMs))
    {
        return false;
    }
    ownerLockRefreshPrimed_ = true;
    lastOwnerLockRefreshMs_ = nowMs; // 无论刷不刷得成都推进,免得每拍都去敲一次磁盘

    // 文件 I/O 在消息线程(§8 只禁音频线程),而且是 0.1Hz × 一百来字节的小文件 ——
    // 与同持 lifecycleMutex_ 的 get/setStateInformation 动辄几 MB 的 sidecar 读写相比可以忽略;
    // 音频线程从不取这把锁(processBlock 只经 session_ 拿裸指针做原子读写)。
    scvb::state::SidecarStore store(sidecarBaseDir());
    return store.refreshOwnerLock(sessionGuid_.toStdString(), scvb::state::currentProcessIdentity(),
                                  scvb::state::epochMsNow());
}

void ScvbOutputAudioProcessor::writeFeaturesChunk(scvb::state::StateChunks& chunks)
{
    // 「原样带走」的两条路(高 codecVer / 引用解不开)都**显式把留底字节写回去**,而不是靠
    // 「chunks 是从 loadedChunks_ 拷来的,什么都不做就是原样回写」。那个前提会塌:
    // 载入一份只带 PRMS 的部分 blob(轨道/参数预设)时 loadedChunks_ 被整个换成 {PRMS},
    // 而那条路不走 readFeaturesChunk、两位不复位 —— 再保存时 chunks 里根本没有 FEAT 可"原样",
    // 那份不认识的字节 / sidecar 的 GUID+sha256 指针就永久消失了(#147 三轮复审)。
    const auto reinstatePreserved = [this, &chunks]() {
        if (!preservedFeatChunk_.empty())
        {
            chunks.set(scvb::state::kFourccFeat, preservedFeatChunk_);
        }
    };

    // [SL-485] FEAT 节的 sampleRate 写**采集**采样率,不写当前采样率(节布局不变,仍是一个字段)。
    // 写当前值的话:44.1k 采的特征在 48k 下存一次就被改标成 48k,重开时「采样率已变」这条硬失效
    // (04 §4.5)永久丢失,段表照旧静默漂移;未 prepare 就保存(sr=0)也会被改标成默认 48k。
    // 各轨采集率不一致(部分轨已在新采样率下重采)时,取通道号最小的那条「与当前不同」的轨 ——
    // 节里只有一个字段,宁可让已重采的轨重开后也亮 ⚠,也不让没重采的轨丢掉提示。代价:这样一份
    // 混合采样率工程**跨存盘撤不掉** ⚠,要把所有有覆盖的轨都在当前采样率下重采才行(逐轨记采样率
    // 要动 FEAT 布局 = 契约变更,不在本卡)。
    const double curSr = sampleRate_.load(std::memory_order_relaxed);
    std::uint32_t sr = curSr > 0.0 ? static_cast<std::uint32_t>(std::llround(curSr)) : scvb::state::kDefaultSampleRate;
    {
        const auto& fs = session_.frameStore();
        for (scvb::u32 ch = 1; ch <= fs.maxChannels(); ++ch)
        {
            const auto& frames = fs.channel(ch);
            if (frames.coverage().empty())
            {
                continue; // 空轨的采集采样率无意义
            }
            // 与当前不同就改写。未 prepare 时 curSr=0,任何真实采集率都与它不同 ⇒ 同一句自然取到
            // 第一条有覆盖轨的采集率,不另设分支(删除式验过:另设的分支判不出来)。
            if (std::llround(frames.sampleRate()) != std::llround(curSr))
            {
                sr = static_cast<std::uint32_t>(std::llround(frames.sampleRate()));
                break;
            }
        }
    }
    const auto data =
        scvb::state::snapshotFeatures(session_.frameStore(), sr, scvb::output::OutputSession::featHopMs());

    // 读到过更高 codecVer(或那一节根本解不出来):原样带走,绝不用空的去覆盖用户的真数据。
    //
    // 但这一判**必须排在 snapshot 之后**:排在前面的话,「开一份本构建读不出来的工程 → 泳道空
    // → 用户重新采集 → 保存」会把**用户刚采的新数据静默丢掉**,重开还是空 —— 那正是本卡要治的
    // 症状,只是换了个入口。取舍口径:用户本会话真的采出了东西,就以新数据为准(那份旧字节
    // 本构建反正也读不出来,而新数据是用户刚花时间做出来的);一个 hop 都没采,才原样带走。
    if (featCodecNewer_ && data.channels.empty())
    {
        reinstatePreserved();
        return;
    }

    if (data.channels.empty())
    {
        // 内存里没有特征。**但「没有」有两种,处置相反**:
        if (featRefUnresolved_)
        {
            // ① 工程本来有引用节,只是这次没读出来(sidecar 不在 / sha256 不符)。删掉 chunk
            //    等于把找回它的**唯一线索**也删了 —— 文件还在磁盘上,工程里却再没有指针。
            //    原样带走,用户把外部文件接回去(换机拷贝/恢复备份)就还能救。
            reinstatePreserved();
            return;
        }
        // ② 真的一轨都没采过 / 特征被清空:删掉 chunk。留着上一版会让重开时又把旧波形捞回来。
        // 上一次真转出过 sidecar 的话,顺手回收那个目录 —— 工程里的引用已经删了,再没人指向它,
        // 不删就是一份永远不会被读到的磁盘垃圾。两道闸与「收回内嵌」那条同口径:
        // 他人活锁不删;引用没解开过(那份根本不是我们认下的)也不删。
        // [SL-233] 判活窗口已经站得住了:owner.lock 的 10s 周期刷新(STATE_SCHEMA §4.3)由
        //   tickOwnerLockRefresh 在 25Hz tick 上实装,他人实例只要还开着工程,锁就一直是活的 ——
        //   此前它在对方**上次保存** 30s 后就被判死,于是这里会把别人正用着的目录删掉。
        //   「宁可少删」的取向不变(孤儿目录只是可恢复的泄漏,remove_all 却不可逆),但现在
        //   少删的只剩真正的死锁场景。
        // !featRefUnresolved_ 在这里是**恒真式防御**:上面那个 if 已经把置位的情形 return 掉了。
        // 留着是因为这两道闸的语义是「删之前要过的两关」,少一关就是缺口,不该靠上文的控制流来兜。
        if (featuresSidecar_ && !featRefUnresolved_)
        {
            scvb::state::SidecarStore store(sidecarBaseDir());
            const auto self = scvb::state::currentProcessIdentity();
            scvb::state::OwnerLock lock;
            const bool heldByOther = store.readOwnerLock(sessionGuid_.toStdString(), lock) &&
                                     scvb::state::isOwnerLockAlive(lock, scvb::state::epochMsNow()) &&
                                     !(lock.pid == self.pid && lock.processStartEpochMs == self.processStartEpochMs);
            if (!heldByOther)
            {
                store.remove(sessionGuid_.toStdString());
            }
        }
        chunks.remove(scvb::state::kFourccFeat);
        featuresSidecar_ = false;
        featureBytes_ = 0;
        preservedFeatChunk_.clear();
        return;
    }

    const auto gz = scvb::state::encodeFeatures(data);
    if (gz.empty())
    {
        return; // 编码失败:保留上一版 chunk,不写半份(04 §5.3 宁可旧数据也不写坏数据)
    }

    // 装 FEAT chunk 的**唯一出口**。写进去的是我们自己刚编出来的真数据,所以这一节从此不再是
    // 「解不开的引用」—— featRefUnresolved_ 必须跟着清掉,且必须清在**每一条**装 chunk 的路径上。
    // 写成 lambda 而不是在四处各写一遍:漏掉任意一条,那一位就会带着 true 活到下一次保存,
    // 于是「特征已清空」被误判成「引用解不开」,真数据 chunk 被当成唯一线索保住,
    // 上一轮刚修掉的幽灵波形原路绕回来(#147 复审【重要】①)。
    const auto installFeat = [this, &chunks](const std::vector<std::uint8_t>& payload, bool sidecar,
                                             std::int64_t bytes) {
        chunks.set(scvb::state::kFourccFeat, payload);
        featuresSidecar_ = sidecar;
        featureBytes_ = bytes;
        featRefUnresolved_ = false;
        featCodecNewer_ = false;
        // 留底也一并松手:这一节已经被我们自己的真数据换掉了,再留着既无意义,
        // 又白占一份内存。
        // [SL-395] 这里原先写的是「最大 8MB 的副本」—— 那个 8MB 上界原本靠「>8MB 转 sidecar」
        // **间接**保证;开关关掉之后**内嵌 FEAT 块没有上界**(长素材 × 多轨的 state 会变大),
        // 这是本卡有意接受的代价。
        preservedFeatChunk_.clear();
    };

    // ADR-007 阈值 + 04 §5.3 回滞:>8MB 转 sidecar,已转出且 <6MB 收回内嵌。
    if (!scvb::state::SidecarStore::shouldUseSidecar(static_cast<std::uint64_t>(gz.size()), featuresSidecar_))
    {
        const bool wasSidecar = featuresSidecar_;
        const bool refWasUnresolved = featRefUnresolved_;
        installFeat(gz, /*sidecar=*/false, static_cast<std::int64_t>(gz.size()));
        if (wasSidecar)
        {
            // 收回内嵌:删掉外部副本,防「工程里一份、sidecar 里另一份」双源分叉(04 §5.3)。
            // 两道闸,少一道都会删掉不该删的:
            //   ① 他人活锁 —— 删比覆盖更彻底,别人正开着同一份 sidecar 时直接 remove 会把它的
            //      特征连根拔掉(写路径已有 CoW,删路径不能是个缺口);
            //   ② 引用没解开过 —— 那份 sidecar 我们**根本没认下来**(文件缺失 / sha256 不符)。
            //      读侧刚说完「这不是我的、不拿别人的冒充」,删侧就把整个目录 remove_all 掉,
            //      等于对一份我们判定为「别人的」数据执行了最彻底的破坏(#147 复审【重要】②)。
            if (!refWasUnresolved)
            {
                scvb::state::SidecarStore store(sidecarBaseDir());
                const auto self = scvb::state::currentProcessIdentity();
                scvb::state::OwnerLock lock;
                const bool heldByOther =
                    store.readOwnerLock(sessionGuid_.toStdString(), lock) &&
                    scvb::state::isOwnerLockAlive(lock, scvb::state::epochMsNow()) &&
                    !(lock.pid == self.pid && lock.processStartEpochMs == self.processStartEpochMs);
                if (!heldByOther)
                {
                    store.remove(sessionGuid_.toStdString());
                }
            }
        }
        return;
    }

    scvb::state::SidecarStore store(sidecarBaseDir());
    const auto self = scvb::state::currentProcessIdentity();
    std::string guid = sessionGuid_.toStdString();

    // 04 §5.6:写之前先判他人活锁 —— 同一份 sidecar 被另一个活着的实例占着(用户「另存为」出
    // 两个工程共用一个 GUID)就 copy-on-write 换新 GUID,绝不覆盖别人的特征。
    std::string newGuid;
    if (store.copyOnWriteIfNeeded(guid, self, scvb::state::epochMsNow(), newGuid))
    {
        guid = newGuid;
        sessionGuid_ = juce::String(newGuid); // 新 GUID 必须随本次保存一起落 PRMS,否则下次找不回来
    }

    if (!store.write(guid, gz.data(), gz.size(), static_cast<std::uint32_t>(data.channels.size()),
                     scvb::state::kFeatCodecVer, self))
    {
        // 写外部文件失败(磁盘满/无权限):退回内嵌,别把特征丢了。工程会大一点,但数据在。
        installFeat(gz, /*sidecar=*/false, static_cast<std::int64_t>(gz.size()));
        DBG("SCVB Output: sidecar write failed; falling back to embedded FEAT");
        return;
    }

    scvb::state::SidecarRef ref;
    ref.sessionGuid = guid;
    ref.sha256 = scvb::state::sha256(gz.data(), gz.size());
    ref.sidecarBytes = static_cast<std::uint64_t>(gz.size());
    const auto refSection =
        scvb::state::encodeReference(ref, data.sampleRate, data.hopMs, static_cast<std::uint8_t>(data.channels.size()));
    if (refSection.empty())
    {
        // 引用节编不出来(guid 非法)→ 内嵌兜底。
        installFeat(gz, /*sidecar=*/false, static_cast<std::int64_t>(gz.size()));
        return;
    }
    // 报**特征**字节数,不是引用节那一百来字节 —— 设置页存储行要的是「这份特征多大」。
    installFeat(refSection, /*sidecar=*/true, static_cast<std::int64_t>(gz.size()));
}

// [SL-524][J122] 进入「CRVS 原样留底」态:记下没被采用的原始字节 + 此刻 live 表的编码(保存时拿它判
// 「用户改过没有」,判据与理由见 crvsPreserved_ 的声明处)。调用方持 lifecycleMutex_。
// 两个调用点:CRVS 在但 decodeCrvs 不收(排在版本名兜底之后,否则兜底本身会被当成「用户改过」);
// [SL-219] CFGS 缺失 / 解不开、在读 CRVS 之前就早退(那两支不做版本名兜底)。
void ScvbOutputAudioProcessor::holdRejectedCrvs(std::vector<std::uint8_t> raw)
{
    crvsPreserved_ = true;
    preservedCrvsChunk_ = std::move(raw);
    crvsAtRejectEncoded_.clear();
    // 编码失败 = 留空。encodeCrvs 是确定性的:同一张表此刻编不出、之后也编不出(保存时走
    // `!crvsEncoded` 那一支,照样写原字节);之后能编出来,说明表已经变了,判「改过」正是本意。
    (void)scvb::state::encodeCrvs(crvsData_, crvsAtRejectEncoded_);
}

void ScvbOutputAudioProcessor::readFeaturesChunk(const scvb::state::StateChunks& chunks)
{
    // 调用前提:**只在加载一份完整工程时调**(正常路径 = 函数最后一步;CFGS 损坏路径 = 那处
    // 早退前补的一次)。只带 PRMS 的部分 blob 不得调它 —— 那种 blob 没有「本工程的特征」这一说,
    // 动 FrameStore 就是把「没有信息」当成了「删除全部」(SL-217/#126 的纪律)。
    featCodecNewer_ = false;
    featuresSidecar_ = false;
    featRefUnresolved_ = false;
    featureBytes_ = 0;
    preservedFeatChunk_.clear();

    const scvb::state::Chunk* feat = chunks.find(scvb::state::kFourccFeat);
    if (feat == nullptr)
    {
        // 走到这里的一定是**带完整 CFGS 的整份工程**(部分 blob 在调用点之前就早退了,见调用处
        // 行注②)。这样的工程没有 FEAT = 它真的没存过特征,该清 —— 不清就会把上一个工程的
        // 波形留下来冒充本工程的。
        session_.frameStore().reset();
        return;
    }

    // 「这一节我读不出来」的**唯一收尾口**。六条路径(高 codecVer / 解码失败 / sidecar 缺失 /
    // sha256 不符 / 内层不自洽 / 内层高 codecVer / hop 时基不符)全走它,一件事都漏不掉:
    //   留底 → 置位 → 如实报字节数 → 清空 FrameStore。
    // 收成一个口而不是各写一遍,理由与写侧的 installFeat 逐字相同:上一轮我在五处各补了一遍
    // 留底,**第六处(sidecar 内层高 codecVer)就漏了** —— 于是刚修好的「原样带走」从内层原样
    // 复发(#147 四轮复审)。同一个教训吃两次就够了。
    //
    // newerCodec = true 表示「不是坏,是太新」:两者对用户的意思不同(一个该提示升级,一个是
    // 数据损坏),但对保存路径的要求完全一样 —— **原封不动带走,绝不用空的去覆盖**。
    const auto preserveAndBail = [this, feat](bool newerCodec) {
        preservedFeatChunk_ = feat->payload;
        // 存储行仍报这一节的真实大小 —— 解不开不等于它不占地方,报 0 会让一份 5MB 的工程
        // 显示「内嵌于工程 0.0 MB」。
        featureBytes_ = static_cast<std::int64_t>(feat->payload.size());
        if (newerCodec)
        {
            featCodecNewer_ = true;
        }
        else
        {
            featRefUnresolved_ = true;
        }
        session_.frameStore().reset();
    };

    const auto decoded = scvb::state::decodeFeatures(feat->payload.data(), feat->payload.size());
    if (decoded.codecVerNewer)
    {
        // 高版本特征:按空处理(画不出来总比画错强),但原样带走原始字节。
        preserveAndBail(/*newerCodec=*/true);
        DBG("SCVB Output: FEAT codecVer newer than build; features shown empty, bytes preserved verbatim");
        return;
    }
    if (!decoded.ok)
    {
        // 损坏:拒解,不半填充(§7.3)。**也留底** —— 与其余五条对称。
        // 「解码失败」未必等于「用户的数据真的坏了」,也可能是本构建解码器的 bug;把它删掉,
        // 一个未来修好的构建就再也没得读了。用户重新采集时 installFeat 会自然覆盖掉这一节,
        // 不会永远赖着。
        preserveAndBail(/*newerCodec=*/false);
        return;
    }

    if (decoded.embedded)
    {
        if (!featureHopMatchesBuild(decoded.features.hopMs))
        {
            preserveAndBail(/*newerCodec=*/false);
            return;
        }
        scvb::state::restoreFeatures(decoded.features, session_.frameStore());
        featureBytes_ = static_cast<std::int64_t>(feat->payload.size());
        return;
    }

    // 引用节:按**引用节里记的** GUID 找外部文件(不是 PRMS 那个)。形状校验在 decodeFeatures
    // 里已经做过(非 dashed UUID 直接拒解),这里拿到的一定能安全拼路径。
    featuresSidecar_ = true;
    featureBytes_ = static_cast<std::int64_t>(decoded.ref.sidecarBytes);

    std::vector<std::uint8_t> gz;
    if (!scvb::state::SidecarStore(sidecarBaseDir()).read(decoded.ref.sessionGuid, gz))
    {
        // 外部文件不在(换机 / 被清理 / 还没同步过来):波形为空。置 featRefUnresolved_ 让
        // 保存侧**原样保留这一节** —— 否则下次保存会把 GUID+sha256 一并删掉,文件还在磁盘上
        // 却再也找不回来。
        preserveAndBail(/*newerCodec=*/false);
        DBG("SCVB Output: sidecar missing for session " << decoded.ref.sessionGuid);
        return;
    }
    if (scvb::state::sha256(gz.data(), gz.size()) != decoded.ref.sha256)
    {
        preserveAndBail(/*newerCodec=*/false); // 不认它,但也不销毁指针
        DBG("SCVB Output: sidecar sha256 mismatch; refusing to load");
        return; // 内容与工程记录的不符:拒载,不拿别的工程的特征冒充本工程的
    }

    // 校验都过了、确实认下了这份 sidecar,**才**把 sessionGuid_ 对齐到引用节的 GUID。
    // 理由:保存侧收回内嵌时 remove(sessionGuid_),两者对不上就删不掉旧 sidecar、留孤儿目录
    // (工程经 CoW 换过 GUID 时就会不一致)。但这一步必须排在验证之后 —— 排在前面的话,
    // 任何带引用节的 FEAT(哪怕文件不存在、哪怕 sha 不符)都能顶掉 sessionGuid_ 并随 PRMS
    // 落盘、改掉桥面 §1.1 的 session_guid,而那份 sidecar 我们压根没认下来
    // (#147 复审【建议】④)。
    if (sessionGuid_.toStdString() != decoded.ref.sessionGuid)
    {
        sessionGuid_ = juce::String(decoded.ref.sessionGuid);
    }
    const auto inner = scvb::state::decodeFeatures(gz.data(), gz.size());
    if (inner.codecVerNewer)
    {
        preserveAndBail(/*newerCodec=*/true); // ← 上一轮漏掉的第六条路
        return;
    }
    if (!inner.ok || !inner.embedded)
    {
        preserveAndBail(/*newerCodec=*/false);
        return; // sidecar 里又是一层引用 = 数据不自洽,拒载
    }
    if (!featureHopMatchesBuild(inner.features.hopMs))
    {
        preserveAndBail(/*newerCodec=*/false);
        return;
    }
    scvb::state::restoreFeatures(inner.features, session_.frameStore());

    // [SL-233] 到这一步「本实例已经认下这份 sidecar」才第一次成立(sha256 过、内层解得开、
    // hop 时基对得上、特征已进 FrameStore)。此时把无主的 owner.lock 认领下来 —— 否则
    // tickOwnerLockRefresh 的所有权前提永远不成立:**只有写过 sidecar 的实例才持锁**,而
    // 「打开一份上次会话存的工程、本会话还没保存」正是最常见的一幕,盘上躺着的是上一会话
    // 留下的死锁,谁都不持有它。后开的第二份副本读到死锁 → 不 copy-on-write 而直接共享同一份
    // sidecar,两边重采集互相覆盖 —— 正是本卡要根治的场景(PR #154 复审【重要】1)。
    // claimOwnerLockIfUnheld 只在「锁不存在 / 已判死 / 本来就归自己」时写盘,**活锁归他人时
    // 一律不动** —— 那把锁是 CoW 唯一的判据,抢过来比不刷新更糟。
    scvb::state::SidecarStore(sidecarBaseDir())
        .claimOwnerLockIfUnheld(sessionGuid_.toStdString(), scvb::state::currentProcessIdentity(),
                                scvb::state::epochMsNow());
}

bool ScvbOutputAudioProcessor::featureHopMatchesBuild(std::uint32_t hopMs)
{
    // hop 时长是 feat 段的几何常量(当前冻结在 10ms),coverage 的 hop 序号全按它换算。
    // 真读到别的值就说明这份特征来自另一套时基 —— 照本构建的 hop 去还原会把整条时间轴拉错位,
    // 画出来的波形对不上音频。宁可空着。当前恒等,属为将来放开 hop 时预留的闸。
    if (hopMs == scvb::output::OutputSession::featHopMs())
    {
        return true;
    }
    DBG("SCVB Output: FEAT hopMs " << static_cast<int>(hopMs) << " != build "
                                   << static_cast<int>(scvb::output::OutputSession::featHopMs())
                                   << "; refusing to restore features");
    return false;
}

bool ScvbOutputAudioProcessor::featureSampleRateStale(int channel) const
{
    const juce::ScopedLock lock(lifecycleMutex_); // FrameStore 由 setState / [M] tick 在同一把锁下改写
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    if (sr <= 0.0)
    {
        return false; // 未 prepare:没有「当前采样率」可比,prepare 之后再判
    }
    const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(channel));
    if (frames.coverage().empty())
    {
        return false; // 没有数据就没有「过期」:空轨的采集采样率无意义
    }
    // 采集采样率的两个来源:加载时取 FEAT 节记录的 sampleRate(restoreFeatures 逐轨写入);
    // 运行期该轨原本为空、第一次落账时记成当前值(OutputSession::pullFeatures)。按整数 Hz 比。
    return std::llround(frames.sampleRate()) != std::llround(sr);
}

bool ScvbOutputAudioProcessor::captureStale(int channel) const
{
    return session_.channelStale(static_cast<scvb::u32>(channel)) || featureSampleRateStale(channel);
}

bool ScvbOutputAudioProcessor::featuresInSidecar() const
{
    const juce::ScopedLock lock(lifecycleMutex_);
    return featuresSidecar_;
}

std::int64_t ScvbOutputAudioProcessor::featureBytes() const
{
    const juce::ScopedLock lock(lifecycleMutex_);
    // 内嵌 = FEAT chunk 大小;转出 = sidecar 文件大小(**不是**引用节那一百来字节)。
    // 只在 load/save 时更新,所以「本会话新采集但尚未存盘」恒为 0 —— 与工程文件里的实际
    // 字节数一致,不是「内存里有多少」。
    return featureBytes_;
}

void ScvbOutputAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    if (data == nullptr || sizeInBytes <= 0)
    {
        return;
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    const std::size_t size = static_cast<std::size_t>(sizeInBytes);

    // PR#53 R1:经 loadState 做 abi 判读 + 迁移(高 abi 拒载、低 abi 走迁移链;未知 chunk 原样保留)。
    scvb::state::StateChunks chunks;
    const scvb::state::StateLoadResult res = scvb::state::loadState(bytes, size, chunks);

    const juce::ScopedLock lock(lifecycleMutex_);

    // 冻结契约(CLAUDE.md §7.3 / STATE_SCHEMA):读到高版本 abi → 拒载并提示升级,绝不静默降级;
    // 同时保留原字节供 getStateInformation 原样回写(Input PR#51 红旗#1/重要#2 同款)。
    if (res.status == scvb::state::StateLoadStatus::RejectedNewer)
    {
        scvb::state::StateHeader hdr;
        stateAbiMismatch_ = true;
        stateAbiSeen_ = scvb::state::parseHeader(bytes, size, hdr) ? hdr.abi : 0u;
        preservedStateBlob_.assign(bytes, bytes + size);
        // [SL-218 #307 复审] 上一份工程留下的横幅⑪ 撤掉:此后保存写回的是这份更高 abi 的原始 blob,
        // 上一份工程的 CRVS 留底不会再写出去,⑪ 说的已不是当前工程(这一支由横幅④ 提示)。
        // 容器损坏那一支不清:什么都没载入,上一份工程仍是当前工程,保存照旧写它的留底。
        stateNotRestoredMask_.store(0, std::memory_order_release);
        DBG("SCVB Output: state abi " << stateAbiSeen_ << " > current " << scvb::state::kCurrentAbi
                                      << "; refusing load (upgrade required)");
        return;
    }
    if (res.status != scvb::state::StateLoadStatus::Ok && res.status != scvb::state::StateLoadStatus::Migrated)
    {
        return; // Corrupt:不可信字节,拒载(不崩溃、不半填充)
    }

    // [SL-490/SL-491 复审] 真要载入了 ⇒ 在途分析的结果整份作废。载入的是另一份工程 / 预设,
    // 那一趟是按旧工程算的:不作废的话,段表会落进新工程的活动版本,clearManual 的清冻结位
    // (落地时才做)会打到新工程的冻结参数上。
    // **只 bump 代号,不调 cancelAnalysis()**:JUCE 不保证本函数在消息线程,而 cancelAnalysis
    // 要动 analysisJob_ / retiredJobs_(只准消息线程)。代号是原子量,handleAsyncUpdate 在
    // 同一把 lifecycleMutex_ 下比对它(见那里),于是「比对通过 → 等锁 → 本函数载入完 → 落地」
    // 这条交错也被挡住。
    // ⚠ 代价(与 cancelAnalysis 之后**不同形**):这里没有 signal 作业线程,它会跑完整条
    // pipeline,结果被那道门丢掉;旧工程那份特征快照(作业按值持有)与这条线程一直活到
    // 跑完、作业对象留到下一次 startAnalysis 退休或析构时才回收。
    // 收掉这笔代价转 SL-525。
    // 运行态一并清掉:结果既然作废,不清的话 UI 会一直停在「分析中」、版本 chip 一直灰着。
    // 放在两道拒载 return 之后:被拒的载入什么都没改,不该连带取消分析。
    analysisGeneration_.fetch_add(1, std::memory_order_acq_rel);
    runtime_.analysisRunning = false;
    runtime_.analysisProgress.store(0.0f, std::memory_order_relaxed);
    analysisRunning_.store(false, std::memory_order_release);
    // [SL-531] 同理丢弃已排未到点的松手档重分段防抖:它到点时读的是载入后的 runtime_ 与段表,
    // 会按那一刻的参数把刚载入的工程重分段一遍,作为载入后的第一条撤销步入栈。与上面同样放在
    // 两道拒载 return 之后。只写两个成员、不碰作业对象,所以不受「本函数不保证在消息线程」的
    // 限制(读写它们的各处都持这把 lifecycleMutex_)。
    discardPendingResegment();

    stateAbiMismatch_ = false;
    preservedStateBlob_.clear();
    loadedChunks_ = chunks; // 保真 FEAT/CRVS/未知 fourcc 供 save 原样回写(T19 未知 fourcc 回写纪律)

    // [J75] T43 / #96:ui.master_chart_mode 是独立 UICF chunk,读侧必须与 CFGS 解耦 —— 放在 CFGS
    // 的早退点(cfg==nullptr / decodeOutputState 失败)之前。否则 CFGS 缺失/损坏时 masterChartMode_
    // 会停在上一个工程的值,下次保存写陈旧值。
    std::uint32_t chartMode = scvb::state::kMasterChartModeDistribution;
    if (const scvb::state::Chunk* uicf = chunks.find(scvb::state::kFourccUiConfig); uicf != nullptr)
    {
        (void)scvb::state::decodeUiConfig(uicf->payload.data(), uicf->payload.size(), chartMode);
    }
    masterChartMode_ = (chartMode == scvb::state::kMasterChartModeTrajectory) ? juce::String("trajectory")
                                                                              : juce::String("distribution");

    // [J150] channels[].auto_label 随 PRMS 走、却要跟 CFGS 里的 label 一起落地(下面 channels 那段):
    // 先在这里读出来。缺席(本功能之前的工程)/ 畸形 ⇒ 全空 ⇒ 非空 label 一律视为用户命名。
    std::array<juce::String, scvb::engine::kNumTracks> loadedAutoLabels;

    // 载入覆盖了撤销步所写的面 ⇒ 整栈清空。两个调用点:PRMS 读回处(下面)与函数末尾(CFGS / CRVS);
    // 为什么清、按什么判见末尾那段注释。
    const auto clearUndoForLoad = [this] {
        authority_.undoManager().clearUndoHistory();
        resetUndoTracking();
        uiGestures_.clear(); // 载入前开的 gesture 起点属于旧工程,收尾时不许按它压步
    };

    // PRMS:123 参数(宿主自动化面)。
    if (const scvb::state::Chunk* prms = chunks.find(scvb::state::kFourccPrms); prms != nullptr)
    {
        std::unique_ptr<juce::XmlElement> xml(
            getXmlFromBinary(prms->payload.data(), static_cast<int>(prms->payload.size())));
        if (xml != nullptr)
        {
            const juce::ValueTree loaded = juce::ValueTree::fromXml(*xml);
            // 首启已读位与参数同在 PRMS(见 OutputUiState.h);属性缺失 = 老工程 ⇒ 这几位 false,
            // 用户会再走一遍首启,之后即落盘不再重放。
            const auto flags = scvb::output::readUiFlags(loaded);
            runtime_.guideSeen.store(flags.guideSeen, std::memory_order_relaxed);
            runtime_.tourSeen.store(flags.tourSeen, std::memory_order_relaxed);
            runtime_.langChosen.store(flags.langChosen, std::memory_order_relaxed);
            // [J148] ui.active_tab:PRMS 解得开时,属性缺失(本版之前存的工程)或非四值 ⇒ Tab1,**照样写回**,
            // 不做「属性缺失就保留现值」—— 那样上一个工程停在哪个 tab,载入这份就还停在哪(#96 陈旧值同族)。
            // 范围只到这一层:PRMS 整节缺失 / XML 解不开时根本进不来,tab 与同节的 123 个参数、上面三个
            // 首启位一起保持现值(「没有信息」不读成「回默认」,与 SL-226 同口径)。本插件存的工程恒带 PRMS。
            // 编辑器开着时,下一帧 scvb.state 带着新值到页面,页面按 §1.31 切过去。
            runtime_.activeTab.store(scvb::output::readActiveTab(loaded), std::memory_order_relaxed);
            // [SL-215] 工程里存过合法 GUID 就沿用它 —— 这是「同一工程反复开,sidecar 指向同一份
            // 特征」的全部依据。缺失(老工程)或形状非法(不可信字节)时保留构造期生成的那一个,
            // 绝不把畸形串带进文件名;下次保存即把这个新的写回去。
            if (const juce::String loadedGuid = scvb::output::readSessionGuid(loaded); loadedGuid.isNotEmpty())
            {
                sessionGuid_ = loadedGuid;
            }
            loadedAutoLabels = scvb::output::readAutoLabels(loaded); // [J150]
            {
                // [SL-545 / J143b] 载入工程 / 预设恢复出来的 lead_select 是插件自己写的,不是宿主自动化。
                const scvb::analysis::LeadWriteOrigin::ScopedPluginWrite leadScope(leadOrigin_, /*active=*/true);
                apvts.replaceState(loaded);
            }
            handles_ = scvb::params::collectParamHandles(apvts);
            // [SL-536] 参数刚被覆盖 ⇒ 就地清栈,不等末尾那处:下面 CFGS 缺失 / 解不开的两处早退走不到
            // 末尾,而只带 PRMS 的轨道 / 参数预设走的正是缺失那一支(#311 复审【重要】)。栈里的
            // `ParamWriteAction` 写的正是这些参数,留着它,Ctrl+Z 会把预设里的值撤回载入前。
            // 代价:同一条栈里的段表 / 配置步一并清掉(JUCE UndoManager 不能按类筛),与载入整份工程同口径。
            clearUndoForLoad();
        }
    }

    // [SL-219②][SL-218] CFGS 缺失 / 解不开的两处早退**在读 CRVS 之前**:段表同样没恢复,诊断位
    // 必须在这里也置上 —— 此前只在下面 CRVS 那一段赋值,而最常见的触发(轨道 / 参数预设只带
    // PRMS,没有 CFGS)走的正是这里,诊断位停在上一次载入的值上。
    // blob 里若带着 CRVS,它在这两支里**没被采用**:按 [SL-524][J122] 同一条口径原样留底
    // (不留的话保存时拿 live 表覆盖它,横幅那句「原数据会原样保留」就是假话)。不带 CRVS 的
    // (预设)不动保留态,与 [SL-217]「缺 chunk 不等于删除」同口径。
    const auto markEarlyReturn = [this, &chunks](std::uint8_t cfgsBit) {
        const scvb::state::Chunk* skipped = chunks.find(scvb::state::kFourccCrvs);
        if (skipped != nullptr)
        {
            holdRejectedCrvs(skipped->payload);
        }
        stateNotRestoredMask_.store(
            static_cast<std::uint8_t>(cfgsBit | (skipped != nullptr ? scvb::output::kNotRestoredCrvsRejected
                                                                    : scvb::output::kNotRestoredCrvsMissing)),
            std::memory_order_release);
    };

    const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);

    // [SL-216] LEAD(lead_select 时间线记录)。落点与 FEAT 同一条取舍:有 CFGS = 这是一份完整工程
    // (CFGS 解码失败也算 —— 与上面 readFeaturesChunk 在损坏分支里照样调用同理),记录整份换成本工程的;
    // 只带 PRMS 的轨道 / 参数预设(cfg == nullptr)不动它 —— 载一个预设不该抹掉这首歌的主唱记录。
    // 音频线程队列里还没排干的块是**上一份工程**那次播放记下的,先丢掉。
    if (cfg != nullptr)
    {
        (void)leadRecorder_.discard();
        leadTimeline_.clear();
        leadChunkNewer_ = false;
        preservedLeadChunk_.clear();
        if (const scvb::state::Chunk* lead = chunks.find(scvb::state::kFourccLead); lead != nullptr)
        {
            std::vector<scvb::analysis::LeadRun> runs;
            const auto st = scvb::analysis::decodeLeadChunk(lead->payload.data(), lead->payload.size(), runs);
            if (st == scvb::analysis::LeadDecodeStatus::Ok)
            {
                leadTimeline_.assign(runs);
            }
            else if (st == scvb::analysis::LeadDecodeStatus::NewerMinor)
            {
                // 新版本写的记录:本构建不解、按「没有记录」分析,保存时原样带走。
                leadChunkNewer_ = true;
                preservedLeadChunk_ = lead->payload;
            }
            else
            {
                // 坏块:按「没有记录」处理(分析整窗取点分析那一刻的 lead_select,[SL-545 / J143b];
                // 播放期覆盖层照常),下次保存以
                // 内存里的记录为准。它是可以重新播一遍补回来的派生数据,不值得为它整份拒载工程。
                DBG("SCVB Output: LEAD chunk malformed, ignored");
            }
        }
    }

    if (cfg == nullptr)
    {
        markEarlyReturn(scvb::output::kNotRestoredCfgsMissing);
        return;
    }
    scvb::state::OutputState s;
    scvb::state::OutputDecodeReport report;
    if (!scvb::state::decodeOutputState(cfg->payload.data(), cfg->payload.size(), s, &report))
    {
        markEarlyReturn(scvb::output::kNotRestoredCfgsRejected);
        // [SL-226] 配置节损坏 ≠ 部分 blob。这是一份**完整工程**,只是 CFGS 坏了 —— 特征仍必须
        // 按本工程的 FEAT 处理,不能让上一个工程的波形留在 FrameStore 里冒充本工程的:
        // loadedChunks_ 上面已经换成本工程的了,不处理的话**下次保存会把上一个工程的特征
        // 写进这个工程**(#147 复审【重要】③)。
        // 这里调它不违反「必须在 changeGroup 之后」那条约束 —— 损坏路径根本走不到 group 绑定。
        readFeaturesChunk(chunks);
        return; // 范围校验失败 → 拒载(CLAUDE.md §7.3)
    }
    preservedCfgsTail_ = std::move(s.unknownTail); // 未来小版本追加字段保留,getStateInformation 原样回写

    groupId_ = static_cast<int>(s.groupId);
    // [J91] 采集态**不随工程恢复**:`CFGS` 里那一位一律忽略,恒回到关。
    // 写侧已恒写 0(见 getStateInformation),这里再挡一道是为了**老工程** —— v5.6 期间存下的
    // 工程里那一位可能是 1,只有读侧也忽略,那批工程才真的自愈。
    // 要采集就再点一次 §1.2 setCaptureEnabled。
    captureEnabled_ = false;
    outputEnabled_ = s.outputEnabled != 0;
    // [加载守卫] 04 §5.3:恢复出 output_enabled=ON ⇒ 待确认,确认前打印器止于 ARMED(见 timerCallback
    // 三态求值)。恢复 OFF ⇒ 清掉(上一个工程残留的待确认不该带进这个工程)。
    // 此前这一位**没有任何写 true 的地方**:横幅⑦与确认钮都在,引擎却照常进 PRINT,
    // 重开工程一按播放就把 DAW 车道(常留在 Latch)上已录的自动化覆盖掉。
    runtime_.printGuard.store(outputEnabled_ ? scvb::output::PrintGuardReason::Restore
                                             : scvb::output::PrintGuardReason::None,
                              std::memory_order_release);
    versionActive_ = static_cast<int>(s.versionActive);
    // [SL-234] 加载期同样夹取:STATE_SCHEMA §三 明写 `ui.scale` 在 CFGS 解码器里「不作范围校验
    // (原样透出,**由上层处理**)」—— 上层就是这里;工程文件是不可信字节(CLAUDE.md §7 铁律 3),
    // 此前直接赋值 —— 手改过 / 被别的工具写坏的工程能把窗口尺寸拉成 0 或几万像素,
    // 而桥面那道 jlimit 只拦得住 UI 发来的值,拦不住加载路径。夹取函数与桥面同一个。
    uiScale_ = scvb::bridge::clampUiScalePercent(s.uiScale);
    uiLanguage_ = juce::String::fromUTF8(s.uiLanguage.c_str(), static_cast<int>(s.uiLanguage.size()));
    uiLanguagePinned_ = true; // 工程存过的语言恒优先,之后不再跟随全局默认
    // [J69/U24] analysis 配置落盘(T35 #62 评审遗留):未知枚举序号已由 codec 回落默认并计数。
    runtime_.loudnessMode = juce::String::fromUTF8(s.loudnessMode.c_str(), static_cast<int>(s.loudnessMode.size()));
    runtime_.centerSlotPolicy =
        juce::String::fromUTF8(s.centerSlotPolicy.c_str(), static_cast<int>(s.centerSlotPolicy.size()));
    // [SL-279] applied.*:codec 已按两级长度回退处理(abi=2 的旧工程取当前值而非默认值)。
    runtime_.appliedLoudnessMode =
        juce::String::fromUTF8(s.appliedLoudnessMode.c_str(), static_cast<int>(s.appliedLoudnessMode.size()));
    runtime_.appliedCenterSlotPolicy =
        juce::String::fromUTF8(s.appliedCenterSlotPolicy.c_str(), static_cast<int>(s.appliedCenterSlotPolicy.size()));
    // [SL-411] segmentation 三项:codec 已做值域校验(在席且越界 → 回落默认并计数;缺席的 abi≤3
    // 旧工程 → 规格默认且不计),所以这里**不再叠第二道夹取** —— decode 的出口只有「规格内」与
    // 「规格默认」两种,再来一次 jlimit 是永不开火的守卫(那种守卫比没有更坏:它看着像在防什么)。
    // [SL-411 R3] 上面 report 的三个计数器**只**在这里落成 `DBG` 行 —— 而 JUCE 的 `DBG` 在 Release
    // 构建里是**空语句**:发行版用户零信号,只有 Debug/Debugger 下看得见。今天这条路只有损坏的工程
    // 走得到(更高 abi 在容器层就 `RejectedNewer` 了,只有手改过的值才可能越界),所以不是当场可见的
    // 缺陷;但**别把这句读成「用户会被通知到」**:值越界回落至今没有 UI 警告通路。[SL-412] 接上的是
    // 另一件事 —— 更高 abi 工程被拒载时的 `scvb.error{newerState}` 横幅 —— 不覆盖这里的越界回落。
    runtime_.segmentationMode =
        juce::String::fromUTF8(s.segmentationMode.c_str(), static_cast<int>(s.segmentationMode.size()));
    runtime_.segmentationSensitivity = s.segmentationSensitivity;
    runtime_.segmentationMinSegmentMs = static_cast<int>(s.segmentationMinSegmentMs);
    // [SL-416] vad 五字段 + transition_ramp_ms:同一条纪律 —— codec 已做值域校验(**在席且越界**
    // → 回落该字段默认并计数;缺席的 abi≤4 旧工程 → 规格默认且不计),所以这里**不再叠第二道夹取**:
    // decode 的出口只有「规格内」与「规格默认」两种,再来一次 jlimit 是永不开火的守卫。
    runtime_.vadThresholdDb = s.vadThresholdDb;
    runtime_.vadHysteresisDb = s.vadHysteresisDb;
    runtime_.vadHangoverMs = static_cast<int>(s.vadHangoverMs);
    runtime_.vadPaddingPreMs = static_cast<int>(s.vadPaddingPreMs);
    runtime_.vadPaddingPostMs = static_cast<int>(s.vadPaddingPostMs);
    runtime_.transitionRampMs = static_cast<float>(s.transitionRampMs);
    // [SL-472] channels[15] 七项:codec 已逐轨逐项校验(在席且非法 → 该项回落构造默认并计数;缺席的
    // abi≤5 旧工程 → 构造默认且不计),这里同样**不叠第二道夹取**。`sourceChannels` 不动(不落盘,
    // 下一拍 refreshSourceChannels 从音频环段头重测)。
    // 落点与其余 CFGS 字段相同:只带 PRMS 的轨道 / 参数预设(cfg == nullptr)走不到这里,不动通道配置。
    for (std::size_t t = 0; t < scvb::state::kOutputChannelCount; ++t)
    {
        const auto& src = s.channels[t];
        auto& dst = runtime_.channels[t];
        dst.enabled = src.enabled;
        dst.label = juce::String::fromUTF8(src.label.c_str(), static_cast<int>(src.label.size()));
        dst.participateAutoPanSet = src.participateAutoPan != scvb::state::kOutputParticipateUnset;
        dst.participateAutoPan = src.participateAutoPan == scvb::state::kOutputParticipateTrue;
        dst.priority = static_cast<int>(src.priority);
        dst.leadLock = src.leadLock;
        dst.leadVolExempt = src.leadVolExempt;
        dst.pairId = static_cast<int>(src.pairId);
        // [J150] auto_label:与 label 相等 ⇒ 这条 label 是上次存盘时自动填的轨道名,继续跟随;不等(含缺席 =
        // 本功能之前的工程)⇒ 非空 label 视为用户命名。旧构建另存时会把这个 PRMS 属性原样带回来,但用户
        // 若在旧构建里改过名字,label 就不再等于它 —— 仍判成用户命名,不会被轨道名覆盖。
        dst.autoLabel = loadedAutoLabels[t];
    }
    // 走既有的通道配置推送路径,不另造:桥面改完配置也只做这一件事(`++configSeq`)。
    // 与桥面「值变化才 bump」不同,这里**无条件** bump,是有意的:载入是整份替换,逐项比对省下的只是
    // 一次广播区重写,而漏 bump 的代价是 Input 侧停在上一份工程的配置上。
    //   · 给 Input 的广播区:下一拍 timerCallback → publishConfigBroadcast 按 configSeq 变化门重写;
    //   · 给本编辑器的 scvb.state:25Hz emitState 每拍按全量 JSON 比对下发(channels 在同一棵子树里),
    //     这一行让 `config_seq` 也跟着变,web 侧据它判「配置换了」。
    //   · 启用位图 enabledMask_ / printer_ 的逐轨启用位由 timerCallback 每拍从 runtime_.channels 重算。
    ++runtime_.configSeq;
    if (report.channelEnabledFallbacks > 0 || report.channelLabelFallbacks > 0 ||
        report.channelParticipateFallbacks > 0 || report.channelPriorityFallbacks > 0 ||
        report.channelLeadLockFallbacks > 0 || report.channelLeadVolExemptFallbacks > 0 ||
        report.channelPairIdFallbacks > 0)
    {
        DBG("SCVB Output: channels[] value out of range, fell back to default (enabled="
            << report.channelEnabledFallbacks << ", label=" << report.channelLabelFallbacks
            << ", participate=" << report.channelParticipateFallbacks
            << ", priority=" << report.channelPriorityFallbacks << ", lead_lock=" << report.channelLeadLockFallbacks
            << ", lead_vol_exempt=" << report.channelLeadVolExemptFallbacks
            << ", pair_id=" << report.channelPairIdFallbacks << ")");
    }
    if (report.vadThresholdDbFallbacks > 0 || report.vadHysteresisDbFallbacks > 0 ||
        report.vadHangoverMsFallbacks > 0 || report.vadPaddingPreMsFallbacks > 0 ||
        report.vadPaddingPostMsFallbacks > 0 || report.transitionRampMsFallbacks > 0)
    {
        DBG("SCVB Output: analysis.vad/transition_ramp_ms 值越界回落默认(threshold="
            << report.vadThresholdDbFallbacks << ", hysteresis=" << report.vadHysteresisDbFallbacks
            << ", hangover=" << report.vadHangoverMsFallbacks << ", pad_pre=" << report.vadPaddingPreMsFallbacks
            << ", pad_post=" << report.vadPaddingPostMsFallbacks << ", ramp=" << report.transitionRampMsFallbacks
            << ")");
    }
    if (report.segmentationModeFallbacks > 0 || report.segmentationSensitivityFallbacks > 0 ||
        report.segmentationMinSegmentMsFallbacks > 0)
    {
        DBG("SCVB Output: analysis.segmentation 值越界回落默认(mode="
            << report.segmentationModeFallbacks << ", sensitivity=" << report.segmentationSensitivityFallbacks
            << ", min_segment_ms=" << report.segmentationMinSegmentMsFallbacks << ")");
    }
    if (report.appliedLoudnessModeFallbacks > 0 || report.appliedCenterSlotPolicyFallbacks > 0)
    {
        DBG("SCVB Output: analysis.applied 枚举未知值回落默认(loudness_mode="
            << report.appliedLoudnessModeFallbacks << ", center_slot_policy=" << report.appliedCenterSlotPolicyFallbacks
            << ")");
    }
    if (report.loudnessModeFallbacks > 0 || report.centerSlotPolicyFallbacks > 0)
    {
        DBG("SCVB Output: analysis 枚举未知值回落默认(loudness_mode="
            << report.loudnessModeFallbacks << ", center_slot_policy=" << report.centerSlotPolicyFallbacks << ")");
    }

    session_.setCaptureEnabled(captureEnabled_);
    session_.setOutputEnabled(outputEnabled_);

    // [J87] 记账门控读的两组字段**都是纯运行时态**,换工程/重载 state 必须一起复位,否则新工程
    // 一开就按上一个工程的口径收窄采集。此前不复位无害 —— 布防那组在引擎侧没有消费方;现在
    // 它们直接决定门控与采集开关(PR #124 评审重要①、PR #131 统筹补充)。
    //
    // **落点是有意的**:这里在「CFGS 解码成功」之后,所以只带 PRMS 的轨道/参数预设(cfg==nullptr)
    // 与两条拒载路径都**不**复位 —— 载一个参数预设不该打断用户正在进行的重采集布防。
    // 「换工程」才复位,「换预设」不动(PR #131 评审建议①:别当漏网补到外面去)。
    //
    //   · 布防七字段 —— 04 §4.2 ③「工作选区不落 state」,本就该每次载入归零;残留的陈旧布防
    //     还会在越界那一拍把用户刚从 state 恢复出来的 capture_enabled 关掉;
    //   · range 三字段 —— CFGS(OutputStateCodec)里**没有** range,所以它同样不随工程走。
    //     不复位的话上一个工程的 manual 区间会继续给新工程当采集门,而 UI 那边读到的是
    //     默认 follow 档 —— 屏幕说「全时间线」、引擎按旧区间挡,是两张皮。
    //     归零到 §1.8 的默认档(follow / 0 / 0),与构造时的初值同口径。
    runtime_.recaptureArmed = false;
    runtime_.recaptureTracksMask = 0;
    runtime_.recaptureStartS = 0.0;
    runtime_.recaptureEndS = 0.0;
    runtime_.recaptureAutoStop = false;
    runtime_.recaptureAutoEnabledCapture = false;
    runtime_.recapturePrevPlayheadS = -1.0;
    runtime_.rangeMode = 0;
    runtime_.rangeStartS = 0.0;
    runtime_.rangeEndS = 0.0;
    applyFeatureGates(); // 复位后立刻套一次门控,不等下一拍 tick

    // CRVS:段真身解码(版本名/段表/pan_curve)。
    //
    // [SL-217] **缺 chunk / 解码失败一律不得清空段表**(§7.3「不得静默丢数据」)。
    //
    // 原实现在这两种情况下把 `crvsData_` 整个重置成默认 —— 两个版本 × 15 轨的段表**一次全清**,
    // 且悄无声息。后果不是「少了点东西」:段表一空,`rebuildAllCurves` 就给 `setCurve(v,t,nullptr)`,
    // `DspArbiter` 引擎权威分支拿不到曲线 → 恒 0 → **每一条轨的声像都跳到正中**,而 UI 上没有任何
    // 提示(这正是 SL-202 现场「多轨落正中、只有全量分析才恢复」的形态)。
    //
    // 为什么「没有 CRVS chunk」不等于「把段表删掉」:一份不含 CRVS 的 blob 对段表**什么都没说**。
    // 宿主给出这种 blob 的正当场合不止一种 —— 轨道预设/参数预设只带 PRMS、别的实例的部分状态、
    // 旧版本或被裁剪过的工程数据。把「没有信息」读成「删除全部」是把沉默当命令。
    // 同函数的 Corrupt 分支(容器本身解不开)已经是「原样返回、什么都不改」;缺 CRVS 比容器损坏
    // 更轻,处置只应更保守,不该更激进 —— 那是本卡之前的倒挂。
    //
    // 为什么不按 Corrupt 同款整体拒载:PRMS/CFGS 这一轮**解码成功了**,拒载会把用户真正要恢复的
    // 参数与配置一并丢掉,等于用一个更大的静默丢失去换一个更小的。保留段表 + 应用其余 chunk,
    // 才是「一个字节都不丢」的那条路。
    //
    // 保留 = 段表、pan_curve、版本名统统不动。代价记在这里,不静默:若宿主**确实**想把工程切到
    // 一份没有段表的状态,用户会看到旧段表还在 —— 但那是可撤销、可重分析、看得见的;而清空是
    // 不可逆、看不见的。两害相权取其轻。
    bool crvsLoaded = false;
    bool crvsChunkPresent = false;
    std::vector<std::uint8_t> rejectedCrvs; // [SL-524] 拒收时的原始字节(chunk 在、decodeCrvs 不收)
    if (const scvb::state::Chunk* crvs = chunks.find(scvb::state::kFourccCrvs); crvs != nullptr)
    {
        crvsChunkPresent = true;
        scvb::state::CrvsData decoded;
        if (scvb::state::decodeCrvs(crvs->payload.data(), crvs->payload.size(), decoded))
        {
            crvsData_ = std::move(decoded);
            crvsLoaded = true;
        }
        else
        {
            rejectedCrvs = crvs->payload;
        }
    }
    // 本次加载没能恢复段表 —— 置位供诊断/上桥(不清数据)。走到这里 CFGS 已解码成功,所以
    // 位图只剩 CRVS 那一位(或 0);两处 CFGS 早退在上面 markEarlyReturn 里置。
    stateNotRestoredMask_.store(crvsLoaded         ? std::uint8_t{0}
                                : crvsChunkPresent ? scvb::output::kNotRestoredCrvsRejected
                                                   : scvb::output::kNotRestoredCrvsMissing,
                                std::memory_order_release);
    if (!crvsLoaded)
    {
        DBG("SCVB Output: [SL-217] 本次 state 未恢复段真身("
            << (crvsChunkPresent ? "CRVS chunk 解码失败" : "无 CRVS chunk") << "),**保留**既有段表不清空");
        // 版本名兜底:全新实例(从未加载过、名字为空)才补默认名,已有名字一律不动。
        for (int v = 0; v < static_cast<int>(scvb::state::kNumVersions); ++v)
        {
            auto& meta = crvsData_.versions[static_cast<std::size_t>(v)].meta;
            if (meta.name.empty())
            {
                meta.name = (v == 0) ? "V1" : "V2"; // 默认版本名([J05])
            }
        }
    }
    // [SL-524][J122] 保留态:成功解码 ⇒ 解除;chunk 在但被拒 ⇒ 记下原始字节 + 此刻 live 表的编码
    // (排在上面版本名兜底之后,否则兜底本身会被当成「用户改过」);缺 chunk ⇒ 不动(见声明处)。
    if (crvsLoaded)
    {
        crvsPreserved_ = false;
        preservedCrvsChunk_.clear();
        crvsAtRejectEncoded_.clear();
    }
    else if (crvsChunkPresent)
    {
        holdRejectedCrvs(std::move(rejectedCrvs));
    }
    crvsRevision_.fetch_add(1, std::memory_order_release);

    // 加载 state 后 CRVS 已整体替换 → 清空 UndoManager,否则 undo() 会恢复加载前的旧 CRVS 快照,
    // 静默丢弃刚加载的段数据(PR#55 第12轮;关闭 #48 tech-debt「fromState 清 undo」的桥面同款)。
    // 桥的 UndoManager 含**两类**动作(在 lifecycleMutex_ 内全清,口径安全):
    //   · CRVS 事务(editSegment/setVersionName/copyVersion/setTrackManual/setPanCurve/
    //     分析回落([J89]))—— 写 `crvsData_`;
    //   · [SL-279] `AppliedAnalysisAction` —— **不写 `crvsData_`**,写 `runtime_` 的
    //     `appliedLoudnessMode` / `appliedCenterSlotPolicy` 两个字符串。
    // 安全性的理由因此**不是**「都写 crvsData_」(那句话随本卡失效),而是:
    // **两类动作写的面都刚被 setStateInformation 从新 blob 里整体覆盖过** ——
    // CRVS 整体替换、applied.* 也刚从 CFGS 读回,留着旧动作只会把它们撤回加载前。
    // 再加新动作类时按这条判:它写的面是不是也被本函数覆盖了;覆盖处与这里之间若有早退,
    // 就得在覆盖处就地清(PRMS 就是这种)。
    //   · [SL-536] `ChannelConfigAction`(写 `runtime_.channels`,CFGS 刚读回)—— 在被覆盖的面上,归这里清;
    //   · [SL-536] `ParamWriteAction`(写 APVTS 参数)—— PRMS 读回处已就地清过(见那里),因为 CFGS 的
    //     两处早退走不到这里。带 PRMS 的整份工程在这里再清一次(幂等);不带 PRMS、CFGS 解码成功的
    //     blob 只靠这一处。
    clearUndoForLoad();

    // 绑定时序(03 §7.2):setStateInformation 后 claim;样本率等 prepareToPlay 提供。
    if (prepared_)
    {
        // PR#53 缺陷1:已 prepared 加载到不同 group 的 state → 走 changeGroup(释放旧 OutputSlot 与旧环
        // 绑定 → 新组 claim 后 attach 新环);直接 prepare() 会让旧 group OutputSlot 保持 active 且已绑
        // sources 继续读旧环。group 未变则 prepare() 幂等 re-claim。
        const scvb::u32 newGroup = static_cast<scvb::u32>(groupId_);
        if (session_.groupId() != newGroup)
        {
            session_.changeGroup(newGroup, static_cast<scvb::u32>(sampleRate_.load(std::memory_order_relaxed)),
                                 static_cast<scvb::u32>(preparedMaxBlock_), scvb::steadyNowMs());
            // [T44] viz 段随组切换 —— 与 setGroupId() 同口径:**只换指向,不建段**,建不建
            // 由下一拍的 syncVizSegment() 按 claim 态裁决。
            // 漏掉这一行时:宿主先 prepareToPlay(publisher 指向默认组 1)、再灌工程 chunk
            // (session 换到工程组 N),Output 于是把 viz 段发布在 g1,而 Monitor 在 gN 上等 ——
            // 永远 attach 不上,正是 v5 实测 P0-5「同工程 Output 在线却显示未连接」。
            // 离线测试恒是「先 setState 再 prepare」,这条路径从没被走到。
            vizPublisher_.setGroup(newGroup);
        }
        else
        {
            session_.prepare(static_cast<scvb::u32>(sampleRate_.load(std::memory_order_relaxed)),
                             static_cast<scvb::u32>(preparedMaxBlock_), scvb::steadyNowMs());
        }
        rebindVersion();
    }
    else
    {
        session_.setGroupId(static_cast<scvb::u32>(groupId_));
    }

    // [SL-226] FEAT → FrameStore(泳道波形)。**必须是本函数的最后一步**,两条理由:
    //
    // ① 上面的 changeGroup() 第一件事就是 frameStore_.reset()([J66]:特征按 channel 索引存、
    //    没有 group 维度,改组必须整店作废)。回灌排在它前面的话,**凡是工程组 ≠ 当前组的工程,
    //    刚灌进去的特征立刻被抹掉** —— 而「宿主先 prepareToPlay(默认组 1)再灌工程 chunk」正是
    //    真机上的常规时序(v5 实测 P0-5 就是这条路)。本卡初版正是栽在这里:同组的用例全绿,
    //    换组的工程照样一片空白。#147 审查揪出。
    //
    // ② 排在 CFGS 早退**之后**,顺带拿到了 SL-217(#126)那条纪律想要的语义:轨道预设/参数预设
    //    这类只带 PRMS 的部分 blob 走不到这里,于是**不动**已有特征 —— 「没有信息」不会被读成
    //    「删掉全部」。而带完整 CFGS 的工程若确实没有 FEAT,那是这个工程真的没存过特征,
    //    该清就清(否则会把上一个工程的波形留下来冒充本工程的)。
    readFeaturesChunk(chunks);
}

void ScvbOutputAudioProcessor::setGroupId(int groupId)
{
    groupId = juce::jlimit(1, kGroupIdMax, groupId);
    const juce::ScopedLock lock(lifecycleMutex_);
    if (groupId == groupId_)
    {
        return;
    }
    groupId_ = groupId;
    session_.setGroupId(static_cast<scvb::u32>(groupId));
    // 改组(J66):释放旧组 OutputSlot → 新组 claim(期间输出直通,§4.2)。
    if (prepared_)
    {
        session_.changeGroup(static_cast<scvb::u32>(groupId),
                             static_cast<scvb::u32>(sampleRate_.load(std::memory_order_relaxed)),
                             static_cast<scvb::u32>(preparedMaxBlock_), scvb::steadyNowMs());
        // [T44] viz 段随组切换:**只换指向,不建段** —— 新组里本实例可能是 kObserver,
        // 建不建由下一拍的 syncVizSegment() 按 claim 态裁决([J66])。
        vizPublisher_.setGroup(static_cast<scvb::u32>(groupId));
    }
}

void ScvbOutputAudioProcessor::applyFeatureGates()
{
    // 调用方须已持 lifecycleMutex_。
    //
    // 记账门控的两维([J87] 04 §1.1/§4.2):
    //   · 常态 —— 时间维 = global.range(follow 档 = 全域);轨维不限(0),轨维由 Input 侧按
    //     广播区 enabled 位布防,不重复门控;
    //   · 局部重采集布防期 —— 时间维换读**工作选区**、轨维换成**选中轨掩码**,`global.range`
    //     一个字节不动(04 §4.2 ①:两维同为硬约束,落在选区外或未勾选轨的 hop 一律丢弃不记账)。
    // 「范围外不覆盖既有特征」是 04 §4.1 的立卡原则:门控只挡**写入**,既有覆盖原样保留。
    const double hopS = featHopSeconds();
    const auto toHop = [hopS](double sec) {
        const double h = sec / hopS;
        return h <= 0.0 ? std::uint64_t{0} : static_cast<std::uint64_t>(h);
    };

    scvb::analysis::HopRange gate{0, std::numeric_limits<std::uint64_t>::max()};
    std::uint32_t trackMask = 0;
    // [SL-240] 布防重采集 = 用户明说「这段素材要换」,写进去的特征同时作废旧 VAD 判决。
    // 单独一个布尔而不是复用 `trackMask != 0`:两者现在恰好同真同假,但那是巧合不是
    // 契约 —— 轨维掩码将来若在别的场合也非零,vadP 会跟着被无声抹掉。
    //
    // 已知边界(#160 复审【建议】3,登记在这里免得以后被当 bug 再查一轮):语义是
    // 「布防期这一 hop **有写入**即作废」,分不清写进来的是新素材还是旧素材。用户布防后
    // 先**试听**一遍旧素材再走,那一段的绿线照样被抹,撤防后需重新分析。这比旧行为
    // (任何写入都抹)已经窄了一大截,且与「布防 = 我要换这段素材」的语义自洽。
    bool vadInvalidate = false;

    if (runtime_.recaptureArmed && runtime_.recaptureEndS > runtime_.recaptureStartS)
    {
        gate = scvb::analysis::HopRange{toHop(runtime_.recaptureStartS), toHop(runtime_.recaptureEndS)};
        trackMask = runtime_.recaptureTracksMask;
        vadInvalidate = true;
    }
    else if (runtime_.rangeMode != 0 && runtime_.rangeEndS > runtime_.rangeStartS)
    {
        gate = scvb::analysis::HopRange{toHop(runtime_.rangeStartS), toHop(runtime_.rangeEndS)};
    }

    session_.setFeatureGate(gate);
    session_.setFeatureTrackMask(trackMask);
    session_.setFeatureVadInvalidate(vadInvalidate);
}

void ScvbOutputAudioProcessor::tickRecapture()
{
    // 调用方 = timerCallback,已持 lifecycleMutex_。
    applyFeatureGates();

    if (!runtime_.recaptureArmed)
    {
        return;
    }

    // [J87] 裁定③ / 04 §4.2 步骤 3:勾了「播放结束自动停止」时,播放头**越过**选区右边界
    // → 自动撤防 + 把采集恢复成布防前的值。
    //
    // 判据是**边沿**(上一拍还在边界左侧、这一拍到了边界或更右)而不是电平(此刻在右侧)。
    // 电平判定有两个当场翻车的场景:①布防时播放头本来就停在选区右边,一按播放就自撤防;
    // ②循环回跳后播放头再次冲过边界 —— 那也是一次真实的越界,边沿判定照样认。
    // 只在**播放中**判:走带停着时播放头不动,那不是「越过」。
    const auto shot = playheadSnapshot();
    const bool playing = (shot.flags & scvb::engine::kPlayheadIsPlaying) != 0;
    if (!playing)
    {
        runtime_.recapturePrevPlayheadS = -1.0; // 停下即重新起算,避免拿停播前的位置凑出假边沿
        return;
    }

    const double sr = sampleRate_.load(std::memory_order_relaxed);
    if (!(sr > 0.0) || shot.timeSamples < 0)
    {
        return;
    }
    const double timeS = static_cast<double>(shot.timeSamples) / sr;
    const double prevS = runtime_.recapturePrevPlayheadS;
    runtime_.recapturePrevPlayheadS = timeS;

    if (!runtime_.recaptureAutoStop)
    {
        return; // 没勾「播放结束自动停止」:越界只是不再记账(门控已经挡住),不自动撤防
    }
    if (prevS < 0.0)
    {
        return; // 布防后的第一拍:还没有上一拍位置,构不成边沿
    }
    if (prevS < runtime_.recaptureEndS && timeS >= runtime_.recaptureEndS)
    {
        disarmRecaptureLocked(); // 与桥面撤防**同一段代码**:两条路分头写,迟早只改一边
    }
}

void ScvbOutputAudioProcessor::applyCaptureEnabled(bool on)
{
    // 调用方须已持 lifecycleMutex_(见头文件声明处的行注)。
    captureEnabled_ = on;
    session_.setCaptureEnabled(on);
}

void ScvbOutputAudioProcessor::applyOutputEnabled(bool on)
{
    // 调用方须已持 lifecycleMutex_。与 applyCaptureEnabled 对称的**内部**写点:不触发 J92a 互斥。
    outputEnabled_ = on;
    session_.setOutputEnabled(on);
    // [加载守卫] 输出一关即解除(见 OutputRuntimeState::printGuard 的头注)。桥面 OFF 与
    // [J92a] 手动开采集连带关输出都走这里。只清不置:再打开时要不要守卫由调用方决定
    // (桥面 §1.3 的 opts.requireConfirm,[J166];置位在 setOutputEnabled 里,不在这个内核里)。
    if (!on)
    {
        runtime_.printGuard.store(scvb::output::PrintGuardReason::None, std::memory_order_release);
    }
}

void ScvbOutputAudioProcessor::setCaptureEnabled(bool on)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    // [J87] 用户在布防期间**显式**拧过采集开关 = 这把闸他自己接管了:撤防时不再替他动
    // (裁定③恢复的是「布防前的原值」,不是「盖掉用户中途的决定」)。唯一的调用方是桥面
    // §1.2 setCaptureEnabled —— 工程恢复那一路直接写 captureEnabled_ + session_,不经过这里。
    runtime_.recaptureAutoEnabledCapture = false;
    applyCaptureEnabled(on);

    // [J92a] 采集与跟随引擎互斥:手动开一个,另一个自动关(用户 2026-08-30 拍板)。
    //
    // **只在这条桥面路上做**。布防替用户开采集走的是 applyCaptureEnabled 那条内部路
    // (armRecapture 里),因此天然豁免 —— §1.23 裁定① 优先。这个豁免不是加了个 if,
    // 是**靠调用点区分**的:点「重采集选区」绝不会顺手关掉用户的输出引擎。
    if (on && outputEnabled_)
    {
        applyOutputEnabled(false);
    }
}

void ScvbOutputAudioProcessor::armRecapture(std::uint16_t tracksMask, double startS, double endS, bool autoStop)
{
    const juce::ScopedLock lock(lifecycleMutex_);

    // 换门控**之前**先按旧门控补拉一次:未选中轨在布防期走 drainOnly(游标直接跳到写头),
    // 若布防那一刻读方本来就落后(离线快速渲染会落后),那段**布防前**就该记账的积压会跟着
    // 被丢掉 —— 那是「选区外既有特征」的一部分,不该少(PR #131 评审 pr-agent)。
    // 采集 OFF 时 pullFeatures 自己早退,这一发是空操作(那时 Input 也根本没在写)。
    session_.flushFeaturePull();

    // [J87] 裁定①「布防即自动打开 01 采集」。只在 false→true 那一跳记「是不是我们开的」——
    // 中途改选区/改轨勾选会再次走到这里(04 §4.2 ②「立即以新值为布防范围」),那时若重记,
    // 记下的就是**已经被我们改成 true** 的值,撤防后再也关不回去了。
    if (!runtime_.recaptureArmed)
    {
        runtime_.recaptureAutoEnabledCapture = !captureEnabled_;
        runtime_.recapturePrevPlayheadS = -1.0; // 越界边沿判定重新起算
    }

    runtime_.recaptureArmed = true;
    runtime_.recaptureTracksMask = static_cast<std::uint16_t>(tracksMask & 0x7FFF);
    runtime_.recaptureStartS = startS;
    runtime_.recaptureEndS = endS;
    runtime_.recaptureAutoStop = autoStop;

    // 先套门控再开采集,顺序不能倒:桥面调用与 25Hz tick 不同拍,先开闸后设门的话中间那一小段
    // 会按 global.range 记账 —— 选区外的既有特征当场被盖,正是本卡要守住的那条性质。
    applyFeatureGates();

    if (!captureEnabled_)
    {
        applyCaptureEnabled(true);
    }
}

void ScvbOutputAudioProcessor::disarmRecapture()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    disarmRecaptureLocked();
}

void ScvbOutputAudioProcessor::disarmRecaptureLocked()
{
    // 调用方须已持 lifecycleMutex_。
    if (!runtime_.recaptureArmed)
    {
        // 幂等:没布防时撤防是空操作。**尤其不能**在这里关采集 —— 桥面的撤防调用
        // (recaptureArm(0,0,0))在 UI 侧是「开关关掉」的常规路径,会重复发。
        runtime_.recaptureTracksMask = 0;
        return;
    }

    runtime_.recaptureArmed = false;
    runtime_.recaptureTracksMask = 0;
    runtime_.recapturePrevPlayheadS = -1.0;

    // [J87] 裁定③「恢复布防前的 capture_enabled 原值」。只有**我们替用户开的**才关回去:
    // 布防前本来就开着的,撤防后必须保持开。而且要求现在确实还开着 —— 布防期间用户手动
    // 关掉过采集的话,那是他自己的决定,撤防不该再去动它(此时值本就已经是要恢复的那个)。
    if (runtime_.recaptureAutoEnabledCapture && captureEnabled_)
    {
        applyCaptureEnabled(false);
    }
    runtime_.recaptureAutoEnabledCapture = false;
    applyFeatureGates(); // 门控当拍回落到 global.range
}

void ScvbOutputAudioProcessor::confirmPrintGuard()
{
    // 契约 §1.34:幂等;只动这一位,不碰输出开关、不开 gesture。下一拍 25Hz tick 若满足
    // PRINT 三与条件即恢复正常打印。加载守卫与 [J166] 首次开输出共用这一个确认入口。
    runtime_.printGuard.store(scvb::output::PrintGuardReason::None, std::memory_order_release);
}

void ScvbOutputAudioProcessor::setOutputEnabled(bool on, bool requireConfirm)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    applyOutputEnabled(on);

    // [J166] 首次开输出:「开」与「置守卫」在同一次调用里完成。本函数与 timerCallback(三态求值)
    // 都在消息线程,所以两者之间没有 25Hz tick 能插进来把这一拍判成 PRINT —— 这正是不拆成
    // 「先开、再发一次置守卫」两次桥调用的理由。
    // 只在「此刻不待确认」时置:已有 Restore(重开工程的加载守卫)就留着它 —— 横幅⑦就是那次确认,
    // 换成 FirstEnable 会让界面从横幅换成确认条,两处说法打架。只置不清:清除走 confirmPrintGuard
    // 与 applyOutputEnabled(false) 两条既有的路。
    if (on && requireConfirm)
    {
        auto expected = scvb::output::PrintGuardReason::None;
        runtime_.printGuard.compare_exchange_strong(expected, scvb::output::PrintGuardReason::FirstEnable,
                                                    std::memory_order_acq_rel);
    }

    // [J92a] 反方向的互斥:手动开跟随引擎 ⇒ 关采集。
    //
    // 布防期这样做 = **本次重采集当场作废**(采集关了,门控就没有意义)。此时**保留布防位**
    // 而不是顺手撤防:撤了用户就丢了刚拖出来的工作选区、且毫无痕迹;留着则
    // 「armed ∧ !capture_enabled」这个组合本身就是可观测的证据,桥面据它出提示
    // (§2.1 两个字段都是现成的,不新增契约字段)。
    //
    // 顺带盖住一个**早于本卡**就存在的洞:用户在布防期手动关采集(§1.23 裁定③ 的「接管」)
    // 同样会落到 armed ∧ !capture,此前界面上一个字都没有。同一条提示两条路都覆盖。
    if (on && captureEnabled_)
    {
        runtime_.recaptureAutoEnabledCapture = false; // 与 setCaptureEnabled 同款:视为用户接管
        applyCaptureEnabled(false);
    }
}

bool ScvbOutputAudioProcessor::setVersionActive(int version)
{
    version = juce::jlimit(1, kVersionMax, version);

    // [SL-484] 契约 §1.9:PRINT 态 C++ 硬拒绝。此前这里没有任何判据,而 UI 那道闸的 phase
    // 用的是用户 range、引擎判 PRINT 用的是段包络,两把尺子不同源 —— UI 显示 ARMED 的那一拍
    // 点 chip,引擎真的切过去,打印器当场改绑新版本曲线,一趟 pass 被拼成两个版本。
    // 判据取 `stepAuthority` 的 VersionSwitchRequest 分支(此前零生产调用点),不另写一份。
    // mode 由 timerCallback 在消息线程求值,本函数也只在消息线程被调,读到的就是当拍的档。
    if (!scvb::engine::stepAuthority(printer_.mode(), scvb::engine::AuthorityEvent::VersionSwitchRequest, {})
             .versionSwitchAccepted)
    {
        return false;
    }

    // ⚠ 这里放了一次锁:`changing` 算完到下面写 `versionActive_` 之间,`setStateInformation`
    // 可能改过它,`changing` 会过期。两个方向都成立:过期成「要切」⇒ 多取消一趟(那趟已被
    // 对方作废);过期成「不切」⇒ 这里不取消,但对方自己 bump 过代号。**两者都靠
    // `setStateInformation` 那次作废兜住** —— 挪走或收窄那处 bump 之前先回来看这里。
    bool changing = false;
    {
        const juce::ScopedLock lock(lifecycleMutex_);
        changing = versionActive_ != version;
    }
    // [SL-490] 分析在途时真切版本 ⇒ **取消**这一趟(结果整份丢弃,与用户点「取消」同口径)。
    // 不取消的话,handleAsyncUpdate 唯一的门是 generation 比对,对切版本不可见;
    // finishAnalysis / applyAnalysisSegments 读的是**写回时刻**的 versionActive_ ——
    // 在 V1 发起的结果会整表写进 V2(pan 锚、冻结位都是按 V1 算的)。
    // 选「取消」而不是「给作业带版本号、按发起时版本写回」:后者要让 finishAnalysis 里
    // 两处读同一个版本的不变式、rebuildAllCurves、打印区间都改认「非活动版本」,面大得多。
    // 放在锁外调:cancelAnalysis 自己按 pendingMutex_ → lifecycleMutex_ 的次序取锁。
    // [SL-491] 这里取消还有一层作用:clearManual 的清冻结位推迟到落地时做,落地时读的
    // versionActive_ 必须等于起跑时那个。切版本即取消是这条的一半;另一半是 setStateInformation
    // 载入时作废在途分析(见那里)。
    if (changing && analysisRunning_.load(std::memory_order_acquire))
    {
        cancelAnalysis();
    }

    const juce::ScopedLock lock(lifecycleMutex_);
    // [SL-531] 真切版本 ⇒ 丢弃已排未到点的松手档重分段防抖。不丢的话它在切完之后到点,
    // 读的是新的 versionActive_ ⇒ 用户在旧版本上拖的那一下,重分段落进了刚切过去的新版本。
    // 选「丢弃」而不是「按旧版本冲刷」:冲刷 = 此刻 startAnalysis,而那是后台作业,
    // 落地在切换之后 —— 上面 [SL-490] 那道「真切版本即取消在途分析」会当场把它取消,
    // 冲刷与丢弃结果相同,还白起一趟线程。判 `changing` 用锁内的当前值(上面那份可能已过期)。
    if (versionActive_ != version)
    {
        discardPendingResegment();
    }
    versionActive_ = version;
    if (prepared_)
    {
        rebindVersion();
    }
    return true;
}

void ScvbOutputAudioProcessor::setMasterChartMode(const juce::String& mode)
{
    // [J75] T43:仅 "trajectory" 是合法非默认档,其余(含未知值)一律回落默认 "distribution"。
    const juce::String normalized = (mode == "trajectory") ? juce::String("trajectory") : juce::String("distribution");
    bool changed = false;
    {
        const juce::ScopedLock lock(lifecycleMutex_);
        if (masterChartMode_ != normalized)
        {
            masterChartMode_ = normalized;
            changed = true;
        }
    }
    // #96:非参数 state 写入后通知宿主工程 dirty(OutputAuthority.cpp 同款口径;REAPER 有时忽略,仅尽力)。
    // 值未变时不通知,避免无谓标脏。
    if (changed)
    {
        updateHostDisplay(juce::AudioProcessorListener::ChangeDetails().withNonParameterStateChanged(true));
    }
}

ScvbOutputAudioProcessor::ConnSnapshot ScvbOutputAudioProcessor::connSnapshot()
{
    const auto now = scvb::steadyNowMs(); // 取锁前采样,与 timerCallback 同一时钟口径
    const juce::ScopedLock lock(lifecycleMutex_);
    ConnSnapshot out;
    for (int t = 0; t < 15; ++t)
    {
        out.channels[static_cast<std::size_t>(t)] = session_.channelConn(static_cast<scvb::u32>(t + 1), now);
    }
    out.generation = session_.registryGeneration();
    out.readOnly = session_.state() == scvb::output::OutputClaimState::kObserver;
    return out;
}

void ScvbOutputAudioProcessor::bridgeSetUiLanguage(const juce::String& lang)
{
    const juce::ScopedLock lock(lifecycleMutex_); // 与 get/setStateInformation 的持久化路径串行
    uiLanguage_ = lang; // 已由桥层 normalize({zh,en,fr});getStateInformation 持久化
    uiLanguagePinned_ = true;
    // setLang 只在用户显式操作时才被调(首启语言卡的选择、设置页的语言按钮);web 启动时
    // 的语言回填走 setLang(..., {push:false}),不经桥。所以「桥的 setLang 被调过」就等价于
    // 「用户显式选过语言」—— 据此置位,首启语言卡此后不再问(v4 实测 P1-6)。
    runtime_.langChosen.store(true, std::memory_order_relaxed);
}

juce::String ScvbOutputAudioProcessor::resolveUiLanguage() const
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

void ScvbOutputAudioProcessor::followGlobalUiLanguage()
{
    const juce::String lang = resolveUiLanguage();
    const juce::ScopedLock lock(lifecycleMutex_);
    if (!uiLanguagePinned_)
    {
        uiLanguage_ = lang;
    }
}

void ScvbOutputAudioProcessor::bridgeSetUiScalePercent(int percent)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    // 边界真源 = scvb::bridge::plugin::Min/MaxUiScale(§1.28/§1.29:C++ 不得二次硬编码档位边界)。
    // [SL-234] 百分比换算收拢进 clampUiScalePercent,与加载期共用同一份边界。
    uiScale_ = scvb::bridge::clampUiScalePercent(percent);
}

// ============================================================================
// [SL-536 / J140] 通道配置(§1.15)与自动化参数(§1.12-§1.14 / §1.16 冻结通道)进插件撤销栈。
// ============================================================================

// 通道配置的一步:只记 patch 里**给了的那几个字段**的前后值(mask 用 ChannelConfigPatch 的
// 有值与否表示)。不整行快照:Input 远程改优先级(applyRemotePriorities)不进撤销栈,整行还原
// 会把那次远程改动一并撤掉。
class ScvbOutputAudioProcessor::ChannelConfigAction final : public scvb::output::CoalescibleUndoAction
{
public:
    ChannelConfigAction(ScvbOutputAudioProcessor& owner, int index, ChannelConfigPatch mask,
                        OutputRuntimeState::Channel before, OutputRuntimeState::Channel after)
        : owner_(owner), index_(index), mask_(std::move(mask)), before_(std::move(before)), after_(std::move(after))
    {
    }

    // 压栈时新值已经由 bridgeApplyChannelConfig 写进去了,第一次 perform 不再写(同 ParamWriteAction)。
    bool perform() override
    {
        if (skipNextPerform_)
        {
            skipNextPerform_ = false;
            return true;
        }
        owner_.applyChannelFields(index_, mask_, after_);
        return true;
    }

    bool undo() override
    {
        owner_.applyChannelFields(index_, mask_, before_);
        return true; // 恒 true 的理由见 ParamWriteAction::undo
    }

    int getSizeInUnits() override { return static_cast<int>(sizeof(ChannelConfigAction)); }

    bool absorb(const scvb::output::CoalescibleUndoAction& newer) override
    {
        const auto* c = dynamic_cast<const ChannelConfigAction*>(&newer);
        if (c == nullptr || c->index_ != index_)
            return false;
        after_ = c->after_;
        return true;
    }

private:
    ScvbOutputAudioProcessor& owner_;
    int index_;
    ChannelConfigPatch mask_;
    OutputRuntimeState::Channel before_;
    OutputRuntimeState::Channel after_;
    bool skipNextPerform_ = true;
};

void ScvbOutputAudioProcessor::applyChannelFields(int index, const ChannelConfigPatch& mask,
                                                  const OutputRuntimeState::Channel& src)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    if (index < 0 || index >= scvb::engine::kNumTracks)
        return;
    auto& channel = runtime_.channels[static_cast<std::size_t>(index)];
    bool changed = false;
    if (mask.enabled)
    {
        changed |= channel.enabled != src.enabled;
        channel.enabled = src.enabled;
    }
    if (mask.label)
    {
        changed |= channel.label != src.label;
        channel.label = src.label;
    }
    if (mask.priority)
    {
        changed |= channel.priority != src.priority;
        channel.priority = src.priority;
    }
    if (mask.leadLock)
    {
        changed |= channel.leadLock != src.leadLock;
        channel.leadLock = src.leadLock;
    }
    if (mask.leadVolExempt)
    {
        changed |= channel.leadVolExempt != src.leadVolExempt;
        channel.leadVolExempt = src.leadVolExempt;
    }
    if (mask.participate)
    {
        // 「显式设置过没有」一起还原:撤掉一次对从没动过的轨的设置,要回到的是「未设置 = 按默认参与」
        // 那一态([J83]),不是「显式 = 某值」。比的是生效值,口径同 bridgeApplyChannelConfig([SL-472 R2])。
        const bool before = channel.participatesInAutoPan();
        channel.participateAutoPan = src.participateAutoPan;
        channel.participateAutoPanSet = src.participateAutoPanSet;
        changed |= before != channel.participatesInAutoPan();
    }
    if (mask.pairId)
    {
        changed |= channel.pairId != src.pairId;
        channel.pairId = src.pairId;
    }
    if (changed)
        ++runtime_.configSeq; // 与桥面写入同一条推送路径:广播区 / scvb.state 都按 configSeq 变化门刷新
}

scvb::output::ParamWriteAction::Writer ScvbOutputAudioProcessor::paramWriter(const juce::String& id)
{
    return [this, id](float normalised) {
        auto* p = apvts.getParameter(id);
        if (p == nullptr)
            return;
        // 与 setTrackManual 那段逐字同形(理由见那里):包 gesture,宿主才把它当一次完整的用户编辑
        // (Read 档有车道数据时照样被宿主顶回去 —— 与用户拖旋钮同一个结局,这正是 J140 核过的前提);
        // 自写位只裹 setValueNotifyingHost(begin/end 不触发 listener)。
        // 打印器在 PRINT 区间里已经替这条车道开着 gesture 时,只写值:值照样落在一对 begin/end
        // 之内(打印器那一对),宿主看到的配对不被打乱(见 AutomationPrinter::laneGestureOpen)。
        const bool printerHolds = printer_.laneGestureOpen(p);
        if (!printerHolds)
            p->beginChangeGesture();
        {
            const scvb::output::AutomationPrinter::ScopedSelfWriteFlag selfWrite(printer_);
            // [SL-545 / J143b] 撤销 / 重做写回 lead_select:插件自己写的,不算宿主自动化。
            const scvb::analysis::LeadWriteOrigin::ScopedPluginWrite leadScope(leadOrigin_, id == kLeadSelectId);
            p->setValueNotifyingHost(normalised);
        }
        if (!printerHolds)
            p->endChangeGesture();
    };
}

void ScvbOutputAudioProcessor::pushUndoStep(std::unique_ptr<scvb::output::CoalescibleUndoAction> action,
                                            const juce::String& name, const juce::String& coalesceKey)
{
    auto& um = authority_.undoManager();
    const std::uint32_t now = juce::Time::getMillisecondCounter();
    // 并进上一步的四个条件缺一不可。「栈顶还是上一步」按**事务名**判:名字带全局流水号,
    // 中间插进任何别的事务(段编辑 / 分析 / 别的参数)或撤销过,栈顶的名字就变了 ——
    // 于是 lastUndoStep_.action 只在确认它仍在栈顶时才解引用(UndoManager 持有它)。
    if (coalesceKey.isNotEmpty() && coalesceKey == lastUndoStep_.key && lastUndoStep_.action != nullptr &&
        (now - lastUndoStep_.atMs) <= kUndoCoalesceMs && !um.canRedo() &&
        um.getUndoDescription() == lastUndoStep_.txn && lastUndoStep_.action->absorb(*action))
    {
        lastUndoStep_.atMs = now;
        return;
    }
    const juce::String txn = name + " #" + juce::String(++undoSerial_);
    auto* raw = action.get();
    um.beginNewTransaction(txn);
    if (um.perform(action.release()))
        lastUndoStep_ = {coalesceKey, txn, now, raw};
    else
        lastUndoStep_ = {};
}

void ScvbOutputAudioProcessor::resetUndoTracking()
{
    lastUndoStep_ = {};
    pendingTakeover_ = {};
}

bool ScvbOutputAudioProcessor::uiBeginParamGesture(const juce::String& id)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    auto* p = apvts.getParameter(id);
    if (p == nullptr)
        return false;
    p->beginChangeGesture();
    UiGesture g;
    g.startNorm = p->getValue();
    g.lastNorm = g.startNorm;
    uiGestures_[id] = g;
    return true;
}

bool ScvbOutputAudioProcessor::uiSetParam(const juce::String& id, float engineeringValue)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    auto* p = apvts.getParameter(id);
    if (p == nullptr)
        return false;
    // 与此前桥面就地写的逐字同款:**不**置自写位 —— 这里写的是 width / freeze / 全局三件,
    // 都不是打印车道,HostEchoListener 层 1a 本来就短路(见 AutomationPrinter.h)。
    // [SL-545 / J143b] 但 lead_select 要标来源:插件界面上改的值不算宿主自动化(用户拧完旋钮试听一段,
    // 那段记录不许让分析以为「有自动化」)。
    const scvb::analysis::LeadWriteOrigin::ScopedPluginWrite leadScope(leadOrigin_, id == kLeadSelectId);
    p->setValueNotifyingHost(p->convertTo0to1(engineeringValue));
    auto it = uiGestures_.find(id);
    if (it != uiGestures_.end())
    {
        it->second.lastNorm = p->getValue();
        it->second.set = true;
    }
    return true;
}

bool ScvbOutputAudioProcessor::uiEndParamGesture(const juce::String& id)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    auto* p = apvts.getParameter(id);
    if (p == nullptr)
        return false;
    p->endChangeGesture();

    auto it = uiGestures_.find(id);
    if (it == uiGestures_.end())
        return true; // 没见过 begin(载入工程时清过 / 调用方不配对):不压步
    const UiGesture g = it->second;
    uiGestures_.erase(it);
    // 拖了又拖回原处(含 pointercancel 回滚到抓握值)、或整次 gesture 没有 setParam:不压步。
    // 容差比较:UI 中止时回传的是工程值,工程值 ↔ 归一化来回换算一圈不保证逐位复原
    // (width / ms_balance 不吸附),差 1 ulp 就会压下一步「几乎没变」的步并清空重做栈(#311 复审)。
    if (!g.set || std::abs(g.lastNorm - g.startNorm) <= kUndoSameNormEps)
        return true;

    auto& um = authority_.undoManager();
    // [SL-536 ③] 首次接管后 UI 跟进的那一下「把该维度冻结位置 1」—— 并进接管那一步。
    // 判据逐项:同一个 freeze id;栈顶仍是接管那一步(事务名核对,理由同 pushUndoStep);
    // 起点就是接管时记下的冻结值;终点**恰好**是「起点 | 该维度位」。任何一条不符都按普通一步压。
    if (pendingTakeover_.action != nullptr && id == pendingTakeover_.freezeId && !um.canRedo() &&
        um.getUndoDescription() == pendingTakeover_.txn)
    {
        const int startFrz = juce::roundToInt(p->convertFrom0to1(g.startNorm));
        const int endFrz = juce::roundToInt(p->convertFrom0to1(g.lastNorm));
        if (startFrz == pendingTakeover_.oldFreeze && endFrz == (pendingTakeover_.oldFreeze | pendingTakeover_.dimBit))
        {
            pendingTakeover_.action->setNewValue(g.lastNorm);
            pendingTakeover_ = {};
            return true;
        }
    }

    // 冻结是开关:两下在窗内连点会并成「什么都没变」的一步,Ctrl+Z 看着像没反应 —— 不并。
    // 其余(全局 width / ms_balance / lead_select、每轨 width)是连续量 / 步进量:并。
    const bool isToggle = id.endsWith("_freeze");
    pushUndoStep(std::make_unique<scvb::output::ParamWriteAction>(paramWriter(id), g.startNorm, g.lastNorm,
                                                                  /*alreadyApplied=*/true),
                 "Param " + id, isToggle ? juce::String() : "param:" + id);
    return true;
}

bool ScvbOutputAudioProcessor::bridgeApplyChannelConfig(int channelIndex, const ChannelConfigPatch& patch)
{
    if (channelIndex < 0 || channelIndex >= scvb::engine::kNumTracks)
    {
        return false;
    }
    const juce::ScopedLock lock(lifecycleMutex_); // [SL-472 R1] 与 get/setStateInformation 串行(label 是 juce::String)
    auto& channel = runtime_.channels[static_cast<std::size_t>(channelIndex)];
    const OutputRuntimeState::Channel channelBefore = channel; // [SL-536] 撤销步的旧值
    bool changed = false;
    if (patch.enabled)
    {
        changed |= *patch.enabled != channel.enabled;
        channel.enabled = *patch.enabled;
    }
    if (patch.label)
    {
        changed |= *patch.label != channel.label;
        channel.label = *patch.label;
    }
    if (patch.priority)
    {
        changed |= *patch.priority != channel.priority;
        channel.priority = *patch.priority;
    }
    if (patch.leadLock)
    {
        changed |= *patch.leadLock != channel.leadLock;
        channel.leadLock = *patch.leadLock;
    }
    if (patch.leadVolExempt)
    {
        changed |= *patch.leadVolExempt != channel.leadVolExempt;
        channel.leadVolExempt = *patch.leadVolExempt;
    }
    if (patch.participate)
    {
        // [SL-472 R2] 比**生效值**(participatesInAutoPan()),不比存储值:从没动过的轨
        // (Set=false、存储 false、生效 true)只下发 false 时,存储值没变而生效值 true→false ——
        // 比存储值会判成「没变」、不 bump configSeq,广播区就停在「参与」上(此前桥面就地版本的继承缺陷)。
        const bool before = channel.participatesInAutoPan();
        channel.participateAutoPan = *patch.participate;
        channel.participateAutoPanSet = true;
        changed |= before != channel.participatesInAutoPan();
    }
    if (patch.pairId)
    {
        changed |= *patch.pairId != channel.pairId;
        channel.pairId = *patch.pairId;
    }
    if (changed)
    {
        ++runtime_.configSeq; // 广播区整体版本号,值变化才 bump(PR#55 缺陷4)

        // [SL-536 / J140] A1-A7 进撤销栈(契约 §1.15 撤销行)。值没变不压步(同改名的「未变不产生
        // 空事务」)。合并只给两个步进量:优先级 ± 与配对 ↑/↓ 连按并成一步;开关与名字每次一步
        // (开关两下并成一步 = 「什么都没变」的一步,Ctrl+Z 看着像没反应)。
        const int fields = (patch.enabled ? 1 : 0) + (patch.label ? 1 : 0) + (patch.priority ? 1 : 0) +
                           (patch.leadLock ? 1 : 0) + (patch.leadVolExempt ? 1 : 0) + (patch.participate ? 1 : 0) +
                           (patch.pairId ? 1 : 0);
        juce::String key;
        if (fields == 1 && patch.priority)
            key = "cfg:" + juce::String(channelIndex) + ":priority";
        else if (fields == 1 && patch.pairId)
            key = "cfg:" + juce::String(channelIndex) + ":pair";
        pushUndoStep(std::make_unique<ChannelConfigAction>(*this, channelIndex, patch, channelBefore, channel),
                     "Channel config ch" + juce::String(channelIndex + 1), key);
    }
    return changed;
}

std::array<OutputRuntimeState::Channel, scvb::engine::kNumTracks> ScvbOutputAudioProcessor::channelsSnapshot()
{
    const juce::ScopedLock lock(lifecycleMutex_); // [SL-472 R1] 见头文件:label 跨线程
    return runtime_.channels;
}

void ScvbOutputAudioProcessor::bridgeSetGuideSeen(bool seen)
{
    const juce::ScopedLock lock(lifecycleMutex_); // 与 get/setStateInformation 的持久化路径串行
    runtime_.guideSeen.store(seen, std::memory_order_relaxed);
}

void ScvbOutputAudioProcessor::bridgeSetTourSeen(bool seen)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    runtime_.tourSeen.store(seen, std::memory_order_relaxed);
}

// createEditor() 与 createPluginFilter() 见 OutputPluginEntry.cpp:抽出去之后本 TU 不再引用
// OutputEditor,免 DAW 的宿主 harness 才能只编 Processor 而不链接 WebView2(见该文件头注)。

void ScvbOutputAudioProcessor::rebuildAllCurves()
{
    const double sr = sampleRate_.load(std::memory_order_relaxed); // 原子读(PR#55 第9轮)
    if (sr <= 0.0)
        return; // 未 prepare → 不构建不发布(防 NaN/inf CurveSegment,PR#55 第7轮缺陷2)

    // 曲线要变了 —— 在这里 +1 就覆盖了**全部**改曲线的路径(段编辑 / 手动写回 / 复制版本 /
    // 撤销重做 / 换版本 / 改 ramp / 分析回落 / 加载工程),不必逐个事务回调各记一笔、也不会漏。
    // 两个消费方:① 打印区间缓存(不刷新的话手动拖出旧包络之后,打印区间停在旧范围,
    // 播放头一走出去就回落 ARMED —— 自动化面与你听到的东西脱节);② viz 车道
    // (VizPublisher 的 needLanes,不刷新的话 Monitor 的车道停在编辑前的样子)。
    curvesRevision_.fetch_add(1, std::memory_order_release);

    for (int v = 1; v <= static_cast<int>(scvb::state::kNumVersions); ++v)
    {
        // pan 角度域曲线 G 也从这里下发(02 §8.1 步骤 5):挂在同一个「覆盖全部改曲线路径」的
        // 钩子上,setPanCurve 的撤销/重做、复制版本、加载工程就都不必各记一笔。
        // 点没变时 OutputAuthority::setPanCurve 整个 no-op,段编辑不会白烘一张 32769 点的表。
        authority_.setPanCurve(v, crvsData_.versions[static_cast<std::size_t>(v - 1)].panCurve);

        for (int t = 0; t < static_cast<int>(scvb::state::kNumTracks); ++t)
        {
            const auto& src =
                crvsData_.versions[static_cast<std::size_t>(v - 1)].tracks[static_cast<std::size_t>(t)].segments;
            if (src.empty())
            {
                authority_.setCurve(v, t, nullptr);
                continue;
            }

            std::vector<scvb::CurveSegment> curveSegments;
            curveSegments.reserve(src.size());
            for (const auto& s : src)
            {
                scvb::CurveSegment cs;
                cs.startSec = static_cast<double>(s.t0) / sr;
                cs.endSec = static_cast<double>(s.t1) / sr;
                cs.pan = static_cast<double>(s.pan);
                cs.volDb = static_cast<double>(s.volDb);
                curveSegments.push_back(cs);
            }

            scvb::TransitionConfig cfg;
            cfg.transitionRampSec = static_cast<double>(runtime_.transitionRampMs) / 1000.0;
            scvb::CurveEvaluator ev;
            ev.build(curveSegments, cfg);
            authority_.setCurve(v, t, &ev); // 不可变契约:setCurve 深拷贝
        }
    }
    // 打印器重取活动版本曲线(编辑后打印头立即反映新曲线真身,ADR-005)。
    printer_.setCurves(authority_.activeCurves());
}

std::uint8_t ScvbOutputAudioProcessor::probeGroupsOnline()
{
    std::uint8_t bitmap = 0;

    // 本组:直接读已映射的本组 OutputSlot 判定(state==active → 本组在线;observer → 同组已有主 Output)。
    const auto ownState = session_.state();
    if (ownState == scvb::output::OutputClaimState::kActive || ownState == scvb::output::OutputClaimState::kObserver)
        bitmap |= static_cast<std::uint8_t>(1u << (groupId_ - 1));

    // 异组:只读探测(契约 §2.4;失败=0 位,不重试不报错)。与 Input / Monitor 同走 GroupProbe
    // (经 backend_ 的 openExistingReadOnly,尺寸 / magic / abi 校验都在那一处);本组位由上面判定,
    // 不交给探测(includeOwnGroup 取缺省 false)。
    bitmap |= scvb::probeGroupsOnline(backend_, static_cast<scvb::u32>(groupId_), scvb::steadyNowMs());
    return bitmap;
}

scvb::state::CrvsData ScvbOutputAudioProcessor::crvsSnapshot()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    return crvsData_;
}

std::vector<scvb::analysis::LeadRun> ScvbOutputAudioProcessor::leadTimelineSnapshot()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    leadRecorder_.drainInto(leadTimeline_);
    return leadTimeline_.runs();
}

ScvbOutputAudioProcessor::AnalysisConfigPair ScvbOutputAudioProcessor::analysisConfigWithApplied()
{
    // [SL-279] **一次取锁读全四个**。分成两个入口读的话,两次 ScopedLock 之间锁是放开的,
    // 「一次读全」就只是一句注释 —— 那正是当初给这两个值上锁时要根除的
    // 「看着有保护、其实没有」(复审第 1 轮点出)。半新半旧的一对会让 stale 派生式在那一帧
    // 算错(当前是新的、applied 还是旧的 ⇒ 徽标闪一下)。
    const juce::ScopedLock lock(lifecycleMutex_);
    return {runtime_.loudnessMode, runtime_.centerSlotPolicy, runtime_.appliedLoudnessMode,
            runtime_.appliedCenterSlotPolicy};
}

scvb::engine::PlayheadPod ScvbOutputAudioProcessor::playheadSnapshot() const
{
    scvb::engine::PlayheadPod pod{};
    // read 失败(写者正在写/读期间更新)时 pod 未被子写,保持零值 —— 是「撕裂混合值」,非「沿用上帧」;
    // 下一 25Hz tick 重读自愈(PR#55 建议④注释修正)。
    playheadShot_.read(pod);
    return pod;
}

scvb::engine::SetNameResult ScvbOutputAudioProcessor::setVersionName(int version, const juce::String& name,
                                                                     juce::String& effectiveOut)
{
    const juce::ScopedLock lock(lifecycleMutex_);

    std::string eff;
    const scvb::engine::SetNameResult result = scvb::engine::normalizeVersionName(version, name.toStdString(), eff);
    effectiveOut = juce::String::fromUTF8(eff.c_str());
    if (result == scvb::engine::SetNameResult::InvalidIndex)
        return result;
    if (crvsData_.versions[static_cast<std::size_t>(version - 1)].meta.name == eff)
        return result; // 未变,不产生空撤销事务

    scvb::output::commitCrvsTransaction(
        authority_.undoManager(), crvsData_, "Rename V" + juce::String(version),
        [&] { crvsData_.versions[static_cast<std::size_t>(version - 1)].meta.name = eff; },
        [] {}); // 改名不影响曲线,不 rebuild
    return result;
}

scvb::engine::CopyVersionResult ScvbOutputAudioProcessor::copyVersion(int src, int dst)
{
    const juce::ScopedLock lock(lifecycleMutex_);

    // [SL-484] 前置校验走 VersionStore::validateCopy(PRINT 拒绝 / 越界 / src==dst),
    // 不在这里另写一份。此前这里只判范围,PRINT 中途复制进活动版本会让打印器下一拍
    // 读到另一版的曲线。调用方把 RejectedPrint 映射成 `{rejected:"printing"}`。
    const auto check = authority_.validateCopy(src, dst, printer_.mode());
    if (check != scvb::engine::CopyVersionResult::Ok)
        return check;

    scvb::output::commitCrvsTransaction(
        authority_.undoManager(), crvsData_, "Copy V" + juce::String(src) + " -> V" + juce::String(dst),
        [&] {
            auto& d = crvsData_.versions[static_cast<std::size_t>(dst - 1)];
            const auto& s = crvsData_.versions[static_cast<std::size_t>(src - 1)];
            d.tracks = s.tracks; // 深拷贝段表(含 origin/locked)
            d.panCurve = s.panCurve;
            d.meta.copiedFrom = src; // name 不复制(保留目标名,J05)
            d.meta.copiedAtMs = static_cast<std::int64_t>(juce::Time::getCurrentTime().toMilliseconds());
        },
        [this] { rebuildAllCurves(); });
    return scvb::engine::CopyVersionResult::Ok;
}

scvb::state::SegmentEditResult ScvbOutputAudioProcessor::editSegment(int track,
                                                                     const scvb::state::SegmentEditArgs& args)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    // 结果门控:仅 Ok 才压入 undo 事务并 rebuild(PR#55 缺陷3)。
    return scvb::output::editSegmentTransactional(authority_.undoManager(), crvsData_, versionActive_, track, args,
                                                  [this] { rebuildAllCurves(); });
}

bool ScvbOutputAudioProcessor::setTrackManual(int ch, bool isPan, float value, int& replacedSegments,
                                              int& replacedLocked)
{
    const juce::ScopedLock lock(lifecycleMutex_);

    if (ch < 1 || ch > 15)
        return false;

    auto& track =
        crvsData_.versions[static_cast<std::size_t>(versionActive_ - 1)].tracks[static_cast<std::size_t>(ch - 1)];
    const int v = versionActive_;

    // —— [J85] 冻结语义修订:**两条通道,只有一条写曲线** ——
    //
    // ① 该维度**已冻结**(freeze 对应位=1)= 冻结中调整。静态值只存**参数面 + 冻结位**,
    //    曲线真身一个字节都不动。引擎权威下 DspArbiter 对冻结维度读的就是 rawPan/rawVol
    //    (DspArbiter.cpp §2.3),所以只写参数面照样出声 —— 那正是「写入自动化前的 preview」。
    // ② 该维度**未冻结** = 用户主动「设为手动」接管。把该轨**每一段的这一维**改写为常值、另一维
    //    原样保留([J131] / SL-180;此前是压成单段常值)+ 参数面,UI 随后把 freeze 位置 1
    //    (tab-tracks.js「拖动 = 接管手动」)。
    //
    // 为什么冻结通道必须停手:整表烘焙成「单段全时限常值」之后,解冻回曲线读到的仍是那条常值段,
    // 而再分析按 ADR-008 不覆盖 origin=user 段 —— 于是**一次冻结即永久锁死**,pan 再也回不到
    // 引擎分析曲线上(v5.3 A2 实测:解冻后 pan 永远停在冻结时的值,重新分析也不动)。
    // 冻结本就该是可逆的临时接管,「解冻即回引擎曲线继续运动」是它的定义,不是附加要求。
    //
    // 位解码走 FreezeBits.h 的共用口径:走哪条通道必须与 DspArbiter 读哪个面**同一个判定**,
    // 两份口径分叉就是「这边按未冻结写曲线、那边按已冻结读参数面」的错位(#106 复审建议⑥)。
    const auto* frzRaw = handles_.rawFrz[static_cast<std::size_t>(v - 1)][static_cast<std::size_t>(ch - 1)];
    const int frz = frzRaw != nullptr ? scvb::engine::freezeBitsOf(frzRaw->load(std::memory_order_relaxed)) : 0;
    const bool dimFrozen = scvb::engine::freezeHasDim(frz, isPan);

    // 冻结通道不替换任何段,`replaced*` 如实回 0(UI 的一次性确认条据此显示计数,
    // 报一个没发生的替换数就是骗用户;PR#55 建议⑤的「如实统计」同口径)。
    replacedSegments = 0;
    replacedLocked = 0;
    float applied = scvb::output::clampManualValue(isPan, value);

    // [SL-536 / J140] 两条通道都进撤销栈,都要知道参数面写之前是多少。
    const juce::String laneId = isPan ? scvb::params::panId(v, ch) : scvb::params::volId(v, ch);
    auto* laneParam = apvts.getParameter(laneId);
    const float laneOldNorm = laneParam != nullptr ? laneParam->getValue() : 0.0f;
    const juce::String freezeId = scvb::params::freezeId(v, ch);
    juce::String takeoverTxn; // 非空 = 本次走了接管通道,事务名(带流水号)

    if (!dimFrozen)
    {
        replacedSegments = static_cast<int>(track.segments.size());
        for (const auto& s : track.segments)
            if (scvb::state::segmentLocked(s.flags))
                ++replacedLocked; // 如实统计锁定段(PR#55 建议⑤)

        // [J131] / SL-180:只改被拖的那一维,另一维**逐段**保留原曲线(段边界不动)。此前压成
        // 单段常值、另一维从首段继承,拖一下音量卡箍就把整条 pan 曲线压平。构造与钳制口径见
        // makeManualDimSegments 头注(单测 SERVICE-5..8 直接断言该纯函数,接线格 HOST SL-180)。
        // [SL-548 / J162] 同一个函数给每段置上被拖那一维的手动位(flags bit3/bit4),读回链靠它判
        // 「哪一维是手动常值」,不再按值推断(接线格 HOST SL-548)。
        std::vector<scvb::state::Segment> next = scvb::output::makeManualDimSegments(track.segments, isPan, value);

        // 事务名带全局流水号:下面要把参数面与冻结位占位**追加进同一条事务**,UI 的冻结跟进到达时
        // 还要凭名字核对「栈顶仍是这一步」(见 uiEndParamGesture / pendingTakeover_)。
        takeoverTxn = "Track manual ch" + juce::String(ch) + " #" + juce::String(++undoSerial_);
        scvb::output::commitCrvsTransaction(
            authority_.undoManager(), crvsData_, takeoverTxn, [&] { track.segments = std::move(next); },
            [this] { rebuildAllCurves(); });
    }

    // 手动值还必须落到**参数面**,否则冻结维度上它根本驱动不了声音。
    //
    // 取值仲裁(DspArbiter §2.3)对冻结维度读的是 rawPan/rawVol(host 参数),不读曲线;
    // 打印器对冻结车道也只是把参数自己的当前值重写成平直线(#68),不采样曲线。而 UI 在
    // 「手动写回成功」之后会**自动把该维度的 freeze 位置 1**(tab-tracks.js「拖动 = 接管手动」)。
    // 于是:第一次手动改能生效(此时 freeze 还是 0,曲线权威),UI 随即置 1,**之后每一次手动改
    // 都只写进曲线、对声音毫无作用** —— 而旋钮照样跟手,因为读回值取自段表。这正是 v4 实测
    // P1-4「先测有效、稍后再调完全无效」。[J85] 之后这一路更是**唯一**的落点:冻结通道不写曲线。
    //
    // 契约 §1.16 把本函数定义为「**冻结(freeze 对应位=1)时的手动静态值**」,PARAMETERS §freeze
    // 定义冻结维度为「引擎不驱动、host/**手动**权威」—— 手动值要当权威,就得落在冻结维度真正
    // 读的那个平面上。
    if (auto* raw = isPan ? handles_.rawPan[static_cast<std::size_t>(v - 1)][static_cast<std::size_t>(ch - 1)]
                          : handles_.rawVol[static_cast<std::size_t>(v - 1)][static_cast<std::size_t>(ch - 1)];
        raw != nullptr)
    {
        const juce::String id = isPan ? scvb::params::panId(v, ch) : scvb::params::volId(v, ch);
        if (auto* p = apvts.getParameter(id))
        {
            // **必须包 gesture**:裸 setValueNotifyingHost 在宿主看来是一次没有起止的孤立写入 ——
            // Cubase 这类宿主要么把它记成一个孤立自动化点、要么在自动化 Read 档下当场把值顶回去
            // (那样这条修复根本不生效)。begin/end 把它标成一次完整的用户编辑,宿主才会接受。
            // 这一点与 §1.16「零 gesture」的字面冲突,已在变更文档里作为裁定②登记。
            // [SL-187] **必须包自写标记**(§3.5 层 2,与打印器自己的写入同款):
            // `v{v}_t{t:02d}_pan/_vol` 是打印车道参数,HostEchoListener 挂在 APVTS 上。不置这一位,
            // 我们**自己**这次写入会在引擎权威(ARMED/PRINT)下被当成「宿主自动化正在回写」
            // 记进 host echo,UI 把用户刚拖完的旋钮灰显掉。
            // [SL-536] 两件事都由 paramWriter 做(撤销 / 重做走同一个 writer),并在 PRINT 区间里
            // 打印器已开着这条车道的 gesture 时不再嵌套 begin/end(#311 复审【重要】)。
            paramWriter(id)(p->convertTo0to1(applied)); // 工程值 → 归一化(§1.13 同款)
        }
    }

    // [SL-536 / J140] 撤销步。参数面上面已经写过了(写法原样不动),这里只记账:动作一律
    // alreadyApplied,压栈不再写第二次。撤销 / 重做经 paramWriter 写回 —— 与上面同一条宿主通路。
    auto& um = authority_.undoManager();
    const float laneNewNorm = laneParam != nullptr ? laneParam->getValue() : laneOldNorm;
    if (takeoverTxn.isNotEmpty())
    {
        // ③ 接管通道:追加进 commitCrvsTransaction 刚开的那条事务(它 beginNewTransaction 之后
        // 的每一次 perform 都归这一条,SegmentEditService.h 的 AppliedAnalysisAction 同款)。
        // 一次 Ctrl+Z = 段表 + 参数面 + 冻结位一起回到拖之前(§1.16 撤销行)。
        if (laneParam != nullptr)
            um.perform(new scvb::output::ParamWriteAction(paramWriter(laneId), laneOldNorm, laneNewNorm,
                                                          /*alreadyApplied=*/true));
        if (auto* frzParam = apvts.getParameter(freezeId))
        {
            // 冻结位占位:此刻 UI 还没把位置上(它在收到本次回执后才发,tab-tracks.js sendManual),
            // 先压「旧 == 新」的空动作,UI 那一下到了由 uiEndParamGesture 把新值填进来。
            auto* placeholder = new scvb::output::ParamWriteAction(paramWriter(freezeId), frzParam->getValue(),
                                                                   frzParam->getValue(), /*alreadyApplied=*/true);
            um.perform(placeholder);
            pendingTakeover_ = {freezeId, frz, isPan ? 1 : 2, takeoverTxn, placeholder};
        }
        lastUndoStep_ = {};
    }
    else if (laneParam != nullptr && std::abs(laneNewNorm - laneOldNorm) > kUndoSameNormEps)
    {
        // ① 冻结通道:只改了参数面,压一步参数改动。不并(UI 已按 MANUAL_COMMIT_MS 防抖成一次提交)。
        pushUndoStep(std::make_unique<scvb::output::ParamWriteAction>(paramWriter(laneId), laneOldNorm, laneNewNorm,
                                                                      /*alreadyApplied=*/true),
                     "Track manual (frozen) ch" + juce::String(ch), juce::String());
    }
    return true;
}

bool ScvbOutputAudioProcessor::setPanCurve(std::optional<int> version, const std::vector<scvb::PanCurvePoint>& points)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    const int target = version.value_or(versionActive_); // 没给版本 = 写此刻的激活版本,必须在锁内取
    // [#272 / SL-451] 过期提交在这里拦:切版本是同步的,而 UI 要等 scvb.state 回声才知道,这之间
    // 送来的点表属于旧版本,照写就是整表覆盖新版本。必须与下面的写入同一次持锁 —— 放锁再写,
    // 中间插进一次切版本,比对就白做。versionActive_ 恒在 1..kNumVersions 内,越界也由这一行挡下
    // (public API 防 UB,PR#55 建议②)。
    if (target != versionActive_)
        return false;
    scvb::output::commitCrvsTransaction(
        authority_.undoManager(), crvsData_, "Set pan curve",
        [&] { crvsData_.versions[static_cast<std::size_t>(target - 1)].panCurve = points; },
        // pan_curve 确实不参与 CurveEvaluator(它不是时间线上的段,是 P→dB 的静态映射),但它
        // **要进实时链**(02 §8.1 步骤 5)。所以这里要 rebuild:`rebuildAllCurves` 里的
        // `authority_.setPanCurve` 会把新点列表烘成 LUT 并发快照。
        // 走这个回调而不是直接调 setPanCurve,是为了**撤销/重做**也走同一条路 ——
        // commitCrvsTransaction 的 onChanged 在 undo/redo 时同样会被调用。
        [this] { rebuildAllCurves(); });
    // [J157] 松手即收掉拖动预览。点表真的变了时,上面 rebuild 里 authority_.setPanCurve 已经撤过
    // (并在点表与最后一份预览相同时沿用了那张表);这一行管的是**点表没变**的那一种 —— 拖出去又
    // 拖回原处松手:已提交曲线一个字节没动、no-op 路不碰预览,不在这里撤的话最后那份预览会一直
    // 留在音频里,而松手之后再也没有人会撤它。
    authority_.cancelPanCurvePreview();
    return true;
}

scvb::output::OutputAuthority::PanCurvePreviewRequest
ScvbOutputAudioProcessor::previewPanCurve(int version, const std::vector<scvb::PanCurvePoint>& points)
{
    using Req = scvb::output::OutputAuthority::PanCurvePreviewRequest;
    Req r = Req::accepted;
    bool pending = false;
    {
        const juce::ScopedLock lock(lifecycleMutex_);
        r = authority_.requestPanCurvePreview(version, points);
        if (r != Req::accepted)
            return r;
        // 先就地试一次:闸门开着的话这一拍就发出去,不必等定时器(拖动的第一下零额外延迟)。
        pending = authority_.pumpPanCurvePreview(static_cast<double>(scvb::steadyNowMs()));
    }
    if (pending)
    {
        if (panPreviewTimer_ == nullptr)
        {
            panPreviewTimer_ = std::make_unique<juce::TimedCallback>([this] {
                bool stillPending = false;
                {
                    const juce::ScopedLock lock(lifecycleMutex_);
                    stillPending = authority_.pumpPanCurvePreview(static_cast<double>(scvb::steadyNowMs()));
                }
                // 自停放在锁外:stopTimer 与 releaseResources 那条「先停定时器再取锁」同一纪律。
                // 没有待发了(发出去 / 被提交或 cancel 撤掉 / 换了版本)就停;否则下一拍再试 ——
                // **这一条是「手指停在半路也听得到最后那一下」的全部依据**。
                if (!stillPending)
                    panPreviewTimer_->stopTimer();
            });
        }
        if (!panPreviewTimer_->isTimerRunning())
            panPreviewTimer_->startTimer(kPanPreviewRetryMs);
    }
    return r;
}

void ScvbOutputAudioProcessor::cancelPanCurvePreview()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    authority_.cancelPanCurvePreview();
    // 定时器不在这里停:下一拍它看到没有待发就自停(与上面同一处判据,不另写一份)。
}

bool ScvbOutputAudioProcessor::panCurvePreviewPending()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    return authority_.panCurvePreviewPending();
}

bool ScvbOutputAudioProcessor::setTransitionRamp(float ms)
{
    const juce::ScopedLock lock(lifecycleMutex_);
    // [SL-416] 值域取 codec 常量(§1.20:20..300)—— 本处此前是 `jlimit(20.0f, 300.0f, ...)` 字面量,
    // 与桥面 `handleSetTransitionRamp` 里那个 `80.0f`、web 滑杆各写一份,本卡收成一处。
    const float clamped = juce::jlimit(static_cast<float>(scvb::state::kOutputTransitionRampMsMin),
                                       static_cast<float>(scvb::state::kOutputTransitionRampMsMax), ms);
    if (runtime_.transitionRampMs == clamped)
        return false; // 未变,不重建

    runtime_.transitionRampMs = clamped;
    rebuildAllCurves(); // 新 ramp 立即烘焙进 CurveEvaluator 并重新发布(PR#55 第5轮缺陷2)
    return true;
}

bool ScvbOutputAudioProcessor::setAnalysisConfig(const juce::String& loudnessMode, const juce::String& centerSlotPolicy,
                                                 bool hasLoudness, bool hasCenter)
{
    // 复评重要①:持 lifecycleMutex_ 写 runtime_.loudnessMode/centerSlotPolicy,与 getStateInformation
    // (同锁读)串行化,消除 juce::String COW 跨线程竞态。传入值已由桥层白名单校验。
    const juce::ScopedLock lock(lifecycleMutex_);
    bool changed = false;
    if (hasLoudness)
    {
        changed |= loudnessMode != runtime_.loudnessMode;
        runtime_.loudnessMode = loudnessMode;
    }
    if (hasCenter)
    {
        changed |= centerSlotPolicy != runtime_.centerSlotPolicy;
        runtime_.centerSlotPolicy = centerSlotPolicy;
    }
    if (changed)
        ++runtime_.configSeq; // PR#55 缺陷4:变化才 bump
    return changed;
}

// [SL-531] 撤销 / 重做真的动了栈 ⇒ 丢弃已排未到点的松手档重分段防抖。
//
// 不丢的话:拖完 Tab3 参数滑杆松手、300ms 内按 Ctrl+Z,防抖随后到点,重分段落在**撤销后**
// 的段表上并作为新事务入栈 —— juce::UndoManager 语义下新事务清空重做栈,刚撤掉的那一步
// 连 Ctrl+Shift+Z 都找不回来(web 侧 [SL-469] 修过的同一种症状,那边够不着这里的计时器)。
//
// 选「丢弃」而不是 web 侧 settlePendingEdits 那种「先冲刷再撤销」:这里的冲刷 = 立刻
// startAnalysis,而分析是后台作业、落地在撤销**之后**,撤销弹出的仍是更早那一步,冲刷
// 换不来「撤掉的就是刚才那一下」。代价:参数值(全局 runtime,不进撤销栈)保留新值,段表
// 不按它重算 —— 要应用得再点一次分析或再动一下滑杆。
// 只在返回 true 时丢:栈上什么都没动,就没有「落进撤销后」这回事,防抖照常到点。
//
// [SL-532] 同一处还作废**已经在跑**的分析([J110] 用户裁定「取消」):防抖已到点、或用户手点
// 「分析」之后按撤销,那一趟随后会作为新事务落进撤销后的状态并清空重做栈 —— 与上面防抖那条
// 同一种症状,只是晚了一步。作废形状照 setStateInformation 载入那处(见 abandonAnalysisInFlight
// 头注),与切版本、载入工程一样结果整份丢弃。同样只在返回 true 时做:栈空的撤销什么都没改,
// 在途分析照常落地。
bool ScvbOutputAudioProcessor::undo()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    const bool ok = authority_.undoManager().undo();
    if (ok)
    {
        resetUndoTracking(); // [SL-536] 栈顶换了:合并窗与接管占位都不再指向栈顶
        discardPendingResegment();
        abandonAnalysisInFlight(); // [SL-532] undo
    }
    return ok;
}

bool ScvbOutputAudioProcessor::redo()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    const bool ok = authority_.undoManager().redo(); // 同 undo():重做后落地同样会清掉剩下的重做栈
    if (ok)
    {
        resetUndoTracking(); // [SL-536] 同 undo()
        discardPendingResegment();
        abandonAnalysisInFlight(); // [SL-532] redo
    }
    return ok;
}

// ============================================================================
// 分析作业(§1.6/§1.7):后台线程跑 AnalysisPipeline,完成后回消息线程写 CRVS。
// ============================================================================

// 线程体只吃**快照**:起线程前在 [M] 持锁把范围内的特征切片拷出来,此后不再触碰
// FrameStore / runtime state / crvsData_ —— 分析期间用户照样可以采集、改配置、切 tab。
class ScvbOutputAudioProcessor::AnalysisJob final : public juce::Thread
{
public:
    AnalysisJob(ScvbOutputAudioProcessor& owner,
                std::array<scvb::analysis::PipelineTrackFeatures, scvb::engine::kNumTracks> features,
                scvb::analysis::PipelineConfig config, std::uint32_t generation, std::int64_t hopSamples,
                std::uint64_t applyFirstHop, std::uint64_t applyLastHop, std::uint16_t unfreezeMask)
        : juce::Thread("scvb-analysis"), owner_(owner), features_(std::move(features)), config_(config),
          generation_(generation), hopSamples_(hopSamples), applyFirstHop_(applyFirstHop), applyLastHop_(applyLastHop),
          unfreezeMask_(unfreezeMask)
    {
    }

    void run() override
    {
        auto result = scvb::analysis::runAnalysisPipeline(
            features_, config_,
            // 进度是 atomic:本回调在 [W],读点在 [M] 的 25Hz emit。
            [this](float p) { owner_.runtime_.analysisProgress.store(p, std::memory_order_relaxed); },
            [this] { return threadShouldExit(); });

        if (threadShouldExit())
        {
            return; // 取消:结果整份丢弃,不碰 CRVS
        }

        // 交接给 [M]:结果放进槽 + 触发 AsyncUpdater。**不用裸 callAsync 捕获 owner 指针** ——
        // 那条路在「分析在途时删插件」下会把回调打在已析构对象上(见析构函数头注)。
        // AsyncUpdater 归 processor 自己所有,析构里 join + cancelPendingUpdate 能把它彻底堵死。
        {
            const juce::ScopedLock lock(owner_.pendingMutex_);
            owner_.pendingAnalysis_.result = std::move(result);
            // [SL-399] 交出去的**不是** `config_.rangeStartSample/EndSample`(那是**计算**窗,
            // 现在恒为整条时间线),而是这一趟的**写回**窗:`finishAnalysis` →
            // `applyAnalysisSegments` 的 `outsideRange` 与段 diff 都读它。
            //
            // [SL-399 R3] 乘这一下用的是**本作业自己的** `hopSamples_`(构造时从 `startAnalysis`
            // 带过来的那一把尺子),不是交接时刻重新 `featHopSeconds() * sampleRate_` 现算的 ——
            // 宿主在分析在途期间改采样率时,后者与构造写回窗时用的不是同一个数。
            // hop 对原样带走给 vadP 那一侧,那边不做除法。
            //
            // [SL-399 R9] 窗的两个下标也是**本作业自己的成员**(与 `hopSamples_` 挨着),
            // 不再读 `owner_` 上的成员:那对成员在 `[M]` 上写、这里在 `[W]` 上读,
            // 中间**不是同一把锁**(`pendingMutex_` vs `lifecycleMutex_`)—— 一对非原子
            // `std::uint64_t` 上的真实数据竞争。搬进作业对象之后,「写回窗随作业走」
            // 就是**结构上的事实**,不是靠 `generation_` 判废来兜。
            owner_.pendingAnalysis_.rangeStartSample = static_cast<std::int64_t>(applyFirstHop_) * hopSamples_;
            owner_.pendingAnalysis_.rangeEndSample = static_cast<std::int64_t>(applyLastHop_) * hopSamples_;
            owner_.pendingAnalysis_.applyFirstHop = applyFirstHop_;
            owner_.pendingAnalysis_.applyLastHop = applyLastHop_;
            owner_.pendingAnalysis_.generation = generation_;
            owner_.pendingAnalysis_.clearManual = owner_.analysisClearManual_;
            owner_.pendingAnalysis_.fullScope = owner_.analysisFullScope_;
            owner_.pendingAnalysis_.resegmentReason = owner_.analysisResegmentReason_;
            owner_.pendingAnalysis_.analyzedTracks = owner_.analysisTracksMask_;
            // [SL-414 第 2 推] 段表兜底的两个入参同样**随作业走**(R3/R9 同款):值 = 本作业
            // `config_.segmentation.minSegmentMs` / `config_.sampleRate`(startAnalysis 装配),
            // 写回时刻不在 `runtime_`/`sampleRate_` 上重取。
            owner_.pendingAnalysis_.minSegmentMs = config_.segmentation.minSegmentMs;
            owner_.pendingAnalysis_.sampleRate = config_.sampleRate;
            owner_.pendingAnalysis_.unfreezeMask = unfreezeMask_; // [SL-491] 随作业走
            owner_.pendingAnalysis_.valid = true;
        }
        owner_.triggerAsyncUpdate();
    }

private:
    ScvbOutputAudioProcessor& owner_;
    std::array<scvb::analysis::PipelineTrackFeatures, scvb::engine::kNumTracks> features_;
    scvb::analysis::PipelineConfig config_;
    std::uint32_t generation_ = 0;
    // [SL-399 R3] 本作业起跑时那把尺子(startAnalysis 的局部量),写回窗的样本换算只认它。
    std::int64_t hopSamples_ = 0;
    // [SL-399 R3/R9] **写回窗**(hop 栅格上的半开区间 `[first, last)`),与作业的**计算窗**
    // 分开:计算窗一律放到整条已采集时间线(与「分析(全部)」同形,连续性锚与区间切分才和
    // 全量分析一致),而写回仍按 scope 的 [startS,endS] —— `applyAnalysisSegments` 的
    // `outsideRange` 读的就是按 `hopSamples_` 乘出来的样本对。
    // 不这么分的话,单段「恢复自动」会拿「当前参数值」当首区间锚、且前面没有任何区间,
    // 解出来的 pan/vol 与全量分析对该段给出的值不同(用户 v5.6.13 实测:−20/−0.2 → −60/−0.9)。
    //
    // **真源是 hop,不是样本**:原先样本对存在 processor 上、由 `finishAnalysis` 拿自己那一刻的
    // `sampleRate_` 反算回 hop —— `prepareToPlay` 并不取消在途作业(它只取锁再
    // `sampleRate_.store(...)`),宿主在分析跑着时改采样率,那一乘一除就不是同一个基数,
    // 「整除无损」当场变假话,裁出来的 vadP 窗整体漂掉(或 `hi <= lo` 静默一个 hop 都不写)。
    // 现在两个下标随作业走,「窗落在 hop 栅格上」是结构上的事实:乘一次(交接处,用本作业的
    // `hopSamples_`)给段表面用,vadP 那一侧直接用 hop 下标,不再有除法。
    //
    // [SL-399 R9/R12] **边界**(别把上面那两句读成「采样率这一族已经收干净了」):
    //   · 交接乘出来的那对样本数,与既有段表 `t0Samples/t1Samples` 在「宿主中途改采样率」时
    //     仍**不同域** —— 与改造前同形、非本卡引入;采样率一变整张段表的样本域就失效是
    //     更上层的问题,不在这里兜。
    //   · 本作业对象是 `[W]` 独占的:成员只在构造时写、`run()` 里读,`[M]` 一个字节都不碰。
    std::uint64_t applyFirstHop_ = 0;
    std::uint64_t applyLastHop_ = 0;
    // [SL-491] 落地时要清冻结位的轨(见 PendingAnalysis::unfreezeMask)。同上:构造时写、run() 里读。
    std::uint16_t unfreezeMask_ = 0;
};

// 退休作业的回收(定义必须在 AnalysisJob 类之后:unique_ptr 析构与 stopThread 都要完整类型)。
void ScvbOutputAudioProcessor::reapRetiredJobs()
{
    // 非阻塞:线程还在跑就留到下一拍。juce::Thread 的析构要求线程已停,故只析构停了的。
    for (auto it = retiredJobs_.begin(); it != retiredJobs_.end();)
    {
        if ((*it) != nullptr && (*it)->isThreadRunning())
        {
            ++it;
            continue;
        }
        it = retiredJobs_.erase(it);
    }
}

void ScvbOutputAudioProcessor::joinRetiredJobs()
{
    for (auto& job : retiredJobs_)
    {
        if (job != nullptr)
        {
            job->stopThread(2000);
        }
    }
    retiredJobs_.clear();
}

void ScvbOutputAudioProcessor::handleAsyncUpdate()
{
    PendingAnalysis pending;
    {
        const juce::ScopedLock lock(pendingMutex_);
        if (!pendingAnalysis_.valid)
        {
            return;
        }
        pending = std::move(pendingAnalysis_);
        pendingAnalysis_ = PendingAnalysis{};
    }

    // 代号不符 = 这份结果所属的作业已经被取消(或已被新作业顶替)→ 整份丢弃,不碰 CRVS。
    // [SL-490/SL-491 复审] 比对与落地**在同一把 lifecycleMutex_ 下**:setStateInformation 持这把锁
    // bump 代号,而它未必在消息线程。锁外比对会留一条交错 ——「比对通过 → 等锁 → 对方载入完新工程
    // → 落地」,作废的结果照样写进新工程。CriticalSection 可重入,finishAnalysis 里再取一次无妨。
    const juce::ScopedLock lock(lifecycleMutex_);
    if (pending.generation != analysisGeneration_.load(std::memory_order_acquire))
    {
        return;
    }
    finishAnalysis(std::move(pending.result), pending.rangeStartSample, pending.rangeEndSample, pending.applyFirstHop,
                   pending.applyLastHop, pending.clearManual, pending.fullScope, pending.resegmentReason,
                   pending.analyzedTracks, pending.minSegmentMs, pending.sampleRate, pending.unfreezeMask);
}

ScvbOutputAudioProcessor::AnalyzeAccepted ScvbOutputAudioProcessor::previewAnalysis(std::uint16_t tracksMask,
                                                                                    double startS, double endS)
{
    AnalyzeAccepted a;
    if (!(endS > startS))
    {
        return a; // ok=false + affected 全 0(§1.6 拒绝态行,不带 reason)
    }
    const juce::ScopedLock lock(lifecycleMutex_);
    const double hopS = featHopSeconds();
    // [SL-242] hop 窗与 `startAnalysis` **同一个纯函数**。dry-run 的用途就是给 UI 判
    // 「这颗钮点不点得动」(§1.5/§1.6 的 disabled 判据),两侧量化口径一分叉,就会出现
    // 「预览说有 1 轨、真跑回 {ok:false, affected:{0,0,0}}」—— 钮亮着、点了没反应,
    // 正是这一族缺陷的老形状。窄于一个 hop 的范围在两侧都判空。
    const auto hopWindow = scvb::output::analyzeHopWindow(startS, endS, hopS);
    if (!hopWindow.valid())
    {
        return a;
    }
    const scvb::analysis::HopRange range{hopWindow.firstHop, hopWindow.lastHop};

    // [SL-193] 段的范围过滤要用样本域(Segment::t0/t1 是 samples)。sr<=0 = 还没 prepare,
    // 此时既没有覆盖也没有可比对的时间基,按「无数据」回全 0(与上面两条早退同档)。
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    if (!(sr > 0.0))
    {
        return a;
    }
    // [SL-242 复审【建议】②/④] 段相交判据也跟 hop 窗同源,不再用未量化的秒值。
    // 真跑那侧 `applyAnalysisSegments` 判 outsideRange 用的就是 `firstHop * hopSamples`
    // / `lastHop * hopSamples`;这里若按 llround(startS * sr) 算,「只与两端不足一个
    // hop 的边角相交」的段会被 dry-run 多算进 intervals / manualKept,真跑却判 outside
    // 原样保留 —— 两个数对不上,正是本函数头注里 [SL-193] 修过的那一族。差值 < 10ms,
    // 但本卡的立论就是「两侧量化口径不许分叉」,自己先守住。
    // `hopSamples <= 0` 守卫与 `startAnalysis`(:2679)对称补齐(#161 复审二轮【建议】):
    // 它为 0 时 rangeS0 == rangeS1 == 0 ⇒ 所有段判 outside ⇒ `manualKept` 恒 0,
    // 而改动前的 `llround(startS * sr)` 不会退化成恒 0 —— 这条退化是同源化顺带引入的。
    // 真实采样率下够不着(sr >= 8k ⇒ hopSamples >= 80),纯对称性:两个入口对同一个
    // 退化输入要给同一个答案,不能一个早退、一个悄悄算出一组全 0 的影响面。
    const std::int64_t hopSamplesPv = static_cast<std::int64_t>(std::llround(hopS * sr));
    if (hopSamplesPv <= 0)
    {
        return a;
    }
    const std::int64_t rangeS0 = static_cast<std::int64_t>(hopWindow.firstHop) * hopSamplesPv;
    const std::int64_t rangeS1 = static_cast<std::int64_t>(hopWindow.lastHop) * hopSamplesPv;
    // [SL-535] 与 `startAnalysis` 同一条参与判据:此刻没连上 Input 的轨不计(它的旧采集数据
    // 不进分析)。dry-run 与真跑口径分叉 = 预览说有 1 轨、真跑被拒,见上面 [SL-242] 那段。
    const std::uint16_t connMask = connectedForDisplayMask(scvb::steadyNowMs());

    for (int t = 0; t < 15; ++t)
    {
        if (tracksMask != 0 && (tracksMask & (1u << t)) == 0)
        {
            continue;
        }
        if (!runtime_.channels[static_cast<std::size_t>(t)].enabled)
        {
            continue;
        }
        if ((connMask & (1u << t)) == 0)
        {
            continue; // [SL-535] 未连接:有旧采集数据也不计
        }
        if (session_.frameStore().channel(static_cast<scvb::u32>(t + 1)).coveredHops(range) == 0)
        {
            continue; // 该轨在本范围内无覆盖 ⇒ 三个数一个都不贡献(口径同 mock affectedOf)
        }
        ++a.tracks;
        // 用户段(user_edited / locked)重分析不覆盖(ADR-008)—— 如实计数供确认条显示。
        const auto& segs = crvsData_.versions[static_cast<std::size_t>(versionActive_ - 1)]
                               .tracks[static_cast<std::size_t>(t)]
                               .segments;
        for (const auto& s : segs)
        {
            // [SL-193] 两处修正,合起来才让 §1.5 的三个数在真机上说人话:
            //
            // ① **`intervals` 此前从没被赋过值** —— 只填 tracks/manualKept,`intervals`
            //    一路留在成员初值 0。桥面把这个 0 原样回给 web,而 web 的「重分析选区」
            //    判据当时正是 `intervals > 0` ⇒ 真机上这颗钮**恒灰**,且影响预览行恒报
            //    「将影响 0 区段」(用户 v5.4 实测:「为什么重分析选区一直是灰色的?」)。
            //    mock 的 affectedOf() 一直算得好好的,所以 web-preview 里永远复现不出来
            //    —— 典型的 mock/native 对不齐。口径取 mock 同款:**范围内、且该轨有覆盖的
            //    已有段数**(§1.5「只算 range ∩ coverage 与已有段相交」)。
            // ② **manualKept 此前不过滤范围**,把整条轨的用户段全数进来 —— dry-run 报的
            //    「{k} 处手动编辑将保留」于是恒大于事后 diff.kept,两个数对不上。
            //
            // 半开区间 [t0, t1) 与 [rangeS0, rangeS1) 相交:t1 > rangeS0 ∧ t0 < rangeS1。
            if (!(s.t1 > rangeS0 && s.t0 < rangeS1))
            {
                continue;
            }
            ++a.intervals;
            if (scvb::state::segmentOrigin(s.flags) != scvb::state::SegmentOrigin::Auto ||
                scvb::state::segmentLocked(s.flags))
            {
                ++a.manualKept;
            }
        }
    }
    a.ok = a.tracks > 0;
    return a;
}

// [SL-255] 松手档防抖:排一次(重复调用就重排,取消上一次)。调用方 = [M] 的两个 setter。
//
// 抑制条件按契约 §1.18 逐字 —— **只有** PRINT 态或分析进行中([J47])。排的时候看一次、
// 到点再看一次:那 300ms 里用户完全可能按下播放或点了「分析」。抑制时**不排**,UI 退回
// 显式「应用到分段(重分析)」按钮,与契约描述一致。
void ScvbOutputAudioProcessor::armResegment(AnalysisDoneReason reason)
{
    if (reason == AnalysisDoneReason::None)
        return;
    const juce::ScopedLock lock(lifecycleMutex_);
    if (analysisRunning() || printer_.mode() == scvb::engine::AuthorityMode::Print)
    {
        resegmentDueAtMs_ = 0; // 抑制:连同已排的一起撤掉
        resegmentReason_ = AnalysisDoneReason::None;
        return;
    }
    resegmentDueAtMs_ = scvb::steadyNowMs() + kResegmentDebounceMs;
    resegmentReason_ = reason;
}

// [SL-255] 到点检查。挂在 25Hz timerCallback 上,分辨率 40ms —— 所以「300ms」实际落在
// 300~340ms;契约说的是防抖**时长**,不是精确定时器。
//
// 为什么不挂 editor 的 emitTick:那一拍被 bridgeReady_ 门着,编辑器一关就停 —— 而用户
// 完全可以拖完滑杆立刻关窗,防抖不该跟着死。
//
// ⚠ 调用方(timerCallback)**已持** lifecycleMutex_,而下面 capturedExtentSeconds() 与
// startAnalysis() 各自还会再取一次 —— 这靠的是 juce::CriticalSection **可重入**。
// 这一句是显式记账:哪天把它换成非重入的锁,这里会死锁。
void ScvbOutputAudioProcessor::tickResegmentDebounce(std::int64_t nowMs)
{
    if (resegmentDueAtMs_ == 0 || nowMs < resegmentDueAtMs_)
        return;
    const auto reason = resegmentReason_;
    resegmentDueAtMs_ = 0;
    resegmentReason_ = AnalysisDoneReason::None;

    // 到点复检:排的时候不在 PRINT / 不在分析,不代表现在还不在。
    if (analysisRunning() || printer_.mode() == scvb::engine::AuthorityMode::Print)
        return;

    // 范围与「点分析」的 "all" 档同一把尺子:follow 取整条已采集时间线,manual/daw_loop
    // 取用户设的区间。轨维不限(0 = 全轨),与 mock 的 allChannels() 同口径。
    const scvb::output::AnalyzeRange r = scvb::output::analyzeAllRange(runtime_.rangeMode, runtime_.rangeStartS,
                                                                       runtime_.rangeEndS, capturedExtentSeconds());

    // ⚠ 恒传 clearManual=false:契约 §1.18「仅改写 origin=auto 且未 locked 的段」([J34])
    // —— applyAnalysisSegments 在 false 档的保留判据(locked || origin != Auto)正是这一条,
    // 逐字同义。传 true 会连用户段一起铲掉,还会写 freeze 参数(带 host gesture),两条都违约。
    pendingResegmentReason_ = reason;
    // [SL-279 复审] `fullScope` 与 `parseAnalyzeScope` 的 `"all"` 分支**读同一个字段**:两条路
    // 调的是同一个纯函数、传的是同一组实参(`analyzeAllRange(rangeMode, rangeStart, rangeEnd,
    // capturedExtent)` + `tracksMask=0`),旁边那句「范围与『点分析』的 "all" 档同一把尺子」说的
    // 就是它 —— 所以「这一轮算不算全量」也该由那把尺子答,而不是各自现算。
    // 松手重分段必须能前移:漏了它就残留一条与本卡同类的误报 —— 改档 ⇒ 徽标亮 ⇒ 拖 VAD/分段滑杆
    // 松手 ⇒ 用新档把整条时间线整表重算替换 ⇒ 段表已全是新口径,徽标却还亮,用户点「重新分析」
    // 产出一个字节不变。而范围档下 `wholeTimeline` 为假,这里同样不前移(§1.21)。
    const auto accepted = startAnalysis(0, r.startS, r.endS, /*clearManual=*/false, /*fullScope=*/r.wholeTimeline);
    if (!accepted.ok)
        pendingResegmentReason_ = AnalysisDoneReason::None; // 没起来就别留着脏 reason
}

// ============================================================================
// [J146] 拖动档预览(契约 §1.18/§1.19;事件 §2.10)。设计与边界见头文件 VadPreviewState 那段头注。
// ============================================================================
void ScvbOutputAudioProcessor::requestVadPreview()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    vadPreviewLastUseMs_ = static_cast<std::int64_t>(scvb::steadyNowMs()); // 待算期间别让空闲收尾误收
    if (scvb::analysis::vadPreviewComputeDue(juce::Time::getMillisecondCounterHiRes(), vadPreviewLastComputeStartMs_,
                                             vadPreviewLastComputeCostMs_,
                                             static_cast<double>(vadPreviewMinGapForTestMs_)))
    {
        vadPreviewPending_ = false;
        previewVadSegmentation();
    }
    else
    {
        vadPreviewPending_ = true; // 合并:只记「有待算」,25Hz 定时器按最新参数补算
    }
}

void ScvbOutputAudioProcessor::tickVadPreviewPending()
{
    if (!vadPreviewPending_)
        return;
    if (!scvb::analysis::vadPreviewComputeDue(juce::Time::getMillisecondCounterHiRes(), vadPreviewLastComputeStartMs_,
                                              vadPreviewLastComputeCostMs_,
                                              static_cast<double>(vadPreviewMinGapForTestMs_)))
        return;
    vadPreviewPending_ = false;
    previewVadSegmentation();
}

const ScvbOutputAudioProcessor::VadPreviewState& ScvbOutputAudioProcessor::previewVadSegmentation()
{
    const juce::ScopedLock lock(lifecycleMutex_);
    const auto nowMs = static_cast<std::int64_t>(scvb::steadyNowMs());
    vadPreviewLastUseMs_ = nowMs;
    // 本次重判决的起点与耗时(自适应占空比的输入,见 `vadPreviewComputeDue`)。任何返回路径都记。
    struct ComputeMark
    {
        double* start;
        double* cost;
        double t0;
        ~ComputeMark()
        {
            *start = t0;
            *cost = juce::Time::getMillisecondCounterHiRes() - t0;
        }
    } mark{&vadPreviewLastComputeStartMs_, &vadPreviewLastComputeCostMs_, juce::Time::getMillisecondCounterHiRes()};

    // 窗:与 `tickResegmentDebounce` → `startAnalysis` **同一把尺子**(范围档 + 已采集时间线 →
    // 计算窗 / 写回窗)。预览回答的是「松手那一趟会怎么判」,窗不同就不是那一趟了。
    const double hopS = featHopSeconds();
    const double extentS = capturedExtentSeconds();
    const scvb::output::AnalyzeRange r =
        scvb::output::analyzeAllRange(runtime_.rangeMode, runtime_.rangeStartS, runtime_.rangeEndS, extentS);
    const auto windows = scvb::output::analysisWindows(r.startS, r.endS, extentS, hopS);
    if (windows.rejects)
    {
        dropVadPreviewLocked(); // 写集为空:松手那一趟也会被拒,没有可预览的东西
        return vadPreview_;
    }
    const std::uint64_t firstHop = windows.compute.firstHop;
    const std::uint64_t lastHop = windows.compute.lastHop;
    std::uint64_t applyFirst = std::max(windows.apply.firstHop, firstHop);
    std::uint64_t applyLast = std::min(windows.apply.lastHop, lastHop);
    const std::size_t numHops = static_cast<std::size_t>(lastHop - firstHop);
    // 与 `startAnalysis` 那道分配上限同源(`analysisWindows` 已判过,这里只为 resize 前就地再断一次)。
    if (numHops == 0 || numHops > static_cast<std::size_t>(scvb::output::kMaxHop) || applyLast <= applyFirst)
    {
        dropVadPreviewLocked();
        return vadPreview_;
    }

    // ---- 写回集 + 缓存新旧 -------------------------------------------------------------------
    // [SL-535] 与 `startAnalysis` 同一条参与判据:此刻没连上 Input 的轨不进写回集(它的段表松手后
    // 一个字节不动,预览也就不画它)。与 `previewAnalysis` 一样各自采一次时钟 —— 其间连接态变了,
    // 后果只是这一帧预览与松手那一趟差一条轨,下一次拖动调用即对齐。
    const std::uint16_t connMask = connectedForDisplayMask(scvb::steadyNowMs());
    const scvb::analysis::HopRange applyHops{applyFirst, applyLast};
    const bool windowSame = firstHop == vadPreviewCacheFirstHop_ && lastHop == vadPreviewCacheLastHop_;
    std::array<bool, scvb::engine::kNumTracks> inSet{};
    bool anyValid = false;
    bool needRebuild = false;
    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        const auto ti = static_cast<std::size_t>(t);
        const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        // 写回集判据与 `startAnalysis` 的预扫逐字同款(enabled ∧ 此刻已连接 ∧ 写回窗内有覆盖;松手档
        // tracksMask=0)。
        inSet[ti] = runtime_.channels[ti].enabled && (connMask & (1u << t)) != 0 && frames.coveredHops(applyHops) != 0;
        // 只数写回集里的轨(判据与理由见 `vadPreviewRebuildThrottled` 的头注)。
        anyValid = anyValid || (inSet[ti] && vadPreviewCacheValid_[ti]);
        if (inSet[ti] && (!vadPreviewCacheValid_[ti] || !windowSame || vadPreviewCacheSeq_[ti] != frames.mutationSeq()))
        {
            needRebuild = true;
        }
    }

    // [J146 复审①] **重建限频**。缓存的前提是「特征没变」,而边播边采时 FrameStore 每 25Hz 都在写
    // (`mutationSeq` 跟着涨、时间线跟着延长 ⇒ 计算窗也在变),不限频的话每一次拖动调用都要对每条
    // 写回轨重建一遍(取样 + 两次整段排序 + n 次 log10),在 [M] 上持 `lifecycleMutex_` —— 长会话
    // 下单次就是几百毫秒量级,40Hz 连发会把消息线程与宿主存盘一起堵住。
    // 所以:距上次重建不足 `kVadPreviewRebuildMinMs` 时**不重建**,这一次沿用手上那份缓存(它自己的
    // 窗、≤1s 前的特征)按**当前参数**照跑状态机 —— 虚影仍随每一次拖动即时变;代价是:
    //   · 这段时间里新采到的那一截不进预览(下一次重建补上);
    //   · 覆盖层按缓存那一刻的修改序号记账,而特征已经变了 ⇒ `waveformOf` 退回读 vadP ——
    //     **采集写入进行中时 VAD 着色不随拖动变**(契约 §1.27 口径补写里写明了这条例外)。
    // 首建(一份有效缓存都没有)不限频。
    const bool throttled = scvb::analysis::vadPreviewRebuildThrottled(
        needRebuild, anyValid, nowMs, vadPreviewLastRebuildMs_, kVadPreviewRebuildMinMs);
    std::uint64_t cFirst = firstHop;
    std::uint64_t cLast = lastHop;
    if (throttled)
    {
        cFirst = vadPreviewCacheFirstHop_;
        cLast = vadPreviewCacheLastHop_;
        applyFirst = std::max(applyFirst, cFirst);
        applyLast = std::min(applyLast, cLast);
        if (applyLast <= applyFirst)
        {
            return vadPreview_; // 缓存那一刻的窗与现在的写回窗不相交:这一拍不动,等下一次重建
        }
    }
    else if (!windowSame)
    {
        // 计算窗变了(采集把时间线往后延了)⇒ 基准的输入变了,整份缓存作废。
        vadPreviewCacheValid_.fill(false);
        vadPreviewCacheFirstHop_ = firstHop;
        vadPreviewCacheLastHop_ = lastHop;
    }
    const std::size_t cHops = static_cast<std::size_t>(cLast - cFirst);

    const scvb::analysis::VadParams vp = analysisVadParamsOf(runtime_);
    const scvb::analysis::SegmentationParams sp = analysisSegParamsOf(runtime_);
    const scvb::analysis::HopRange computeHops{cFirst, cLast};

    vadPreviewPosterior_.resize(cHops);
    std::uint16_t mask = 0;
    bool rebuilt = false;
    std::vector<std::int16_t> kwq; // 取样暂存(按页批量取,见下)
    std::vector<std::int16_t> pkq;
    std::vector<std::uint8_t> vdq;
    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        const auto ti = static_cast<std::size_t>(t);
        auto& spans = vadPreview_.spans[ti];
        spans.clear();
        // 不在写回集里的轨:松手那一趟不会改它,预览也不画它 —— 覆盖层与缓存一并释放。
        if (!inSet[ti])
        {
            std::vector<std::uint8_t>().swap(vadPreviewQ_[ti]);
            vadPreviewCache_[ti] = scvb::analysis::VadPreviewTrackCache{};
            vadPreviewCacheValid_[ti] = false;
            continue;
        }
        const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        const std::uint64_t featSeq = frames.mutationSeq();
        if (!vadPreviewCacheValid_[ti] || vadPreviewCacheSeq_[ti] != featSeq)
        {
            if (throttled && !vadPreviewCacheValid_[ti])
            {
                std::vector<std::uint8_t>().swap(vadPreviewQ_[ti]);
                continue; // 限频期里新进写回集的轨:没有可沿用的缓存,等下一次重建再出现
            }
            if (!throttled)
            {
                // 取样口径与 `startAnalysis` 相同:计算窗逐 hop,未覆盖 hop 留 0(VAD 自然判成静音)。
                // 按覆盖区间推进,每个区间走 `appendRange` 按页批量取(每 4096 hop 才查一次页索引,
                // 与 SL-232 的批量写同形);值与逐 hop `kwMs(h)` 逐位相同(同一个 `dequantizeKwMs`)。
                std::vector<float> kw(cHops, 0.0f);
                for (const auto& cr : frames.coverage().intersect(computeHops))
                {
                    kwq.clear();
                    pkq.clear();
                    vdq.clear();
                    frames.appendRange(cr, kwq, pkq, vdq);
                    const auto base = static_cast<std::size_t>(cr.begin - cFirst);
                    for (std::size_t i = 0; i < kwq.size(); ++i)
                    {
                        kw[base + i] = scvb::analysis::dequantizeKwMs(kwq[i]);
                    }
                }
                vadPreviewCache_[ti] = scvb::analysis::buildVadPreviewTrackCache(kw.data(), kw.size());
                vadPreviewCacheSeq_[ti] = featSeq;
                vadPreviewCacheValid_[ti] = true;
                ++vadPreviewCacheBuilds_;
                rebuilt = true;
            }
            // throttled ∧ 缓存有效但旧:沿用(见上面那段头注)。
        }

        const auto hopSegs = scvb::analysis::runVadPreviewTrack(vadPreviewCache_[ti], static_cast<std::int64_t>(cFirst),
                                                                vp, sp, hopS, vadPreviewPosterior_.data());

        // 覆盖层 = 写回窗那一截后验的量化值(与 `finishAnalysis` 写 vadP 同一个量化器、同一个窗)。
        auto& q = vadPreviewQ_[ti];
        q.resize(static_cast<std::size_t>(applyLast - applyFirst));
        const std::size_t off = static_cast<std::size_t>(applyFirst - cFirst);
        for (std::size_t i = 0; i < q.size(); ++i)
        {
            q[i] = scvb::analysis::quantizeVadPosterior(vadPreviewPosterior_[off + i]);
        }
        // 限频期记哨兵(沿用的缓存算自旧窗,这条轨自己没被写过也不算数,见 `vadPreviewOverlaySeq`)。
        vadPreviewQSeq_[ti] = scvb::analysis::vadPreviewOverlaySeq(throttled, vadPreviewCacheSeq_[ti]);

        // 段:裁到写回窗(窗外那一截松手后一个字节不动,画出来就是假话),hop → 秒。
        for (const auto& hs : hopSegs)
        {
            const std::uint64_t b = static_cast<std::uint64_t>(std::max<std::int64_t>(hs.startHop, 0));
            const std::uint64_t e = static_cast<std::uint64_t>(std::max<std::int64_t>(hs.endHop, 0));
            const std::uint64_t lo = std::max(b, applyFirst);
            const std::uint64_t hi = std::min(e, applyLast);
            if (hi > lo)
            {
                spans.emplace_back(static_cast<double>(lo) * hopS, static_cast<double>(hi) * hopS);
            }
        }
        mask = static_cast<std::uint16_t>(mask | (1u << t));
    }
    if (rebuilt)
    {
        vadPreviewLastRebuildMs_ = nowMs;
    }

    if (mask == 0)
    {
        dropVadPreviewLocked(); // 写回集为空(没有启用且有数据的轨)
        return vadPreview_;
    }
    vadPreviewApplyFirstHop_ = applyFirst;
    vadPreviewApplyLastHop_ = applyLast;
    vadPreview_.active = true;
    vadPreview_.startS = static_cast<double>(applyFirst) * hopS;
    vadPreview_.endS = static_cast<double>(applyLast) * hopS;
    vadPreview_.tracksMask = mask;
    ++vadPreview_.seq;
    return vadPreview_;
}

void ScvbOutputAudioProcessor::dropVadPreviewLocked() noexcept
{
    const bool wasActive = vadPreview_.active;
    vadPreview_.active = false;
    vadPreview_.startS = 0.0;
    vadPreview_.endS = 0.0;
    vadPreview_.tracksMask = 0;
    for (std::size_t t = 0; t < vadPreview_.spans.size(); ++t)
    {
        // swap 进空 vector = 真的把堆内存还回去(clear 只清长度不还容量)。
        std::vector<std::pair<double, double>>().swap(vadPreview_.spans[t]);
        std::vector<std::uint8_t>().swap(vadPreviewQ_[t]);
        vadPreviewCache_[t] = scvb::analysis::VadPreviewTrackCache{};
    }
    vadPreviewCacheValid_.fill(false);
    std::vector<float>().swap(vadPreviewPosterior_);
    vadPreviewApplyFirstHop_ = 0;
    vadPreviewApplyLastHop_ = 0;
    vadPreviewPending_ = false; // 收尾了就没有「待算」可言(丢弃事件后不该再补算出一帧)
    if (wasActive)
    {
        ++vadPreview_.seq; // 让 editor 发一帧 active:false 收尾
    }
}

void ScvbOutputAudioProcessor::tickVadPreviewExpiry(std::int64_t nowMs) noexcept
{
    if (!vadPreview_.active)
        return;
    // 还有人要接手这份预览:松手防抖已排(到点会起流水线)或分析在跑(落地时 finishAnalysis 收尾)。
    if (resegmentDueAtMs_ != 0 || analysisRunning())
        return;
    if (nowMs - vadPreviewLastUseMs_ < kVadPreviewIdleMs)
        return;
    dropVadPreviewLocked();
}

std::uint8_t ScvbOutputAudioProcessor::vadPreviewQAt(int track, std::uint64_t hop, std::uint64_t mutationSeq,
                                                     std::uint8_t fallback) const noexcept
{
    if (!vadPreview_.active || track < 0 || track >= scvb::engine::kNumTracks)
        return fallback;
    const auto ti = static_cast<std::size_t>(track);
    const auto& q = vadPreviewQ_[ti];
    // 特征在覆盖层算出之后被改过 ⇒ 覆盖层作废(下一次拖动调用会按新特征重算)。
    if (q.empty() || vadPreviewQSeq_[ti] != mutationSeq)
        return fallback;
    if (hop < vadPreviewApplyFirstHop_ || hop >= vadPreviewApplyLastHop_)
        return fallback; // 写回窗外:松手那一趟不写这里的 vadP,预览也不改它
    const auto i = static_cast<std::size_t>(hop - vadPreviewApplyFirstHop_);
    return i < q.size() ? q[i] : fallback;
}

ScvbOutputAudioProcessor::VadPreviewHead ScvbOutputAudioProcessor::vadPreviewHead() const
{
    const juce::ScopedLock lock(lifecycleMutex_);
    return VadPreviewHead{vadPreview_.seq, vadPreview_.active};
}

ScvbOutputAudioProcessor::VadPreviewState ScvbOutputAudioProcessor::vadPreviewSnapshot() const
{
    const juce::ScopedLock lock(lifecycleMutex_);
    return vadPreview_;
}

std::size_t ScvbOutputAudioProcessor::vadPreviewBytes() const
{
    std::size_t n = vadPreviewPosterior_.capacity() * sizeof(float);
    for (std::size_t t = 0; t < vadPreviewQ_.size(); ++t)
    {
        n += vadPreviewQ_[t].capacity();
        n += vadPreviewCache_[t].bytes();
        n += vadPreview_.spans[t].capacity() * sizeof(std::pair<double, double>);
    }
    return n;
}

ScvbOutputAudioProcessor::AnalyzeAccepted ScvbOutputAudioProcessor::startAnalysis(std::uint16_t tracksMask,
                                                                                  double startS, double endS,
                                                                                  bool clearManual, bool fullScope)
{
    AnalyzeAccepted a;
    if (analysisRunning_.load(std::memory_order_acquire))
    {
        a.busy = true; // §1.6/§7 manifest:analyze 唯一登记的 reason
        return a;
    }
    if (!isPrepared())
    {
        return a; // 未 prepare:按「无可分析数据」回 {ok:false, affected:{0,0,0}}
    }

    const juce::ScopedLock lock(lifecycleMutex_);

    const double sr = sampleRate_.load(std::memory_order_relaxed);
    const double hopS = featHopSeconds();
    const std::int64_t hopSamples = static_cast<std::int64_t>(std::llround(hopS * sr));
    if (hopSamples <= 0 || !(endS > startS))
    {
        return a;
    }

    // [SL-242] 范围 → hop 窗走 `analyzeHopWindow` 的**向内取整**,不再是截断:截断会让
    // `cfg.rangeStartSample` 落到 startS 之前最多一个 hop,而 applyAnalysisSegments 的
    // `outsideRange` 读的就是这个数 —— 紧贴范围左边、`t1 == startS` 的那一段会被判成
    // 「相交」而删掉,本次产出又补不回它(判据与代价见 AnalyzeScopeMath.h 的头注)。
    //
    // [SL-399] 从「一个窗」变成「两个窗」,算术与拒绝判据收在纯函数 `analysisWindows()` 里
    // (tests/core 直接断言);下面这一段就是它的**接线**。两窗为什么分开、代价是什么 ——
    // 见紧随其后的头注。
    const auto windows = scvb::output::analysisWindows(startS, endS, capturedExtentSeconds(), hopS);
    if (windows.rejects)
    {
        return a; // 写集为空(scope 落在已采集时间线之外 / 空窗)⇒ §1.6 拒绝态
    }
    const std::uint64_t applyFirstHop = windows.apply.firstHop;
    const std::uint64_t applyLastHop = windows.apply.lastHop;
    const scvb::analysis::HopRange applyHops{applyFirstHop, applyLastHop};
    // 计算窗 = 整条已采集时间线(见下)。
    const std::uint64_t firstHop = windows.compute.firstHop;
    const std::uint64_t lastHop = windows.compute.lastHop;
    const std::size_t numHops = static_cast<std::size_t>(lastHop - firstHop);

    // [SL-399 R4(b)] 分配上限,**与 `analyzeHopWindow` 的 `kMaxHop` 同源**(不再各写一个字面量)。
    //
    // 如实记账:**今天这一道是冗余的** —— `analysisWindows()` 已经把 `lastFloor > kMaxHop` 判成
    // 拒绝态(`windows.rejects` 上面就返回了),而计算窗的 `firstHop` 恒为 0,所以
    // `numHops == lastHop <= kMaxHop` 恒成立。留着它是因为它守的东西**不是同一件事**:
    // 那一处守「窗的量级合不合理」,这一处守「下面那几次 `assign(numHops, …)` 会不会在
    // **消息线程**上抛 `bad_alloc`(这一段没有 try/catch)」。两者将来只改一处就会分叉 ——
    // 同源常量 + 就地再断一次,是本仓对「静默 UB / 无 try-catch 的分配」那族一贯的写法
    // (判据与推理的原文见 `AnalyzeScopeMath.h` 的 `kMaxHop`)。
    if (numHops > static_cast<std::size_t>(scvb::output::kMaxHop))
    {
        return a; // 与 analysisWindows 同一档拒绝态;够不着,但这里是唯一能挡住 assign 的地方
    }

    // [SL-399] **计算窗 = 整条已采集时间线**(与「分析(全部)」同形),写回窗 = 上面那个 scope 窗。
    //
    // 为什么:pan/vol 不是逐段独立算出来的 —— `AnalysisPipeline` 在**一次 run 内跨区间**携带
    // 上一区间的解(`hasPrev/prevPan`,`wCont=0.6` 的连续性项 + `wSide=0.8` 的跨侧翻转项),
    // 首区间的锚还是 `cfg.tracks[t].currentPan`(**当前参数值**)。只喂一段时,「上一区间」不存在、
    // 锚又是用户刚手动改过的值 ⇒ 解出来的槽位/侧别与全量分析不同 ⇒ 平衡那一趟再基于新 pan 重解
    // ⇒ pan 与 vol 双双漂移(用户 v5.6.13 实测:冻结前 −20/−0.2,「恢复自动」后变 −60/−0.9)。
    // 把计算窗放到整条时间线之后,这一趟的输入与全量分析**逐字同形**,「恢复自动 == 全量分析对
    // 该段给的值」于是是构造性成立的,而不是靠调参凑。
    //
    // 写回面**全部按写回窗裁**(这是本卡第二处要害,别只改一处):
    //   · 段表新段 —— `applyAnalysisSegments` 把产出**裁到** [rangeStartSample, rangeEndSample)
    //     (不是「相交就整段写」:整条时间线解出来的是一条 [0, capturedExtent) 的长段,
    //     「相交」会让范围外那半截被静默改写);
    //   · vadP 写回 —— `finishAnalysis` 同样裁到写回窗(vadP 在 CRVS 事务之外,撤销救不回来);
    //   · 冻结清除面 —— 按**写回窗内的覆盖**(`applyCovered`)筛,不再用计算窗的 `anyCovered`。
    //   · **轨内 pan 锚**(`tc.currentPan` 的段表一侧)—— 按该轨此刻 `participateInAutoPan` 与
    //     冻结位分两种:**参与且未冻结**取计算窗起点(锚只做连续性种子,与全量同形),
    //     **不参与**取写回窗起点(锚就是写回值,语义「保持原样」)。R2;判据 = H1 / H4。
    // scope 外的段(含同轨其它手动段)于是一个字节不动 ⇒ 契约 §1.6 的**可观测面零变化**,
    // 与 #255「计算集 ⊋ 写回集」同一条理。确认框那句「只重算选中的这一段」照旧为真。
    // 范围本来就是整条时间线时(`analyze("all")` / 松手重分段),两窗重合 ⇒ 行为零变化。
    //
    // ⚠ 代价:**窄 scope 的分析现在按整条时间线的量级算**(与 [SL-393 复审⑦] 记的成本口径同向)。
    //
    // [SL-399 R4(c)] **量级表**(deepseek 复审② 点名「只算了内存、没算停顿、也没给长会话那一档」)。
    // 行宽 = `numHops × 15 轨 × 9 B`(`f.kwMs` 4B + `f.peak` 4B + `f.covered` 1B —— 类型见
    // `PipelineTrackFeatures`);查找次数 = 每 hop 每轨 3 次(`hasHop` / `kwMs` / `peak`),
    // 取「15 轨都过预扫」的上界:
    //
    //   | 会话 | numHops | 分配(kwMs+peak+covered) | 查找次数上界 |
    //   | --- | --- | --- | --- |
    //   | 30 秒 | 3k   | ≈ 405 KB  | ≈ 135k  |
    //   | 10 分钟 | 60k | ≈ 8 MB    | ≈ 2.7M  |
    //   | 1 小时 | 360k | ≈ 49 MB   | ≈ 16M   |
    //
    // 这一段**全程持 `lifecycleMutex_` 跑在消息线程上**(同一把锁还串着
    // `get/setStateInformation`(宿主存工程)与 25Hz `timerCallback` —— 本文件那两处头注记的
    // 正是同族问题被当成 P0 修过)。这两个数以前只有 `analyze("all")` 付得起,现在**每一次**
    // 段级「恢复自动」、每一次范围档拖滑杆松手的重分段都要付。这是本卡有意换回来的代价
    // (修的是「只喂一条轨 ⇒ 恒 (0,0)」与「接力断在开头」两件事),不是漏算。
    //
    // 还挂着的两条收敛(统筹已另立 **SL-406**,不在本卡):
    //   · 取样循环按 `coverage_` 区间推进(与 [SL-232] 给 `setVadPosteriorRange` 做的那次同形),
    //     迭代数与实际数据量同阶,而不是与「会话长度」同阶;
    //   · 把取样这趟挪出 `lifecycleMutex_`(先取快照句柄再放锁)。
    // **拒绝的那条路不再付这笔账** —— `a.tracks == 0` 的早退现在挪到了重循环**之前**
    // (见下面的只读预扫),SL-396 那条提示的常规路径(拖到没采的地方点一下)回到「不花时间
    // 也不花内存」。`numHops` 另有一道显式上限,不留消息线程上的 `bad_alloc`。

    // 取样:把范围内每轨的 kw/peak 拷成线程私有快照(30s × 15 轨 ≈ 180KB,量级可忽略)。
    //
    // [SL-393] **计算集与写回集是两回事**,这里取的是**计算集**:范围内所有 enabled 且有
    // 覆盖的轨,不按 `tracksMask` 筛。([SL-535] 起还要「此刻已连接」,见下面预扫那段。)
    //
    // 为什么:pan 是**指派**出来的,不是逐轨算出来的 —— 一个区间里活跃轨只有一条时,
    // `generateSlots` 的多轨分支整个跳过、唯一的槽就是正中(AutoAssign.cpp:200-208,
    // reason 逐字写着「独唱段居中」),而单轨居中又让左右系数相等 ⇒ 平衡解首轮收敛、
    // 修正量恒 0(AutoAssign.cpp:675-682)。于是「只喂一条轨」的重算必然产出 (0, 0)。
    // 那是引擎的**设计行为**(tests/core/test_assign.cpp:120 逐字钉着),不是失败路径 ——
    // 病在入口只把一条轨交给它。用户实测 SL-393:段级「恢复自动」之后声像回正中、
    // 音量变 0.0;Tab2 的单轨「重新识别」同根因、同现象。
    //
    // `tracksMask` 因此降级为**写回掩码**(见下面的 writeMask 与 applyAnalysisSegments):
    // 参与计算的轨可以更多,但**被改写段表的轨仍然只有掩码内那些**,契约 §1.6
    // 「仅把目标段 origin 重置为 auto 后重算」逐字仍成立(可观测面没变)。
    //
    // ⚠ [SL-393 复审【建议】⑦] **成本口径**:上面那句「30s × 15 轨 ≈ 180KB,量级可忽略」
    // 是**按全轨**估的,而计算集放宽之后它对**窄 scope 同样成立**(窄 scope 现在也按
    // 「范围内全部 enabled + 有覆盖的轨」重算,不再只算掩码内那几条)。所以:
    //   · 别拿「单轨重识别应该很便宜」当前提做优化判断 —— 它现在是 15 轨全量 VAD + 分段
    //     的价(走 `analyzeAllRange` 时更是整条已采集时间线);
    //   · `finishAnalysis` 的 vadP 写回在**消息线程**、持 `lifecycleMutex_`
    //     (:3283-3318 那一段),量级已由 SL-232 的批量入口兜住,但仍是这笔账的一部分。
    //   这是 SL-393 有意换回来的代价(修的是「只喂一条轨 ⇒ 恒 (0,0)」),不是漏算。
    // [#256 复审⑤] 15 换成单一真源。本仓 `kNumTracks` 有四五处定义,§6 的「单一真源」纪律对
    // 版本号之外的技术常量同样适用,而这里判错的后果恰好是「静默少算/多算一条轨」那一族。
    // 选 `scvb::engine` 那一份(不是新造),与 OutputAuthority.h 的 `kNumTracks` 同源。
    // 注:本文件另外两处同型声明(AnalysisJob 的构造参数与成员,`:2665` / `:2705`)一并换掉 ——
    // 同一个类型三处两种写法,下一个人只会照最近的那一处抄。
    std::array<scvb::analysis::PipelineTrackFeatures, scvb::engine::kNumTracks> features;
    // [SL-399] **写回窗内的覆盖**单独记一位。`features[t].anyCovered` 说的是**计算窗**
    // (现在是整条已采集时间线),拿它当写回判据会让「scope 内无数据、别处有数据」的轨也进
    // 写回面 —— 冻结清除那两处(参数面写入,带 gesture)与回执判据都读这一位。
    std::array<bool, scvb::engine::kNumTracks> applyCovered{};
    std::uint16_t analyzedTracks = 0;
    const std::uint16_t writeMask = tracksMask;

    // [SL-399 R4(a)] **只读预扫** —— 回执与拒绝态在重循环**之前**算完。
    //
    // 原先这三条判据(`enabled` / 写回窗内有覆盖 / `inWriteMask`)挤在取样循环里,于是
    // `a.tracks == 0` 的早退发生在**整条时间线的 `assign(numHops)` 与逐 hop 取样之后**。
    // 而「scope 内没有采集数据」恰恰是 SL-396 那条提示的**常规**路径:用户拖到没采的地方点
    // 一下就撞 —— 1 小时工程上那是 15 轨 × 49 MB 在消息线程、持 `lifecycleMutex_` 下分配完就丢。
    // 预扫只做 `coveredHops`(按覆盖区间求交,代价与**实际数据量**同阶,与 numHops 无关),
    // 拒绝那条路于是回到「不花时间也不花内存」。
    //
    // ⚠ 判据与后面那趟取样**必须同源**:预扫这一趟填出来的 `applyCovered[]` 就是后面
    // 冻结清除面与指派器口径读的那一份(`features[t].anyCovered` 是计算窗的账,不能替它)。
    //
    // [SL-535] **参与判据 = enabled ∧ 此刻已连接**(`connectedForDisplayMask`,UI「未连接」同一口径)。
    // 用户实测:把通道 10 的轨改到通道 1 之后,通道 10 已没有 Input,但它的旧采集数据仍在
    // FrameStore 里 ⇒ 点「分析」时它照样进计算集,唯一出声的那条轨于是被当成「两条之一」
    // 分到一侧而不是居中。只看 enabled 与覆盖分不开「这条轨还在」与「这条轨的 Input 早没了」。
    // 未连接的轨:**不进计算集**(下面取样那一趟)、**不进写回集**(这一趟;它的段表一个字节不动)。
    // 不改 enabled 位、不清采集数据 —— Input 连回来,下一次分析它自动回到参与面。
    // 两处必须**都**判:只判取样 ⇒ 它仍在写回集里,回执 `affected.tracks` 多算它,而且「有数据的轨
    // 全都没连上」时不再落 §1.6 拒绝态、照样受理一趟没有输入的分析;
    // 只判这里 ⇒ 它仍喂计算集,别的轨的声像照旧被它挤偏(即本卡的用户症状)。
    // 所有分析入口(桥面 analyze 的全部形状、松手重分段)都经本函数,判据只落这里与 previewAnalysis。
    const std::uint16_t connMask = connectedForDisplayMask(scvb::steadyNowMs());
    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        if (!runtime_.channels[static_cast<std::size_t>(t)].enabled)
        {
            continue;
        }
        if ((connMask & (1u << t)) == 0)
        {
            continue; // [SL-535] 未连接:不进写回集
        }
        const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        applyCovered[static_cast<std::size_t>(t)] = frames.coveredHops(applyHops) > 0;
        // [SL-399] 回执与写回集仍按 **scope 窗**(applyHops)判:回执 `affected.tracks` 与拒绝态
        // 「range ∩ coverage = ∅」说的都是「scope 内有几条轨的段会被改」,计算窗放宽不该让这两个数
        // 跟着变宽 —— 那会让 §1.6 的回执语义漂掉,而且「选了一段没采集数据的范围」将不再被拒
        // (SL-396 那条提示也就永远不会弹)。
        if (!applyCovered[static_cast<std::size_t>(t)] || !scvb::output::inWriteMask(writeMask, t))
        {
            continue;
        }
        ++a.tracks;
        // [SL-255 复审③] 本轮**真参与分析**的轨(mask ∩ enabled ∩ 已连接 ∩ 范围内有覆盖)——
        // 与 previewAnalysis 计 tracks/manualKept 的四条判据逐字同款([SL-535] 加了「已连接」)。diff 的 kept
        // 按这个集合筛轨,两个 {k} 才在同一把尺子上。
        //
        // [SL-393] 这里刻意**仍按写回集**统计:回执 `affected.tracks` 与拒绝态
        // 「range ∩ coverage = ∅」说的都是「有几条轨的段被改了」,计算集变宽不该让
        // 这两个数跟着变宽 —— 那会让 §1.6 的回执语义漂掉。
        analyzedTracks = static_cast<std::uint16_t>(analyzedTracks | (1u << t));
    }

    if (a.tracks == 0)
    {
        return a; // 写回集 ∩ 覆盖 = ∅(计算集里可能还有别的轨,但没有轨会被改写)
    }

    // [#256 R10(复审 3-2)] **这三处(取样 / 清冻结 / 写回)走的是同一条轨维度**:上界与上面
    // `features` 的声明同源(`scvb::engine::kNumTracks`)—— 三处一起换。
    // 本卡只收这三处;其余 15 容量容器一律挂账(本次核:`startAnalysis` 里除这三处已无
    // `t < 15` 的循环,剩下那几处都在别的函数里 —— 所以这句是**范围声明**,不是「还有几处没换」的记账)。
    // ⚠ 上一版把这句写成「本节三处循环**只用来索引 `features`**」是**假话**:三处各自还索引
    // 别的容器(取样 / 清冻结 / 写回各读各的),复审 3-2 点名。别再往回收窄成那句话。
    // (引函数名与变量名,不引行号 —— 行号一改就漂。)
    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        auto& f = features[static_cast<std::size_t>(t)];
        if (!runtime_.channels[static_cast<std::size_t>(t)].enabled)
        {
            continue;
        }
        if ((connMask & (1u << t)) == 0)
        {
            continue; // [SL-535] 未连接:旧采集数据不进计算集(判据见上面预扫那段)
        }
        const auto& frames = session_.frameStore().channel(static_cast<scvb::u32>(t + 1));
        if (frames.coveredHops(scvb::analysis::HopRange{firstHop, lastHop}) == 0)
        {
            continue; // 该轨计算窗内无采集数据(写回集那三个数已由上面的预扫算完)
        }

        f.kwMs.assign(numHops, 0.0f);
        f.peak.assign(numHops, 0.0f);
        f.covered.assign(numHops, 0u);
        for (std::size_t i = 0; i < numHops; ++i)
        {
            const std::uint64_t hop = firstHop + i;
            if (!frames.hasHop(hop))
            {
                continue; // 未覆盖 hop 留静音(0),VAD 自然判成静音
            }
            f.kwMs[i] = frames.kwMs(hop);
            f.peak[i] = frames.peak(hop);
            f.covered[i] = 1u;
            f.anyCovered = true;
        }
    }

    // 配置:VAD/分段参数取 runtime state(桥面 setVadParams/setSegmentation 写的那份)。
    scvb::analysis::PipelineConfig cfg;
    cfg.sampleRate = sr;
    cfg.hopMs = static_cast<int>(scvb::output::OutputSession::featHopMs());
    cfg.rangeStartSample = static_cast<std::int64_t>(firstHop) * hopSamples;
    cfg.rangeEndSample = static_cast<std::int64_t>(lastHop) * hopSamples;
    // 单位换算(threshold_db 是绝对门限、VadParams::thresholdDb 是基准之下的深度)与字段对位
    // [J146] 收进 `analysisVadParamsOf` / `analysisSegParamsOf`(本文件顶部),拖动档预览走同一份。
    cfg.vad = analysisVadParamsOf(runtime_);
    cfg.segmentation = analysisSegParamsOf(runtime_);
    // J69/02 §5.6:中心槽策略取 state(Tab4 那一档此前零消费方,拧了不生效)。
    if (runtime_.centerSlotPolicy == "lead_exclusive")
        cfg.assign.centerSlotPolicy = scvb::analysis::CenterSlotPolicy::LeadExclusive;
    else if (runtime_.centerSlotPolicy == "even_spread")
        cfg.assign.centerSlotPolicy = scvb::analysis::CenterSlotPolicy::EvenOffset;
    else
        cfg.assign.centerSlotPolicy = scvb::analysis::CenterSlotPolicy::PriorityQueue;
    // [SL-252 / J95②a] 响度口径取 state —— **这一行就是此前整条链断掉的地方**。
    // `centerSlotPolicy` 传了、`loudnessMode` 没传,于是三档 z 恒等、切档重分析结果一模一样
    // (用户 v5.6.3 实测第 19 条「三个模式结果好像是一样的」= 断链,不是巧合)。
    // 字符串→枚举走 core 的 `parseLoudnessMode`(唯一真源,顺带兼容历史拼写 "k_integrated")。
    // **`.fellBack` / `.warning` 在此刻意丢弃**(#168 复审【建议】):上游 §1.21 的三值校验
    // 已经把非法串挡在 `runtime_.loudnessMode` 之外,这里回落默认档是够不到的兜底;
    // 且紧邻上方的 `centerSlotPolicy` 走 if/else 也是同款静默兜底,两者口径一致。
    // 真要把 warning 透出来,该走流水线的 `result.warnings`(addWarningOnce)那条通路,
    // 而不是在配置装配处另起一套 —— 那是独立改动,不在本卡。
    cfg.balance.loudnessMode = scvb::analysis::parseLoudnessMode(runtime_.loudnessMode.toRawUTF8()).mode;
    // [SL-216 / J136] 主唱进分析:把计算窗内的 lead_select 记录交给管线(先排干音频线程那一侧,
    // 刚播完就点分析时最后几块还在队列里)。取**计算窗**而非写回窗 —— 区间链从计算窗起点排起,
    // 写回窗外的上下文区间也要按同一份主唱来排,否则范围分析与全量分析在窗内的解会不一样。
    leadRecorder_.drainInto(leadTimeline_);
    cfg.leadRuns = leadTimeline_.runsOverlapping(cfg.rangeStartSample, cfg.rangeEndSample);
    // [SL-545 / J143 + J143b] **点分析这一刻**的 lead_select:计算窗里没有宿主写的记录时整窗用它,
    // 有时只补宿主记录盖不到的地方(判据在管线里,见 AnalysisPipeline.h `leadFallback`)。
    // ⚠ 计算窗是整条已采集时间线,所以「有没有宿主记录」判的是**全部已记录部分**,不只是这次 scope。
    // 取值口径与 processBlock 记录那一句同(截断取整 + 夹到 0..15),记下的与回落的是同一把尺子。
    cfg.leadFallback = handles_.rawLeadSelect != nullptr
                           ? std::clamp(static_cast<int>(handles_.rawLeadSelect->load(std::memory_order_relaxed)), 0,
                                        scvb::analysis::kLeadMaxValue)
                           : 0;

    // §1.6「重新识别(含手动段)」= clearManual:除了不再保留用户段(见 finishAnalysis),还必须
    // **把 freeze 位清零**。此前只清段不清位,于是:
    //   ① 指派层看见 freeze&1 仍为 1,把该轨当 manual 处理 → pan 直接取 currentPan(参数面上那个
    //      手动值)→ 新产出的 auto 段把手动值**原样烘焙**进去;
    //   ② DspArbiter 对冻结维度读的仍是 rawPan/rawVol,曲线怎么换都不影响声音。
    // 两条合起来就是 v5 实测 P0-3「点了重新识别、再分析或关冻结,pan 还是那个手动值」——
    // 关冻结之所以也没用,是因为曲线里已经是同一个数了。
    // 只对**本次真会被分析的轨**(在 scope 内、启用、范围内有覆盖)动手:范围内无数据的轨清了位
    // 就会掉进一条空曲线,那是把「保持现状」改成了静默丢值。
    //
    // [SL-242] 注:freeze 是**轨级**参数(§1.12-§1.14),没有「只解冻这一段」这回事,
    // 所以窄范围的 clearManual 照样把整轨的位清零 —— 这不是本卡新引入的:Tab3 工具条的
    // 选区版 `analyze(scope,{clearManual:true})` 一直走这条路,段级入口只是接上了同一条。
    // 不清位的话曲线换了也没用(DspArbiter 对冻结维度读的是 rawPan/rawVol,P0-3 那一族),
    // 「只清范围内的冻结」在参数面上无从表达。要改成「窄范围不动 freeze」是产品语义决策
    // (需用户拍板),不是这里顺手改的事。
    //
    // [SL-491] 这里**只算清哪几轨,不真清**:参数面那次写入推迟到 finishAnalysis 的落地分支。
    // 原先在作业起跑前就同步清,而取消那条路(cancelAnalysis / 代号不符整份丢弃)根本不经过
    // finishAnalysis —— 点了「重新识别(含手动段)」再点取消,冻结位已被静默解掉,撤销也救不回来。
    // 推迟**不改变分析输入**:下面给指派器的 `tc.freeze` 本来就是按本次意图直接置 0,
    // 不回读参数原子;作业线程只吃快照,不读 rawFrz。推迟期间冻结维仍按手动值出声,
    // 落地那一刻才与新曲线一起交还引擎。筛法与原先那次真实清位逐条相同。
    std::uint16_t unfreezeMask = 0;
    if (clearManual)
    {
        for (int t = 0; t < scvb::engine::kNumTracks; ++t)
        {
            // [SL-393] 计算集变宽之后,这里**必须**再按写回集筛一道:清 freeze 是对
            // 用户参数面的写入(还带 gesture),而计算集里那些轨只是来当上下文的,
            // 用户没要求动它们。少这一道 = 恢复一段就把别的轨的冻结一并解掉。
            if (!scvb::output::inWriteMask(writeMask, t))
            {
                continue;
            }
            // [SL-399] **按写回窗内的覆盖筛**,不是 `features[t].anyCovered`(那是计算窗的账):
            // 计算窗现在是整条时间线,拿它筛会让「scope 内根本没有数据、别处有」的轨也被清冻结 ——
            // 而这一趟对那条轨一个字节都不写。参数面写入还带 gesture,宿主自动化里会多出写入点。
            if (!applyCovered[static_cast<std::size_t>(t)])
            {
                continue;
            }
            const auto* frzRaw =
                handles_.rawFrz[static_cast<std::size_t>(versionActive_ - 1)][static_cast<std::size_t>(t)];
            if (frzRaw == nullptr || juce::roundToInt(frzRaw->load(std::memory_order_relaxed)) == 0)
            {
                continue; // 本就未冻结:不发多余的 gesture(宿主自动化里会多出一个空写入点)
            }
            unfreezeMask = static_cast<std::uint16_t>(unfreezeMask | (1u << t));
        }
    }

    // [SL-399 R2] 写回窗起点(样本)。不参与自动声像的轨按它取段表锚 —— 见下面那段头注。
    // 与 `cfg.rangeStartSample` **同一个 hopSamples、同一条 hop 栅格**:两者都是
    // `hop下标 × hopSamples`,不是一个从秒值算、一个从样本算。
    const std::int64_t applyStartSample = static_cast<std::int64_t>(applyFirstHop) * hopSamples;

    for (int t = 0; t < scvb::engine::kNumTracks; ++t)
    {
        const auto& c = runtime_.channels[static_cast<std::size_t>(t)];
        auto& tc = cfg.tracks[static_cast<std::size_t>(t)];
        tc.enabled = c.enabled;
        tc.priority = static_cast<double>(c.priority);
        tc.pairId = c.pairId;
        tc.leadLock = c.leadLock;
        tc.leadVolExempt = c.leadVolExempt;
        tc.participateInAutoPan = c.participatesInAutoPan();
        tc.source =
            c.sourceChannels == 2 ? scvb::analysis::SourceChannels::Stereo : scvb::analysis::SourceChannels::Mono;
        const auto* frz = handles_.rawFrz[static_cast<std::size_t>(versionActive_ - 1)][static_cast<std::size_t>(t)];
        tc.freeze = frz != nullptr ? scvb::engine::freezeBitsOf(frz->load(std::memory_order_relaxed)) : 0;
        // [SL-399] 同上一处:写回窗内的覆盖(不是计算窗的 `anyCovered`)—— 喂给指派器的
        // `tc.freeze` 与上面那次清位筛选(落地时真清)必须同口径,否则「参数面清了 0、指派器还当它冻结」。
        if (clearManual && applyCovered[static_cast<std::size_t>(t)] && scvb::output::inWriteMask(writeMask, t))
        {
            // 本次意图是清位([SL-491] 真实清位在落地时做);直接照意图取值,不回读参数原子。
            // [SL-393] 同样按写回集筛:计算集里的上下文轨,冻结位要**照实**喂给指派器,
            // 假装它们没冻结会把别人的手动值当成可自由指派的槽位算进来。
            tc.freeze = 0;
        }
        // 「现值」在 AutoAssign 里服务**两个分支**(AutoAssign.cpp:235-244),两者的权威面不同,
        // 必须**分开取源** —— 一视同仁会把另一个分支的权威顶掉:
        //   · freeze&1(冻结 pan)→ 权威是**参数面**。DspArbiter 对冻结维度读的就是 rawPan
        //     (setTrackManual 头注已裁定这一点)。用户在宿主里拧冻结 pan 是该维度上唯一有效的
        //     路径,若这里改取段表旧值,一点分析就把用户刚拧的值改写回去 —— 那正是清单上挂着的
        //     P1-D 那一族现象,不能在这轮再给它加一条新成因。
        //   · !participate(不参与)→ 权威是**段表**。这条轨压根不进指派,它该保持自己原来的
        //     声像;而参数面在从未打印过的工程里恒是 0,拿它当现值等于把每条不参与的轨按到
        //     正中再烘焙进段表(v5.1 实测 P0-B 的放大器)。
        //
        // 段表一侧的锚取**哪个窗的起点所在的段**,分两种情形(判据按该轨**此刻**的
        // `tc.participateInAutoPan` 与冻结位;`clearManual` 要清冻结的按清过之后算,
        // 因为上面几行按意图置 0 的就是同一个 `tc.freeze`):
        //
        //   · **参与自动声像且 pan 未冻结** —— 锚只做**连续性种子**(整条时间线那条区间链的
        //     链首那一格),这一趟的题面与 `analyze("all")` 逐字同形是 b″ 的前提。所以取
        //     **计算窗**起点,即 `cfg.rangeStartSample`(计算窗恒从 0 起 ⇒ 恒为 0)。
        //   · **不参与自动声像** —— 这条轨压根不进指派:`AutoAssign` 的 `!participateInAutoPan`
        //     分支直接写 `currentPan`,锚**就是写回值**,语义是「这条轨保持它原来那一份」。
        //     它必须取**写回窗**起点所在的段:本函数里那个局部量 `applyStartSample`(由
        //     `applyFirstHop × hopSamples` 算出来,随后作为构造参数进作业对象)。
        //     取计算窗起点(恒 0)会把整轨**首段**的 pan 写到用户选中的那一段上 ——
        //     轨内 pan 随时间变化时,首段的值与写回处可能毫无关系(正是下面这两条
        //     `sg.t1 <= rangeT0` / `best == nullptr` 分支要防的那种行为;它们在第二种情形
        //     下**仍然活着**,不是死代码)。
        //
        // 反过来说:第一种情形下那两条分支确实退化成「恒取覆盖 0 的那一段 / 首段」,
        // 但那里锚只喂链首、值由整条时间线解出来,与全量分析**逐字同形**才是要的结果 ——
        // 这是有意,不是漏改。H1 钉第一种情形,H4 钉第二种。
        const auto* rawPan = handles_.rawPan[static_cast<std::size_t>(versionActive_ - 1)][static_cast<std::size_t>(t)];
        const double rawPanValue =
            rawPan != nullptr ? static_cast<double>(rawPan->load(std::memory_order_relaxed)) : 0.0;
        if ((tc.freeze & 1) != 0)
        {
            tc.currentPan = rawPanValue; // 冻结维度:参数面是权威
        }
        else
        {
            const auto& existing = crvsData_.versions[static_cast<std::size_t>(versionActive_ - 1)]
                                       .tracks[static_cast<std::size_t>(t)]
                                       .segments;
            tc.currentPan = rawPanValue;
            const std::int64_t rangeT0 = tc.participateInAutoPan ? cfg.rangeStartSample : applyStartSample;
            const scvb::state::Segment* best = nullptr;
            for (const auto& sg : existing)
            {
                if (sg.t0 <= rangeT0 && rangeT0 < sg.t1)
                {
                    best = &sg; // 命中范围起点所在段:直接用它
                    break;
                }
                if (sg.t1 <= rangeT0)
                {
                    best = &sg; // 起点之前最近的一段(段表按 t0 升序,越后越近)
                }
                else if (best == nullptr)
                {
                    best = &sg; // 范围整体落在首段之前:退而取首段
                    break;
                }
            }
            if (best != nullptr)
            {
                tc.currentPan = static_cast<double>(best->pan);
            }
        }
    }

    // 旧作业对象在**这里**回收,而不是在它自己的完成回调里 —— 在 run() 尚未返回时销毁
    // juce::Thread,debug 构建会撞 ~Thread 的 jassert(!isThreadRunning())。
    if (analysisJob_ != nullptr)
    {
        // 只 signal 不 join:join 在消息线程上最多堵 2 秒。退休区 + 每拍非阻塞回收。
        analysisJob_->signalThreadShouldExit();
        retiredJobs_.push_back(std::move(analysisJob_));
    }

    runtime_.analysisRunning = true;
    runtime_.analysisHasProgress = true;
    runtime_.analysisProgress.store(0.0f, std::memory_order_relaxed);
    analysisRunning_.store(true, std::memory_order_release);

    const std::uint32_t gen = analysisGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    analysisClearManual_ = clearManual;
    analysisFullScope_ = fullScope; // [SL-279] 随作业走
    analysisTracksMask_ = analyzedTracks;
    // [SL-399 R3/R9] 写回窗**不在这里落任何成员**:它作为构造参数直接进作业对象
    // (`AnalysisJob` 的 `applyFirstHop_/applyLastHop_`,与 `hopSamples_` 挨着),此后
    // **只活在作业里** —— `AnalysisJob::run()` 在 `[W]` 上按本作业自己的 `hopSamples_`
    // 乘出样本对给 `applyAnalysisSegments`(段表面是样本域),vadP 那一侧直接用 hop、不做除法。
    // 原先那对 processor 成员是 `[M]` 写 / `[W]` 读、**两把不同的锁**,是一处真实竞争;
    // 而 `finishAnalysis` 里那次 `llround(featHopSeconds()*sampleRate_)` 会在宿主于分析在途
    // 期间改采样率时算成两个基数(理由见 `AnalysisJob` 里那段成员头注)。
    // [SL-399 R12] 划边界:交接乘出来的那对样本数与既有段表 `t0Samples/t1Samples` 在
    // 「宿主中途改采样率」时**仍不同域** —— 与改造前同形、非本卡引入;采样率一变整张段表的
    // 样本域就失效是更上层的问题,别把上面这句读成「采样率这一族已经收干净了」。
    // [SL-255 复审①] 作业真造出来了才把 reason **取走**(取走即清):早退的那几支不消费它,
    // 留给调用方(tickResegmentDebounce 的 !accepted.ok 分支)清。此后 reason 随作业走。
    analysisResegmentReason_ = pendingResegmentReason_;
    pendingResegmentReason_ = AnalysisDoneReason::None;
    analysisJob_ = std::make_unique<AnalysisJob>(*this, std::move(features), cfg, gen, hopSamples, applyFirstHop,
                                                 applyLastHop, unfreezeMask);
    analysisJob_->startThread();

    // [SL-284] 新作业一受理就把回退级清 0 —— **不清零会造出假绿**(#183 复审)。
    //
    // `finishAnalysis` 只在结果真正落地时写,而落地不是必然的:代号不符时
    // `handleAsyncUpdate` 直接 return(见上方那道 generation 门),`finishAnalysis` 压根不跑。
    // 若这里不清零,那一趟读到的是**上一趟留下的级** —— 而调用方(测试/排障)判「这一趟
    // 首趟收敛没有」时会把陈旧值当本趟答案,方向恰好是**假绿**:
    // 前提断言绿、而段表也还是上一趟的陈旧快照,于是「产出不该变」的断言一并空过。
    // 清 0 之后那种情形读到 0 = 「本次没有落地的平衡结果」,断言按 `== 1` 当场红。
    //
    // 这与本字段自己的口径完全同构:0 不是合法级,它就表示「没有可用的答案」,
    // 必须显式红而不是被当成收敛。名字也因此更贴切 —— 「最近一次**落地**的级」,
    // 新作业一开跑,旧值就不再是「最近一次落地」的答案了。
    lastMaxFallbackLevel_.store(0, std::memory_order_relaxed);

    a.ok = true;
    a.intervals = 0; // 受理回执:区间数要跑完才知道,不谎报
    return a;
}

void ScvbOutputAudioProcessor::cancelAnalysis()
{
    // 先 bump 代号:即便 run() 已经把结果放进槽并触发了 AsyncUpdater,那份结果的代号也已过期,
    // handleAsyncUpdate 会整份丢弃 —— 与「取消 = 结果整份丢弃,不碰 CRVS」的承诺对齐。
    analysisGeneration_.fetch_add(1, std::memory_order_acq_rel);

    if (analysisJob_ != nullptr)
    {
        // 同 startAnalysis:消息线程不 join(cancelAnalyze 是 web 直达的入口,堵它就是堵 UI)。
        analysisJob_->signalThreadShouldExit();
        retiredJobs_.push_back(std::move(analysisJob_));
    }
    {
        const juce::ScopedLock lock(pendingMutex_);
        pendingAnalysis_ = PendingAnalysis{};
    }
    const juce::ScopedLock lock(lifecycleMutex_);
    runtime_.analysisRunning = false;
    runtime_.analysisProgress.store(0.0f, std::memory_order_relaxed);
    analysisRunning_.store(false, std::memory_order_release);
}

void ScvbOutputAudioProcessor::finishAnalysis(scvb::analysis::PipelineResult result, std::int64_t rangeStartSample,
                                              std::int64_t rangeEndSample, std::uint64_t applyFirstHop,
                                              std::uint64_t applyLastHop, bool clearManual, bool fullScope,
                                              AnalysisDoneReason resegmentReason, std::uint16_t analyzedTracks,
                                              double minSegmentMs, double sampleRate, std::uint16_t unfreezeMask)
{
    {
        const juce::ScopedLock lock(lifecycleMutex_);

        // [SL-399 R3] 这里**不再**重算写回窗的 hop 换算基数。原先那行
        // `llround(featHopSeconds() * sampleRate_)` 与构造 `rangeStartSample/EndSample` 时用的
        // 那个 `sampleRate_` 可能不是同一个数(`prepareToPlay` 只取锁再 `store`,**不取消**
        // 在途作业,它也不在 `cancelAnalysis()` 的调用点里),于是
        // 「由 `applyHop * hopSamples` 构造 ⇒ 整除无损」那句注释会在宿主中途改采样率时变假,
        // 裁出来的 vadP 窗整体漂掉或是 `hi <= lo` 静默一个 hop 都不写。
        // 现在写回窗**随作业走 hop**(`applyFirstHop/applyLastHop` 是交接处原样带过来的),
        // vadP 那一侧直接用 hop 下标 —— 花括号里没有除法,也就没有「除回来」这件事。

        if (!result.cancelled)
        {
            // [SL-284] 平衡回退级记账 —— 与本轮**计算集**同源。
            // [SL-393] 原话是「与本次真正落地的那批段同源」,计算集放宽之后那句不再成立:
            // `maxFallbackLevel` 是跨**整个计算集**取的最坏值,而计算集里的上下文轨这一轮
            // 根本不写回段表 —— 最坏那一级完全可能来自一条没落地的轨。目前没有产品消费方
            // (只在诊断里读),故只订正这句话、不改取值口径;真要改成「只统计写回集」是另一件事。
            // 放在 `!result.cancelled` 里面:取消的那份结果整份丢弃,不该污染诊断值
            // (口径逐字见 `lastMaxFallbackLevel_` 的声明处)。
            lastMaxFallbackLevel_.store(result.maxFallbackLevel, std::memory_order_relaxed);

            // [SL-206] VAD 后验写回 FrameStore —— 泳道绿线(§1.27 瓦片 vad 列)唯一的数据源。
            // 此前这一步整个不存在:管线把后验算完就扔(传 nullptr),`vadP` 全仓没有生产者,
            // 真机恒 0、绿线一次都没画出来过;web-preview 的 mock 自己算了一份,于是三个版本
            // 都被 mock 盖住(用户两次被这条误导)。
            // ⚠ **后验 ≠ 状态机判决**,泳道绿线与段块必然有出入,这是设计不是 bug(02 §2.4:
            // 后验供 UI 热图)。`runEnergyVad` 的后验是 (l[k]-toff)/(ton-toff) 的截断值,
            // `p>0.5` 只表示「过了双阈值中点」,不等于经过迟滞 + 丢短 + padding + 并段之后的判决;
            // 守卫分支(LoudRegion 判全段有声)下后验甚至可能整体 <0.5。记在这里,免得下次
            // 「绿线和段块对不齐」被当成 bug 再查一轮。
            // 只写**本轮写回集**的轨与 hop(掩码外的轨、posterior 为空的轨都跳过),绝不碰
            // 范围外的账。[SL-393] 原话是「本次真参与分析的轨」——计算集放宽之后那句就漂了:
            // 参与分析的轨现在包含只来当上下文的那些,而它们的 vadP 一个字节都不该被动;
            // 量化口径(0..1 → 0..255,与读侧 `vadP(h) > 127` 同侧)见 `quantizeVadPosterior`。
            //
            // [SL-232] 走**批量**入口 `setVadPosteriorRange`:逐 hop 的老写法是每个 hop 两次
            // std::map 查找(hasHop 的 coversFully + setVadP 的 pageFor),而外层循环次数恒等于
            // `lastHop - firstHop`、与实际有多少数据无关 —— 满选 1h × 15 轨 ≈ 1080 万次查找,
            // 全程持 lifecycleMutex_ 跑在消息线程上(P0-A 冻死同族)。批量版先按覆盖区间收窄、
            // 再按页推进,每 4096 hop 才查一次索引,迭代数与实际数据量同阶。语义逐字不变。
            {
                auto& store = session_.frameStore();
                for (int t = 0; t < 15; ++t)
                {
                    // [SL-393] **按写回集筛**。计算集放宽之后,`result.vadPosterior` 里会带着
                    // 上下文轨的后验 —— 那些轨这一轮只是来给指派器当上下文的,用户没要求动它们。
                    // 不筛的话「恢复这一段」会把别的轨的 FrameStore vadP(§1.27 瓦片 vad 列、
                    // 泳道绿线的唯一数据源)静默重写;而 vadP 写回**在 CRVS 事务之外**
                    // (见下方合并注),撤销的语义面只有段表 —— 也就是说**撤销救不回来**。
                    if (!scvb::output::inWriteMask(analyzedTracks, t))
                    {
                        continue;
                    }
                    const auto& post = result.vadPosterior[static_cast<std::size_t>(t)];
                    if (post.empty())
                    {
                        continue;
                    }
                    // ⚠ 这一段是**纯防御码,当前产线不可达**:`startAnalysis` 已把 startS
                    // clamp 到 ≥0,`rangeStartSample` 恒非负 ⇒ `result.firstHop >= 0`。
                    // 留着是因为 firstHop 的来源(范围换算)将来若放开负范围,这里不该静默越界。
                    // 语义:负的那一截没有对应 hop,整体左裁;HopRange 是 uint64,裁完才敢转。
                    // 先与 post.size() **比较**再取负 —— `-INT64_MIN` 是 UB,够不着但守卫免费。
                    const auto span = static_cast<std::int64_t>(post.size());
                    const std::size_t skip = result.firstHop >= 0 ? std::size_t{0}
                                             : result.firstHop <= -span ? post.size() // 整条都落在 0 之前:全裁掉
                                                                        : static_cast<std::size_t>(-result.firstHop);
                    if (skip >= post.size())
                    {
                        continue;
                    }
                    const auto begin = static_cast<std::uint64_t>(result.firstHop + static_cast<std::int64_t>(skip));
                    const std::size_t usable = post.size() - skip;
                    // [SL-399] **再按写回窗裁一道**。计算窗现在是整条已采集时间线,`result.vadPosterior`
                    // 也就覆盖整条;不裁的话「只分析后半段」会把**前半段**的 vadP 一并写掉 ——
                    // 泳道绿线在从没分析过的那半亮起来(HOST 那条 `voicedFront == 0` 实得 36 就是它),
                    // 而 vadP 写回在 CRVS 事务之外,**撤销救不回来**(见下方合并注)。
                    // [SL-399 R3] 窗**直接用 hop 下标**(与 `result.firstHop` 同一域):段表面那一侧
                    // 才用样本对,这一侧不做任何乘除。
                    const std::uint64_t applyLo = applyFirstHop;
                    const std::uint64_t applyHi = applyLastHop;
                    const std::uint64_t lo = std::max(begin, applyLo);
                    const std::uint64_t hi = std::min(begin + static_cast<std::uint64_t>(usable), applyHi);
                    if (hi <= lo)
                    {
                        continue; // 这一轨的产出整段落在写回窗外:一个 hop 都不写
                    }
                    const std::size_t offset = skip + static_cast<std::size_t>(lo - begin);
                    store.channel(static_cast<scvb::u32>(t + 1))
                        .setVadPosteriorRange(scvb::analysis::HopRange{lo, hi}, post.data() + offset,
                                              static_cast<std::size_t>(hi - lo));
                }
            }

            // ⚠ 合并注(#151 SL-206 × #152 SL-209):vadP 写回**留在 CRVS 事务之外**。
            // 它写的是 FrameStore(采集特征面),不在 commitCrvsTransaction 的快照口径(CrvsData)里,
            // 塞进 mutator 只会让 redo 重跑一遍同样的写、undo 又还原不了它。撤销的语义面只有段表。

            // [SL-209] 分析结果**可撤销**(用户新需求):把整轮回落包成一次 CRVS 事务压进
            // 既有 UndoManager —— 与段编辑同栈,Ctrl+Z 恢复分析前的段表、Ctrl+Y 重放分析结果。
            //
            // 为什么整表快照就够、不需要「按实际被替换面」另算:`commitCrvsTransaction` 快照的是
            // **整个 CrvsData**(两版本 × 15 轨),undo 原样还原 —— 那份快照里本来就含着这一轮
            // 保留下来的用户段与范围外 auto 段。所以「分析不覆盖 user 段」与「分析可撤销」天然共存:
            // 撤销恢复的是**分析前的那一刻**,不管这一轮实际替换了哪几段。
            //
            // 一次分析 = **一条**撤销步:beginNewTransaction 起新事务,整轮合并循环在同一个
            // mutator 里跑完;局部重分析同理(它改的面更小,快照口径不变)。
            //
            // ⚠ 旧注(「§1.6 撤销行逐字『否』,故不走 commitCrvsTransaction」)已被本卡推翻,
            // 契约 §1.6「撤销」行已随本卡改判为「是」([J89],2026-08-28 用户批准;
            // 变更文档 20260827-sl209-analyze-undoable.md),代码与契约文字一致。
            // 旧注提的第二条顾虑(Ctrl+Z 以 reason:"undo" 重发段表、与分析完成的 reason:"analyze"
            // 打架)不成立:两者本就是两次不同的事件,undo 重发用 "undo" 正是 §2.8 的枚举语义,
            // UI 的分析态由 analysis_run 驱动,不看段表 reason。
            //
            // ⚠ **恒等的那一轮不压撤销步**(#152 复审【建议】1 立的规矩;[SL-255] 起判据
            // 由「零产出」放宽成「段表没变」,理由见下面 tableChanged 处的头注)。
            //
            // [SL-255] 段表前后比对(§2.8 的 diff 块;此前是硬编码全 0 的桩)。
            //
            // ⚠ `beforeTracks` 是**整表深拷贝**(15 轨 × 每轨 vector<Segment>),不是引用
            // —— 旧注那句「只多留一份引用」是错的([SL-255] 复审【建议】)。它有两个用途,
            // 缺一不可:① diff 的「改前」侧;② 判「这一轮到底改没改」(见下)。量级与
            // commitCrvsTransaction 内部那两份 CrvsData 快照同阶,不是新增的数量级。
            // ⚠ 这里的版本下标必须与 `applyAnalysisSegments` 取到**同一个版本**
            // ([SL-255] 复审④):下面「事务外先应用一次 → 还原 → 事务里重放」的还原步
            // (`liveTracks = beforeTracks`)只有在两者指向同一个版本时才成立 —— 一旦指向
            // 两个版本,还原会还错版本,而事务里的重放又把改动应用一次,净效果是**双重应用**。
            // 故这里不另加 jlimit 夹取(全文件另外十处取活动版本用的都是这个裸表达式,
            // 夹取反而让这一处与 applyAnalysisSegments 变成两个式子)。
            //
            // ⚠ 但「同一个表达式」只是**必要**条件,**真正的保证是锁**([SL-255] 复审⑤):
            // 两处读的是两个时刻的 `versionActive_`,它们相等靠的是本函数全程持
            // `lifecycleMutex_`,而写 `versionActive_` 的每一条路(`setVersionActive` 与
            // `setStateInformation`)取的都是同一把锁。两条写路还各自作废在途分析,
            // 所以这里的版本也等于起跑时那个 —— 见本函数下方 [SL-491] 清冻结位那段。
            // 将来若有人收窄锁粒度(比如让 apply / commit 各自取一次锁),表达式再一样
            // 也会分叉 —— 改锁粒度前先回来看这一段。
            //
            // 取值域由两条写路各自保证(`setVersionActive` 的 jlimit、`setStateInformation` 经
            // 解码器的范围校验);夹取既已去掉,就在 debug 下钉住。
            jassert(versionActive_ >= 1 && versionActive_ <= kVersionMax);
            const int vIdx = versionActive_ - 1;
            auto& liveTracks = crvsData_.versions[static_cast<std::size_t>(vIdx)].tracks;
            const auto beforeTracks = liveTracks;

            // **先在事务外应用一次**,拿到「改后」再决定压不压撤销步。
            // `applyAnalysisSegments` 的写面只有 `versions[active].tracks[*].segments`
            // (整个函数唯一的赋值目标),所以「应用 → 还原 → 在事务里重放」与「直接在
            // 事务里跑一次」逐字节等价;代价是多跑一遍纯内存的合并循环,相对整条流水线
            // 可忽略。
            applyAnalysisSegments(result, rangeStartSample, rangeEndSample, clearManual, analyzedTracks, minSegmentMs,
                                  sampleRate);

            // 判据从「有没有产出」升级成「段表到底变没变」([SL-255] 复审②的连带)。
            //
            // 为什么必须升级:复审②把 `armResegment` 提到 `if (changed)` 之外后,
            // 「拖到某值 → 停手挑一会儿 → 再松手」会跑**两遍**同参数流水线,第二遍的
            // 产出与第一遍逐字节相同 —— 照压不误的话用户按一次 Ctrl+Z 段表纹丝不动,
            // 而攒着的**重做栈被清空**(新事务入栈必清 redo,juce 语义)。
            // 这与既有口径一致:`editSegmentTransactional` 判失败不进 undo(PR#55 缺陷3)、
            // `setVersionName` 名字未变则短路。空事务就是不该入栈。
            //
            // ⚠ **不能拿 `lastSegmentDiff_` 是否全空来代替**:`changed` 只比 pan/volDb,
            // 「边界挪了但两个值没变」的重分段 diff 全空、段表却真变了,漏压这一步用户
            // 就撤不回来。所以这里比的是五个字段全等(`segmentsIdentical`)。
            //
            // 旧判据 `producedAny`(15 轨全无产出)是本判据的真子集:无产出 ⇒
            // applyAnalysisSegments 恒等 ⇒ tableChanged 为假,行为不变。
            bool tableChanged = false;
            for (int t = 0; t < static_cast<int>(scvb::state::kNumTracks) && !tableChanged; ++t)
            {
                tableChanged = !scvb::output::segmentsIdentical(beforeTracks[static_cast<std::size_t>(t)].segments,
                                                                liveTracks[static_cast<std::size_t>(t)].segments);
            }

            // [SL-279] 「上次全量分析所用口径」前移:**只在一次覆盖整条已采集时间线的全轨重算**
            // 那一轮。只重分析了一部分之后不该把「需重新分析」提示灭掉 —— 没算到的段仍按旧口径。
            // `fullScope` 由 `AnalyzeRange::wholeTimeline` 定(判据只此一处,见 AnalyzeScopeMath.h),
            // 一路随作业走到这里 —— 不在这里按范围现算,那会把判据抄成第二份。
            // 今天有两条路会置真:§1.6 `analyze` 的 `"all"` 档(含无参)与 §1.18/§1.19 的松手自动
            // 重分段;两者都只在**走了「整条已采集时间线」那条分支**时为真 —— 判据是分支,不是档位
            // 字面(范围空/倒挂时 `rangeMode != 0` 也走整条,见 AnalyzeScopeMath.h 与 core 用例 ⑤;
            // 桥面上进不来那个组合,靠的是 handleSetRange / hostLoopSeconds 两道校验)。
            // 加第三条路时**按这个判据判,别数调用点**。
            // 不再 `&& !result.cancelled`([SL-279] 复审第 5 轮):这一整块就在本函数上方那个
            // `if (!result.cancelled)`(:3182)里面,那个合取项**恒真** —— 写着它像是在这里
            // 处理取消,其实没有,读者会去找一个不存在的判据。取消档要在 :3182 那里读。
            const bool markApplied = fullScope;
            const juce::String appliedLoudnessBefore = runtime_.appliedLoudnessMode;
            const juce::String appliedCenterBefore = runtime_.appliedCenterSlotPolicy;
            const juce::String appliedLoudnessAfter = markApplied ? runtime_.loudnessMode : appliedLoudnessBefore;
            const juce::String appliedCenterAfter = markApplied ? runtime_.centerSlotPolicy : appliedCenterBefore;
            const bool appliedChanged =
                (appliedLoudnessAfter != appliedLoudnessBefore) || (appliedCenterAfter != appliedCenterBefore);

            if (tableChanged)
            {
                // 还原,让事务拿到正确的「改前」快照,再由 mutator 重放同一次合并。
                liveTracks = beforeTracks;
                // 事务名与「点分析」区分开(变更文档兼容性段承诺过):用户在撤销栈里
                // 认得出哪一步是拖滑杆松手带出来的重分段,哪一步是自己点的分析。
                const char* txnName = (resegmentReason != AnalysisDoneReason::None) ? "Resegment" : "Analyze";
                scvb::output::commitCrvsTransaction(
                    authority_.undoManager(), crvsData_, txnName,
                    [&] {
                        applyAnalysisSegments(result, rangeStartSample, rangeEndSample, clearManual, analyzedTracks,
                                              minSegmentMs, sampleRate);
                    },
                    [this] { rebuildAllCurves(); });
                // [SL-279] **同一条撤销步**:commitCrvsTransaction 内部刚 beginNewTransaction 过,
                // 这里再 perform 一个动作会归进同一条事务(juce 语义)—— 一次 Ctrl+Z 同时还原
                // 段表与基线,一次 Ctrl+Y 又把两者一起前移。恒等的那一轮不压(空动作不入栈)。
                if (appliedChanged)
                {
                    authority_.undoManager().perform(new scvb::output::AppliedAnalysisAction(
                        runtime_.appliedLoudnessMode, runtime_.appliedCenterSlotPolicy, appliedLoudnessBefore,
                        appliedCenterBefore, appliedLoudnessAfter, appliedCenterAfter));
                }
            }
            else
            {
                rebuildAllCurves();
                // 段表逐字节没变 ⇒ 没有要撤的东西,不压撤销步(既有规矩)。但分析**确实**
                // 按当前设置跑过了,基线照样前移 —— 否则「需重新分析」提示会一直亮着,
                // 而用户已经重分析过了。
                runtime_.appliedLoudnessMode = appliedLoudnessAfter;
                runtime_.appliedCenterSlotPolicy = appliedCenterAfter;
            }

            // 应用完再比:改后的段表就是即将发出去的那一份。
            // 轨维只数**本轮真参与分析**的轨(见 analyzedTracks 的来源),范围维在
            // diffTrackInto 里按半开区间筛 —— 两条都与 previewAnalysis 的 manualKept
            // 同源,A-07 预览行与 A-02 摘要行的 {k} 才在同一把尺子上([SL-255] 复审③)。
            lastSegmentDiff_ = scvb::output::SegmentDiff{};
            for (int t = 0; t < static_cast<int>(scvb::state::kNumTracks); ++t)
            {
                if ((analyzedTracks & (1u << t)) == 0)
                {
                    continue; // 没参与的轨整表恒等,也不该贡献 kept
                }
                scvb::output::diffTrackInto(t + 1, beforeTracks[static_cast<std::size_t>(t)].segments,
                                            liveTracks[static_cast<std::size_t>(t)].segments, rangeStartSample,
                                            rangeEndSample, lastSegmentDiff_);
            }

            // [SL-491] clearManual 的**真实**清冻结位 —— 从 startAnalysis 起跑前挪到这里(落地分支)。
            // 取消 / 代号不符两条路都不经过本函数,于是「重新识别 → 取消」不再静默解冻。
            // 排在段表与 rebuildAllCurves 之后:冻结维交还引擎的那一刻,引擎读到的已是新曲线,
            // 不会先按旧 auto 曲线响几块。
            // 版本下标用此刻的 versionActive_。它等于起跑时那个,靠的是**两处**把改 versionActive_
            // 的路都接到作废上:setVersionActive 真切版本时 cancelAnalysis([SL-490]);
            // setStateInformation 载入时 bump 代号(复审补上)。今天写 versionActive_ 的只有这两处
            // 外加构造期;**再加第三条写路时必须同样作废在途分析**,否则清位会落到别的版本上。
            // 落地时再判一次「仍冻结」:分析期间用户自己解冻了的,不再发一次空 gesture。
            // gesture 三段式与 setTrackManual 的参数面写入同口径:宿主要看见一次完整的用户编辑,
            // 否则 Read 档下会把值当场顶回去。
            for (int t = 0; t < scvb::engine::kNumTracks; ++t)
            {
                if ((unfreezeMask & (1u << t)) == 0)
                {
                    continue;
                }
                const auto* frzRaw =
                    handles_.rawFrz[static_cast<std::size_t>(versionActive_ - 1)][static_cast<std::size_t>(t)];
                if (frzRaw == nullptr || juce::roundToInt(frzRaw->load(std::memory_order_relaxed)) == 0)
                {
                    continue;
                }
                auto* p = apvts.getParameter(scvb::params::freezeId(versionActive_, t + 1));
                if (p == nullptr)
                {
                    continue;
                }
                p->beginChangeGesture();
                p->setValueNotifyingHost(p->convertTo0to1(0.0f));
                p->endChangeGesture();
            }
        }

        runtime_.analysisRunning = false;
        runtime_.analysisProgress.store(result.cancelled ? 0.0f : 1.0f, std::memory_order_relaxed);
        // [J146] 任何一趟分析落地都结束拖动档预览:松手那一趟的 vadP 已按同一组参数写好(覆盖层与它
        // 逐位相同,撤掉不会让泳道跳),段表也已是真结果;别的分析(点「分析」)落地时预览的前提
        // 「段表还是上一次的」也不成立了。
        dropVadPreviewLocked();
        // [SL-255] 完成时的 §2.8 reason:松手档那一路随作业带过来(`resegmentReason`),
        // 点「分析」那一路带的是 None ⇒ 落 Analyze。
        //
        // ⚠ reason **随作业走、不留成员**([SL-255] 复审①):取消那条路根本不经过本函数
        // (handleAsyncUpdate 代号不符就整份丢弃),留在成员里的话「松手重分段 → 取消 →
        // 再点分析」会让后面那次「点分析」以 reason:"vad" 发出 —— Tab4 的陈旧基线与
        // undo 钮白名单都认不到它。代号一丢,reason 跟着丢。
        if (!result.cancelled)
        {
            analysisDoneReason_ =
                (resegmentReason != AnalysisDoneReason::None) ? resegmentReason : AnalysisDoneReason::Analyze;
        }
        crvsRevision_.fetch_add(1, std::memory_order_release);
    }
    analysisRunning_.store(false, std::memory_order_release);
}

// [SL-209] 分析产物合入段表(原 finishAnalysis 的内联循环;抽出来是为了能整个塞进
// commitCrvsTransaction 的 mutator)。调用方须已持 lifecycleMutex_。
void ScvbOutputAudioProcessor::applyAnalysisSegments(const scvb::analysis::PipelineResult& result,
                                                     std::int64_t rangeStartSample, std::int64_t rangeEndSample,
                                                     bool clearManual, std::uint16_t writeMask, double minSegmentMs,
                                                     double sampleRate)
{
    auto& version = crvsData_.versions[static_cast<std::size_t>(versionActive_ - 1)];

    for (int t = 0; t < 15; ++t)
    {
        // [SL-393] 掩码外的轨**只是上下文**:它们进了计算集(否则单轨会被判成「独唱」而
        // 按到正中,见 startAnalysis 的头注),但用户要改的只有掩码内那些。这一道不加,
        // 「恢复这一段」就会顺手把同范围内别的轨的段一并重写 —— 那与确认文案许诺的
        // 「只重算选中的这一段」正好相反,而且没有任何提示。
        if (!scvb::output::inWriteMask(writeMask, t))
        {
            continue;
        }
        const auto& src = result.segments[static_cast<std::size_t>(t)];
        if (src.empty())
        {
            // [SL-399 R16] 这道空判今天**只**挡「整条时间线上一段都没有」的轨(计算窗已经放到
            // 整条时间线,`src` 覆盖的就是它)。它**不再是**「scope 内无产出」的逃生口 ——
            // 改造前它挡的正是后者,于是「选区落在静音里」那一发对该轨是 **no-op**;计算窗放宽
            // 之后那句描述不再成立。窗内旧段的实得是**两支**([SL-399 R31] 补齐另一支):
            //   · 窗落在**更长的人声**里 ⇒ 整条 run 的产出被下面的 `clippedT0/clippedT1`
            //     **裁到窗内** ⇒ 旧段被一条**更短的 auto 段取代**(这是主路径:段多是从整条 run
            //     里 `split` 出来的,run 还在);
            //   · 窗内**确实无产出**(静音)⇒ 旧段被清掉、无替代。
            // 两支都是「旧段没了」,而且**两支都不归这个空判管** —— 它只挡整轨零段;两支的结局都由
            // 下面的 `kept`(与窗相交的 auto 段不保留)+ 裁剪循环(窗内有产出就写、没有就不写)
            // 一起决定,窄 scope 下这里一律走不到。
            // [SL-399 R22] ⚠ 「用户段免疫」只在 `clearManual=false` 档成立:**`clearManual=true`
            // 档下只有锁定段免疫**(`isUser = isLocked || (!clearManual && origin != Auto)`,
            // 见下面的 `kept`;这是 §1.6「重新识别(含手动段)」的既有语义,与本卡无关)。
            // 于是多出一个组合:**窗内有未锁定的手编段 + 全量分析在窗内无产出 + `clearManual=true`**
            // ⇒ 这些手编段被清掉、**而且没有任何东西替代**(改造前那一发是 no-op)。判据 **H5c**。
            // ⚠ [SL-399 R26] 走这条 `clearManual=true` 路的**有两个入口**,别只想到工具条那颗:
            //   · 选区「重新识别」(`tab-wave.js` 的 `doReidentify` / `analyze(scope,{clearManual:true})`);
            //   · **段检查器的「恢复自动」**(`tab-wave.js` 的 `segmentRestoreScope` + 同一个
            //     `clearManual:true`)—— 而它**出钮条件的四条**正是「未锁定的手编段」
            //     (`renderInspectorRestore`:`origin != auto` ∧ `!seg.locked` ∧ `editable`
            //     ∧ `!restoreWindowTooShort`;另有 `segmentRestoreScope` 回 null 时整行收起,
            //     与 smoke 的 b16b 同一条),所以上面那个组合在这颗钮上是**主路径**,不是边角。
            //     [SL-399 R31] 上一推的补记把这条路的结论写成了「被清掉」,本推改成**两支并列**
            //     (被裁出的短段取代 / 被清),`restoreWindowTooShort` 头注也按同一实情重写。
            // 用户可见的那一面写在 `CHANGELOG.md` 的 SL-399 条目里(作用面已放宽到两颗钮)。
            //
            // 这是**有意**的产品语义(裁定 b″ 逐字):写回窗内的段表 == 全量分析在该窗内的样子;
            // 全量分析在窗内没有段,窗内就不该留着旧段。改造前的 no-op 是「VAD 在 scope 里没
            // 看到人声」的**副作用**,不是设计 —— 用户刚点的那颗钮写着「重新识别」,却对那段
            // 什么都不做,才是更难解释的那一半。
            //
            // 判据:**H5**(窗内无产出 ⇒ 该段被清、其余段逐字节不变)/ **H5b**(窗落在两段之间的
            // 精确静音间隙上 ⇒ 段表逐字节不变)/ **H5c**(`clearManual=true` 档:窗内未锁定的
            // 手编段被清、锁定段逐字节留下);删除式 **D8**(把「裁完窗内无产出 ⇒ continue」
            // 注回去 ⇒ H5 红在「S 仍在」那格)。把窗内产出与既有段按**区间**对齐(而不是整段清)
            // 是另一件事,统筹已立 **SL-410**。
            continue;
        }
        auto& dst = version.tracks[static_cast<std::size_t>(t)].segments;

        // 保留两类既有段:
        //   ① 用户段(user_edited / user_created / locked)—— ADR-008「重分析不覆盖」;
        //   ② **完全落在本次分析范围之外**的 auto 段 —— 局部重分析只对
        //      (轨道 × 时间区间)失效,绝不能触碰其他区间的已有结果(ADR-008 / §4.4)。
        // 修复前这里是「本次产出 + 用户段」整表替换,于是「划了循环区 → 点分析」
        // 会把循环区**之外**先前分析出来的段全部静默抹掉,UI 上毫无提示。
        // 与范围**相交**的 auto 段(含跨边界者)由本次产出取代 —— 那正是被重分析的区间。
        std::vector<scvb::state::Segment> kept;
        for (const auto& sg : dst)
        {
            // clearManual(§1.6 opts「重新识别(含手动段)」)= 连用户段一并重算:
            // 用户读了二次确认文案、点了确认,就该真的清掉手动段 —— 此前 opts 整个被丢弃,
            // 行为与普通分析逐字节相同,是「按钮亮着、点了没用」。范围外的段仍然保留。
            //
            // ⚠ `locked` 段**不在 clearManual 的清除面内**:契约 §1.6「`locked=true` 段不受
            // 影响,**须先逐段解锁**」、§5.4「`locked` 段免疫」—— clearManual 只放开
            // 「origin≠auto」那一层保护,锁是用户显式挂上的第二道闸,只有 `set_locked` 摘得掉。
            // 修复前这两个判据被折进同一个 `!clearManual &&` 短路里,于是 clearManual 把
            // 锁定段一并抹掉,与冻结契约、与 mock 的 `isProtectedSegment` 三方对不齐
            // (#148 复审【重要】③;这是 #87 接 opts 时漏掉的一处,契约文字一字未动)。
            const bool isLocked = scvb::state::segmentLocked(sg.flags);
            const bool isUser =
                isLocked || (!clearManual && scvb::state::segmentOrigin(sg.flags) != scvb::state::SegmentOrigin::Auto);
            const bool outsideRange = sg.t1 <= rangeStartSample || sg.t0 >= rangeEndSample;
            if (isUser || outsideRange)
            {
                kept.push_back(sg);
            }
        }

        // ---- [SL-414 第 2 推] 三段式:clash 过滤 → 段表兜底并入 → 裁剪落笔 ---------------
        // 顺序的真源 = masterPlan 02 §3.4 步骤 5(commit 8829bf4):兜底在新段做完 clash
        // 过滤**之后**、写回窗裁剪**之前**,对该轨「幸存新段」跑。
        //
        // **为什么兜底必须在 clash 过滤之后**(#261 首轮 Claude-A【重要】②):并入后的长段
        // 可能与既有用户段 clash —— 若在管线里并、到这里再过滤,「与用户段重叠的 210ms 短段」
        // 会把并出来的整条长段一起拖进 clash,从「丢 210ms 那条」升级成「丢整条」。先过滤:
        // 与用户段重叠的新段整条落选,留下的空档由兜底的「相接」判据兜住(幸存新段在空档
        // 两侧不相接 ⇒ 不并),用户段天然是屏障,长段不再跨用户段。
        //
        // **裁剪为什么留在最后**:整条时间线重分析(range = 全覆盖)时裁剪是恒等变换,兜底
        // 看到的就是管线区间产物原样;选区/范围档重分析时,裁剪在兜底**之后**才发生 ⇒ 窗边
        // 裁出的残段([SL-399 R8] 那条账)在兜底眼里不存在,照旧按 R8 的口径留在段表里
        // (spec 8829bf4 的语序)。
        //
        // ⚠ 落到实现上,「裁剪在兜底之后」靠的是**两个几何各归其位**([SL-414 第 2 推] 裁定 1):
        //   · clash 判据用**裁剪后**的几何(与改造前逐字同形,否则全量产出的新段会与窗外
        //     kept auto 段在 raw 域假性相交、把整条产出错杀);`clippedT1 <= clippedT0` 的整段
        //     丢弃同理(那一段在窗内没有任何落笔面);
        //   · `survivors` 里存的是**原始几何**(`as.t0Samples` / `as.t1Samples`,逐字抄),
        //     裁剪挪到下面组 `next` 的循环里**落笔那一步**才发生。
        // 反过来(把裁剪后的几何存进 `survivors`)语序就变成「裁剪 → clash → 兜底」:选区重
        // 分析时一条被窗裁到 < MIN SEG 的残段会被并进邻段、**改用邻段的 pan/vol**,SL-399 的
        // 不变量「写回窗内段表 == 全量分析在该窗内的样子」被静默动一处。**HOST SL414 (c)** 钉
        // 的就是这一格(写回窗左端切进首段内部、裁出 1000ms 的窗边残段 ⇒ 它照旧留在表里、
        // pan/vol 仍是它自己的)。
        //
        // [SL-399 R3/R9] **兜底的两个入参随作业走**:`minSegmentMs` / `sampleRate` 是本作业
        // `config_.segmentation.minSegmentMs` / `config_.sampleRate`(交接处随 `PendingAnalysis`
        // 一起带过来),**不在写回时刻从 `runtime_` / `sampleRate_` 重取** —— 分析在途时拖
        // MIN SEG、或 `prepareToPlay` 换 SR(它不取消在途作业)都不会把别的基数混进这一趟。
        std::vector<scvb::analysis::AnalysisSegment> survivors;
        survivors.reserve(src.size());
        for (const auto& as : src)
        {
            // [SL-399] **新段按写回窗裁剪**(不是「相交就整段写」)。计算窗放宽到整条时间线之后,
            // `src` 覆盖的是整条时间线,而上面那道 `outsideRange` 只管**既有**段(决定留谁),
            // 不管**新**段(决定写谁)。
            //
            // ⚠ 这里必须**裁**(而不是 WIP 首版的「相交就整段写」):整条时间线上解出来的段是
            // 一整条 `[0, coveredS)`,它「与 scope 相交」⇒ 整段写下去 ⇒ 范围**外**那半截被
            // 静默改写。SL-209「局部(选区)分析不碰范围外的段」与 R6「范围 A 分析 → 范围 B
            // 分析 → A 的段仍在」当场红,连带两条「段表该变却没变 ⇒ 撤销步没压进去」的格。
            // 裁到窗内之后,窄 scope 写出来的段与首版(计算窗 = scope 窗)时**逐字同形**:
            // 首段 t0 == 窗起点、末段 t1 == 窗终点,pan/vol 仍取整条时间线上下文解出来的值
            // (那才是本卡要的:值来自全量上下文,写回只落选区)。
            //
            // [SL-399 R8] **窗边裁剪可能产出短于 `segmentationMinSegmentMs` 的段** —— 这是
            // 与改造前「分析窗边界处天然出短段」**同形**的老形态,不是新缺陷;不同的是
            // **频率变高了**:计算窗恒覆盖整条时间线,于是首末两段几乎总要被裁一次,而改造前
            // 只有「scope 边界恰好落在 VAD 段内部」时才现形。UI 对最短段的展示假设(段块最小
            // 可点宽度 / 检查器的「起止」可编辑性)此前就是按这个形态成立的,没有新增前提;
            // 兜底跑在裁剪**之前**(见本段头注的三段式),窗边残段在兜底眼里不存在 ⇒ R8 的账不动。
            // ⚠ 这句**有前提**([SL-414 第 4 推] 补,pr-agent 的反例):它指的是**长段被窗裁出来的**
            // 残段 —— 那种段的原始几何 ≥ MIN SEG,兜底看不见它的短。若某条产物**自身**就短于
            // MIN SEG、而它相接的邻段整条落在窗外,兜底仍会把它并进**窗内**那一侧(窗外那条已经
            // 不在 `survivors` 里),而全量分析会把它并进**窗外**那条 ⇒ 这一档与全量分析不同形,
            // 见 **SL-417**(行为面另立封存,不在本卡;要真对齐得让兜底看见窗外的相接邻段,
            // 那是 [SL-399] 的设计面改动)。
            //
            // ⚠ [SL-414 第 2 推] 上面这对 `clippedT0/clippedT1` **只喂 clash 判据**,不进
            // `survivors`(见本段头注的三段式):兜底必须看见**原始几何**,否则窗边残段会被
            // 并进邻段。
            const std::int64_t clippedT0 = std::max(as.t0Samples, rangeStartSample);
            const std::int64_t clippedT1 = std::min(as.t1Samples, rangeEndSample);
            if (clippedT1 <= clippedT0)
            {
                continue; // 完全在窗外的产出:丢掉(它的信息属于窗外,不该在这里落笔)
            }
            // 与保留段重叠则让位(用户段优先;范围外 auto 段本就不该与范围内产出重叠)。
            bool clash = false;
            for (const auto& k : kept)
            {
                if (clippedT0 < k.t1 && k.t0 < clippedT1)
                {
                    clash = true;
                    break;
                }
            }
            if (!clash)
            {
                scvb::analysis::AnalysisSegment s;
                // **原始几何**(逐字抄管线产出):裁剪留到组 `next` 那一步。
                s.t0Samples = as.t0Samples;
                s.t1Samples = as.t1Samples;
                s.pan = as.pan;
                s.volDb = as.volDb;
                s.origin = scvb::analysis::Origin::Auto;
                survivors.push_back(s);
            }
        }

        // [SL-414] 段表兜底(相接口径与「值取被并入段」见 Segmentation.h 头注):对幸存新段
        // 跑,users/locked 不在幸存列表里(它们在 kept)且相接判据保证绝不并过被 clash 丢掉
        // 的空档 —— 两侧语义在此会合。入参随作业走(R3/R9),见本段头注。
        scvb::analysis::mergeShortAutoSegments(survivors, minSegmentMs, sampleRate);

        std::vector<scvb::state::Segment> next;
        next.reserve(survivors.size() + kept.size());
        for (const auto& s : survivors)
        {
            // [SL-414 第 2 推] **裁剪落笔在这一步**:上面喂给 clash / 兜底的是原始几何,
            // 到这里才夹进写回窗(表达式与上面那对逐字同形,只是晚了半步)。于是窗边残段在
            // 兜底眼里是「一条原始长段」⇒ 不并 ⇒ 裁完照旧留下([SL-399 R8] 的账)。
            const std::int64_t t0 = std::max(s.t0Samples, rangeStartSample);
            const std::int64_t t1 = std::min(s.t1Samples, rangeEndSample);
            // ⚠ `t1 <= t0` 今天**到不了**:上面那道 `clippedT1 <= clippedT0` 已保证每条幸存段
            // 与窗有正长度交集,而兜底只会把几何往外延。留着是落笔点的形状守卫 —— 零长/反向段
            // 写进段表是既有判据里的坏形态,将来若有人换掉对齐判据,这里不会默默写出一条。
            if (t1 <= t0)
            {
                continue;
            }
            scvb::state::Segment seg;
            seg.t0 = t0;
            seg.t1 = t1;
            seg.pan = juce::jlimit(-100.0f, 100.0f, static_cast<float>(s.pan));
            seg.volDb = juce::jlimit(-24.0f, 12.0f, static_cast<float>(s.volDb));
            // [SL-548 / J162] 分析产出的段不带手动位(bit3/bit4);`kept` 里的段原样保留自己的位。
            // 于是被接管的轨上一旦混进新产出的段,就不再「每段都带位」⇒ 该维不再算手动常值。
            seg.flags = scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::Auto, false);
            next.push_back(seg);
        }
        next.insert(next.end(), kept.begin(), kept.end());
        std::sort(next.begin(), next.end(),
                  [](const scvb::state::Segment& x, const scvb::state::Segment& y) { return x.t0 < y.t0; });
        dst = std::move(next);
    }
}
