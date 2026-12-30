// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <juce_audio_processors/juce_audio_processors.h>

#include <array>
#include <optional>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map> // [SL-536] uiGestures_
#include <memory>
#include <utility>
#include <vector>

#include "OutputAuthority.h"
#include "output/StateRestoreDiag.h" // [SL-218] 未恢复节位图(JUCE-free)
#include "output/SegmentDiff.h" // [SL-255] §2.8 diff 块的纯函数比对(JUCE-free,scvb_tests 直接断言)
#include "OutputParams.h"
#include "OutputUiState.h" // [J148] OutputActiveTab(runtime_.activeTab 的序号类型)
#include "ParamUndo.h" // [SL-536] 参数 / 配置进插件撤销栈
#include "diag/StreamLog.h" // 音频流启停与起播的诊断行
#include "diag/VizRateMeter.h" // [B 线 M07b] viz 实得速率(进程内计数,不进共享内存)
#include "dsp/ParamSmoother.h"
#include "engine/PlayheadShot.h"
#include "AutomationPrinter.h"
#include "ipc/PlatformSegmentBackend.h" // 按平台选段后端(Windows 分支自带 NOMINMAX,见该头)
#include "analysis/AnalysisPipeline.h"
#include "analysis/VadPreview.h" // [J146] 拖动档预览的计算核(与流水线 S1 同一份实现)
#include "output/BusXfade.h"
#include "output/MeterShot.h"
#include "output/OutputSession.h"
#include "output/VizPublisher.h"
#include "state/OutputStateCodec.h"
#include "state/SegmentEdit.h"
#include "state/StateCodec.h"

namespace scvb::output
{
class OutputEditor; // 桥编辑器(T29),createEditor 实例化。

// 写入守卫待确认的来由(契约 §2.1 `print_guard.reason`)。两种来由**同一套机制、同一条判据**:
// 不是 None 即待确认,确认前打印器止于 ARMED(零 gesture、零写入;试听照常)。
//   · Restore     —— 加载守卫(04 §5.3):恢复出 output_enabled=ON。UI 出横幅⑦「继续写入自动化」;
//   · FirstEnable —— [J166] 首次开输出:UI 请求「开,但先等我确认」(§1.3 opts.requireConfirm)。
//                    UI 出 Tab1 的 write 确认条,点「知道了,开始」才确认。
// 确认入口两种来由共用一个:§1.34 confirmPrintGuard。
enum class PrintGuardReason : std::uint8_t
{
    None = 0,
    Restore = 1,
    FirstEnable = 2,
};

// 上桥字面量(契约 §2.1 `print_guard.reason` 的取值域)。None 不上桥(pending=false 时不带 reason)。
inline const char* printGuardReasonName(PrintGuardReason r) noexcept
{
    switch (r)
    {
    case PrintGuardReason::Restore:
        return "restore";
    case PrintGuardReason::FirstEnable:
        return "firstEnable";
    case PrintGuardReason::None:
        break;
    }
    return "";
}
} // namespace scvb::output

// Output 桥面的运行时 state(T29;除下面标注的两个首启已读位外,**消息线程独占** ——
// [M] 写 / OutputEditor::emitTick 读)。
// 与 CFGS(OutputStateCodec)承载的持久化子集互补:此处字段是「桥面可写、未必持久化」的运行时态,
// 持久化扩展归后续任务(**例外**:`segmentation*` 三项自 [SL-411] 起随工程保存,见其声明处);
// CRVS 段真身单独以 crvsData_ 承载(段/pan_curve/版本名)。
struct OutputRuntimeState
{
    // range(§1.8;0=follow 1=daw_loop 2=manual)
    int rangeMode = 0;
    double rangeStartS = 0.0;
    double rangeEndS = 0.0;

    // analysis(§1.18/§1.19/§1.20/§1.21)
    // [SL-416] vad 五字段 + transition_ramp_ms(下面那一行)**随工程保存**(CFGS 第四档,abi=5):
    // 初值引用 codec 的规格默认(值域与默认值的单一真源 = `OutputStateCodec.h` 的 `kOutputVad*` /
    // `kOutputTransitionRampMs*`),别在这里写第二份字面量。**本卡动手前这三处本来就互不相同**
    // (引擎初值 −45/3/200 vs web 滑杆 def −38/6/180 vs 02 §0.3 的出厂档 −38/6/250)——
    // A24 里用户念的「默认」正是引擎那一组;本卡把它们收到**一处**。
    float vadThresholdDb = scvb::state::kOutputVadThresholdDbDefault;
    float vadHysteresisDb = scvb::state::kOutputVadHysteresisDbDefault;
    int vadHangoverMs = static_cast<int>(scvb::state::kOutputVadHangoverMsDefault);
    int vadPaddingPreMs = static_cast<int>(scvb::state::kOutputVadPaddingPreMsDefault);
    int vadPaddingPostMs = static_cast<int>(scvb::state::kOutputVadPaddingPostMsDefault);
    // [SL-411] 分段三项**随工程保存**(CFGS 第三档,abi=4):`getStateInformation` 写盘、
    // `setStateInformation` 恢复,值域由 codec 校验(valley|vad_only / 0..100 / 50..2000)。
    // 此前它们只活在这里 —— 重开工程一律回默认,而**分析同样按默认跑**
    // (消费方见 `OutputProcessor.cpp` 的 `cfg.vad.minSegmentMs` / `cfg.segmentation.*`)。
    //
    // [SL-411 R14] 两个默认值**引用 codec 的常量**(值域与默认值的单一真源 = `OutputStateCodec.h`),
    // 别再在这里写第二份 50.0f / 120 —— 那种「默认值散在几处」正是本卡修的漂移面。
    // `"valley"` 仍是字面量:codec 用**字符串**承载这一档、序号↔串的映射在 `segModeString()`
    // (`OutputStateCodec.cpp`),没有可引用的字符串常量;改 mode 的拼写要连着桥面白名单
    // (`BridgeArgs.h::isSegmentationMode`)一起改。
    juce::String segmentationMode = "valley"; // 02-dsp-spec §362:valley(默认)/ vad_only
    float segmentationSensitivity = scvb::state::kOutputSegSensitivityDefault;
    int segmentationMinSegmentMs = static_cast<int>(scvb::state::kOutputSegMinSegmentMsDefault);
    // [SL-416] 同一条纪律:初值引用 codec 的规格默认(§1.20:20..300,默认 80);桥面
    // `handleSetTransitionRampMs` 也按同一对常量夹取。
    float transitionRampMs = static_cast<float>(scvb::state::kOutputTransitionRampMsDefault);
    juce::String loudnessMode = "kw_integrated";
    juce::String centerSlotPolicy = "priority_queue";
    // [SL-279] 上次**全量分析**所用的那一档(03 §6.3 stale 派生式的另一半)。
    // 与上面两项同锁协议:setAnalysisConfig / finishAnalysis / 撤销动作持锁写,
    // getStateInformation / analysisConfigWithApplied 持锁读。
    juce::String appliedLoudnessMode = "kw_integrated";
    juce::String appliedCenterSlotPolicy = "priority_queue";

    // channels[15](§1.15;index = ch-1)
    // [SL-472] 除 `sourceChannels` 外七项**随工程保存**(CFGS 第五档,abi 5→6):`getStateInformation`
    // 写、`setStateInformation` 恢复,值域由 codec 校验。**下面的初值同时是旧工程(abi≤5)与坏值的回落值**
    // —— `OutputStateCodec.h` 的 `OutputChannelState` 逐项抄了这一组;改这里的初值要连着那边一起改
    // (`HOST SL472` 的旧工程那一格会逐项对拍两边)。[J150] `autoLabel` **不在这一组**:它不进 CFGS,
    // 随 PRMS 走(见该字段的注释)。
    struct Channel
    {
        bool enabled = true;
        juce::String label;
        int sourceChannels = 0; // 只读;0=未检测(每拍由 refreshSourceChannels 从音频环段头回填)
        bool participateAutoPanSet = false; // false=未显式设置 → participatesInAutoPan() 一律 true([J83])
        bool participateAutoPan = false;
        int priority = 5;
        bool leadLock = false;
        bool leadVolExempt = false;
        int pairId = 0; // 0=无配对,1..7=配对组
        // [J150] 最近一次**自动**填进 label 的 DAW 轨道名(空 = 没有)。「label 是不是用户亲手起的」
        // 不另存标志位,而是由这两者**推导**(见 labelFollowsTrackName):label 为空、或仍等于上次自动填的
        // 名字 ⇒ 跟随轨道名;否则 ⇒ 用户命名,不再被轨道名覆盖。于是桥面 setChannelConfig、撤销、载入
        // 改 label 时都不用同步任何标志 —— 改成别的名字自然成了用户命名,清空自然回到自动。
        // 不进 CFGS:随工程存在 PRMS 根节点属性 `channels_auto_label`(见 OutputUiState.h)。
        juce::String autoLabel;
        bool labelFollowsTrackName() const { return label.isEmpty() || label == autoLabel; }

        // 参与自动 pan 的取值口径(三处消费方 —— 广播区 / §2.1 快照 / 分析流水线 —— 同源)。
        //
        // **未显式设置时一律参与**,不再按源声道推导。[J60] 原本写的是「mono 默认参与 /
        // stereo 默认不参与」,理由是「立体声源自带声像,自动 pan 会把它压塌」。但检测值来自
        // `getMainBusNumInputChannels()`,那是**轨道总线布局**,不是素材本身是不是立体声 ——
        // Cubase 里一条单声道人声放在立体声轨上就报 2。于是接上检测之后,真机上 15 条人声轨
        // 里绝大多数被判成「不参与」,而 AutoAssign 对不参与的轨按「保持现值」处理,现值 = 从未
        // 被写过的 pan 参数 = 0 —— 分析把 0 烘焙进段表,打印器再把 0 写进自动化:
        // 「大部分轨回到中间、只剩两条(恰好是 mono 轨)在左边」(v5.1 实测 P0-B)。
        // 这比 v5 的「全居中」更隐蔽:它一半有效,看起来像分配算法本身不平衡。
        //
        // 真正该由用户决定的是「这条轨要不要参与」,轨道页每轨都有那个开关;检测值继续服务
        // 它该服务的地方(分布图的 ST 角标与张开线、viz 的 stereoMask、dual-pan 解码)。
        // 本行的默认档由 **[J83]** 裁决(取代 [J60] 的按源声道推导);变更文档见
        // docs/contract-changes/20260826-j83-participate-default.md。
        bool participatesInAutoPan() const { return participateAutoPanSet ? participateAutoPan : true; }
    };
    // [#256 R10(复审 3-2;B1 更正)] 上界取 `scvb::engine::kNumTracks` —— 真源是
    // `src/core/engine/VersionStore.h` 里**namespace 作用域**的 `inline constexpr int kNumTracks = 15`
    // (⚠ **不是** `engine/DspArbiter.h` 那个同名常量:它是 `DspArbiter` 的**类作用域**成员,
    // 给不出 `scvb::engine::kNumTracks` 这个限定名),经本文件已 include 的 `OutputAuthority.h`
    // → `engine/VersionStore.h` 可见,不必新加 include。与 `startAnalysis` 里那三处循环同源:
    // 常量整体漂到 16 时声明与循环一起跟上,不会出现「数组 15 / 循环 16」这种越界。
    // 声明不算挂账,所以这一处换掉。
    std::array<Channel, scvb::engine::kNumTracks> channels;

    // ui(active_tab/guide_seen/tour_seen;scale/language 由 Processor 成员承载)
    //
    // [J148] active_tab 自本版起随 PRMS 持久化(§1.31「重开面板恢复上次 tab」),于是它与下面
    // 几位一样跨线程:宿主线程的 get/setStateInformation 读写、消息线程的 setActiveTab 桥入口写、
    // 25Hz 的 buildStateSubtree 读。故存**序号**进 atomic(juce::String 装不进 atomic),名字 ⇄ 序号
    // 的换算只在 OutputUiState.h 一处。单字段、无跨字段不变式,写方不需要持 lifecycleMutex_。
    std::atomic<scvb::output::OutputActiveTab> activeTab{scvb::output::OutputActiveTab::kMaster};
    // 首启已读位同样跨线程:自 T37 起它们随 PRMS 持久化,
    // 于是宿主线程的 setStateInformation 会写、消息线程 25Hz 的 buildStateSubtree 会读。
    // 用 atomic 而不是让读方去抢 lifecycleMutex_ —— 25Hz 的 emit 路径不该为两个 bool
    // 跟宿主的 prepare/setState 抢锁。写方仍走 bridgeSetGuideSeen/bridgeSetTourSeen。
    std::atomic<bool> guideSeen{false};
    std::atomic<bool> tourSeen{false};
    // 用户显式选过语言(§1.30 setLang 被调用过)。与上面两位同机制随 PRMS 持久化。
    std::atomic<bool> langChosen{false};

    // 运行时态(不入 state chunk、不随工程持久化)
    // 写入守卫(04 §5.3 / 契约 §1.3、§1.34 / 05 §2.0 横幅⑦;[J166] 起也管首次开输出)。
    // 值 = 待确认的来由(见 PrintGuardReason),None 即不待确认。四个写点,全在 processor 里:
    //   · setStateInformation:CFGS 解码成功后置为「恢复出来的 output_enabled」—— 恢复 ON 即 Restore,
    //     恢复 OFF 即 None;
    //   · setOutputEnabled(true, requireConfirm=true)([J166],桥面 §1.3 opts):此刻不待确认才置
    //     FirstEnable(已有 Restore 就留着 Restore,它的横幅就是那次确认);
    //   · confirmPrintGuard(桥面 §1.34 唯一确认入口,两种来由共用):置 None;
    //   · applyOutputEnabled(false):输出一关,「待确认的那次 ON」这个条件就不在了,守卫随之解除
    //     (不解除的话横幅会在开关 OFF 时仍说「输出开关处于写入自动化状态」)。
    // 行为读方 = timerCallback 的三态求值(非 None 时即便「播放中 ∧ 在区间内」也只给 ARMED);
    // 展示读方 = 桥面 emit(scvb.state.print_guard.{pending, reason},经 printGuardReason())。
    // 同一实例上宿主再次 setStateInformation(带插件状态的宿主撤销、A/B 对比、载入预设)也会
    // 重新置位 —— 有意如此:processor 分不出「重开工程」与「宿主重灌状态」,宁可多要一次确认
    // 也不在状态被换掉之后照旧打印。代价是这类操作后横幅⑦会再出现一次(USER_GUIDE 已写)。
    // 首次开输出的确认条挂着时宿主重灌 ON ⇒ 来由换成 Restore,仍待确认:横幅⑦随之出现;同一个窗口里
    // 确认条若还挂着会与它并存(两枚钮都是 §1.34 这一个入口,点哪个都算确认)。
    // atomic:setStateInformation 可在宿主线程上跑,桥面 emit 在消息线程 25Hz 读(同 guideSeen 的理由)。
    // 单个 atomic 装「待确认 + 来由」两件事,读方不会看到「待确认但来由是上一次的」这种撕裂。
    std::atomic<scvb::output::PrintGuardReason> printGuard{scvb::output::PrintGuardReason::None};
    static_assert(std::atomic<scvb::output::PrintGuardReason>::is_always_lock_free,
                  "printGuard 必须 lock-free(§8;宿主线程写、消息线程读)");
    bool recaptureArmed = false;
    std::uint16_t recaptureTracksMask = 0;
    double recaptureStartS = 0.0;
    double recaptureEndS = 0.0;
    bool recaptureAutoStop = false;
    // [J87] 布防时是不是**由我们**替用户打开的 01 采集(裁定①)。撤防时只有这一位为真才把
    // 采集关回去(裁定③「恢复布防前的原值」)—— 布防前本来就开着的,撤防后必须保持开。
    bool recaptureAutoEnabledCapture = false;
    // [J87] 上一拍的播放头位置(秒),用于「越过选区右边界」的**边沿**判定(裁定③)。
    // 用边沿而不是电平:布防时播放头若已在选区右侧,电平判定会当场自撤防。<0 = 尚无上一拍。
    double recapturePrevPlayheadS = -1.0;
    bool analysisRunning = false;
    bool analysisHasProgress = false;
    // [W] 分析线程写 / [M] 25Hz emit 读 —— runtime_ 其余字段都由 lifecycleMutex_ 串行,
    // 只有这一条是跨线程的,必须 atomic(裸 float 在严格内存模型下是 UB)。
    std::atomic<float> analysisProgress{0.0f};

    // config_seq(§2.1 顶层;ctrl 广播区整体版本号,任一字段变化 +1)
    std::uint32_t configSeq = 0;
};

// ScvbOutputAudioProcessor —— Output 插件处理器(01 §5.2 伪代码全实现,T24)。
// 读 15 环 → covered 判定/读中换代弃用/失准计数(ShmRingMixSource)→ 取值仲裁(OutputAuthority/
// DspArbiter)→ gain/pan(mono equal-power / stereo dual-pan+width,[J57])→ 求和 → ms_balance
// ([J58] 总线 M/S)→ busXfade 替换总线([J32] 200ms 注入延迟 + 80ms per-channel 淡入)。
// T29:持有 CRVS 段真身(crvsData_)+ OutputRuntimeState,提供桥编辑器(OutputEditor)入口。
class ScvbOutputAudioProcessor final : public juce::AudioProcessor, private juce::Timer, private juce::AsyncUpdater
{
public:
    ScvbOutputAudioProcessor();
    ~ScvbOutputAudioProcessor() override;

    void prepareToPlay(double sampleRate, int samplesPerBlock) override;
    void releaseResources() override;

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override;

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;
    void processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midiMessages) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "SCVB Output"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int index) override;
    const juce::String getProgramName(int index) override;
    void changeProgramName(int index, const juce::String& newName) override;

    void getStateInformation(juce::MemoryBlock& destData) override;
    void setStateInformation(const void* data, int sizeInBytes) override;

    // T15:123 参数冻结布局(APVTS)。
    juce::AudioProcessorValueTreeState& getAPVTS() { return apvts; }
    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout();

    // T17:50Hz 打印器挂 Processor 而非 Editor。
    scvb::output::AutomationPrinter& getPrinter() { return printer_; }

    // [M] UI/桥入口(T25 冻结契约):group/采集/输出开关/活动版本。
    void setGroupId(int groupId);
    void setCaptureEnabled(bool on);
    // [J166] requireConfirm = 契约 §1.3 的 `opts.requireConfirm`:`on=true` 时在**同一次调用里**
    // 置写入守卫(FirstEnable),点「知道了,开始」(→ confirmPrintGuard)之前打印器止于 ARMED。
    // 与「开」放在同一次调用里是要点:分成两次桥调用的话,中间那一拍 25Hz tick 就可能进 PRINT。
    void setOutputEnabled(bool on, bool requireConfirm = false);
    // [加载守卫 / J166] 契约 §1.34 confirmPrintGuard 的落地方(幂等,零 gesture;两种来由共用)。
    void confirmPrintGuard();
    scvb::output::PrintGuardReason printGuardReason() const
    {
        return runtime_.printGuard.load(std::memory_order_acquire);
    }
    bool printGuardPending() const { return printGuardReason() != scvb::output::PrintGuardReason::None; }

    // [J87] 局部重采集布防(04 §4.2;桥面 §1.23 recaptureArm 的落地方)。两个口都在 [M]。
    // 放在 processor 而不是 editor 里,是因为**撤防有两条触发路径**:桥面显式撤防,与 25Hz
    // tick 里「播放头越过选区右边界」的自动撤防(裁定③)。两条必须走同一段「关采集/恢复原值」
    // 的代码,分头写迟早会漂。armRecapture 只在 false→true 那一跳记「是不是我们开的采集」——
    // 中途改选区/改轨勾选会再次调用它(04 §4.2 ②「立即以新值为布防范围」),那时不能重记,
    // 否则布防前的原值就被现在这个(已被我们改成 true 的)值冲掉,撤防后再也关不回去。
    void armRecapture(std::uint16_t tracksMask, double startS, double endS, bool autoStop);
    void disarmRecapture();
    // [SL-484] 返回 false = PRINT 态拒绝(契约 §1.9 `{rejected:"printing"}`),versionActive_ 不动。
    // 判据不在这里另写:走 `stepAuthority(..., VersionSwitchRequest)` 那一份。
    // [SL-490] 真切换且分析在途时,先 cancelAnalysis() —— 结果整份丢弃,不写进新版本。
    // [SL-531] 真切换时同样丢弃已排未到点的松手档重分段防抖。
    [[nodiscard]] bool setVersionActive(int version);
    int groupId() const { return groupId_; }
    int versionActive() const { return versionActive_; }
    bool captureEnabled() const { return captureEnabled_; }
    bool outputEnabled() const { return outputEnabled_; }
    double sampleRate() const { return sampleRate_.load(std::memory_order_relaxed); } // 原子读(PR#55 第9轮)
    // [Z1] 新实例的出厂档位(百分比)。mac 上 Output 默认 80:100% 的 1180×780 在笔记本屏幕上太大。
    // 优先级不变:工程 state > 全局默认(uidefaults)> 本常量。Windows 仍是 100。
    // OutputStateCodec 的默认值不跟着改:那是「解不出来时」的默认,golden 依赖它。
#if JUCE_MAC
    static constexpr int kFactoryUiScalePercent = 80;
#else
    static constexpr int kFactoryUiScalePercent = 100;
#endif
    int uiScalePercent() const { return uiScale_; }
    juce::String uiLanguage() const { return uiLanguage_; }
    // [J75] T43:写 state ui.master_chart_mode(随工程持久化);"trajectory" 以外一律回落 "distribution"。
    void setMasterChartMode(const juce::String& mode);
    juce::String masterChartMode() const { return masterChartMode_; }
    // [SL-215] 会话 GUID(36 字符 dashed UUID,恒非全零)。桥面 §1.1 快照的 session_guid 取这里。
    juce::String sessionGuid() const { return sessionGuid_; }
    // [J150] 宿主标识(闭集 "reaper" / "live" / "cubase" / "other",取值口径见 HostId.h)。
    // 桥面 §1.1 快照的 `host` 取这里;构造期判定一次,实例寿命内不变。
    const char* hostId() const { return hostId_; }
    // [J150] **仅供测试**:让**之后构造**的实例按指定宿主类型判定;传 std::nullopt 恢复按真实宿主判定。
    // 为什么需要它:harness 进程本身不是任何 DAW,不注入就只测得到 "other" 那一支 ——
    // 把构造函数里那一行判定换成常量 "other",用例照样全绿。生产代码不得调用。
    // 与 setSidecarBaseDirForTesting 同款(进程级静态、单测线程写)。
    static void setHostTypeForTesting(std::optional<juce::PluginHostType::HostType> type);
    // [SL-233] **仅供测试**:把 sidecar 落盘根目录改到临时目录,避免单测写真实用户会话目录
    // (崩溃即残留、并行 worktree 互相串扰)。传空 path 恢复默认位置。生产代码不得调用。
    // 与 uidefaults::setStorageDirForTesting 同款(那处的理由逐条适用)。
    static void setSidecarBaseDirForTesting(const std::filesystem::path& dir);

    // [SL-215/SL-226] 设置页存储状态行的两个真源:特征落在哪(内嵌/外部)+ 实际多少字节。
    // 两个必须成对读 —— 只看字节数分不出「内嵌 0.5MB」与「转出后引用节 0.5MB」。
    std::int64_t featureBytes() const;
    bool featuresInSidecar() const;
    // 桥面 ui 落 state(§1.30 setLang / §1.29 commitUiScale)。基类 WebViewHost 只维护 editor
    // 局部值,而 §2.1 的 ui.language / ui.scale 取自这里 —— 不落 processor,下一次 state emit
    // 会把旧值回推给 UI(T37 真机 bug A-1:选中文后切 tab 变回英文)。
    void bridgeSetUiLanguage(const juce::String& lang); // 已由桥层 normalize({zh,en,fr})
    // [M] 语言还没定的实例(没载入过工程里的语言、也没在本实例选过)改用系统级全局默认。
    // 构造时调一次,createEditor() 建编辑器之前再调一次:先插好、后在别的插件里选语言时,本实例构造那会儿
    // 全局默认还是空的,而语言卡又因「已选过」不再弹 —— 不重读就一直停在出厂的 en。
    void followGlobalUiLanguage();
    // 语言还没定的实例此刻该用的语言:有全局默认用全局默认,没有就用出厂的;已定的就是它自己的。
    // 存盘写的是这个值:选了语言之后还没开过本实例的窗口就存盘时,成员里仍是旧值,照它存下去,重开工程
    // 就会被当成「工程里存过的语言」固定住。只算不改成员,所以开着的窗口不会因为存盘当场换语言。
    juce::String resolveUiLanguage() const;
    void bridgeSetUiScalePercent(int percent); // clamp [MinUiScale, MaxUiScale] × 100
    // 首启已读位(§1.32/§1.33)。**必须走这两个口而不是直接写 runtime()**:两位自 T37 起
    // 随 PRMS 持久化,读方 getStateInformation 持 lifecycleMutex_ 且可能不在消息线程 ——
    // 写方不持同一把锁就等于没有锁。runtime_ 的其余字段仍是消息线程独占,不受此约束。
    void bridgeSetGuideSeen(bool seen);
    void bridgeSetTourSeen(bool seen);
    // 只读观察态(O3:同组已有主 Output);写函数据此回 {observer:true}。
    bool isReadOnly() const { return session_.state() == scvb::output::OutputClaimState::kObserver; }
    // [SL-478] 宿主**持续**不给时间线(§5.1 `noTimeline`;04 §2.6)。[M] 读写,消息线程独占。
    // 判据与 §4.2 [J51]「连续无时间线 ≥0.5s → 清注入 mask」**同一条**(timerCallback 里
    // `timelineInvalidTicks_` 那段),不另起一套:单块 `timelineValid_` 每块都刷新,直接上桥会
    // 让横幅⑥ 与两把开关的拒绝态随宿主抖动逐块翻转。负 t0 是有效时间线([J51]),不算。
    // 恢复是**即时**的(下一拍看到有效块就清),与清 mask 那一侧同款。releaseResources 会把单块标志
    // 复位成有效,所以宿主停掉音频引擎后它也会在下一拍撤掉,不会冻在 true。
    // 消费者:`OutputEditor` 的 `scvb.error{noTimeline}` 生产者,与 §1.2/§1.3/§1.23 三处拒绝分支。
    bool hostTimelineMissing() const noexcept { return timelineMissing_; }
    // 是否已 prepare(sampleRate_>0);触 rebuild 的写入口据此回 badArg(PR#55 第7轮缺陷2)。
    bool isPrepared() const { return sampleRate_.load(std::memory_order_relaxed) > 0.0; }
    // CRVS 修订号:setStateInformation 替换 crvsData_ 后 +1;editor 据此重发 scvb.segments(PR#55 第8轮缺陷1)。
    std::uint32_t crvsRevision() const { return crvsRevision_.load(std::memory_order_acquire); }
    // [M] 该轨累计失准计数(gapCount;ctrl 全局小节 + Tab4 诊断,进程寿命只增)。
    scvb::u32 gapCount(int channel) const { return session_.gapCount(static_cast<scvb::u32>(channel)); }
    // [M] 该轨**本次失准发作**的缺口数(scvb.conn.channels[].misalignCount 数据源)。恢复健康
    // 满 1s 即归零 —— 累计值上桥会把「路由失准」横幅永久钉死(T37 三轮 A 族)。
    scvb::u32 misalignCount(int channel) const { return session_.misalignCountRecent(static_cast<scvb::u32>(channel)); }
    // [M] 该轨采集数据是否已过期(§2.8 segments.channels[].stale 数据源;04 §4.5)。两条来源取或:
    //   ① fingerprint watchdog(上游改动,软提示)—— 由 session_ 在 tick() 的命令环消费里推进;
    //   ② [SL-485] 采样率硬失效:该轨有覆盖,而它的采集采样率 ≠ 当前采样率(见 featureSampleRateStale)。
    bool captureStale(int channel) const;
    // [SL-485] 04 §4.5「硬失效(立即全局 stale):sample_rate 变化」。段表 / 特征都只存样本数或
    // hop 序号,换采样率后按当前 sr 换算的秒数整体漂移(44.1k→48k 约 8.8%)。规格选的是**失效 +
    // 提示**,不是换算(不在这里偷偷按比例重标定)。未 prepare(sr=0)时不判。
    bool featureSampleRateStale(int channel) const;

    // scvb.conn(契约 §2.3)的整帧数据面快照。T29 桥曾以「claim 态推导」的占位值充数
    // (全轨 slotState=2、heartbeatFresh 恒 false),UI 的 `slotState=2 ∧ heartbeatFresh`
    // 口径下连接数恒为 0 —— 音频照常出声但 Tab2 永远显示「组 X 尚无输入」(T37 真机 bug B)。
    // 持 lifecycleMutex_:registry 段的映射/解映射走 prepareToPlay/changeGroup,不能与之竞争。
    struct ConnSnapshot
    {
        std::array<scvb::output::ChannelConnInfo, 15> channels{};
        std::uint32_t generation = 0;
        bool readOnly = false;
    };
    ConnSnapshot connSnapshot();

    // PR#53 R1:setStateInformation 读到 abi > kCurrentAbi → 拒载并置位(冻结契约 §7.3:高版本拒载
    // + 提示升级,绝不静默降级;原 blob 由宿主工程保有)。消息线程读写(setStateInformation 持
    // lifecycleMutex_),T30 桥经此把 abiMismatch 横幅推给 UI(Input PR#51 红旗#1 同款)。
    bool hasStateAbiMismatch() const noexcept { return stateAbiMismatch_; }
    // [SL-217] 最近一次 setStateInformation 是否**没能恢复段真身**(缺 CRVS chunk / 解码失败 /
    // [SL-219] CFGS 缺失或解不开、在读 CRVS 之前就早退了)。此时段表被**保留**而不是清空
    // (§7.3 不得静默丢数据)。
    // [SL-218] 上桥走下面的位图:编辑器按它发 §5.1 `stateNotFullyRestored`(琥珀横幅)。
    // 两条整份拒载的早退都**不置位**:更高 abi 另有 `newerState` 横幅;容器损坏那支保存时写的是
    // live 状态、并不原样保留原字节,在那一支亮这条横幅(「原数据会原样保留」)就是一句假话。
    // 清位:更高 abi 那一支清成 0(上一份工程的留底此后不会写出去);容器损坏那一支不动。
    // 另一处清位在 getStateInformation:保留态因用户改过段表而解除时,CRVS 位为 rejected 就清成 0。
    bool hasCrvsNotRestored() const noexcept
    {
        return (stateNotRestoredMask() & scvb::output::kNotRestoredCrvsAny) != 0;
    }
    // [SL-218] 横幅⑪ 的条件(位定义见 StateRestoreDiag.h)。0 = 横幅不亮;写入点见 stateNotRestoredMask_。
    // get/setStateInformation 写(持 lifecycleMutex_,不保证在消息线程)、编辑器 emitTick 读(消息线程)⇒ 原子。
    std::uint8_t stateNotRestoredMask() const noexcept { return stateNotRestoredMask_.load(std::memory_order_acquire); }
    scvb::u32 stateAbiSeen() const noexcept { return stateAbiSeen_; }

    // ---- T29 桥面入口(消息线程)----
    // 版本层 + 撤销(T18;供测试/后续)。
    scvb::output::OutputAuthority& authority() { return authority_; }

    // 段真身只读快照(持 lifecycleMutex_;供 emitTick 构建 scvb.state/scvb.segments,避免与宿主
    // prepareToPlay/setStateInformation 的 CRVS 写竞争 —— PR#55 重要1)。
    scvb::state::CrvsData crvsSnapshot();

    // [SL-216] lead_select 时间线记录的快照(先排干音频线程队列;持 lifecycleMutex_)。
    // [SL-545] 每段带 `automated`(宿主写的 = true),见 leadOrigin_。
    std::vector<scvb::analysis::LeadRun> leadTimelineSnapshot();

    // [SL-279] 当前 + 「上次全量分析所用」**四个值一次锁读全**。
    // 分成两个入口读会在两次 ScopedLock 之间放开锁 —— 那时「一次读全」只是一句注释,
    // 真正让它不出错的是「四个写者与 emitTick 都在消息线程上」,不是这把锁(复审第 1 轮)。
    struct AnalysisConfigPair
    {
        juce::String loudnessMode;
        juce::String centerSlotPolicy;
        juce::String appliedLoudnessMode;
        juce::String appliedCenterSlotPolicy;
    };
    AnalysisConfigPair analysisConfigWithApplied();

    // [SL-472 R1] runtime_.channels 的**跨线程**读写口。本卡起 `getStateInformation` / `setStateInformation`
    // (宿主可能在非消息线程调)持 lifecycleMutex_ 读写整节,而其中 `label` 是 `juce::String` ——
    // 与 POD 字段「最坏读到旧值」不同档,引用计数缓冲区的赋值与拷贝撞上是 use-after-free。
    // 所以消息线程这两处也必须持同一把锁,**别再直接读写 runtime().channels**:
    //   · 桥面 setChannelConfig 的写入 → `bridgeApplyChannelConfig`(持锁应用,值变化才 ++configSeq,
    //     返回是否变化);
    //   · 25Hz buildStateSubtree 的读取 → `channelsSnapshot`(持锁拷贝整节;同一 tick 里
    //     `crvsSnapshot` / `analysisConfigWithApplied` 已经各取一次这把锁,多一次同量级)。
    // 本类内部持锁的读点(timerCallback / publishConfigBroadcast / startAnalysis)不经这两个口。
    struct ChannelConfigPatch
    {
        std::optional<bool> enabled;
        std::optional<juce::String> label;
        std::optional<int> priority;
        std::optional<bool> leadLock;
        std::optional<bool> leadVolExempt;
        std::optional<bool> participate; // 有值 ⇒ 显式设置(participateAutoPanSet = true)
        std::optional<int> pairId;
    };
    // 返回值 = **生效配置有没有真的变**(变了才 ++configSeq);index 越界同样返回 false、且什么都不写 ——
    // 所以 false 不等于「写入成功但值相同」,别拿它判写入成败(桥面入口在调用前已校验 ch 1..15)。
    bool bridgeApplyChannelConfig(int channelIndex, const ChannelConfigPatch& patch); // index = ch-1
    std::array<OutputRuntimeState::Channel, scvb::engine::kNumTracks> channelsSnapshot();

    // [SL-284] 最近一次**落地**的分析里最坏的平衡回退级(§6.4 回退链):1..4;从未落地过 = 0。
    //
    // 供测试**先断前提再断推论**:很多「换档/换素材后产出该不该变」的断言,成立前提都是
    // 「首趟 `solveBalance` 收敛」(z 只有在 level 2 的 `balHint->zHat` 里才进指派代价)。
    // 前提断不了时,红出来的信息是结论层的现象(「pan 变了」),排障要从结论倒推原因。
    // 判「首趟都收敛」用 `== 1`,**不要用 `<= 1`** —— 0 表示这次压根没跑过平衡,
    // 那种情况下任何「产出不该变」的断言都是空过,必须显式红而不是被当成收敛。
    int lastMaxFallbackLevel() const noexcept { return lastMaxFallbackLevel_.load(std::memory_order_relaxed); }

    // 运行时 state(消息线程独占;仅桥 native function 写 / emitTick 读,宿主不触,无需锁)。
    // 例外:loudnessMode/centerSlotPolicy 与 [SL-279] 的 applied.* 由 setAnalysisConfig /
    // finishAnalysis / 撤销动作持锁写、getStateInformation 持锁读,
    // emitState 必须经 analysisConfigWithApplied() **一次读全四个** —— 其余字段仍消息线程独占。
    OutputRuntimeState& runtime() { return runtime_; }
    const OutputRuntimeState& runtime() const { return runtime_; }

    // [J70] 跨组只读探测(u8 位图,bit0=组A…bit7=组H;探测失败=0 位,不弹错、不重试)。
    std::uint8_t probeGroupsOnline();

    // 音频线程 playhead 快照(SPSC,供 scvb.playhead;避免消息线程直读宿主 AudioPlayHead)。
    scvb::engine::PlayheadPod playheadSnapshot() const;

    // 音频线程电平快照(SPSC,供 scvb.meters;线性幅度,dB 换算在 emitMeters)。
    scvb::output::MeterPod meterSnapshot() const;

    // [M] 某轨在 [startS,endS) 内的采集覆盖(§2.7 scvb.captureProgress 数据面)。
    // 数据源 = OutputSession 的 FrameStore(Input 写 feat 段 → Output 25Hz 增量拉取)。
    // 持 lifecycleMutex_:FrameStore 由 timerCallback 的 session_.tick 写,与本读点串行。
    struct CoverageInfo
    {
        float pct = 0.0f; // 0..100(契约 §2.7 coveragePct 就是百分数,不是 0..1)
        double coveredS = 0.0;
        std::vector<scvb::analysis::HopRange> ranges; // 覆盖区间(hop 域;秒换算用 featHopSeconds)
    };
    CoverageInfo coverageOf(int channel, double startS, double endS);

    // [M] §2.7 `scvb.captureProgress` 的一帧(这一帧该带哪些轨、各带什么)。
    //
    // 放在 processor 而不是 editor:editor 编不进任何 C++ 测试目标(要真 WebView2),
    // 放这里 host harness 才能拿真采集、真存盘重开的数据直接断言帧内容([J152])。
    // editor 只管「什么时候要一帧」(周期 / 两个例外)与序列化。
    //
    // 增量基线归调用方持有(editor 一份;测试自己一份),本函数按本帧结果推进它。
    struct CaptureProgressBaseline
    {
        std::array<std::vector<scvb::analysis::HopRange>, 15> ranges{}; // 上一帧已报过的覆盖区间
        std::array<float, 15> pct{}; // 上一帧已报过的覆盖率
        // clearCoverage 之后作废:否则下一帧的差集会把已被清掉的区间当成仍在,覆盖条撤不下去。
        // pct 落哨兵 −1:与任何真实百分比都不等。
        void reset()
        {
            for (auto& r : ranges)
                r.clear();
            pct.fill(-1.0f);
        }
    };
    struct CaptureProgressTrack
    {
        int ch = 0; // 1..15
        std::vector<scvb::analysis::HopRange> added; // 相对基线新增的区间(hop 域)
        float pct = 0.0f; // 0..100
    };
    // forceFull=false:周期帧 —— **只在播放中**出帧,且只带本帧有变化的轨(§2.7)。
    // forceFull=true :[J152] 两个例外帧(mBridgeReady 后首帧 / clearCoverage 受理后)——
    //   **不看走带**,15 轨全带;分母窗口为空(follow 档、从未采集、播放头在 0)时各轨 0% 照发,
    //   否则「清空了全部覆盖」那一下界面上的数字永远等不到归零。
    // 返回空 = 这一拍不发。分母窗口见 `AnalyzeScopeMath.h` 的 `captureProgressWindow`。
    std::vector<CaptureProgressTrack> captureProgressFrame(CaptureProgressBaseline& baseline, bool forceFull);

    // [SL-252 / SL-257] 某段的**上报响度** L_seg(§2.8 `loudnessLufs`),emit 时按 FEAT 重算。
    // 此前上桥恒为 `0.0`:`applyAnalysisSegments` 把 `AnalysisSegment` 抄进 `state::Segment`
    // 时丢掉了它,而 `state::Segment` 没有响度字段(宪法 params-v0 定死持久化段字段),
    // 于是「字段在、UI 消费点在、就是没有值」—— 与 SL-177 修过的 `stale` 同族。
    // 走**按 FEAT 重算**而不是加缓存:零契约文字变更、不动 state abi,重开工程照样有值
    // (FEAT 随工程走),改完段边界后自动跟着变(缓存做不到这一点)。
    // 口径与分析流水线逐条一致:未覆盖 hop 计 0(静音),再 `lufsFromMeanKw`。
    // 持 lifecycleMutex_(与写 FrameStore 的 timerCallback 串行),[M] 调用。
    // 入参是**采样点**而不是秒([SL-262] 口径核对的结论):秒→hop 走浮点除法时,段边界恰落
    // hop 边界的情况有约 **4.9%** 会被截断到 k−1(实测 1..200000 个边界里 9721 次,
    // 例:`29*0.01/0.01 = 28.999999999999996 → 28`),把段尾最后一个 hop 排除出上报窗口。
    // 改走与分析流水线**逐字同款**的整型 `samples / hopSamples`,两侧口径彻底对齐。
    double segmentLoudnessLufs(int channel, std::int64_t t0Samples, std::int64_t t1Samples) const;
    // hop → 秒的换算系数(feat 段几何常量,不是采样率派生量)。
    static double featHopSeconds();

    // [M] 某轨在 [startS,endS) 内的**波形瓦片**(§1.27 requestWaveform 的数据面)。
    // 每列聚合该列覆盖到的所有 hop:maxDb 取 peak 的最大值、minDb 取 K 加权的最小值、
    // vad 取该列是否有 vadP>127 的 hop。未覆盖列 covered=0 且 min/max 留 -160 哨兵
    // (泳道据此画斜纹)。持 lifecycleMutex_:与写 FrameStore 的 timerCallback 串行。
    // 单列最多采样多少个 hop。概览块(512 列跨全曲)是缩略图,抽样对观感无损;
    // 有了它,waveformOf 的代价与 cols 同阶,而不是与「请求跨度」同阶(P0-A 活锁的止血点)。
    static constexpr std::uint64_t kMaxHopsPerCol = 4096;
    // 单次 requestWaveform 允许的最大时间跨度(秒)。24h 远超任何真实工程,
    // 只用来挡住被污染的时长(真机上出现过 2^40 采样 ÷ 48k ≈ 265 天)。
    static constexpr double kMaxRequestSpanS = 24.0 * 60.0 * 60.0;

    struct WaveformTile
    {
        std::vector<double> minDb;
        std::vector<double> maxDb;
        std::vector<int> vad;
        std::vector<int> covered;
        // [J145] §1.27 `valleys[]`:[startS,endS) 内的吸附谷时刻(秒,升序,至多 cols 个)。
        // 算法与口径见 `analysis/WaveValleys.h`;门槛取当前 `runtime_.segmentationSensitivity`
        // (与 S1 谷切分候选同一条 minDepth)。未覆盖 / 已覆盖跨度超上限 ⇒ 空。
        std::vector<double> valleys;
    };
    WaveformTile waveformOf(int channel, double startS, double endS, int cols);
    // [J145] 瓦片 → §1.27 回包 `{minDb,maxDb,vad,covered,stale,passId,valleys}`(字段序与契约一致)。
    // 放在 processor 而不是 OutputEditor:编辑器依赖 WebView2、不在 host 套件的 TU 清单里,
    // 拼装留在那边的话「谷点有没有真的进回包」离线永远测不到 —— 而此前坏的恰恰是这一跳。
    // stale / passId 这一版恒 0(见实现处注释)。纯函数,不取锁。
    static juce::var waveformResponse(const WaveformTile& tile);

    // [M] 已采集内容的时间线右端(秒)= 全轨 coverage 的最大终点;无采集数据回 0。
    // follow 档下「分析全部」的终点取它,而不是当前播放头 —— 见 parseAnalyzeScope 的头注。
    double capturedExtentSeconds();
    // [M] 清除选中轨 × 区间的采集覆盖(§1.24 clearCoverage:打洞,页数据留待后续覆盖)。
    // 返回实际清除的总时长秒数(各轨相加,供 UI 反馈)。
    double clearCoverage(std::uint16_t tracksMask, double startS, double endS);

    // ---- 分析作业(§1.6/§1.7)------------------------------------------------------
    // 长耗时分析在**后台线程**跑(契约 §1.6「绝不阻塞消息线程」):startAnalysis 只做取样 +
    // 起线程并立即返回;进度经 runtime_.analysisProgress 上桥;完成后回到消息线程写 CRVS。
    struct AnalyzeAccepted
    {
        bool ok = false;
        // 桥面只允许 §5.6 八值闭集里的 reason,而 §7 manifest 给 analyze 只登记了 "busy"。
        // 「范围∩覆盖=∅」按 §1.6 拒绝态行回 {ok:false, affected:{0,0,0}}(**不带 reason**),
        // 所以这里不再自造 "noData"/"notPrepared" 字符串,只留一个 busy 布尔。
        // [SL-535] 「有覆盖的轨此刻都没连上 Input」同样落这个拒绝态(分析只认已连接的轨)。
        bool busy = false;
        int intervals = 0; // 影响面预估(受理回执用)
        int tracks = 0;
        int manualKept = 0;
    };
    // tracksMask=0 表示不限轨;[startS,endS) 为分析范围(follow 档由调用方折算)。
    // clearManual(§1.6 opts):true = 「重新识别(含手动段)」,连用户段一并重算;
    // false(默认)= ADR-008 语义,用户段一律保留。
    // [SL-279] `fullScope` = **这一轮真的重算了「全轨 × 整条已采集时间线」吗**,不是「桥面 scope
    // 字面是不是 `"all"`」—— 字面 `"all"` 在 `daw_loop`/`manual` 档下只重算 `global.range`。
    // 判据只此一处:`AnalyzeRange::wholeTimeline`(AnalyzeScopeMath.h)∧ 调用方传 `tracksMask=0`;
    // 调用方**读**它,别各自现算。判据是**走没走「整条已采集时间线」那条分支**,不是「档位字面
    // 是不是 follow」—— `rangeMode != 0` 但范围空/倒挂时也走整条那一支(core 用例 ⑤ 钉了这一格)。
    // 桥面上两者今天等价:`handleSetRange` 挡掉 `manual` 的倒挂范围、`hostLoopSeconds` 挡掉空
    // `daw_loop`,所以「范围档 + 无效范围」进不来 —— 等价是**这两道校验给的**,不是判据自带的。
    // 今天两条路会置真:§1.6 `analyze` 的 `"all"` 档(含无参)、§1.18/§1.19 的松手自动重分段;
    // 加第三条路时按判据判,别数调用点。
    // 它一路随作业走到 finishAnalysis,那里据它决定要不要 markApplied(把「上次分析所用口径」
    // 前移)。只重分析了一部分之后不该把「需重新分析」提示灭掉:没算到的段仍按旧口径。
    AnalyzeAccepted startAnalysis(std::uint16_t tracksMask, double startS, double endS, bool clearManual = false,
                                  bool fullScope = false);
    void cancelAnalysis();
    bool analysisRunning() const { return analysisRunning_.load(std::memory_order_acquire); }
    // [SL-255] 这一轮流水线是**谁触发的** —— 决定段表以哪个 §2.8 `reason` 发出。
    // 必须一路带到 editor:`takeAnalysisDone()` 是取走即清,而编辑器隐藏期完成的那一次要
    // 靠 `pendingAnalyzed_` 闩住;只闩一个 bool 的话,恢复可见时 reason 会退化成 "analyze",
    // 而 Tab3 的倒计时撤条只认 `vad|segmentation|analyze` 里**对应的那一个**。
    enum class AnalysisDoneReason
    {
        None = 0,
        Analyze, // 用户点「分析」(§1.6)
        Vad, // setVadParams 松手档防抖(§1.18)
        Segmentation // setSegmentation 松手档防抖(§1.19)
    };

    // [M] 取走「分析刚完成」标记(取走即清)。editor 据此把段表以对应 reason 发出。
    // [M] 最近一次流水线的 diff(供 §2.8 载荷)。发过一次就不再变,直到下一轮分析。
    const scvb::output::SegmentDiff& lastSegmentDiff() const { return lastSegmentDiff_; }

    AnalysisDoneReason takeAnalysisDone()
    {
        const auto v = analysisDoneReason_;
        analysisDoneReason_ = AnalysisDoneReason::None;
        return v;
    }

    // [SL-255] 松手档防抖:两个 setter 改完就来排一次,300ms 内再来就重排(取消上一次)。
    // 抑制条件按契约 §1.18 —— **只有** PRINT 态或分析进行中([J47]);排的时候看一次、
    // 到点再看一次(300ms 里状态可能已经变了)。
    void armResegment(AnalysisDoneReason reason);
    // 干跑影响面(§1.5 previewAnalyze):不改任何数据,只数「范围 × 有覆盖的轨」
    // ([SL-535] 起只数此刻已连接的轨,与 startAnalysis 同一条参与判据)。
    AnalyzeAccepted previewAnalysis(std::uint16_t tracksMask, double startS, double endS);

    // ---- [J146] 拖动档预览(契约 §1.18/§1.19 的「拖动档」;事件 §2.10 scvb.vadPreview)--------------
    //
    // `setVadParams` / `setSegmentation` 每次调用(web 侧已节流到 ≤50Hz)在写完 runtime、排好松手档
    // 防抖之后调 `previewVadSegmentation()`:按**当前** runtime 参数、在松手那一趟会用的**同一个窗**
    // (`analyzeAllRange` + `analysisWindows`,与 `tickResegmentDebounce` 同一把尺子)上即时重判决,
    // 产出两样东西:
    //   ① 每条写回集轨的 S1 段(VAD 段 + 超长段谷切分,裁到写回窗,秒)—— editor 经 §2.10 发给 UI
    //      画「预览分段边界虚影」;
    //   ② 写回窗内逐 hop 的量化后验(**覆盖层**)—— `waveformOf` 的 vad 列在覆盖层有效时读它、
    //      不读 FrameStore 的 vadP,于是 UI 重拉瓦片就看到「VAD 着色随阈值实时变化」(05 §2.3)。
    //
    // **非破坏**(契约 §1.18「不写 versions 曲线」):不写 CRVS、不写 FrameStore(vadP 也不写 ——
    // 它随工程持久化)、不压撤销栈、不发布任何播放快照(`OutputAuthority` 的快照池一次都不碰,
    // 所以与 [SL-445] 的快照回收零交集)、不碰 [A]。全程 [M] 持 `lifecycleMutex_`。
    //
    // 代价:每轨把「与参数无关的那一半」(VAD 基准 = 两次整段排序 + ℓ 包络的 log10)缓存住,
    // 按 `ChannelFrames::mutationSeq()` + 计算窗判有效;命中时单次调用只剩 O(n) 的状态机与后处理。
    // 边播边采时特征一直在变,重建限频 `kVadPreviewRebuildMinMs`(1s)一次,期间沿用旧缓存按当前参数照跑
    // (理由与代价见实现处头注「重建限频」)。
    // 缓存与覆盖层**有界**(≈ 每轨每 hop 8B 缓存 + 1B 覆盖层 + 计算窗 4B 后验暂存;4 分钟 15 轨
    // ≈ 3.2MB,与拖动时长无关),预览结束即整份释放(见 `dropVadPreviewLocked`)。
    //
    // 预览**什么时候结束**(seq +1、active=false,editor 下一拍发一帧收尾):
    //   · 松手那一趟(或任何一趟)分析落地 —— `finishAnalysis`(此时 vadP 已按同一组参数写好,
    //     覆盖层与 vadP 逐位相同,撤掉覆盖层不会让泳道跳一下);
    //   · 丢弃事件(撤销 / 重做真的动了栈、真切版本、宿主载入工程)—— `discardPendingResegment`;
    //   · 空闲 `kVadPreviewIdleMs`:既没有新的拖动调用,也没有已排的松手防抖、没有在跑的分析
    //     (抑制态松手 / 重分段没受理)—— `tickVadPreviewExpiry`。
    struct VadPreviewState
    {
        std::uint32_t seq = 0; // 每次重算或结束 +1;editor 按它 diff-then-emit
        bool active = false;
        double startS = 0.0; // 写回窗(秒,半开)
        double endS = 0.0;
        std::uint16_t tracksMask = 0; // 写回集(bit t = 轨 t+1)
        std::array<std::vector<std::pair<double, double>>, scvb::engine::kNumTracks> spans{}; // 秒,半开
    };
    // [M] 按当前 runtime 参数**当场**重算预览并返回(引用在下一次调用 / 结束前有效)。
    const VadPreviewState& previewVadSegmentation();
    // [M] editor 的拖动档入口:到点就当场重算(= 上面那个),没到点只记「有待算」、由 25Hz 定时器按最新
    // 参数补算 —— 自适应占空比,判据见 `scvb::analysis::vadPreviewComputeDue`(复审②:长会话里单次
    // 重判决 ~40ms,web ≤50Hz 连发会把消息线程占满)。典型会话恒为当场算。
    void requestVadPreview();
    // 用例专用:给占空比判据加一个下限(毫秒),让「合并」这一支在本机的小素材上也能确定性地走到。
    void setVadPreviewMinGapForTesting(std::int64_t ms) { vadPreviewMinGapForTestMs_ = ms; }
    // [M] 当前预览状态的**无锁引用** —— 只给单线程场景用(host 用例)。editor 走下面两个加锁版。
    const VadPreviewState& vadPreview() const { return vadPreview_; }
    // 加锁版(editor 发 §2.10 用)。为什么要锁:宿主可以在消息线程之外调 setStateInformation,
    // 它经 discardPendingResegment 结束预览、把 spans 的堆内存 swap 掉 —— editor 在 [M] 上不加锁
    // 逐段读就会与之竞争。所以 editor 只读这两个:
    //   · 头(seq + active):每拍比 seq 用,只拷两个标量;
    //   · 快照:seq 变了才取,整份拷贝(每轨几十到几百对 double,≤50Hz 下可忽略)。
    struct VadPreviewHead
    {
        std::uint32_t seq = 0;
        bool active = false;
    };
    VadPreviewHead vadPreviewHead() const;
    VadPreviewState vadPreviewSnapshot() const;
    // [M] 诊断 / 用例:缓存重建次数(命中时不变 —— <50ms 的机制就是它)与当前占用字节。
    std::uint64_t vadPreviewCacheBuilds() const { return vadPreviewCacheBuilds_; }
    std::size_t vadPreviewBytes() const;

    // ---- CRVS 写事务(全部持 lifecycleMutex_,与 prepareToPlay/setStateInformation 同锁纪律)----
    scvb::engine::SetNameResult setVersionName(int version, const juce::String& name, juce::String& effectiveOut);
    scvb::engine::CopyVersionResult copyVersion(int src, int dst);
    scvb::state::SegmentEditResult editSegment(int track, const scvb::state::SegmentEditArgs& args);
    // 成功返回 true;replacedSegments/replacedLocked = 替换前的段数 / 锁定段数(供确认条计数)。
    bool setTrackManual(int ch, bool isPan, float value, int& replacedSegments, int& replacedLocked);
    // 松手提交(§1.17):一次调用 = 一条撤销步。[J157] 顺带撤掉拖动预览(提交的点表与最后一份
    // 预览相同时 authority 沿用那张表,音频不开淡入窗口;不同就烘新表、照常淡入)。
    // [#272 / SL-451] `version` = 点表捕获时的版本。≠ 当前激活版本(含越界)⇒ 返回 false、什么都不写
    // (段真身 / 撤销栈 / 预览都不动);比对与写入在同一次持锁里。`nullopt` = 调用方没给版本 ⇒ 写此刻的
    // 激活版本(锁内取),恒返回 true。
    bool setPanCurve(std::optional<int> version, const std::vector<scvb::PanCurvePoint>& points);
    // [J157 / SL-447] 拖动预览(契约 §1.37 `previewPanCurve`;消息线程)。**不是** CRVS 事务:
    // 不写 crvsData_、不进撤销栈、不落盘、不回推 scvb.state。受理但这一拍没发出去(限速 / 回收闸,
    // 见 OutputAuthority::pumpPanCurvePreview)⇒ 起一个 kPanPreviewRetryMs 的重试定时器,
    // 直到发出去或被撤掉 —— 手指停在半路就不会再有新请求,不重试的话最后那一下永远听不到。
    scvb::output::OutputAuthority::PanCurvePreviewRequest
    previewPanCurve(int version, const std::vector<scvb::PanCurvePoint>& points);
    // 撤掉拖动预览,音频回到已提交那张(§1.37 的 `points = null`;编辑器关掉时也调)。
    void cancelPanCurvePreview();
    // 单测 / 诊断:还有没有待发的预览(重试定时器在不在转,看的就是它)。
    bool panCurvePreviewPending();
    // 设置过渡 ramp(ms):值变化才重建全部曲线并重新发布(transitionRampSec 烘焙进 CurveEvaluator)。
    // 返回 true = 值已变化并重建(PR#55 第5轮缺陷2)。
    bool setTransitionRamp(float ms);
    // [J69/U24] 设置 analysis.loudness_mode / center_slot_policy(持 lifecycleMutex_,与 getStateInformation
    // 同锁读,消除 juce::String COW 跨线程竞态 —— 复评重要①)。hasLoudness/hasCenter = patch 是否含该字段;
    // 传入值已由桥层白名单校验。变化才 bump configSeq,返回是否变化。
    bool setAnalysisConfig(const juce::String& loudnessMode, const juce::String& centerSlotPolicy, bool hasLoudness,
                           bool hasCenter);
    // [SL-531] 真的动了栈(返回 true)时顺带丢弃已排未到点的松手档重分段防抖,理由见实现处。
    bool undo();
    bool redo();

    // ---- [SL-536 / J140] UI 的 gesture 三段式(契约 §1.12-§1.14)经这三个口落地 ----
    // 桥面(OutputEditor::handle*ParamGesture / handleSetParam)先按白名单校验 id,再转到这里;
    // 这里做宿主那一半(begin/setValueNotifyingHost/end,与此前桥面就地写的逐字同款),外加
    // **记撤销步**:begin 记起点、set 记末值,end 时起点 ≠ 末值才压一步(拖动 = 一步,
    // 键盘 / 滚轮连按在 kUndoCoalesceMs 窗内并成一步,冻结开关不并)。返回 false = 参数不存在。
    bool uiBeginParamGesture(const juce::String& id);
    bool uiSetParam(const juce::String& id, float engineeringValue); // 工程值 → 归一化(§1.13)
    bool uiEndParamGesture(const juce::String& id);

    // 同键编辑相距不超过它就并成一步(ms)。取 UI 侧 `MANUAL_COMMIT_MS` 同一个数:那是既有的
    // 「键盘 / 滚轮连按提交一次」的窗,两边口径对齐(契约 §0.9「合并」一句)。
    static constexpr std::uint32_t kUndoCoalesceMs = 300;
    // 「起点 == 末值 ⇒ 不压步」的归一化容差(0..1 域):工程值 ↔ 归一化往返不保证逐位复原。
    // 1e-6 远小于任何一个参数的一步(最细的 ms_balance 一步 = 1/200)。
    static constexpr float kUndoSameNormEps = 1.0e-6f;

private:
    // [SL-536] 通道配置(§1.15)的撤销动作;定义在 .cpp(要调下面的 applyChannelFields)。
    class ChannelConfigAction;
    // 按 mask(patch 里给了哪些字段)把 src 的那几个字段写回 channels[index];值变了才 ++configSeq。
    // 调用方须已持 lifecycleMutex_(undo()/redo() 与 bridgeApplyChannelConfig 都持着)。
    void applyChannelFields(int index, const ChannelConfigPatch& mask, const OutputRuntimeState::Channel& src);
    // 一次「与用户拖旋钮同形」的宿主写:begin → setValueNotifyingHost → end,中间置打印器自写位
    // (§3.5 层 2;车道参数 pan/vol 的撤销不被记成 hostEcho,非车道参数本来就不记)。
    scvb::output::ParamWriteAction::Writer paramWriter(const juce::String& id);
    // 压一步(或并进上一步):key 非空、与上一步同键、相距 ≤ kUndoCoalesceMs、且栈顶仍是上一步
    // (事务名逐字相同、没有可重做的)才并。调用方须已持 lifecycleMutex_。
    void pushUndoStep(std::unique_ptr<scvb::output::CoalescibleUndoAction> action, const juce::String& name,
                      const juce::String& coalesceKey);
    // 载入工程 / 撤销 / 重做后把下面三份记账清掉(它们指向的栈顶已经不是原来那一步)。
    void resetUndoTracking();

    struct UiGesture
    {
        float startNorm = 0.0f;
        float lastNorm = 0.0f;
        bool set = false; // 这次 gesture 里有没有 setParam(没有 = 不压步)
    };
    std::map<juce::String, UiGesture> uiGestures_; // [M] 持 lifecycleMutex_
    struct LastUndoStep
    {
        juce::String key; // 合并键(空 = 不可并)
        juce::String txn; // 事务名(带流水号,全局唯一 —— 靠它判「栈顶还是不是这一步」)
        std::uint32_t atMs = 0;
        scvb::output::CoalescibleUndoAction* action = nullptr; // 由 UndoManager 持有;只在 txn 核对通过后解引用
    };
    LastUndoStep lastUndoStep_;
    // [SL-536 ③] 首次接管:接管那一步里压了一个冻结位占位动作,UI 随后把该维度冻结位置 1 的
    // 那次 gesture 并进这一步(而不是另起一步),于是一次 Ctrl+Z 连段表、参数面、冻结位一起回滚。
    struct PendingTakeover
    {
        juce::String freezeId; // 接管时的 v{v}_tNN_freeze(UI 的跟进写的是同一个 id,见 tab-tracks.js sendManual)
        int oldFreeze = 0;
        int dimBit = 0; // 1 = pan / 2 = vol
        juce::String txn;
        scvb::output::ParamWriteAction* action = nullptr; // 同上:只在 txn 核对通过后解引用
    };
    PendingTakeover pendingTakeover_;
    std::uint32_t undoSerial_ = 0;

    // 25Hz [M] 定时器:心跳(4Hz 折半)+ session tick(per-channel 判定/看门狗/全局小节)。
    void timerCallback() override;

    // [A] 从 playhead 构造 C8 快照并发布(§5.2 / C8)。
    void publishPlayhead(const juce::AudioPlayHead::PositionInfo& pos, bool haveTime, bool playing, bool bypassed);
    // [A] 时间线跳变记账(§5.2 步骤 2):processBlock 与 processBlockBypassed 共用。
    void trackPodEpoch(bool haveTime, int64_t t0, int total, bool playing) noexcept;

    // [M] 按 claim 态裁决 viz 段的建/释放:唯一写方 = 本组 claim 到 OutputSlot 的那一个
    // ([J66] 同组内只读观察)。**每拍都做** —— claim 态会在接管/让位/改组时翻转。
    void syncVizSegment();
    // [M] 组装 viz 发布输入并交给 vizPublisher_(内部 4Hz 分频)。调用方须已持 lifecycleMutex_。
    void publishVizFrame(std::uint64_t nowMs);
    // [SL-535] 此刻「已连接」的轨掩码(bit t = 轨 t+1)。判据 = `isConnectedForDisplay`,
    // 与 UI 显示「未连接」的口径同一个函数(不用 registry 的 connectedMask:那一份还剔掉走带停住时挂起的轨与判了失准
    // 的轨 —— 实时下是缺口之后持续读不到的(#459),离线下是缺口之后还没读到的;宿主在静音段挂起 Input 是常态,
    // 不该让这条轨退出分析)。调用方须已持 lifecycleMutex_。
    // 消费方:viz 发布的 connectedMask、分析的参与面(startAnalysis / previewAnalysis)。
    std::uint16_t connectedForDisplayMask(std::uint64_t nowMs) const;

    // [A] 读全局三件 raw(host 恒权威,不参与仲裁)。
    float readGlobalWidth() const noexcept;
    float readMsBalance() const noexcept;

    // [A] 按时间线读 15 环做 unity 求和(§5.4 bypass 语义)。处理 buffer 的 [offset, offset+n),
    // n ≤ preparedMaxBlock_;t0 = 该段首样本的时间线位置。
    void renderBypassedUnity(juce::AudioBuffer<float>& buffer, int offset, int n, int64_t t0);

    // [A] processBlock 的一段(§5.2 步骤 3 起):处理 buffer 的 [offset, offset+n),
    // n ≤ preparedMaxBlock_(内部缓冲的定长);t0 = 该段首样本的时间线位置。[SL-487]
    // 正常块长下只有一段,与分段前逐位相同。超长块才会分段,下面三处因此按「段」而不是按「块」发生:
    //   · 电平(publishMeters / publishSilentMeters)每段发一次,后发覆盖先发 —— 电平表看到的是
    //     **最后一段**,不是整块的最坏值;
    //   · authority_.processBlock 每段调一次:DspArbiter 判换表看 LUT 指针、判换版本看快照指针,
    //     同一宿主块内两者不变,不会误触发 30ms 切换斜坡;
    //   · 负 t0 按段判:跨过 0 的超长块前几段直通、后几段混音,中间经 busXfade 等功率交叉。
    void renderSpan(juce::AudioBuffer<float>& buffer, int offset, int n, bool haveT0, int64_t t0);
    // 总线交叉的唯一入口:离线下先同块到位再渲染([J95①],理由见实现处的注释)。
    void renderBus(float* const* out, const float* const* in, const float* const* mix, int n, bool targetMix) noexcept;

    // [A] 本块电平测量并发布(§2.5 数据面)。hasData/nch 为本块读环结果,trackGain 为本块
    // 起点仲裁目标导出的线性增益;busL/busR = 求和后的总线缓冲(nullptr = 本块未混音)。
    void publishMeters(const std::array<bool, 15>& hasData, const std::array<scvb::u32, 15>& nch,
                       const std::array<float, 15>& trackGain, const float* busL, const float* busR, int n) noexcept;
    // [A] 全部归零发布(直通/观察/无注入轨路径:电平表落回地板,不冻在上一块的值)。
    void publishSilentMeters() noexcept;

    // [M] 版本切换/接线:authority 重绑活动版本 + 打印器重绑车道(曲线真身)。
    void rebindVersion();

    // [M] 命令环收到的远程优先级落 runtime state(§3.4);有变化返回 true(调用方 bump config_seq)。
    bool applyRemotePriorities();

    // [M] [J150] Input 经 ctrl 段轨道名区带来的 DAW 轨道名 → 「用户没改过名」的通道的 label。
    // 只在本实例 kActive 时做(只读观察实例不改配置,与 publishConfigBroadcast 同口径);
    // 已连接、归属对得上、名字非空才采信(三道门在 OutputSession::readOwnedTrackName)。
    // 有变化返回 true(调用方 bump config_seq,广播区 / UI / 存档一起跟上)。
    bool applyTrackNames(scvb::u64 nowMs);

    // [M] 非阻塞回收退休的分析作业(每拍一次;线程还在跑就留到下一拍)。
    void reapRetiredJobs();
    // [M] **阻塞**回收:只在析构调用 —— 见析构里的行注(R5 的不变式全靠它)。
    void joinRetiredJobs();

    // [M] 音频环段头 channels(Input 的 prepareToPlay 写定,[J57])→ runtime.channels[].sourceChannels。
    // 有变化返回 true(调用方 bump config_seq,让广播区/UI 一起跟上)。
    bool refreshSourceChannels();

    // 后台分析线程体 + 完成回落(见 startAnalysis)。
    class AnalysisJob;
    friend class AnalysisJob;
    // [SL-209] 分析产物合入段表(finishAnalysis 的 mutator;须持 lifecycleMutex_)。
    // [SL-393] `writeMask` = **写回集**(mask ∩ enabled ∩ 已连接 ∩ 范围内有覆盖,即 analyzedTracks;
    // 「已连接」为 [SL-535] 所加):
    // 计算集比它宽(见 startAnalysis 的头注),掩码外的轨只当上下文,段表一个字节都不许动。
    // [SL-414 第 2 推] `minSegmentMs` / `sampleRate` = **本作业自己的**两个兜底入参
    // (`config_.segmentation.minSegmentMs` / `config_.sampleRate`,随 PendingAnalysis 交接),
    // 不在写回时刻从 `runtime_`/`sampleRate_` 重取 —— [SL-399 R3/R9]「口径随作业走」。
    void applyAnalysisSegments(const scvb::analysis::PipelineResult& result, std::int64_t rangeStartSample,
                               std::int64_t rangeEndSample, bool clearManual, std::uint16_t writeMask,
                               double minSegmentMs, double sampleRate);
    // [SL-399 R3] vadP 写回那一侧要的是**写回窗的 hop 下标**(不再拿采样率除回来 —— 见
    // `AnalysisJob` 里 `applyFirstHop_/applyLastHop_` 的头注)。段表面仍吃上面那对样本数
    // (同一趟作业、同一个 hopSamples)。
    void finishAnalysis(scvb::analysis::PipelineResult result, std::int64_t rangeStartSample,
                        std::int64_t rangeEndSample, std::uint64_t applyFirstHop, std::uint64_t applyLastHop,
                        bool clearManual, bool fullScope, AnalysisDoneReason resegmentReason,
                        std::uint16_t analyzedTracks, double minSegmentMs, double sampleRate,
                        std::uint16_t unfreezeMask);
    // 线程 → 消息线程的交接:AsyncUpdater 而不是裸 callAsync(见 handleAsyncUpdate 头注)。
    void handleAsyncUpdate() override;
    // [M] 把 runtime 配置镜像进 ctrl 广播区(§4.3);config_seq 未变则不写。
    void publishConfigBroadcast();

    // 由 CRVS 段真身重建全部 30 轨 CurveEvaluator 并注入 authority + 打印器重取活动版本曲线。
    // 不可变契约(ADR-005);非锁定 —— 调用方须已持 lifecycleMutex_(rebindVersion 与 CRVS 写事务)。
    void rebuildAllCurves();

    // [SL-226] 特征持久化两端。调用方须已持 lifecycleMutex_(与 get/setStateInformation 同锁)。
    // writeFeaturesChunk:FrameStore → FEAT chunk;超 ADR-007 阈值转 sidecar(写引用节)。
    // readFeaturesChunk:FEAT chunk → FrameStore(embedded 直解;引用节经 sessionGuid 读 sidecar)。
    void writeFeaturesChunk(scvb::state::StateChunks& chunks);
    void readFeaturesChunk(const scvb::state::StateChunks& chunks);
    // sidecar 落盘根目录 = <appdata>/Synchain/SCVB(与 UiDefaultsStore 同根,STATE_SCHEMA §4.3)。
    static std::filesystem::path sidecarBaseDir();
    // [SL-233] 25Hz tick 内的 owner.lock 续租(10s 分频,STATE_SCHEMA §4.3)。调用方须已持
    // lifecycleMutex_(要读 featuresSidecar_ / sessionGuid_)。nowMs = steady 时钟(只用于分频),
    // 心跳写的是墙钟 —— 判活比的是墙钟,两者不能混。返回 true = 本拍真的写了心跳。
    bool tickOwnerLockRefresh(std::uint64_t nowMs);
    // 特征的 hop 时基是否与本构建一致(当前冻结 10ms,恒真;为将来放开 hop 预留的闸)。
    static bool featureHopMatchesBuild(std::uint32_t hopMs);

    // [J87] 采集开关的**不加锁**内核:调用方须已持 lifecycleMutex_。setCaptureEnabled 是它的
    // 加锁外壳;25Hz tick 全程持锁,自动撤防那一路直接用内核,不去依赖 CriticalSection 的可重入。
    void applyCaptureEnabled(bool on);
    // [J92a] 与 applyCaptureEnabled 成对的**内部**写点(不触发互斥)。
    // 互斥只由**桥面**的 setCaptureEnabled / setOutputEnabled 触发 —— 布防替用户开采集走的是
    // applyCaptureEnabled 这条内部路,天然豁免(§1.23 裁定① 优先)。
    void applyOutputEnabled(bool on);
    // [J87] 撤防的**不加锁**内核:桥面撤防与「越界自动撤防」共用它,两条路不许分头写。
    void disarmRecaptureLocked();
    // [J87] 把记账门控(时间维 gate + 轨维 mask)按当前布防态套到 session 上。
    // arm/disarm 与 25Hz tick 三处都调:桥面调用与 tick 不同拍,只在 tick 里设会留一个 40ms
    // 的窗口,那段时间仍按 global.range 记账 —— 选区外的既有特征会在那一小段里被盖掉。
    void applyFeatureGates();
    // [J87] 25Hz tick 内的布防维护:套门控 + 「越过选区右边界」自动撤防。
    void tickRecapture();

    juce::CriticalSection lifecycleMutex_; // 串行化 prepare/release/setState/claim/心跳

    // IPC(段操作持 lifecycleMutex_ 于非实时线程;音频线程只经 session_ 拿裸指针做原子读写)。
    scvb::PlatformSegmentBackend backend_; // 按平台选定的段后端(见 ipc/PlatformSegmentBackend.h)
    scvb::output::OutputSession session_;
    // [T44/J75] viz 段发布器(Monitor 只读数据面)。只在 [M] 触碰;processBlock 对 viz 段零写入。
    scvb::output::VizPublisher vizPublisher_;
    // 日志行里的实例标签,几种行共用一个,对得上是哪个实例。声明在 vizRate_ 之前:它的初值要用。
    const std::string logTag_{
        scvb::diag::makeVizRateInstanceTag(juce::AudioProcessor::getWrapperTypeDescription(wrapperType))};
    // [B 线 M07b] viz 实得速率(tick = vizTimer_ 回调,publish = 发布器真的发出去的帧),每约 10 s 收一窗,
    // 装了平台文件日志(mac)时写一行 viz-rate。只在 vizTimer_ 回调里记(消息线程、持 lifecycleMutex_),
    // prepareToPlay 里 restart;processBlock 不碰。声明在 vizTimer_ 之前:析构时定时器先拆、它后拆。
    scvb::diag::OutputVizRate vizRate_{logTag_};
    // [SL-192] viz 发布的**独立定时器**,与主 25Hz [M] tick 分开。
    //
    // 为什么不把主 tick 提到 30Hz:那条 tick 上挂着心跳、session tick、看门狗、配置广播、
    // 打印区间等一整串东西,提频等于给它们全体加 20% 的调用次数 —— 本卡只需要 viz 一件更快。
    // 为什么不把 viz 留在主 tick 上:25Hz < 30Hz,发布率会被 tick 直接卡死在 25Hz。
    //
    // 实得频率要 **60Hz**:发布闸门 `kPublishIntervalMs`(25ms)夹在一拍(16.7ms)与两拍(33.3ms)之间,
    // 两头都留着余量 ⇒ 稳定每两拍一帧 = 30.0Hz。拍距若与闸门贴着(同频不同相),定时器抖动让某拍
    // 差 1ms 没够着闸门,那一帧就整个丢掉,实得频率掉到 30Hz 以下还发抖 —— **正是本卡在读方那两级
    // 栽过的同一个坑**(见 MonitorProcessor.cpp 的 kVizPollHz 注释)。
    // 起表用的请求周期按平台取(mac 13ms,其余 16ms),理由见 VizPublisher.h 的 kPublishTimerRequestMs。
    // 未到闸门的那一拍在 `publishVizFrame` 的 `due()` 处早退:不采输入、不构造任何东西。
    std::unique_ptr<juce::TimedCallback> vizTimer_;
    // [J157] 拖动预览的重试定时器:**只在有待发预览时转**,发出去 / 被撤掉即自停。
    // 10 ms 而不是 50 ms:限速闸门本身是 50 ms,重试若也按 50 ms 走就会与闸门同频不同相
    // (上面 vizTimer_ 那条注释讲的同一个坑),某拍差 1 ms 没够着就要多等一整拍。
    std::unique_ptr<juce::TimedCallback> panPreviewTimer_;
    static constexpr int kPanPreviewRetryMs = 10;

    // 取值仲裁 + 平滑(T16/DspArbiter + T18 版本层)。
    scvb::output::OutputAuthority authority_;
    // 打印器(T17;本卡接线 setShot/setCurves/bindVersion/startPrinting/hostEchoShield)。
    scvb::output::AutomationPrinter printer_;
    // 打印区间缓存([M] 独占):段表(crvsRevision)变了才重算,不在 25Hz 里逐拍扫 15 轨段表。
    std::uint32_t lastPrintRangeRevision_ = 0xFFFFFFFFu; // 首拍必算
    bool printRangeValid_ = false;
    double printRangeStartS_ = 0.0;
    double printRangeEndS_ = 0.0;
    // 消息线程上次从快照读到的 DAW 循环区(秒)。见 timerCallback。
    bool lastHostLoopValid_ = false;
    double lastHostLoopStartS_ = 0.0;
    double lastHostLoopEndS_ = 0.0;
    // 总线交叉淡变 + per-channel 淡入(§5.2 过渡语义 R2)。
    scvb::output::BusXfade busXfade_;

    // C8 playhead 快照(音频线程写 / 打印器消息线程读)。
    scvb::engine::PlayheadShot playheadShot_;
    // 电平快照(音频线程写 / 桥 emitMeters 消息线程读)。
    scvb::output::MeterShot meterShot_;

    juce::AudioProcessorValueTreeState apvts;
    scvb::params::ParamHandles handles_;

    // state(params-v0 §二 最小 T24 子集)。
    int groupId_ = 1;
    bool captureEnabled_ = false;
    // [J169 / SL-568] 新插实例的输出开关默认「跟随宿主」(关)。此前默认开且不带守卫:新实例不经 01 采集
    // (J92a 连带关输出)而是先局部重采集(armRecapture 不关输出)→ 分析 → 播放,就会不经确认写宿主自动化。
    // 这里只管「新插」:载入工程走 setStateInformation,CFGS 解得开就按工程里存的值(开 ⇒ 加载守卫);
    // CFGS 缺失 / 解不开 / 整份拒载时不动它(保持实例当前值)。音频线程的 DSP 权威读的是 session_ 那一份,
    // 构造函数里按本成员同步一次。
    bool outputEnabled_ = false;
    int versionActive_ = 1;
    int uiScale_ = kFactoryUiScalePercent;
    juce::String uiLanguage_ = "en";
    // 本实例的语言已经定了:载入过工程里存的语言,或在本实例上选过。之后不再跟随全局默认。
    // 与 uiLanguage_ 同一把锁(lifecycleMutex_)。
    bool uiLanguagePinned_ = false;
    juce::String masterChartMode_ = "distribution"; // [J75] T43(ui.master_chart_mode)
    // [SL-215] 会话 GUID:构造时生成一次,setStateInformation 读到工程里存过的合法值就改用那个。
    // 同一工程反复开 → 恒是同一串(sidecar 文件名才稳定);全新实例 → 各自唯一。
    // 存取口径与相邻的 uiLanguage_ / masterChartMode_ 逐字相同(同样由 setStateInformation 写、
    // 桥面按值读),不另立一套同步纪律。
    juce::String sessionGuid_;
    // [J150] 宿主标识:构造期写一次、之后只读;指向 HostId.h 里的字符串字面量(静态寿命)。
    const char* hostId_ = "other";

    // T29:桥面运行时 state + CRVS 段真身(消息线程独占)。
    OutputRuntimeState runtime_;
    scvb::state::CrvsData crvsData_;

    // PR#53 R1:state abi 拒载标志 + 保留的宿主原始字节 + 上次成功加载的容器(未知 chunk 原样回写)。
    bool stateAbiMismatch_ = false;
    // [SL-217/SL-218] 最近一次载入没恢复的节(段表已保留,不清空);位定义见 StateRestoreDiag.h。
    // 置位:setStateInformation 每次走到「载入」就整份重算(两处 CFGS 早退 + CRVS 段)。清零另有两处
    // (#307 复审第 1 轮):更高 abi 拒载那一支;getStateInformation 判出「改过」、解除 CRVS 保留态时
    // (仅 CRVS 位为 rejected)。所以 0 ≠「上次载入全部恢复」,只表示横幅⑪ 不亮。
    std::atomic<std::uint8_t> stateNotRestoredMask_{0};
    static_assert(std::atomic<std::uint8_t>::is_always_lock_free, "stateNotRestoredMask_ must be lock-free");
    scvb::u32 stateAbiSeen_ = 0;
    std::vector<std::uint8_t> preservedStateBlob_; // 拒载更高 abi 后保留的宿主原始字节(getStateInformation 原样回写)
    scvb::state::StateChunks loadedChunks_; // 上次成功加载的容器(FEAT/CRVS/未知 fourcc 原样回写,T19 纪律)
    std::vector<std::uint8_t>
        preservedCfgsTail_; // CFGS 已知字段之后的未知尾部(未来小版本追加;save 原样回写,防静默丢字段)

    // [SL-226] 特征持久化的两位运行时态。
    // featuresSidecar_:上一次落盘是否走了 sidecar —— `shouldUseSidecar` 的回滞(>8MB 转出 /
    // <6MB 收回)需要「当前在哪一侧」才判得了,只看本次字节数会在阈值附近来回抖。
    bool featuresSidecar_ = false;
    // featCodecNewer_:读到 codecVer 高于本构建的 FEAT。此时特征按空处理,但**绝不重编码** ——
    // 保存时原样回写 loadedChunks_ 里那份原始 chunk(与容器级 abi 拒载同一条纪律:
    // 不认识的数据只能原样带走,不能用「我这边是空的」去覆盖用户的真数据)。
    bool featCodecNewer_ = false;
    // featRefUnresolved_:工程里有 FEAT 引用节,但外部 sidecar 读不出来(文件不在 / sha256 不符)。
    // 此时内存里没有特征,而保存路径的「一轨都没采过 → 删掉 FEAT chunk」会把**指针本身**也删掉 ——
    // 文件还躺在磁盘上,工程里却再没有找回它的线索。置位后保存改为原样保留那一节。
    bool featRefUnresolved_ = false;
    // 特征实际字节数(压缩后)。内嵌 = FEAT chunk 大小;转出 = sidecar 文件大小(**不是**引用节的
    // 一百来字节)。设置页存储状态行的分子;仅在 load/save 时更新,故「本会话新采集但尚未存盘」
    // 恒为 0 —— 与工程文件里的实际字节数一致,不是「内存里有多少」。
    std::int64_t featureBytes_ = 0;
    // 上面两位(featCodecNewer_ / featRefUnresolved_)要「原样带走」的那份**原始 FEAT 字节**。
    // 必须自己留一份,**不能指望 loadedChunks_**:载入一份只带 PRMS 的部分 blob(轨道/参数预设)
    // 时 loadedChunks_ 会被整个换成 {PRMS},而那条路不走 readFeaturesChunk、两位也就不复位 ——
    // 「什么都不做就是原样回写」的前提当场失效,那份不认识的字节永久消失(#147 三轮复审)。
    std::vector<std::uint8_t> preservedFeatChunk_;

    // [SL-216 / J136] lead_select 的时间线记录:音频线程在走带播放时每块 record 一条(无锁 SPSC),
    // 消息线程在 timerCallback / startAnalysis / getStateInformation 里排干进 leadTimeline_。
    // leadTimeline_ 只在持 lifecycleMutex_ 时读写(get/setStateInformation 不保证在消息线程)。
    // 分析在它的值变化处切开区间([SL-570 / J167]),选中轨在它被选中的那段并入集合 C(见 AnalysisPipeline.h `leadRuns`)。
    scvb::analysis::LeadRecorder leadRecorder_;
    scvb::analysis::LeadTimeline leadTimeline_;
    // [SL-545 / J143b] lead_select 最近一次改值是谁写的(插件自己 / 宿主);processBlock 每块连同值一起
    // record,分析只把宿主写的记录当自动化。插件自己写 lead_select 的三处都包
    // `LeadWriteOrigin::ScopedPluginWrite`:uiSetParam(插件界面)、paramWriter(撤销 / 重做)、
    // setStateInformation 的 replaceState(载入工程 / 预设)。**再加第四处写 lead_select 的路径,必须同样包上**,
    // 否则那一路写的值会被记成宿主写的 —— 一截凭空的自动化证据。
    // 监听器构造期挂到 APVTS 的 lead_select 上、析构时摘下;JUCE 只在值真的变了时调它。
    scvb::analysis::LeadWriteOrigin leadOrigin_;
    class LeadOriginListener final : public juce::AudioProcessorValueTreeState::Listener
    {
    public:
        explicit LeadOriginListener(scvb::analysis::LeadWriteOrigin& origin) noexcept : origin_(origin) {}
        void parameterChanged(const juce::String& /*parameterID*/, float /*newValue*/) override
        {
            origin_.noteValueChanged();
        }

    private:
        scvb::analysis::LeadWriteOrigin& origin_;
    };
    LeadOriginListener leadOriginListener_{leadOrigin_};
    // 读到更高 minor 的 LEAD chunk:本构建不解,保存时原样回写这份字节(与 preservedFeatChunk_
    // 同一条纪律,也同样不能指望 loadedChunks_ —— 只带 PRMS 的预设载入会把它整个换掉)。
    bool leadChunkNewer_ = false;
    std::vector<std::uint8_t> preservedLeadChunk_;

    // [SL-524] CRVS 拒载(chunk 在、decodeCrvs 不收:字节坏 / [SL-483] 段值非有限或越界 / minor 更高)
    // 之后要原样带走的**原始 CRVS 字节**。此前保存一律从 live crvsData_ 重编码,而拒载时 live 表
    // 是「保留下来的旧表」(新开实例 = 空表)⇒ 下一次保存就把用户原来的段表与版本永久覆盖掉。
    // [J122] 口径:拒载后保存**原样写回**这份字节(不重编码),直到用户做了任何改变段表/版本的操作;
    // 从那以后保存写新表(否则会反过来丢掉用户之后的编辑)。
    // 「改过没有」按**内容**判:拒载那一刻把 live 表编码存进 crvsAtRejectEncoded_,保存时 live 编码
    // 与它不同 ⇒ 改过。这样不必在每个写 crvsData_ 的入口各挂一个标记(漏一个就是丢用户编辑),
    // 任何改动路径(编辑 / 分析 / 重新识别 / 复制版本 / 改名 / 撤销重做)都被同一处比较覆盖。
    // 这里的「保存」指**任何一次** getStateInformation 调用,不只是用户手动存盘:宿主在撤销点、自动保存、
    // 预设比对时都会调。所以「改了又撤销回原样」之后写原字节还是新表,取决于中间宿主有没有取过 state:
    // 没取过 ⇒ live 表与拒载时逐字节相同,仍写原字节;取过 ⇒ 那一次已判出「改过」,保留态解除且不再恢复,
    // 之后写 live 表(原字节从此不再写回)。两种结果都不丢用户的编辑。
    // 已开实例的情形(有意,按 [J122] 同一口径):实例里已有段表 A,再载入一份 CRVS 被拒的 B,
    // 界面仍显示 A(SL-217 保留),保存却写回 B 的原字节 —— 那份字节才是宿主给的工程内容;
    // 代价是 A 在下次重开时不再出现(B 仍被拒 ⇒ 空表),除非用户在此之前改动过段表。
    // 拒载时的提示由 [SL-218] 接上:琥珀横幅⑪(§5.1 `stateNotFullyRestored`,detail.rejected 含 "CRVS",
    // 位图见上面 stateNotRestoredMask_)。
    // 解除只在两处:判出「改过」且容器编码成功的那次保存,或下一次 CRVS 成功解码。载入**不带** CRVS 的
    // blob(轨道/参数预设) 不动它 —— 与 [SL-217]「缺 chunk 不等于删除」同口径,也不能指望 loadedChunks_ 还留着原字节
    // (那条路会把 loadedChunks_ 整个换成 {PRMS},理由同上面 preservedFeatChunk_)。
    // [SL-219] 「chunk 在、却没被采用」还有第二种来路:CFGS 缺失或解不开,setStateInformation 在读
    // CRVS 之前就早退了。那份 CRVS 同样要原样带走,否则 [SL-218] 横幅那句「原数据会原样保留」是假话。
    // 两条路共用 holdRejectedCrvs(进入保留态的唯一写法)。
    bool crvsPreserved_ = false;
    std::vector<std::uint8_t> preservedCrvsChunk_;
    std::vector<std::uint8_t> crvsAtRejectEncoded_;
    void holdRejectedCrvs(std::vector<std::uint8_t> raw);

    bool prepared_ = false;
    // 跨线程读写(宿主 prepareToPlay/音频线程写 vs editor emitTick/消息线程读)→ 必须原子(PR#55 第9轮)。
    std::atomic<double> sampleRate_{0.0}; // 0 = 未 prepare(宿主 prepareToPlay 前),防御零除(PR#55 第7轮)
    static_assert(std::atomic<double>::is_always_lock_free, "sampleRate_ 必须 lock-free(§8 实时线程纪律)");
    int preparedMaxBlock_ = 512;

    // 音频线程时间线状态(§5.2 步骤 2)。
    int64_t lastT0Out_ = std::numeric_limits<int64_t>::lowest();
    int64_t expectedNextOut_ = std::numeric_limits<int64_t>::lowest();
    uint32_t podEpoch_ = 0;
    // [A-5] 当前宿主块的尾(时间线位置):超长块按段读(SL-523)时传给 IMixSource::read,见那里。
    int64_t readerBlockEnd_ = 0;
    std::atomic<uint64_t> timelineInvalidBlocks_{0}; // [A] 无时间线计数(超长块按段计,见 renderSpan)/ [M] 仅 DBG
    std::atomic<uint32_t> timelineValid_{1}; // [A] 本块时间线有效标志(负 t0 视为有效,[J51])
    std::atomic<uint32_t> crvsRevision_{0}; // CRVS **整体替换**修订号([M] 写 / emitTick 读;PR#55 第8轮缺陷1)
    // 求值曲线修订号:**每次 rebuildAllCurves 都 +1**,涵盖所有段编辑路径(editSegment /
    // setTrackManual / copyVersion / undo·redo / 换版本 / 改 ramp / 分析回落 / 加载工程)。
    //
    // 为什么不复用 crvsRevision_:那一个是「段表被整体换掉了,桥要重发一次 §2.8」的信号,
    // OutputEditor 拿它触发 reason:"snapshot" 全量下发。段编辑路径**已经各自**发过带具体
    // reason 的 §2.8(edit / trackManual / undo / …),再让 crvsRevision_ 跟着动会紧随其后
    // 多发一次 "snapshot" —— 而 web 侧按 reason 分叉:非 trackManual 的回推被当成「失效性回推」,
    // 会连同**排队中的**手动值一起作废(tab-tracks.js onSegments)。那等于把刚修好的
    // 「手动写回不丢」又拆一遍。故分成两个号:替换给桥,求值给引擎侧的两个消费方。
    std::atomic<uint32_t> curvesRevision_{0};
    // 轨启用位图(bit{N-1} = ch N 的 channels[].enabled)。[M] 25Hz 写 / [A] 每块 acquire 读。
    // §1.15 的 enabled 此前**全 Output 侧零消费**:混音不看它、打印器的车道闸(setTrackEnabled,
    // 已实现且有单测)没有任何生产调用点 —— 开关一拧,音频与自动化都毫无反应(v4 实测 P1-5)。
    std::atomic<std::uint32_t> enabledMask_{0x7FFFu};
    void publishEnabledMask() noexcept; // [M] 从 runtime_.channels 算出 enabledMask_
    void syncNonRealtimeFlag() noexcept; // [A] 块首

    // 诊断行(口径见 diag/StreamLog.h;没装平台文件日志时什么都不做)。
    scvb::diag::PlayStartProbe playStart_; // [A] 写 / [M] 读
    scvb::diag::PlayStartLog playStartLog_; // [M]
    bool loggedNonRealtime_ = false; // 上次写进日志的离线标志。持 lifecycleMutex_
    void logStream(const char* event); // 非实时线程,持 lifecycleMutex_
    void tickStreamLog(std::uint64_t nowMs); // [M] 25Hz,持 lifecycleMutex_
    void beginPlayStartBlock(bool haveTime, int64_t t0, int total, bool playing) noexcept; // [A] trackPodEpoch 之前调

    // 音频线程零分配缓冲(prepareToPlay 分配)。
    std::vector<float> accumL_;
    std::vector<float> accumR_;
    std::array<std::vector<float>, 15> trackBuf_; // stereo 容量(2 × preparedMaxBlock)
    // [A] bypass 路径的本块读环结果(renderBypassedUnity 写 / processBlockBypassed 读):
    // bypass 期间同样要报电平,否则液柱冻在 bypass 前那一刻(I5)。音频线程独占,不跨线程。
    std::array<bool, 15> bypassHasData_{};
    std::array<scvb::u32, 15> bypassChannels_{};

    // 平滑器([A] 独占):ms_balance g_M/g_S(10ms)、全局 width(10ms)、per-channel 注入 fade(80ms)。
    scvb::dsp::LinearSmoother gMSmoother_{1.0f};
    scvb::dsp::LinearSmoother gSSmoother_{1.0f};
    scvb::dsp::LinearSmoother globalWidthSmoother_{100.0f};
    std::array<scvb::dsp::LinearSmoother, 15> channelFade_;
    // [SL-488] 上一段**真的混进了母线**的轨(bit{ch-1};= 那一段读环成功的轨)。[A] 独占。
    // 用途:轨刚离开 inject(面板关轨)时,它的 80ms 淡出还要乘在真样本上 —— 所以这一段
    // 仍要读它的环。只认「上一段真混进过」而不是只看 fade 当前值:直通 / 观察 / 无注入这些
    // 早退路径不推进 fade,残留的 fade 值不代表它刚才在响。每段开头取出即清,只有走完
    // 混音路径才重写,任何早退都让它归零;prepareToPlay 也清(理由见那里)。
    scvb::u32 releasableMask_ = 0;
    // [#459] 读不到、而且这一块计了缺口的轨(bit{ch-1}),记到它下一次读到为止。[A] 独占。实时下这样的轨不再因一笔缺口
    // 被踢出注入集(OutputSession::evaluateChannels),它读回来的那一块不整幅接回,而是从 0 走 gapDeClick_ 的短淡入
    // (kGapDeClickSeconds,不是 ADR-010 的 80 ms 段间过渡)。之后不计缺口的读失败(交接、写方停着)不清它;只是写方停着
    // 的失败不置它。读到即清;prepareToPlay、离线、旁路路径读到时也清。不影响 channelFade_ 的任何用途。
    scvb::u32 gapRampMask_ = 0;
    // [#459] 上面那段短淡入的逐轨增益,平时恒 1;renderSpan 只在真混进去的样本上推进,与 channelFade_ 相乘。[A] 独占。
    std::array<scvb::dsp::LinearSmoother, 15> gapDeClick_;
    // [A-8] U3(b)-ii:注入轨全部停滞期间,总线输入一旦听得见就闩成「回原声」,直到有注入轨重新读到数据(或不再全部
    // 停滞)为止。见 renderSpan 里那一段的注释。[A] 独占;prepareToPlay 与 renderSpan 的两条早退清它。
    bool stalledRawLatched_ = false;
    bool busTargetMix_ = false; // [A] 总线已经在往混音走(renderBus 记,prepareToPlay 清)
    // [A] 起播时先接(OutputSession::noteEarlyStart)用:上一块输出的总线是不是静音(≤ kStalledBusAudibleFloor)。是的话前面
    // 没有声音可接,第一块直接到位;不是就走 80 ms 总线交叉。每块块尾记,prepareToPlay 清成「不是」。
    bool lastBusSilent_ = false;
    // [A] 块首,noteBlockTransport 之后。
    void noteEarlyStart(bool playing, bool haveTime, int64_t t0, int total) noexcept;
    void noteBusOutput(const juce::AudioBuffer<float>& buffer) noexcept; // [A] 块尾
    // [A] 先接的这一组这一段是不是都读到了(读进 trackBuf_,同一段不能再读第二遍)。tried / ok = 试过 / 读到的轨。
    struct EarlyRead
    {
        scvb::u32 tried = 0;
        scvb::u32 ok = 0;
        bool complete = false;
    };
    EarlyRead readEarlyGroup(scvb::u32 mask, int n, int64_t t0) noexcept;

    // [M] 状态。
    uint64_t lastHeartbeatMs_ = 0;
    // [SL-233] owner.lock 续租的分频计时(steady 时钟)。primed 位表达「首拍立刻刷一次」——
    // 不能靠初值 0 来表达:steadyNowMs() 是开机以来的毫秒数,开机 10s 内被拉起的宿主 now-0
    // 还不到一个周期,首刷会被推迟(PR #154 复审【建议】1)。两者都只被 tick 在持锁下读写。
    std::uint64_t lastOwnerLockRefreshMs_ = 0;
    bool ownerLockRefreshPrimed_ = false;
    int timelineInvalidTicks_ = 0;
    bool timelineMissing_ = false; // [SL-478] 见 hostTimelineMissing() 头注([M] 独占)
    // 分析作业([M] 起/停;线程体只读快照,完成后经 AsyncUpdater 回消息线程写 CRVS)。
    std::unique_ptr<AnalysisJob> analysisJob_;
    // 已退休、但线程可能还没跑完的作业([M] 独占)。
    //
    // 取消/重启分析原先在**消息线程**上 stopThread(2000) 等 join —— 最多把消息泵堵 2 秒,
    // 而它可由 web 的 cancelAnalyze 直接触发。这与 P0-A(消息线程上做可长时间阻塞的事)
    // 同属一类,一并改掉:这里只 signal 不 join,把作业挪进退休区,由 25Hz 的
    // reapRetiredJobs() **非阻塞**地回收(isThreadRunning() 为假才析构)。
    // 代号(analysisGeneration_)已保证退休作业即便跑完也不会碰 CRVS。
    // 析构时仍然 join —— 那是拆机时刻,阻塞是对的,也必须等线程真的停了才放对象。
    std::vector<std::unique_ptr<AnalysisJob>> retiredJobs_;
    std::atomic<bool> analysisRunning_{false};
    // 作业代号:每次 start/cancel 都 +1。线程把自己的代号连同结果放进 pendingResult_,
    // [M] 取件时比对 —— 不匹配即整份丢弃。这道门同时挡住两件事:
    //   ① 「已投递完成消息 → 用户随后取消」的竞态(旧口径会照写 CRVS,与「取消 = 结果整份丢弃」相左);
    //   ② 取消后紧接着重启的新作业,不会被上一份迟到的结果污染。
    std::atomic<std::uint32_t> analysisGeneration_{0};

    // [SL-284] 最近一次**真正落地**的分析里最坏的平衡回退级(1..4;从未落地过 = 0)。
    //
    // **两处写:`startAnalysis` 受理新作业时清 0、`finishAnalysis` 落地时写实际级**
    // (理由逐字见 .cpp 那两处注释;⚠ 那行 `store(0)` **不是多余的** —— 它关掉的是
    //  「这一趟没落地、却把上一趟的级当本趟答案」那条假绿通路)。
    //
    // 落地那次已经过了 generation 比对,不是被丢弃的那份,所以它与 CRVS 里那批段**同源**:
    // 读到 1 就表示「产出这些段的那次分析,每个区间首趟都收敛」;
    // 读到 **0** 表示「本次没有落地的平衡结果」(新作业刚受理、或结果被代号门丢弃)——
    // 那不是「收敛」,判前提要用 `== 1` 而**不是** `<= 1`。
    //
    // 用 atomic 而不进 `lifecycleMutex_`:它是个诊断标量,不与别的字段组成不变量,
    // 读侧也不需要与段表原子一致 —— 多一层锁耦合不如少一层。
    std::atomic<int> lastMaxFallbackLevel_{0};

    // 结果交接槽([W] 写 / [M] 取,pendingMutex_ 串行)。
    juce::CriticalSection pendingMutex_;
    struct PendingAnalysis
    {
        scvb::analysis::PipelineResult result;
        // [SL-399] 写回窗两个口径一起带走:样本对给**段表面**(`applyAnalysisSegments` 的
        // `outsideRange` 与段 diff 都是样本域),hop 对给 **vadP 写回**(hop 域,不再除回来)。
        // [SL-399 R3] 样本对在交接处由 `applyFirstHop * hopSamples` 乘出来(hopSamples 随作业走);
        // 两者**同源**,不是两份账。
        std::int64_t rangeStartSample = 0;
        std::int64_t rangeEndSample = 0;
        std::uint64_t applyFirstHop = 0;
        std::uint64_t applyLastHop = 0;
        std::uint32_t generation = 0;
        bool clearManual = false;
        bool valid = false;
        // [SL-414 第 2 推] 段表兜底的两个入参,**随作业走**([SL-399 R3/R9] 同一条纪律):
        // 值 = 本作业 `config_.segmentation.minSegmentMs` / `config_.sampleRate`(startAnalysis
        // 装配、交接处从作业的 `config_` 抄过来),写回时刻不在 `runtime_`/`sampleRate_` 上重取
        // —— 分析在途时拖 MIN SEG 或 `prepareToPlay` 换 SR(#2768 头注:不取消在途作业)都不
        // 会把别的基数混进这一趟的段表。
        double minSegmentMs = 0.0;
        double sampleRate = 0.0;
        // [SL-255 复审①] 本轮是不是松手档触发的,以及**真参与分析**的轨集合。
        // 这两样跟着结果走(而不是留在成员里),取消那条路才能把它们一起丢掉 ——
        // 见 pendingResegmentReason_ 的头注。
        AnalysisDoneReason resegmentReason = AnalysisDoneReason::None;
        std::uint16_t analyzedTracks = 0;
        bool fullScope = false; // [SL-279] 与 clearManual 同款:随作业走,取消那条路一起丢掉
        // [SL-491] clearManual 这一趟**落地时**要清冻结位的轨(bit t = 轨 t+1)。起跑时按
        // 「写回集 ∧ 写回窗有覆盖 ∧ 当时已冻结」算好,作为作业构造参数随作业走([SL-399 R9]
        // 同款,不落 processor 成员)。取消 / 代号不符 ⇒ 这份连同结果一起丢,冻结位一个都不动。
        std::uint16_t unfreezeMask = 0;
    };
    PendingAnalysis pendingAnalysis_;
    // 分析刚完成([M] 置位 / editor 取走)。§2.8 的 reason 要落 "analyze" —— web 有两处认它:
    // Tab4 的「参数已改、结果陈旧」基线同步,与 Tab3 的分析 diff 摘要条。只 bump crvsRevision_
    // 会让段表以 "snapshot" 发出,那两处静默失效。
    AnalysisDoneReason analysisDoneReason_ = AnalysisDoneReason::None;
    // [SL-255] 松手档防抖:0 = 未排;否则是到点时刻(steadyNowMs 口径)。
    std::int64_t resegmentDueAtMs_ = 0;
    AnalysisDoneReason resegmentReason_ = AnalysisDoneReason::None;
    // 「下一次起飞的那一轮是谁触发的」——**只在 tickResegmentDebounce → startAnalysis
    // 这一小段里活着**:startAnalysis 真造出作业时就把它取走(取走即清)塞进作业口径的
    // analysisResegmentReason_,此后一路随 PendingAnalysis 走。
    //
    // ⚠ 为什么不能把 reason 一直留在成员里等 finishAnalysis 来读([SL-255] 复审①):
    // 取消那条路**根本不经过 finishAnalysis**(handleAsyncUpdate 代号不符就 return),
    // 于是「松手重分段 → 点取消 → 再点分析」会让后面那次「点分析」以 reason:"vad" 发出,
    // Tab4 的陈旧基线与 undo 钮白名单都认不到它。让 reason 随作业走,代号一丢它就跟着丢。
    AnalysisDoneReason pendingResegmentReason_ = AnalysisDoneReason::None;
    // [SL-255] 最近一次流水线的段表前后比对(§2.8 载荷的 diff 块)。事务里两份 CrvsData
    // 快照本来就同时在手,顺手算完存这儿;editor 发段表时取走。
    scvb::output::SegmentDiff lastSegmentDiff_;
    void tickResegmentDebounce(std::int64_t nowMs); // [M] 25Hz;调用方已持 lifecycleMutex_
    // [SL-531] 撤掉已排未到点的那一次(撤销 / 重做 / 真切版本 / 载入工程时调);调用方已持 lifecycleMutex_。
    // [J146] 同一批事件也结束拖动档预览:那一趟不会再到点了,留着「将要应用成这样」的虚影是假话。
    void discardPendingResegment() noexcept
    {
        resegmentDueAtMs_ = 0;
        resegmentReason_ = AnalysisDoneReason::None;
        dropVadPreviewLocked();
    }

    // ---- [J146] 拖动档预览的内部状态(全部 [M]、持 lifecycleMutex_)-------------------------------
    VadPreviewState vadPreview_;
    // 覆盖层:写回窗 [vadPreviewApplyFirstHop_, vadPreviewApplyLastHop_) 内逐 hop 的量化后验
    // (与 `finishAnalysis` 写 vadP 同一个 `quantizeVadPosterior`)。空 = 该轨无覆盖层。
    std::array<std::vector<std::uint8_t>, scvb::engine::kNumTracks> vadPreviewQ_{};
    // 覆盖层算出时该轨的 `mutationSeq()`:特征此后被改过(采集写入 / 清除 / 载入)⇒ 覆盖层作废,
    // `waveformOf` 退回读 vadP。
    std::array<std::uint64_t, scvb::engine::kNumTracks> vadPreviewQSeq_{};
    std::uint64_t vadPreviewApplyFirstHop_ = 0;
    std::uint64_t vadPreviewApplyLastHop_ = 0;
    // 与参数无关的缓存(见 VadPreview.h),键 = 计算窗 + 该轨 `mutationSeq()`。
    std::array<scvb::analysis::VadPreviewTrackCache, scvb::engine::kNumTracks> vadPreviewCache_{};
    std::array<std::uint64_t, scvb::engine::kNumTracks> vadPreviewCacheSeq_{};
    std::array<bool, scvb::engine::kNumTracks> vadPreviewCacheValid_{};
    std::uint64_t vadPreviewCacheFirstHop_ = 0;
    std::uint64_t vadPreviewCacheLastHop_ = 0;
    std::uint64_t vadPreviewCacheBuilds_ = 0;
    std::vector<float> vadPreviewPosterior_; // 计算窗长的后验暂存(复用,不每次重分配)
    std::int64_t vadPreviewLastUseMs_ = 0;
    static constexpr std::int64_t kVadPreviewIdleMs = 1500;
    // [J146 复审①] 与参数无关那一半的重建限频(边播边采时特征每 25Hz 都在变,见实现处头注)。
    std::int64_t vadPreviewLastRebuildMs_ = 0;
    static constexpr std::int64_t kVadPreviewRebuildMinMs = 1000;
    // [J146 复审②] 自适应占空比:上一次重判决的起点 / 耗时(juce 高精度毫秒)、是否有合并下来待算的一次。
    double vadPreviewLastComputeStartMs_ = 0.0;
    double vadPreviewLastComputeCostMs_ = 0.0;
    bool vadPreviewPending_ = false;
    std::int64_t vadPreviewMinGapForTestMs_ = 0;
    void tickVadPreviewPending(); // [M] 25Hz;调用方已持 lifecycleMutex_(会重算 ⇒ 会分配,不标 noexcept)
    // 结束预览:清覆盖层 / 段 / 缓存(整份释放内存);原本 active 才 seq +1(让 editor 发收尾帧)。
    void dropVadPreviewLocked() noexcept;
    // [M] 25Hz;调用方已持 lifecycleMutex_。空闲结束条件见 previewVadSegmentation 的头注。
    void tickVadPreviewExpiry(std::int64_t nowMs) noexcept;
    // 覆盖层有效时返回该 hop 的量化后验,否则返回 fallback(= FrameStore 的 vadP)。
    std::uint8_t vadPreviewQAt(int track, std::uint64_t hop, std::uint64_t mutationSeq,
                               std::uint8_t fallback) const noexcept;
    // [SL-532] 撤销 / 重做真的动了栈时作废在途分析([J110]);调用方已持 lifecycleMutex_。
    // 与 setStateInformation 载入时那次作废同形:bump 代号 + 清运行态三件,不碰作业对象、
    // 不 signal 作业线程 —— 它跑完整条 pipeline 后,结果被 handleAsyncUpdate 的代号门丢掉
    // (与那处同一笔代价,收尾归 SL-525)。这里的约束比载入那处松:undo()/redo() 只从
    // OutputEditor 的 handleUndo/handleRedo(消息线程)进来,技术上可以照 cancelAnalysis 那样
    // signal + 退休作业;暂不做,是为了与 SL-525 一并收成同一个形状。
    // 没有在跑的分析时什么都不动:上一趟落地后的 progress 与代号原样保留。
    void abandonAnalysisInFlight() noexcept
    {
        if (!analysisRunning_.load(std::memory_order_acquire))
            return;
        analysisGeneration_.fetch_add(1, std::memory_order_acq_rel);
        runtime_.analysisRunning = false;
        runtime_.analysisProgress.store(0.0f, std::memory_order_relaxed);
        analysisRunning_.store(false, std::memory_order_release);
    }
    static constexpr std::int64_t kResegmentDebounceMs = 300; // 契约 §1.18 逐字
    // 本次作业是否带 clearManual(§1.6 opts);[M] 写、交接时随结果一起传给 finishAnalysis。
    //
    // ⚠ [SL-399 R9] 这四个**同路**成员(`analysisClearManual_` / `analysisFullScope_` /
    // `analysisResegmentReason_` / `analysisTracksMask_`)仍留在 processor 上,由 `[M]` 写、
    // 由 `[W]` 的 `AnalysisJob::run()` 在交接时读 —— 与写回窗同一种形状。本 PR 只把**新引入的
    // 那两个 hop**(写回窗)收进作业对象(`AnalysisJob` 的 `applyFirstHop_/applyLastHop_`),
    // 既有这四个**不动**:它们同属一条「作业口径该随作业走」的账,统筹已另立 **SL-408**
    // (把这四个一并搬进 `AnalysisJob` 构造参数),不在本卡顺手改 —— 一次改五个会让本轮的
    // 删除式与四格 host 判据的作用面一起漂。
    // [SL-399 R20] **它们今天靠什么兜**(别读成「没有竞争,只是没搬」):与写回窗搬走前**同一形状** ——
    // `[M]` 持 `lifecycleMutex_` 写、`[W]` 在交接时读,**两把不同的锁**;结果良性靠的是
    // `handleAsyncUpdate` 里那道 `generation_` 比对把不匹配的 pending 整份判废
    // (`cancelAnalysis` 不 join 就清 `analysisRunning_`,旧线程可能正卡在 `pendingMutex_` 之前)。
    // 也就是说:今天得到的是「值反正会被丢掉」,**不是**「没有竞争」—— R9 对写回窗做的
    // 正是把这条论证换成结构性事实;这四个等 SL-408 用同一招收掉。
    bool analysisClearManual_ = false;
    // [SL-279] 本轮是不是「分析(全部)」。与 analysisClearManual_ 同款:startAnalysis 受理时写、
    // 随 PendingAnalysis 走到 finishAnalysis。
    bool analysisFullScope_ = false;
    // 同上,本次作业的触发档与真参与分析的轨集合([M] 写,交接时随结果走)。
    AnalysisDoneReason analysisResegmentReason_ = AnalysisDoneReason::None;
    std::uint16_t analysisTracksMask_ = 0;
    // [SL-399 R9] **写回窗从这里搬走了**(原先留在 processor 上的那两个 hop 下标成员已整个删除):
    // 它现在**只活在作业对象里**(`AnalysisJob` 的两个 hop 成员),与 `hopSamples_` 挨着 ——
    // 那才是「随作业走」的结构性保证。
    //
    // 为什么非搬不可(复审【重要】①):留着的话 `run()` 在 **[W]** 上持 `pendingMutex_` 读它、
    // 而 `startAnalysis` 在 **[M]** 上持 `lifecycleMutex_` 写它 —— **两把不同的锁**,
    // 一对非原子 `std::uint64_t` 上的真实竞争(`cancelAnalysis` 不 join 就清
    // `analysisRunning_`,旧线程可能正卡在 `pendingMutex_` 之前)。今天结果良性靠的是
    // `generation_` 把那份 pending 判废,那是「值反正会被丢掉」,不是「没有竞争」。

    // 广播区上次写出的 config_seq(哨兵 = 从未写过,首次 tick 必写一次让 Input 立刻拿到实况)。
    std::uint32_t lastBroadcastConfigSeq_ = 0xFFFFFFFFu;
    // 上次写出的组号。改组后 ctrl 段整个换了一张,旧组的 config_seq 对新组毫无意义 ——
    // 只比 config_seq 会让「换组后新组广播区永不写」(C 族症状在换组路径原样复现)。
    // 存组号而不是在每个 changeGroup 调用点手工复位:调用点会增加,这道判据不会漏。
    int lastBroadcastGroup_ = 0;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(ScvbOutputAudioProcessor)
};
