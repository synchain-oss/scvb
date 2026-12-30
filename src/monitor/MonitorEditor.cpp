// SPDX-License-Identifier: GPL-3.0-or-later
#include "MonitorEditor.h"

#include "MonitorBridgeApi.h"
#include "MonitorProcessor.h"

#include "BridgeBase.h"
#include "UiDefaultsStore.h" // [rc-misc c] setLang / commitUiScale 写系统级全局默认

#include <ScvbMonitorWebData.h> // juce_add_binary_data 生成:嵌入的 web/monitor UI 资源

#include <utility>

namespace scvb::monitor
{
namespace
{
using WBC = juce::WebBrowserComponent;

// scvb.viz 的推送闸 —— **已取消**(SL-192)。原先这里是 `kVizEmitIntervalMs = 250`,
// 注释写着「与发布器的 4Hz 同频 —— 更快也没有新数据」。两处错:
//
//   ① 这个闸挂在 WebViewHost 的 **25Hz** 基准 tick 上,而 `now - last >= 250` 在
//      40ms 的栅格上最早只能命中 280ms(7 拍)—— 实得推送率是 **3.57Hz**,比发布器
//      本身还慢,于是每隔约 2 秒就有一帧被整个跳过;
//   ② 「更快也没有新数据」把「有没有新数据」与「多久去看一眼」混为一谈。载荷相不相同
//      由下面的 `emitIfChanged` 判(值未变不发,契约 §0.4),闸只决定**检测延迟**。
//
// 现在每 tick(40ms)取一次载荷交给 `emitIfChanged`:重复帧被 JSON 比对挡掉,新帧的检测
// 延迟从 ≤280ms 降到 ≤40ms。
//
// 桥面实得频率 = **≤25Hz**(本基准 tick 的上限;既有 50→25 减负裁定,本卡不重开)。
// 段侧发布已由 SL-192 提到 **30Hz**(冻结契约变更,`docs/contract-changes/20260827-viz-30hz.md`)
// —— 即段侧比桥面快,页面每秒看到 25 帧,漏掉的是「更旧的那一帧」,不是数据丢失。
//
// ⚠ 代价要说实话:本函数**每 tick 都全量构造一次载荷**(~30 个属性 + 5 个定长 15 数组 +
// 15 次轨名 UTF-8 + JSON 序列化),`emitIfChanged` 只挡「发出去」那一步,挡不掉构造。
// 升频后播放中几乎每拍都是新帧(段侧 30Hz > tick 25Hz),脏闸真正省下的是**数据静止期**。
// 这**不**是「与同 tick 上的 `scvb.playhead` 相当」——那句话我先前写错了,两者差一个数量级。
// 要省的话,可用 `seq`/`publishMs` + 三态/组号/needLanes 做一道廉价前置闸(检测延迟仍 ≤40ms);
// 现在**不做**:那道闸的输入集一旦漏一个,就是「事件停更而页面看着完全正常」那类错,
// 而本卡没有测量证据说这段构造已经构成问题。真要做,先量再改。

const char* vizStateName(ScvbMonitorAudioProcessor::VizState s)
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

MonitorEditor::MonitorEditor(ScvbMonitorAudioProcessor& processor)
    : WebViewHost(processor,
                  [&processor, this]() {
                      scvb::webview::WebViewHost::Config c;
                      // role 取 "monitor":设计盒 **960×720 / 七档**,真源 =
                      // web/shared/design-box.js 的 DESIGN.monitor → gen-design-box.py 生成
                      // src/core/DesignBox.h 的 kMonitorDesignW/H + kMonitorPresets,
                      // designBoxWindowSize 与 parseUiScaleArg 都有 monitor 分支(05 J75 节 C,尺寸由 T46 定稿)。
                      c.role = "monitor";
                      c.userDataFolderName = "SCVBMonitorWV2"; // 与 Input/Output 各自独立(UDF per-plugin)
                      c.version = JucePlugin_VersionString;
                      c.lang = processor.uiLanguage();
                      c.uiScale = static_cast<float>(processor.uiScalePercent()) / 100.0f;
                      c.channelLimit = static_cast<int>(scvb::kMaxChannels);
                      // 嵌入资源供给面。空 source ⇒ ResourceProvider 对每个请求回 nullopt ⇒
                      // WebView2 转去真网络取 https://juce.backend/... ⇒「找不到服务器 IP」(P0-C)。
                      c.resourceSource = {ScvbMonitorWebData::namedResourceListSize,
                                          ScvbMonitorWebData::originalFilenames, ScvbMonitorWebData::namedResourceList,
                                          &ScvbMonitorWebData::getNamedResource};
                      c.augmentOptions = [this](juce::WebBrowserComponent::Options& options) {
                          registerNativeFunctions(options);
                      };
                      return c;
                  }()),
      processor_(processor), pluginVersion_(JucePlugin_VersionString)
{
}

void MonitorEditor::registerNativeFunctions(juce::WebBrowserComponent::Options& options)
{
    // Monitor 只注册**一个**专属函数:组选择。名字不是 `setGroupId` —— 契约 §1.4 的那个是
    // Output 的改组(断连本组全部、要弹确认条),与「换一个组来看」是两件事(T46 提出,采纳)。
    options = options.withNativeFunction(juce::Identifier(bridge::kFnSetObservedGroup),
                                         [this](const juce::Array<juce::var>& a, WBC::NativeFunctionCompletion c) {
                                             handleSetObservedGroup(a, std::move(c));
                                         });
}

juce::var MonitorEditor::buildSnapshot()
{
    // 整体持生命周期锁:下面读 processor_ 的 viz 快照与组号,而宿主可以在别的线程上
    // prepareToPlay / releaseResources / setStateInformation,[M] 定时器也在 refreshViz 里改写同一份数据。
    const juce::ScopedLock lock(processor_.lifecycleLock());
    // 与 Input/Output 同款:每次 requestInitialState(含 WebView 重载)都清 diff 基线,
    // 下一个 emitTick 重发各事件首帧。
    //
    // **本函数可重入、无副作用** —— 这是对消费侧的一条承诺,别往里加带副作用的东西:
    // 页面把「已 online 却持续拿不到车道」的自愈路建在重复调用它上面(重拉一次必带车道的首帧),
    // 而 WebView 每刷新一次也会走这条路。净效果只有「下一个 tick 四个事件各重发一次首帧」:
    // 不建段、**不碰共享内存**(读的是 [M] 已落进 processor_ 的那一帧,不是段本身)、
    // 不改 state、不触发 claim;基类那侧的 bridgeReady_ = true 也是幂等赋值。
    //
    // 注:`vizSnapshot()` 返回的是**成员的 const 引用,不是副本** —— 早先这行注释写成「副本」,
    // 那是错的,而且这个错误前提被写进了给消费侧的承诺里。真正让它安全的是上面那把锁。
    lastStateJson_.clear();
    lastGroupsJson_.clear();
    lastVizJson_.clear();
    lastPlayheadJson_.clear();
    sentLanes_ = false; // 快照已带车道,但基线复位让下一 tick 也必带一次(WebView 重载安全)
    lastSentLaneRevision_ = 0;
    lastSentLaneGroup_ = -1;
    lastGroupsMs_ = 0;

    // 形状:{abi, version, group_id, groups_online, ui:{scale,language}, viz:<首帧,必带车道>}。
    // 首帧带上 viz —— 否则页面要空等一整个低频发布周期(250ms)才出图。
    // 键名拼写照契约 §0.2 规则①与裁定 A-30:镜像宪法 state 字段的键**逐字 snake_case**
    // (`group_id` / `ui:{scale, language}` / `groups_online`);camelCase 在 §8.3 明记为旧文。
    auto* ui = new juce::DynamicObject();
    ui->setProperty("scale", scvb::bridge::uiScaleForPage(uiScale()));
    ui->setProperty("language", lang());

    auto* obj = new juce::DynamicObject();
    obj->setProperty("abi", static_cast<int>(scvb::kScvbAbi));
    obj->setProperty("version", pluginVersion_);
    obj->setProperty("group_id", processor_.groupId());
    obj->setProperty("groups_online", static_cast<int>(processor_.groupsOnline()));
    obj->setProperty("ui", juce::var(ui));
    // 首帧 viz **必带车道** —— 否则页面要空等一整个 4Hz 周期才出图。
    obj->setProperty("viz", buildVizPayload(/*includeLanes=*/true));
    return juce::var(obj);
}

juce::var MonitorEditor::buildStatePayload() const
{
    // 拼写同上:`group_id` + 嵌套 `ui:{scale, language}`,与快照回执**同一种键名**
    // (A-30:同一 state 字段全契约只有一种拼写)。
    auto* ui = new juce::DynamicObject();
    ui->setProperty("scale", scvb::bridge::uiScaleForPage(uiScale()));
    ui->setProperty("language", lang());

    auto* obj = new juce::DynamicObject();
    obj->setProperty("group_id", processor_.groupId());
    obj->setProperty("ui", juce::var(ui));
    obj->setProperty("viz", vizStateName(processor_.vizState()));
    obj->setProperty("fresh", processor_.vizFresh());
    return juce::var(obj);
}

juce::var MonitorEditor::buildVizPayload(bool includeLanes) const
{
    // 载荷形状 = T46 的 `web/monitor/viz-contract.js` 镜像表(`VIZ_FIELDS` 的 json 列)。
    // 两条硬口径:
    //   ① **UI 永不见样本**(契约 §0.2 第 3 条)—— 时间量在这里就换成秒;
    //   ② 每轨数据一律**定长 15 的平行数组、下标即轨号**,与段内定长表同形。
    //      不用 [{ch,…}] 对象数组:段本来就是定长表,包成对象反而凭空造出「ch 合不合法」的问题。
    const auto& v = processor_.vizSnapshot();
    const bool online = processor_.vizState() == ScvbMonitorAudioProcessor::VizState::kOnline;

    auto* obj = new juce::DynamicObject();
    obj->setProperty("magic", "SCVB");
    obj->setProperty("abi", static_cast<int>(scvb::kScvbAbi));
    obj->setProperty("generation", static_cast<int>(v.generation));
    obj->setProperty("columnCount", static_cast<int>(scvb::kVizColumns));
    obj->setProperty("trackCount", static_cast<int>(scvb::kMaxChannels));
    obj->setProperty("panScale", static_cast<int>(scvb::kVizPanScale));

    // `online` = **段已 attach 且可读**;`fresh` = **帧还在更新**。这是两件事,分别给。
    // 曾经把它们与在一起 —— 于是「写方停摆」在载荷上与「真掉线」完全同形,消费侧只能靠
    // 「先看哪个字段」的判据顺序把它们分开,而顺序写反是「看起来完全正常」的错(T46 实测踩到:
    // Output 明明还在跑,页面把整张图清空了)。现在两个字段各说各的事实,不需要任何顺序约定:
    //   online=true,  fresh=true  ⇒ 在线且在更新
    //   online=true,  fresh=false ⇒ **在线但停更**(Output 还在,只是不发帧)⇒ 横幅,**别清图**
    //   online=false              ⇒ 掉线 / 未接通 ⇒ 空态
    obj->setProperty("online", online);
    obj->setProperty("fresh", processor_.vizFresh());
    // 帧自带组号:换组后若有在途帧,消费侧可据此丢弃 —— 不必依赖「事件一定按序到达」这条假设。
    obj->setProperty("group_id", processor_.groupId());
    obj->setProperty("seq", static_cast<int>(v.seq));
    obj->setProperty("publishMs", static_cast<juce::int64>(v.publishMs));
    obj->setProperty("sampleRate", static_cast<int>(v.sampleRate));
    obj->setProperty("versionActive", static_cast<int>(v.versionActive));
    obj->setProperty("playheadEpoch", static_cast<int>(v.playheadEpoch));
    obj->setProperty("playheadFlags", static_cast<int>(v.playheadFlags));
    obj->setProperty("onlineMask", static_cast<int>(v.onlineMask));
    obj->setProperty("coveredMask", static_cast<int>(v.coveredMask));
    obj->setProperty("stereoMask", static_cast<int>(v.stereoMask));
    obj->setProperty("leadMask", static_cast<int>(v.leadMask));
    obj->setProperty("laneRevision", static_cast<int>(v.laneRevision));

    // samples → 秒。`sample_rate == 0`(未 prepare)时**一律给 null/0,绝不做除法** ——
    // 除零得 NaN,而 NaN 在画布上是「什么都不画」,与「没有数据」长得一模一样,查起来极痛苦。
    const double sr = static_cast<double>(v.sampleRate);
    const bool haveSr = sr > 0.0;
    obj->setProperty("windowStartS", haveSr ? static_cast<double>(v.windowStartSamples) / sr : 0.0);
    obj->setProperty("windowSpanS", haveSr ? static_cast<double>(v.windowSpanSamples) / sr : 0.0);
    // playhead_samples < 0 = 无时间线 ⇒ **null 而不是 0**:给 0 会把竖线钉在开头,
    // 看着像「停在 0 秒」,和「没有时间线」是两件完全不同的事。
    obj->setProperty("playheadS", (haveSr && v.playheadSamples >= 0)
                                      ? juce::var(static_cast<double>(v.playheadSamples) / sr)
                                      : juce::var());
    const bool loopValid =
        (v.playheadFlags & scvb::kVizLoopValid) != 0u && haveSr && v.loopStartSamples >= 0 && v.loopEndSamples >= 0;
    obj->setProperty("loopStartS", loopValid ? juce::var(static_cast<double>(v.loopStartSamples) / sr) : juce::var());
    obj->setProperty("loopEndS", loopValid ? juce::var(static_cast<double>(v.loopEndSamples) / sr) : juce::var());

    // 每轨标量:定长 15,下标即轨号。哨兵 → **null**(不是 0)——
    // 0 在三条里分别是「居中 / 0 dB / 宽度 0」,每一个都是合法值,拿它当「没数据」会画出合法的假柱。
    juce::Array<juce::var> colorIndex;
    juce::Array<juce::var> panNow;
    juce::Array<juce::var> volDb;
    juce::Array<juce::var> widthPct;
    juce::Array<juce::var> labels;
    for (scvb::u32 t = 0; t < scvb::kMaxChannels; ++t)
    {
        colorIndex.add(static_cast<int>(v.trackColor[t]));
        panNow.add(scvb::vizPanIsNone(v.panNow[t]) ? juce::var() : juce::var(scvb::vizUnpackPan(v.panNow[t])));
        volDb.add(scvb::vizPanIsNone(v.volDb[t]) ? juce::var() : juce::var(scvb::vizUnpackFixed(v.volDb[t])));
        widthPct.add(scvb::vizPanIsNone(v.widthPct[t]) ? juce::var() : juce::var(scvb::vizUnpackFixed(v.widthPct[t])));
        labels.add(juce::String::fromUTF8(v.label[t].c_str(), static_cast<int>(v.label[t].size())));
    }
    obj->setProperty("colorIndex", colorIndex);
    obj->setProperty("trackPanNow", panNow);
    obj->setProperty("trackVolDb", volDb);
    obj->setProperty("trackWidthPct", widthPct);
    obj->setProperty("trackLabels", labels);
    // [SL-362] 全局「最大角度」:哨兵(= 写方未提供,含旧写方)时**发 undefined**,与每轨那三个
    // 同一条口径 —— 让 web 侧一处判「有没有」,而不是拿一个魔数在两侧各判一次。
    // 读方收到 undefined 就回落 100(`distGeometry` 的缺省 = 不缩放)。
    obj->setProperty("globalWidthPct", scvb::vizPanIsNone(v.globalWidthPct)
                                           ? juce::var()
                                           : juce::var(scvb::vizUnpackFixed(v.globalWidthPct)));

    // 车道 + 位图:只在 lane_revision 变化(或首帧/换组)时带。稳态帧只有上面那些标量 ——
    // 15×1024 个数逐帧走 juce::var 会在 4Hz 上白烧消息线程。
    // 读方约定(T46 已实现):revision 或 groupId 对不上时**宁可当作没有车道**,
    // 也不拿旧车道配新帧头 —— 那会得到一张「时间轴新、线旧」而看起来完全正常的图。
    if (includeLanes)
    {
        juce::Array<juce::var> lanes;
        juce::Array<juce::var> coverage;
        for (scvb::u32 t = 0; t < scvb::kMaxChannels; ++t)
        {
            juce::Array<juce::var> lane;
            lane.ensureStorageAllocated(static_cast<int>(scvb::kVizColumns));
            for (scvb::u32 i = 0; i < scvb::kVizColumns; ++i)
            {
                lane.add(static_cast<int>(v.pan[t][i])); // 原始 int16 定点(含哨兵),解码归读侧
            }
            lanes.add(lane);

            juce::Array<juce::var> words;
            words.ensureStorageAllocated(static_cast<int>(scvb::kVizCoverageWords));
            for (scvb::u32 w = 0; w < scvb::kVizCoverageWords; ++w)
            {
                // 位序 LSB 优先(列 i → words[i>>>5] 的 bit(i&31));JS 侧务必 `>>> 0` 折回无符号。
                words.add(static_cast<juce::int64>(v.coverage[t][w]));
            }
            coverage.add(words);
        }
        obj->setProperty("lanes", lanes);
        obj->setProperty("coverage", coverage);
    }
    return juce::var(obj);
}

juce::var MonitorEditor::buildPlayheadPayload() const
{
    // 载荷形状**逐字复用 Output 侧 scvb.playhead**(T46 的 onPlayhead 消费代码因此一行没改)。
    // Monitor 没有 range 概念,inRange 恒 true。
    const auto pod = processor_.playheadSnapshot();
    const bool playing = (pod.flags & scvb::engine::kPlayheadIsPlaying) != 0;
    const double sr = pod.sampleRate > 0.0 ? pod.sampleRate : 48000.0;
    const double timeS = pod.timeSamples >= 0 ? static_cast<double>(pod.timeSamples) / sr : 0.0;

    auto* obj = new juce::DynamicObject();
    obj->setProperty("timeS", timeS);
    obj->setProperty("isPlaying", playing);
    obj->setProperty("inRange", true);
    // loopStartS/loopEndS:仅 cycle + tempo 都有效时出现(§4.1 字段纪律:拿不到就不写)。
    if ((pod.flags & scvb::engine::kPlayheadCycleValid) != 0 && (pod.flags & scvb::engine::kPlayheadTempoValid) != 0 &&
        pod.bpm > 0.0)
    {
        obj->setProperty("loopStartS", pod.loopStartPpq * 60.0 / pod.bpm);
        obj->setProperty("loopEndS", pod.loopEndPpq * 60.0 / pod.bpm);
    }
    return juce::var(obj);
}

void MonitorEditor::emitTick()
{
    // 整体持锁,理由同 buildSnapshot()。四个事件的载荷都从 processor_ 读,必须在同一把锁下
    // 取到自洽的一帧 —— 否则 scvb.state 的 group_id 与 scvb.viz 的车道可能来自换组前后两侧。
    const juce::ScopedLock lock(processor_.lifecycleLock());
    // 隐藏(关闭/最小化)时事件一律被丢弃 —— **早退**,别先把 15×1024 车道构造成 juce::var
    // 再序列化成约 100KB 字符串然后整个扔掉。基线不推进这条判断本身是对的(恢复可见后要补发),
    // 只是构造代价得被同一个判据挡住,不能只挡在 emitIfChanged 的末尾。
    if (!webView().isVisible())
    {
        return;
    }
    const auto now = scvb::steadyNowMs();

    // scvb.playhead:每 tick(WebViewHost 定时器 25Hz —— 宿主给到的上限就是这个)。
    // 竖线跟手靠它,不靠 viz 段里那份 4Hz 的冗余副本。
    emitIfChanged(bridge::kEvPlayhead, buildPlayheadPayload(), lastPlayheadJson_);

    // scvb.state:变化即发(首帧必发)。
    emitIfChanged(bridge::kEvState, buildStatePayload(), lastStateJson_);

    // scvb.groups:1Hz(J70 只读探测位图)。
    if (now - lastGroupsMs_ >= 1000)
    {
        lastGroupsMs_ = now;
        auto* obj = new juce::DynamicObject();
        // 契约 §2.4 逐字:`{ groups_online: u8 }`。曾经发的是 `{ online }` —— 与 Output 侧不一致,
        // 消费侧读不到就是「八枚组胶囊的绿点永远不亮,而页面一切正常、零报错」。
        obj->setProperty("groups_online", static_cast<int>(processor_.groupsOnline()));
        emitIfChanged(bridge::kEvGroups, juce::var(obj), lastGroupsJson_);
    }

    // scvb.viz:**变化即发**(SL-192;桥面实得 ≤25Hz = 本 tick 上限,段侧 30Hz,
    // 重复帧由 emitIfChanged 兜住)。
    {
        // 车道只在 revision 变化(或从未送过)时带 —— 稳态帧就是一小把标量。
        const auto rev = processor_.vizSnapshot().laneRevision;
        const int grp = processor_.groupId();
        // 组号进基线:lane_revision 每组各自从 0 起递增,只比 revision 会在撞值时永久漏发。
        const bool needLanes = !sentLanes_ || rev != lastSentLaneRevision_ || grp != lastSentLaneGroup_;
        if (emitIfChanged(bridge::kEvViz, buildVizPayload(needLanes), lastVizJson_))
        {
            // [B 线 M07b] 页面实得刷新率:只数**真的发出去**的那一帧(重复帧被 JSON 比对挡掉的、
            // 隐藏期被丢弃的都不算)。只计数,不新增任何事件或载荷字段。
            processor_.noteVizPushed(now);
            if (needLanes)
            {
                // 只在**事件真的发出去**之后才推进基线:编辑器隐藏时事件被丢弃,
                // 若此时推进,恢复可见后就再也不会补发车道了(PR#54 R4 同款教训)。
                sentLanes_ = true;
                lastSentLaneRevision_ = rev;
                lastSentLaneGroup_ = grp;
            }
        }
    }
}

bool MonitorEditor::emitIfChanged(const char* name, const juce::var& payload, juce::String& lastJson)
{
    const juce::String json = juce::JSON::toString(payload);
    // 隐藏(关闭/最小化)时事件会被丢弃 —— 此时**不推进缓存**,否则隐藏期的变化被吞,
    // 恢复可见后不再重发(与 Input 的 advanceEmitCache 同口径,PR#54 R4)。
    if (!webView().isVisible())
    {
        return false;
    }
    if (json == lastJson)
    {
        return false;
    }
    lastJson = json;
    webView().emitEventIfBrowserIsVisible(juce::Identifier(name), payload);
    return true;
}

void MonitorEditor::handleSetObservedGroup(const juce::Array<juce::var>& args, WBC::NativeFunctionCompletion complete)
{
    if (args.size() < 1 || !(args[0].isInt() || args[0].isDouble()))
    {
        auto* err = new juce::DynamicObject();
        err->setProperty("ok", false);
        err->setProperty("reason", "badArg");
        complete(juce::var(err));
        return;
    }
    const int requested = static_cast<int>(args[0]);
    if (requested < 1 || requested > 8)
    {
        auto* err = new juce::DynamicObject();
        err->setProperty("ok", false);
        err->setProperty("reason", "badArg");
        complete(juce::var(err));
        return;
    }
    processor_.setObservedGroup(requested);
    auto* ok = new juce::DynamicObject();
    ok->setProperty("ok", true);
    // 键名与同文件其余三处一致(§0.2 规则① / A-30 的 snake_case)。实际生效值经回执 + scvb.state 双回推。
    ok->setProperty("group_id", processor_.groupId());
    complete(juce::var(ok));
}

void MonitorEditor::handleSetLang(const juce::Array<juce::var>& args, WBC::NativeFunctionCompletion complete)
{
    WebViewHost::handleSetLang(args, std::move(complete)); // 归一化 {zh,en,fr} + 回执
    processor_.setUiLanguage(lang());
    // [rc-misc c] 与 Output/Input 同一份系统级全局默认(§10.1「形制同 §1.30」):
    // 在 Monitor 里选的语言,新插的 Output/Input/Monitor 都沿用,还没定语言的实例下次打开窗口时也沿用。
    // 此前只写本实例 state。
    scvb::uidefaults::setLangChosenGlobal(true);
    scvb::uidefaults::setLangGlobal(lang());
}

void MonitorEditor::persistUiScaleAsDefault()
{
    // §10.1 commitUiScale「保持」= 落本实例 state + 系统级全局默认(形制同 §1.29)。
    // [rc-misc c] 此前只写实例 state,新插的 Monitor 永远从 100% 起步。
    const int percent = juce::roundToInt(uiScale() * 100.0f);
    processor_.setUiScalePercent(percent);
    scvb::uidefaults::setUiScalePercentMonitor(percent);
}

} // namespace scvb::monitor
