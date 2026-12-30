// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB Output —— 页面接线(外壳层)。
// -----------------------------------------------------------------------------
// 当前阶段(T31 Wave 2「交互接线」):
//   • 本文件负责**外壳与事件仓**:createBridge → requestInitialState(§0.6 门控由页面
//     掌握)→ 订阅契约 §2 的十个事件([J146] 起含 §2.10 `scvb.vadPreview`,它不进 store)→ 维护一份深合并后的 store → 驱动 header /
//     横幅区 / footer / 缩放 / 引导页 / tab 路由;Tab1 的全部渲染与上行调用在
//     web/output/tab-master.js(createTabMaster)。
//   • **Wave 1 的 WAVE1_NUMBERS 静态填数路径已删除**:所有 {n}/{m}/{k}/{p}/{t}
//     一律由事件算出(mock fixture 下渲染结果与 Wave 1 同数,因为两者同源于
//     scvb.segments / scvb.captureProgress)。
//   • **T32 Wave 1**:Tab2 的列头 / 15 轨行矩阵 / 图例脚注已迁到
//     web/output/tab-tracks.js(createTabTracks),本文件只留一句装配调用;
//     电平弹道空壳在 web/output/canvas/meter.js(Wave 2 实现)。
//   • Tab3 / Tab4 仍是 T27b 灰模骨架,泳道模板保持原样待 T33-T35 替换 ——
//     它们的模板仍用 web/shared/mock-data.js 撑列宽,零状态渲染逻辑。
//   • 浏览器直开(无 __JUCE__、无注入的 window.__SCVB_MOCK__)必须零 console.error——
//     createBridge 的失败走 try/catch,只 console.warn 一句并在 footer 落一行提示。
//
// 纪律:函数名/事件名逐字照 web/shared/bridge.js 的 BRIDGE_FUNCTIONS/BRIDGE_EVENTS
// (= 冻结契约 docs/SCVB_CONTRACT.md §1/§2);状态一律写 data-* 属性;词条一律走 key。
// =============================================================================

import { createBridge } from "../shared/bridge.js";
import {
    applyI18n,
    fillValues,
    LANGS,
    valueUnitPrefix,
} from "../shared/i18n.js";
import { DESIGN } from "../shared/design-box.js";
import { setRuleText } from "../shared/guide-ref.js";
import {
    createTabMaster,
    deepMerge,
    format,
    connectedCount,
    misalignedTracks,
    outputPhase,
    restoreGuardPending,
    footerPrintKey,
    secondsToTimecode,
    shouldShowGuide,
    segmentsEventApplies,
    applySegmentsEvent,
    HISTORY_AVAIL_INIT,
    historyAfterCall,
    connPillModel,
    historyAfterPanCurve,
    historyAfterRename,
    historyAfterSegments,
    historyAfterUndoableWrite,
    withUndoEvidence,
    GROUP_IDS,
    CHANNEL_COUNT,
    HOST_ECHO_FRESH_MS,
    HOST_ECHO_RELEASE_STOPPED_MS,
    // [SL-270] 释放窗口按走带态分档;下面那行 console 读数必须用**当时那一档**,
    // 否则它会把「播放中根本不会让徽标灭」的间隔也报成一次眨眼。
    // 两档的常量都要:退出定时器**两拍各排一个**(见 scvb.params 订阅)。
    // [SL-356] 走带态去抖:停走边沿要按它排一拍 render(见 scvb.playhead 订阅)。
    HOST_ECHO_TRANSPORT_HOLD_MS,
    hostEchoReleaseMs,
    hostEchoVisible,
    playbackStartedAt,
    hostEchoUseWideWindow,
    transportPlayingAt,
} from "./tab-master.js";
import {
    createTabTracks,
    hasSegmentedMaterial,
    staleTrackCount,
} from "./tab-tracks.js";
import { createTabWave } from "./tab-wave.js";
import {
    recapTrackerInit,
    recapOnState,
    recapOnPlayhead,
    mergeRecapDone,
    fmtRecapSeconds,
} from "./recapture-toast.js";
import { createTabSuggestions } from "./tab-suggestions.js";
import { createCurveEditor } from "./canvas/curve-editor.js";
import { createTabSettings, docsUrl } from "./tab-settings.js";
import {
    createTour,
    shouldShowTourAsk,
    shouldAutoShowTourAsk,
} from "./tour.js";
import {
    HOST_HINT_BANNERS,
    hostHintFlags,
    snapshotHost,
    trackPrintEdges,
} from "./host-hints.js";
import { createLangStart, shouldShowLangStart } from "../shared/lang-start.js";
import {
    disableNativeContextMenu,
    isEditableTextTarget,
} from "../shared/context-menu.js";
import { suppressBareAltMenu } from "../shared/alt-menu.js";
import {
    enforceZoomLock,
    installShellFit,
    noteNativeScale,
    scalePresets,
    zoomLocked,
} from "../shared/shell-fit.js";
import { createScaleSelect } from "../shared/scale-select.js";
// [J147] 宿主速度模型:本文件只负责喂(scvb.playhead 订阅),消费者是 Tab1 手动范围。
import { emptyTempo, observeTempo } from "./host-tempo.js";

// ------------------------------------------------------------- 设计盒尺寸(05 §1.2)
// 真源 = web/shared/design-box.js DESIGN.output;index.html 里不写第二份数字
// (页面零硬编码设计盒宽高,grep 断言)。
const card = document.getElementById("card");
card.style.setProperty("--box-w", DESIGN.output.w + "px");
card.style.setProperty("--box-h", DESIGN.output.h + "px");

// [SL-380] 机制 9 的「CSS zoom」那一半,本页从前**一行都没有**:改档位时宿主把窗口
// 变成了 1180F×780F,而 #card 恒 1180×780 —— F<1 画面超出窗口(用户实测 B13 的
// 「超出框」),F>1 窗口空一圈而画面不长(「还得手动 Ctrl+滚轮」)。倍率改由实际视口
// 决定,档位那条路一字未动(理由与公式见 shell-fit.js 文件头)。
installShellFit({ el: card, box: DESIGN.output });

// ------------------------------------------------------------- createBridge(T28 附桥)
// 浏览器直开走 web-preview 才有 window.__SCVB_MOCK__;裸开本文件时两者皆无,
// createBridge 会 throw——按纪律只 warn,不 throw 到全局(零 console.error)。
let bridge = null;
try {
    bridge = createBridge({
        role: "output",
        mockBackend: window.__SCVB_MOCK__,
    });
} catch (e) {
    console.warn("SCVB Output:createBridge 未接上后端 —— " + e.message);
    const hint = document.getElementById("footer-hint");
    if (hint) {
        // dev 兜底(仅无后端直开浏览器可见):不入词条,用英文避免硬编码中文
        hint.textContent = "No backend attached — open via web-preview (T28)";
    }
}

// ------------------------------------------------------------- 事件仓(单向渲染源)
// 契约 §2.1「全 UI 的单向渲染源」:事件只往 store 里写,DOM 只从 store 里读。
const store = {
    ready: false, // requestInitialState() 已回(§0.6 mBridgeReady)
    state: {}, // scvb.state 深合并结果(+ §1.1 快照的 state 子树)
    snapshot: null, // §1.1 返回(session_guid / version / *_global / conn)
    params: {
        values: {},
        hostEcho: false,
        hostEchoAt: 0,
        full: true,
        versionActive: 1,
    },
    conn: null, // §2.3
    groups: 0, // §2.4 groups_online 位图(事件缺失 = 0 ⇒ 绿点全灭)
    playhead: null, // §2.6
    // [J147] 宿主速度 / 拍号 / 拍位置的观察记录(host-tempo.js)。只由 `scvb.playhead` 订阅经
    // `observeTempo()` 推进;缺速度字段的帧不动它(停带时沿用最后一次读到的值)。
    // 只在内存里:关掉插件窗口再打开 = 新页面 = 从头观察。
    tempo: emptyTempo(),
    // [SL-356] 走带态去抖的记账:最近一次「**不是**明确停走」的那一帧的时刻(ms)。
    // 0 = 本会话还没观测到过这样的一帧。只由 `scvb.playhead` 订阅经 `transportPlayingAt()`
    // 推进,消费者只有 `hostEchoUseWideWindow()`。为什么需要它:见 host-echo.js 的
    // `HOST_ECHO_TRANSPORT_HOLD_MS` 头注(播放中一帧 false 会把徽标当拍打掉)。
    playingAt: 0,
    // [SL-394] **本次播放的起点**(ms);0 = 本会话还没开始过一段播放。
    // 只由 `scvb.playhead` 订阅经 `playbackStartedAt()` 推进,消费者只有
    // `hostEchoVisible()`。它回答的是「宿主这一次写,是不是发生在当前这一段播放里」
    // —— 徽标常亮判据的另一半(详见 host-echo.js 的 `hostEchoVisible` 头注)。
    playbackStartedAt: 0,
    segments: null, // §2.8(合并后的全轨段表视图)
    coverage: {}, // ch → coveragePct(§2.7)
    // [J152] ch → true:本会话里报过 > 0 的轨。Tab1 覆盖率的分母(见 tab-master coveragePercent):
    // 全量帧里从没采过的轨报 0 不进分母,**采过、后来被清光**的轨仍在分母里 —— 否则整轨清光后数字不降。
    coverageSeen: {},
    // §2.9 code → payload(active:false 即删)。键 = 裸 code,同一 code 的后一帧覆盖
    // 前一帧。轨级的 srMismatch / channelConflict(载荷带 ch)也不例外 —— srMismatch 的
    // 横幅 ③ 口径就是一次只显示一个轨号(05 §2.0),这是既定行为,不是漏了复合键。
    errors: new Map(),
    unknownCodes: [], // §5.1 降级纪律①:未知 code 原样入诊断区
    readOnly: false, // secondOutput / conn.outputReadOnly
    noTimeline: false, // §5.1 noTimeline
    loopMissing: false, // §1.8 的 noLoop 拒绝态(档位 disabled 但不隐藏)
    // 此刻宿主给不出可用循环区(§2.6 的 loopStartS/loopEndS 缺字段)。daw_loop 档下据此显示
    // 「循环区已失效,沿用上次范围」。**必须是活判定而不是常真**:这条提示原先只挂在
    // 「档位 == loop」上、无任何谓词,于是循环区完好时也一直挂着(T37 三轮 A 族 L-5)。
    loopStale: false,
    session: {
        // 本工程会话内的一次性判定(不入 state chunk)
        // [J166] 本窗口里**确认过**写入守卫(名字沿用旧称 Seen,语义是「确认过」不是「出现过」):
        // 只在 §1.34 confirmPrintGuard 成功回执之后置真,置位点只有两处 —— Tab1 确认条「知道了,开始」
        // (tab-master.js)与横幅⑦「继续写入自动化」(本文件);确认条上过屏、点了撤销都不算。
        writeConfirmSeen: false,
        printDoneUntil: 0,
        wasPrinting: false,
        guideClosed: false,
        langChosen: false, // 首启语言选择卡本会话已选(不入 state chunk,零桥/零契约)
        // 询问步本会话已答(开始 / 暂不 / tour 已结束)。**必须与 setTourSeen 的回执解耦**:
        // 桥回执 + 下一拍 scvb.state 之前,syncTourAsk 会照旧判「该弹」,询问卡在 tour 结束
        // 的那一帧当场重弹、tour 被重放(T37 真机 bug A-2)。判定见 tour.js shouldAutoShowTourAsk。
        tourAnswered: false,
        // C++ 侧 `{rejected:"printing"}` 的**渲染窗口**(§5.6「UI 与 C++ 双保险」的 C++ 半边命中时)。
        // 之所以要一个时间戳而不是就地 setAttribute:renderHeader 每次都按 phase 重算 chip 的
        // data-disabled,就地写会在同一拍被抹回 0(UI 与引擎状态不同步时 phase 恰恰不是 print)。
        rejectedPrintingUntil: 0,
        // B-04:布防期内输出开关 ON 过的粘滞位(footer 琥珀警告的「或被打开」半边)
        recapOutputOpened: false,
        // [SL-373] 用户手动关掉过的**建议类横幅**(⑧⑨⑩;[J150] 起加上宿主提示 ⑫⑬⑭),key = 横幅锚点名,
        // value = 关掉那一刻的**内容签名**。用户 v5.6.8 原话:「上方的黄色警告横幅
        // 加一个 x 可以关掉,不然一直在很烦」。
        //
        // 为什么记签名而不是记一个布尔:「关掉」要管的是**这一条**,不是这一类。
        // 记布尔 = 永久关闭 ⇒ 三条轨过期时关掉它,之后又有五条轨过期,用户再也收不到
        // 提醒 —— 把「烦」修成了「瞎」。签名一变就重新出现;签名里放什么见
        // `showDismissible()` 的 `sig` 形参说明,谁来填见 `bannerSignature` 的头注。
        //
        // 另一半在 `showDismissible()`:**条件为假的那一帧把记录删掉**。没有这一半的话
        // 签名不变的那几条(⑨⑩ 文案里没有占位符,签名恒为空串)一旦被关掉就永远不再
        // 出现 —— 卡面点名的「条件消失再出现要能再显示」正是这一格。
        // 落在 session 里 = 只活到本插件会话结束,不入 state chunk、不落盘、不进契约。
        dismissedBanners: new Map(),
        // [D1] header 撤销/重做两钮的可用性(契约无 canUndo/canRedo 信号 ⇒ 回执驱动;
        // 判据与两条不变式见 tab-master.js 的 historyAfterCall / historyAfterSegments)
        history: HISTORY_AVAIL_INIT,
        // [J125] toast③ 的记账(判据与口径见 recapture-toast.js 头注)。`recapTracker` =
        // 本次布防期间播放头走过的选区时长;`recapDone` = 待显示的那条 toast
        // (null = 不显)。纯会话态:不入 state chunk、不落盘、不进契约。
        recapTracker: recapTrackerInit(),
        recapDone: null,
        // [J150] 宿主专属提示的打印边沿记账(只由 host-hints.js 的 trackPrintEdges 写,
        // 三格语义见该函数头注)。与上面 `wasPrinting` **分开**:那一格由 renderFooter
        // 在 render 里推进(rAF 合帧),这三格逐事件推进,两者的采样点不同,混用会互相吃边沿。
        hintEverPrinted: false,
        hintPrintEnded: false,
        hintWasPrinting: false,
    },
};

/**
 * 渲染视图切换:tour 激活期返回 demo store(纯 UI 展示层),否则返回真实事件仓 store。
 * 真实事件始终写 store(期间照常入内存、逐字节不变);只有渲染消费面被临时切到 demo。
 */
let tour = null;
let langStart = null;

function viewStore() {
    return tour && tour.isActive() ? tour.demoStore() : store;
}

/** 拒绝态提示的挂留时长(与 footer 打印结束提示同族的一次性可见反馈)。 */
const REJECT_HINT_MS = 4000;

// 渲染调度的两个模块级位(声明必须早于第一次 activateTab() —— 它在 tab 装配前
// 就跑过一次;语义与用法见文件下半部「渲染」小节的 requestRender/render)。
/** 三个 tab 装配完毕的门控:装配前 render() 直接返回。 */
let tabsReady = false;
/** 本帧已排过一次整页 render(rAF 合帧)。 */
let renderQueued = false;

// ------------------------------------------------------------- 小工具
// (两位轨号 tt() 随 Tab2 行模板一并迁去 tab-tracks.js —— 外壳层已用不到)
function $(gb) {
    return document.querySelector(`[data-gb="${gb}"]`);
}

async function call(name, ...args) {
    if (!bridge || typeof bridge[name] !== "function") return null;
    try {
        return await bridge[name](...args);
    } catch (e) {
        console.warn(`SCVB Output:bridge.${name}() 调用失败 —— ${e.message}`);
        return null;
    }
}

/** 词条 + 占位符 → textContent(applyI18n 写整串,填充必须排在它之后)。
 *  传了 valueKeys 时改走 fillValues:那几个占位符的值包 .sc-v(#455,拉丁界面走等宽数字),
 *  词条仍整句写入。 */
function fill(node, key, vals, valueKeys) {
    if (!node) return;
    if (!Object.prototype.hasOwnProperty.call(dictNow, key)) return;
    if (valueKeys) fillValues(node, dictNow[key], vals || {}, valueKeys);
    else node.textContent = format(dictNow[key], vals || {});
}

/** 切 data-t(同一节点在两条词条间切换,如 footer.printing ↔ .follow)后再填。 */
function fillKeyed(node, key, vals, valueKeys) {
    if (!node) return;
    node.setAttribute("data-t", key);
    fill(node, key, vals, valueKeys);
}

// ------------------------------------------------------------- i18n
let lang = "zh";
let dictNow = {};

// 「拆格」钩子:data-t-split="key" 的容器把一条词条按 " · " 拆成 N 个等距格子。
// 用途 = 设计稿里 justify-content:space-between 的刻度行(分布图底轴 L552-554、
// 曲线窗 X 轴 L499-501)。applyI18n 只认 data-t / data-t-aria,写 data-t 会被整串覆盖,
// 故另立本钩子;词条仍是字典里的单条(零新增自由文案)。
//
// 格子里打头的整词(曲线窗 X 轴的 Left / Center / Right、Gauche / Centre / Droite)另包一层
// `.split-axis__word`,拉丁界面走 sans(#454);后面的「L −100」这类单字母 + 数字是刻度记号,
// 留在等宽。只认「两个以上字母 + 空格」打头:分布图底轴的 L / C / R、中文的「左 L −100」
// 都不切,结构与改前相同。
const SPLIT_AXIS_WORD_RE = /^(\p{L}{2,})(\s.*)$/u;
function renderSplitAxes(t) {
    document.querySelectorAll("[data-t-split]").forEach((el) => {
        const key = el.getAttribute("data-t-split");
        const text = Object.prototype.hasOwnProperty.call(t, key) ? t[key] : "";
        el.replaceChildren(
            ...text.split(" · ").map((part) => {
                const span = document.createElement("span");
                const m = SPLIT_AXIS_WORD_RE.exec(part);
                if (m) {
                    const word = document.createElement("span");
                    word.className = "split-axis__word";
                    word.textContent = m[1];
                    span.append(word, m[2]);
                } else {
                    span.textContent = part;
                }
                return span;
            }),
        );
    });
}

function refreshI18n() {
    dictNow = applyI18n(document, lang);
    renderSplitAxes(dictNow);
    render();
}

function setLang(next, { push = true } = {}) {
    if (!LANGS.includes(next)) return;
    lang = next;
    document
        .querySelectorAll(
            '[data-lang="zh"], [data-lang="en"], [data-lang="fr"]',
        )
        .forEach((btn) => {
            // 语言胶囊是普通 button(非 role="tab"),可达属性用 aria-pressed;
            // aria-selected 只在 role="tab" 的四个主 tab 上使用(见 activateTab)。
            btn.setAttribute(
                "aria-pressed",
                String(btn.getAttribute("data-lang") === lang),
            );
        });
    refreshI18n();
    // 契约 §1.30:写 state ui.language;未知 code 由 C++ 回退 zh 并经 scvb.state 回推。
    if (push) call("setLang", next);
}

document.querySelectorAll("[data-lang]").forEach((btn) => {
    btn.addEventListener("click", () => setLang(btn.getAttribute("data-lang")));
});

// ------------------------------------------------------------- tab 路由 + 石板滑块(05 §2.0)
// 滑块几何逐字照设计稿 1874-1881:left = 3px(条壳 padding)+ (tab-1) × 136px,宽恒 136px。
// 两个几何常量的真源是 index.html 的 --sp-3 与 --tab-w,这里读回来算 left 写成行内 px
// (不读 offsetLeft/offsetWidth —— 首帧布局未定时它们为 0,正是灰模「滑块只盖住最左一点」的成因)。
const content = document.getElementById("content");
const tabbar = document.getElementById("tabbar");
const slate = document.getElementById("tabs-slate");
const TAB_ORDER = ["master", "tracks", "wave", "settings"];

function slateLeftPx(idx) {
    // 兜底值 = 设计稿 L287 的 padding:3px 与 L1877/L1681 的 136px。
    const cs =
        typeof window !== "undefined" && window.getComputedStyle
            ? window.getComputedStyle(tabbar)
            : null;
    const pad = (cs && parseFloat(cs.getPropertyValue("--sp-3"))) || 3;
    const w = (cs && parseFloat(cs.getPropertyValue("--tab-w"))) || 136;
    return pad + idx * w;
}

// [#481] 用户刚点的 tab,宿主还没在 scvb.state 里确认。点击之前发出的旧 state 可能此刻才到,
// 照它切页就会闪回旧页 —— 所以确认之前不跟随 state。
// 回执之前到的 state 都早于这次点击(桥按序送达),同名也不算确认。
const TAB_CONFIRM_MS = 1000; // 回执之后等 state 确认的上限,到点重新以 state 为准
const TAB_REPLY_MS = 10000; // 等回执的上限:宿主可能卡住,窗口不可见时回执还会被丢掉
let tabHold = null; // { name, acked, timer }

function holdTabUntilConfirmed(name, reply) {
    const release = () => {
        tabHold = null;
        syncTabFromState(); // state 只在有变化时才来,不能等下一帧
    };
    if (tabHold) clearTimeout(tabHold.timer);
    const hold = { name, acked: false, timer: 0 };
    hold.timer = setTimeout(release, TAB_REPLY_MS);
    tabHold = hold;
    reply.then(() => {
        if (tabHold !== hold) return; // 又点了别的,或已到上限
        clearTimeout(hold.timer);
        hold.acked = true;
        hold.timer = setTimeout(release, TAB_CONFIRM_MS);
    });
}

function activateTab(name, { push = true } = {}) {
    const idx = TAB_ORDER.indexOf(name);
    if (idx < 0) return;
    const was = content.getAttribute("data-tab");
    content.setAttribute("data-tab", name);
    // T33 性能批:render() 只投影**当前激活**的那个 tab(见 render 的注释),
    // 故切 tab 必须补一次整页 render —— 新页的投影可能停在上次离开时的那帧。
    if (was !== name) requestRender();
    tabbar.style.setProperty("--tab-i", String(idx));
    if (slate) slate.style.left = slateLeftPx(idx) + "px";
    tabbar.querySelectorAll("[data-tab-btn]").forEach((btn) => {
        const on = btn.getAttribute("data-tab-btn") === name;
        btn.setAttribute("aria-selected", String(on));
        // roving tabindex(WAI-ARIA tabs 模式):tablist 整体只占**一个** Tab 停靠位,
        // 停在激活项上;组内移动归 ←/→ / Home / End(见下方 keydown)。少了这一半,
        // 键盘用户要按四次 Tab 才穿过 tab 条,且 Tab 落点与视觉选中项对不上。
        btn.setAttribute("tabindex", on ? "0" : "-1");
    });
    // 契约 §1.31:写 state ui.active_tab(重开面板恢复上次 tab);
    // tour 期间的跨 tab 翻页是纯 UI 本地态,不经此口(§2.6)—— 故 push 可关。
    if (push) holdTabUntilConfirmed(name, call("setActiveTab", name));
}

tabbar.querySelectorAll("[data-tab-btn]").forEach((btn) => {
    btn.addEventListener("click", () =>
        activateTab(btn.getAttribute("data-tab-btn")),
    );
});

// WAI-ARIA tabs 模式的键盘约定(APG「Tabs with Automatic Activation」):
// ←/→ 在组内循环移动,Home/End 跳首/末;**选中即激活**,走的是与点击完全同一条
// activateTab 路径 —— 所以凡是挂在 activateTab 上的行为(切页补 render、写
// state ui.active_tab、石板滑块)键盘与鼠标必然一致,不存在第二套分支要维护。
// Enter/Space 不接管:button 原生就会派发 click,已被上面那条接住。
// ↑/↓ 也不接管:本 tablist 是横排(aria-orientation 默认 horizontal),竖直键留给页面。
const TAB_KEYS = ["ArrowLeft", "ArrowRight", "Home", "End"];

tabbar.addEventListener("keydown", (e) => {
    // 上游已消费掉这次按键就放行 —— 任何先按下 preventDefault 的组件都自动免疫,
    // 不必在这里逐个点名(tour 的 ←/→ 就走这条:它的 keydown 挂在 document
    // **捕获**阶段且不 stopPropagation,事件照样冒泡到这里)。
    if (e.defaultPrevented) return;
    // 但 defaultPrevented 只盖得住 tour **认识**的那几个键;Home/End 它不消费,
    // 于是导览期间焦点若落在 tab 按钮上,Home/End 会把页切走而 tour 的步进机原地不动,
    // spotlight 指向一个已 display:none 的锚点。tour 活着就整体让位,这条缝才是关死的。
    if (tour && tour.isActive()) return;
    if (e.altKey || e.ctrlKey || e.metaKey) return;
    if (TAB_KEYS.indexOf(e.key) < 0) return;
    // 认 closest 而不是 e.target 本身:Tab3 的按钮里就嵌着 <span>,今天它们不可聚焦,
    // 但哪天条内多一个可聚焦子元素,认死 e.target 会让 ←/→ **静默**失效。
    const el =
        e.target instanceof Element ? e.target.closest("[data-tab-btn]") : null;
    const cur = el ? TAB_ORDER.indexOf(el.getAttribute("data-tab-btn")) : -1;
    if (cur < 0) return; // 焦点不在四个 tab 上(如条内滑块)—— 不接管
    const n = TAB_ORDER.length;
    let next = cur;
    if (e.key === "ArrowLeft")
        next = (cur - 1 + n) % n; // 循环:最左再按 → 回最右
    else if (e.key === "ArrowRight") next = (cur + 1) % n;
    else if (e.key === "Home") next = 0;
    else next = n - 1; // End
    e.preventDefault(); // Home/End 否则会把内容区滚到头/尾
    activateTab(TAB_ORDER[next]);
    // 焦点跟着走:roving tabindex 已把新激活项改成 tabindex=0、旧的改成 -1,
    // 不显式移焦的话焦点会留在一个 tabindex=-1 的元素上,再按 Tab 会跳回页首。
    const btn = tabbar.querySelector(
        '[data-tab-btn="' + TAB_ORDER[next] + '"]',
    );
    if (btn && typeof btn.focus === "function") btn.focus();
});

activateTab("master", { push: false });

// [rc-misc h] 05 §2.0 第 1 行:点击 header 连接 pill 跳 Tab2(轨道页看逐轨连接状态)。
// pill 在 index.html 上是 role="button" + tabindex="0",键盘 Enter / 空格同效。
{
    const connPill = $("header-conn-pill");
    if (connPill) {
        const goTracks = () => activateTab("tracks");
        connPill.addEventListener("click", goTracks);
        connPill.addEventListener("keydown", (e) => {
            if (e.key === "Enter" || e.key === " ") {
                e.preventDefault();
                goTracks();
            }
        });
    }
}

// --------------------------------------- Tab1 ① 三件套开关的 data-on / aria 派生(单一状态源)
// 状态真源 = .master-flow 上的 data-cap / data-out(05 §1.3);开关的**视觉**真源 =
// base.css 的 `.sc-toggle[data-on="1"]`。两者之间只允许一条派生边,写在这里:
//     data-cap ∈ {armed, capturing} ⇒ .cap-toggle[data-on="1"][aria-checked="true"]
//     data-out === "1"              ⇒ .out-toggle[data-on="1"][aria-checked="true"]
// MutationObserver 让「事件写属性」与「DevTools 手改属性静态验证四态」走同一条派生。
// 冒烟不变式:任何 data-cap ∈ {armed, capturing} ⇒ cap-toggle 的 aria-checked === "true"。
const masterFlow = $("master-flow");

function syncFlowToggles() {
    if (!masterFlow) return;
    const cap = masterFlow.getAttribute("data-cap");
    const pairs = [
        [".cap-toggle", cap === "armed" || cap === "capturing"],
        [".out-toggle", masterFlow.getAttribute("data-out") === "1"],
    ];
    for (const [sel, on] of pairs) {
        const el = masterFlow.querySelector(sel);
        if (!el) continue;
        el.setAttribute("data-on", on ? "1" : "0");
        el.setAttribute("aria-checked", String(on));
    }
}

if (masterFlow) {
    syncFlowToggles();
    new MutationObserver(syncFlowToggles).observe(masterFlow, {
        attributes: true,
        attributeFilter: ["data-cap", "data-out"],
    });
}

// ------------------------------------------------------------- 光标跟随高光(05 §4「光标发光」)
// document 级**单**监听(15 轨密排下不能每行挂监听),逐字照设计稿 L1474-1489:
// 坐标写在**被悬停的元素自己**身上(--mx/--my 是 [data-glow]::after 的圆心,必须是局部坐标)。
let glowLast = null;
document.addEventListener("pointermove", (e) => {
    const el =
        e.target instanceof Element ? e.target.closest("[data-glow]") : null;
    if (glowLast && glowLast !== el)
        glowLast.style.setProperty("--glow-o", "0");
    if (el) {
        const r = el.getBoundingClientRect();
        el.style.setProperty("--mx", e.clientX - r.left + "px");
        el.style.setProperty("--my", e.clientY - r.top + "px");
        el.style.setProperty("--glow-o", "1");
    }
    glowLast = el;
});

// ------------------------------------------------------------- 撤销证据③(SL-536)
// [SL-536 / J140] `setChannelConfig`(A1-A7)与 gesture 收尾 `endParamGesture`(冻结 / W /
// Tab1 三件)自本卡起入插件撤销栈,但它们**没有**段表事件可认(证据②认不到)。两个 tab 的
// 上行都经各自的 `call()` 直取 `bridge[name]`,所以给它们一份包过回执的**同形**桥
// (包法与判据见 tab-master.js `withUndoEvidence` / `historyAfterUndoableWrite`)。
// 包在这里而不是各 tab 里:header 两钮属外壳,可用性 reducer 的全部喂点都在本文件。
const tabBridge = withUndoEvidence(bridge, () => {
    store.session.history = historyAfterUndoableWrite(store.session.history);
    requestRender();
});

// ------------------------------------------------------------- Tab1(tab-master.js)
const tabMaster = createTabMaster({
    root: document,
    bridge: tabBridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    onLocalChange: () => requestRender(),
});
tabMaster.mount();

// ------------------------------------------------------------- Tab2(tab-tracks.js)
// T32:列头 + 15 轨行矩阵 + 图例脚注全部由 createTabTracks() 生成(列宽单一真源 =
// tab-tracks.js 的 TRACK_COLS,页面与 app.js 都不写第二份);Wave 2 起 15 行的值
// 全部由事件算出,行内全部上行调用也在该文件(本文件只做订阅转发)。
const tabTracks = createTabTracks({
    root: document,
    bridge: tabBridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    onLocalChange: () => requestRender(),
});
tabTracks.mount();

// ------------------------------------------------------------- Tab1 曲线编辑器(T34)
// 曲线窗内部(加点/拖拽/Q/shape/删除/side 三段选/叠加线/a11y)全部在 canvas/curve-editor.js;
// 本文件只做一句装配调用(与 Tab2 的 createTabTracks 同款),state/params 经 getStore 读取。
const curveEditor = createCurveEditor({
    canvas: document.querySelector('[data-gb="master-pancurve-canvas"]'),
    root: document,
    bridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    // T33 起全页统一走 rAF 合帧的 requestRender(),不再逐事件同步整页 render()
    onLocalChange: () => requestRender(),
    // [rc-misc g] 曲线写入入栈的证据是 setPanCurve 的回执(判据见 historyAfterPanCurve)
    onPanCurveCommitted: (res) => {
        store.session.history = historyAfterPanCurve(
            store.session.history,
            res,
        );
        requestRender();
    },
});
curveEditor.mount();

// ------------------------------------------------------------- Tab3(tab-wave.js)
// T33:工具条/标尺/15 泳道/选区叠加层/段检查器全部由 createTabWave() 生成与投影
// (泳道模板的单一真源 = tab-wave.js 的 waveLaneHtml,本文件不再写第二份);
// 本文件只做装配调用与订阅转发(segments / captureProgress / playhead,见下)。
const tabWave = createTabWave({
    root: document,
    bridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    onLocalChange: () => requestRender(),
    // 空态 CTA「去 Tab1 打开采集」等页间跳转(05 §2.3 行 318)
    gotoTab: (name) => activateTab(name),
});
tabWave.mount();

// ---------------------------------------------- Tab3 第二视图(tab-suggestions.js)
// T41:建议表 + CSV 导出。它是 **Tab3 内的视图切换**,不是第五个 tab —— 契约 §1.31
// setActiveTab 的四值枚举是冻结面。视图态纯本地(不写 state、不新增 state 字段);
// 打开时泳道主栏与段检查器由 CSS 按 section 的 data-view 整体让位。
const tabSuggest = createTabSuggestions({
    root: document.querySelector('section[data-tab-panel="wave"]'),
    bridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    // 13 个列头是首次打开时才现建的,那时 applyI18n 早已刷过一轮 —— 补刷这一块
    applyI18n: (node) => node && applyI18n(node, lang),
    onViewChange: () => requestRender(),
});

// ------------------------------------------------------------- Tab4(tab-settings.js)
// T35:缩放 select 与语言胶囊的接线仍在本文件(scale/语言是外壳级),Tab4 的
// 其余全部内容(两设置块 / 说明块 / 存储 / 诊断 / 版本号)在 createTabSettings。
const tabSettings = createTabSettings({
    root: document,
    bridge,
    getStore: () => viewStore(),
    getT: () => dictNow,
    onLocalChange: () => requestRender(),
    onReopenTour: () => tour && tour.start(),
    onViewWorkflow: () => showWorkflowCard(),
    onOpenDocs: () => openDocsInBrowser(),
});
tabSettings.mount();
// 四个 tab 装配完毕,render() 从这里起可以跑(装配前 render 直接早退 ——
// activateTab 在装配之前就跑过一次)。**必须排在最后一个 mount() 之后**:
// 合并 T34/T35 时这一行曾被解冲突弄丢,整页会永不渲染而 smoke 照样全绿
// (node 侧断言面不含 DOM 投影)。
tabsReady = true;

// 布防 badge 三处的点击跳转(05 §2.3 行 300 ①:点击跳 Tab3 定位选区)——
// Tab1 Range 旁与 Tab2 图例行两枚在别的卡里,跳转归外壳;Tab3 自己的 badge
// 由 tab-wave.js 内部接线(同一 locateRecapture 口径)。
for (const gb of [
    "master-range-recapture-badge",
    "tracks-legend-recapture-badge",
]) {
    const el = $(gb);
    if (el) {
        el.addEventListener("click", () => {
            activateTab("wave");
            tabWave.locateRecapture();
        });
    }
}

// [J125] toast③ 的两枚钮。「立即重分析」= 跳 Tab3 + 走与「重分析选区」同一条 §1.6
// `analyze(scope)`(05 §2.0「一键跳 §2.3 重分析」);scope 用 toast 记下的范围,不读当前选区。
// 两枚钮都先把 toast 收掉再干活:重分析回执要等一拍,期间再点一次就是第二次分析。
// 收掉之前先把焦点交给当前那枚 tab(同 moveFocusOffDismiss 的理由:藏起一个正持焦的
// 元素,Chromium 会把焦点丢回 <body>,键盘用户得从卡片开头重走一遍 Tab)。
{
    const focusOff = (btn) => {
        if (document.activeElement !== btn) return;
        const tab = document.querySelector(
            '[role="tab"][aria-selected="true"]',
        );
        if (tab && typeof tab.focus === "function")
            tab.focus({ preventScroll: true });
    };
    const goto = $("toast-recaptured-goto");
    if (goto) {
        goto.addEventListener("click", () => {
            const done = store.session.recapDone;
            store.session.recapDone = null;
            requestRender();
            if (!done) return;
            activateTab("wave");
            focusOff(goto);
            tabWave.reanalyzeRange({
                tracksMask: done.tracksMask,
                startS: done.startS,
                endS: done.endS,
            });
        });
    }
    const close = $("toast-recaptured-close");
    if (close) {
        close.addEventListener("click", () => {
            focusOff(close);
            store.session.recapDone = null;
            requestRender();
        });
    }
}

// ------------------------------------------------------------- tour(T36b)
// 首启交互式引导;蒙版/spotlight/说明框/步骤机/demo badge 在 tour.js。
// 询问步(tour-ask)与「重看引导」入口(settings-reopentour)在上/下方接线。
tour = createTour({
    root: document,
    card,
    bridge,
    getT: () => dictNow,
    // 导览的 demo 仓只从真快照取 `version`(设置页 / 页脚的版本号),其余照旧全是 demo。
    getRealSnapshot: () => store.snapshot,
    activateTab,
    getActiveTab: () => content.getAttribute("data-tab"),
    requestRender: () => requestRender(),
    expandGuide: () => tabSettings.expandNine(),
    zoomLanes: () => tabWave.zoomLanes(),
    showDemoSelection: () => tabWave.showDemoSelection(),
    showDemoSegment: () => tabWave.showDemoSegment(),
    resetWaveView: () => tabWave.resetWaveView(),
    // 结束(完成或 Skip)即刻落「本会话已答」位:setTourSeen 的回执与下一拍 scvb.state
    // 都还没到,syncTourAsk 若只看 state 会在这一帧把询问卡重新弹出来(bug A-2)。
    // 闭包里的 tourAskUi 在本文件下方才 const 声明 —— 本回调只在用户答复时触发(那时模块
    // 早已求值完毕),不会撞 TDZ;不要把它改成 mount 期同步调用。
    onEnd: () => {
        store.session.tourAnswered = true;
        if (tourAskUi.overlay) tourAskUi.overlay.hidden = true;
    },
});
tour.mount();

// 首启语言选择卡(T36b 第四轮):独立 overlay,先于红字九条页;选中语言即关闭并露出红字页。
langStart = createLangStart({
    root: document,
    card,
    onPick: (code) => {
        store.session.langChosen = true;
        if (langStart) langStart.setShown(false);
        setLang(code); // 复用既有语言切换与持久化(契约 §1.30)
    },
});
langStart.mount();

// ------------------------------------------------------------- 查看工作流程大卡(与 tour 步 2 同一张大卡)
// 设置页「查看工作流程」入口:独立 overlay,渲染 workflow.* 五节点 + 优先级;零桥、零 state。
// ---------------------------------------------------- 说明文档外链(SL-214)
// 地址由 tab-settings.js 的 docsUrl() 按界面语言取([J149]:固定指向 prod 分支上的手册,
// 不随插件版本号变),取舍与已知边界写在那里。

/**
 * 在**系统浏览器**里打开说明文档。
 *
 * 通道 = `window.open` → WebView2 的 NewWindowRequested → JUCE 的
 * `newWindowAttemptingToLoad` → `URL::launchInDefaultBrowser()`(见
 * src/plugin-common/WebViewHost.cpp 的同名重写)。
 * **不新增桥函数**:契约函数表里没有「打开外部 URL」这一项,而这条路本就是 JUCE
 * 给的现成通道,走它就不用动冻结契约。
 * 不用 `<a href>` 直接导航:那会把插件窗**整页替换**成一个网页,而插件窗没有后退键,
 * 用户回不来。`window.open` 走的是新窗口请求,JUCE 已对它 put_Handled(true),
 * WebView2 不会自己弹窗。
 */
function openDocsInBrowser() {
    const url = docsUrl(lang);
    // noopener:被打开方拿不到 window.opener,标准外链纪律
    window.open(url, "_blank", "noopener");
}

let workflowCard = null;
function ensureWorkflowCard() {
    if (workflowCard) return workflowCard;
    const style = document.createElement("style");
    style.id = "scvb-workflow-card-style";
    style.textContent = [
        ".workflow-card__flow { display: flex; flex-wrap: wrap; align-items: center; gap: var(--sp-6); margin-top: var(--sp-12); }",
        ".workflow-card__item { display: inline-flex; align-items: center; gap: var(--sp-6); white-space: nowrap; }",
        ".workflow-card__node { padding: var(--sp-6) var(--sp-10); border-radius: var(--r-pill); background: rgba(var(--wh), 0.12); border: 1px solid rgba(var(--wh), 0.2); font-size: var(--fs-110); color: var(--txt-dark-2); white-space: nowrap; }",
        ".workflow-card__arrow { color: var(--txt-dark-4); }",
        ".workflow-card__priority { margin-top: var(--sp-10); padding: var(--sp-8) var(--sp-10); border-radius: var(--r-md); background: rgba(var(--wh), 0.08); border: 1px solid rgba(var(--wh), 0.16); font-size: var(--fs-115); color: var(--txt-dark-3); }",
        // [SL-213 用户裁定 2026-08-27] 收口钮由左下的「取消」改成**右下的「确认」**。
        // 右对齐用 `align-self:flex-end`,前提是面板本身是 flex 列 —— .sc-modal 不是,
        // 故一并给面板加 workflow-card__panel。不用 float / margin-left:auto 那类招:
        // 它们会把按钮从正常流里摘出去,基线与上一块的间距都得再补一遍。
        ".workflow-card__panel { display: flex; flex-direction: column; }",
        ".workflow-card__close { margin-top: var(--sp-14); align-self: flex-end; }",
    ].join("\n");
    document.head.appendChild(style);

    const overlay = document.createElement("div");
    overlay.className = "sc-scrim";
    overlay.setAttribute("data-gb", "workflow-card");
    overlay.style.zIndex = "150";
    overlay.hidden = true;

    const panel = document.createElement("div");
    panel.className = "sc-modal workflow-card__panel";
    panel.style.width = "560px";
    panel.style.maxWidth = "calc(100% - 2 * var(--sp-24))";
    panel.setAttribute("role", "dialog");
    panel.setAttribute("aria-modal", "true");
    panel.setAttribute("aria-labelledby", "workflow-card-title");

    const title = document.createElement("p");
    title.className = "sc-modal__title";
    title.id = "workflow-card-title";
    title.setAttribute("data-t", "tour.step2.title");

    const flow = document.createElement("div");
    flow.className = "workflow-card__flow";
    [
        "workflow.capture",
        "workflow.analyze",
        "workflow.tweak",
        "workflow.write",
        "workflow.manual",
    ].forEach((key, i) => {
        const item = document.createElement("span");
        item.className = "workflow-card__item";
        if (i > 0) {
            const arrow = document.createElement("span");
            arrow.className = "workflow-card__arrow";
            arrow.textContent = "→";
            item.appendChild(arrow);
        }
        const node = document.createElement("span");
        node.className = "workflow-card__node";
        node.setAttribute("data-t", key);
        item.appendChild(node);
        flow.appendChild(item);
    });

    const priority = document.createElement("div");
    priority.className = "workflow-card__priority";
    priority.setAttribute("data-t", "workflow.priority");

    const close = document.createElement("button");
    // [SL-213] 走 CTA 主按钮样式:裸 .sc-btn 在深色模态上是「白 .3 底 + --txt-2 深灰字」,
    // 与 .sc-modal 的深底几乎糊成一片(用户实测「按钮配色与背景几乎同色」)。
    // --acc-cta 实心紫 + --acc-ink 深字是 tokens 里既有的主行动配方,对比度足;
    // base.css 那句「一屏最多一枚主行动」在这里成立 —— 本卡就这一个动作。
    close.className = "sc-btn sc-btn--cta workflow-card__close";
    close.type = "button";
    close.setAttribute("data-t", "common.confirm");
    close.addEventListener("click", () => {
        workflowCard.hidden = true;
    });

    panel.append(title, flow, priority, close);
    overlay.appendChild(panel);
    card.appendChild(overlay);

    // 点蒙版(卡外)关闭;Esc 关闭。
    overlay.addEventListener("click", (e) => {
        if (e.target === overlay) overlay.hidden = true;
    });
    overlay.addEventListener("keydown", (e) => {
        if (e.key === "Escape") overlay.hidden = true;
    });

    workflowCard = overlay;
    return workflowCard;
}

function showWorkflowCard() {
    const c = ensureWorkflowCard();
    applyI18n(c, lang); // 用当前语言刷标题/五节点/优先级/关闭按钮
    c.hidden = false;
    const btn = c.querySelector(".workflow-card__close");
    if (btn) btn.focus({ preventScroll: true });
}

// ------------------------------------------------------------- 缩放档位(footer 下拉 + 设置页,05 §1.2)
// 档位表单一真源 = web/shared/design-box.js 的 DESIGN.output.presets(05 §1.2「常量真源」栏)。
// 「超出当前屏幕」判据(05 §1.2):W*F > screen.availWidth ∨ H*F > screen.availHeight
// → 档位灰掉并提示,绝不隐藏。
function scaleOverflows(f) {
    const s = typeof window !== "undefined" ? window.screen : null;
    if (!s || !s.availWidth || !s.availHeight) return false;
    return (
        DESIGN.output.w * f > s.availWidth ||
        DESIGN.output.h * f > s.availHeight
    );
}

// [UI-1] 两处入口(右下角 + 设置页「界面缩放」)是**同一件**共享下拉(web/shared/scale-select.js):
// 同一张档位表、同一个超屏判据、同一个 previewScale(10 秒防呆)、同一个当前档(renderScale 里
// 两个一起 setValue)—— 所以改一处另一处必然跟着变。设置页那一处原是原生 <select>,展开列表是
// 浏览器自绘的白底系统列表(用户 2026-10-15 报),而且它从来没把超屏档灰掉。
// [M09] scalePresets:旧 rect 语义下只留 1 档;新语义下原样返回同一张档位表。
const outputScalePresets = scalePresets(DESIGN.output.presets);
const scaleSelects = [
    createScaleSelect({
        wrap: $("footer-scale-select"),
        trigger: $("footer-scale-trigger"),
        label: $("footer-scale-label"),
        panel: $("footer-scale-panel"),
        presets: outputScalePresets,
        overflows: scaleOverflows,
        optGb: (pct) => `footer-scale-opt-${pct}`,
        getT: () => dictNow,
        onPick: (f) => previewScale(f),
        placement: "up",
        align: "end",
    }),
    createScaleSelect({
        wrap: $("settings-scale-select"),
        trigger: $("settings-scale-trigger"),
        label: $("settings-scale-label"),
        panel: $("settings-scale-panel"),
        presets: outputScalePresets,
        overflows: scaleOverflows,
        optGb: (pct) => `settings-scale-opt-${pct}`,
        getT: () => dictNow,
        onPick: (f) => previewScale(f),
        placement: "down",
        align: "start",
    }),
].filter(Boolean);
// [M09] 旧 rect 语义 ⇒ 缩放锁 100%:footer 缩放下拉旁那一行提示摘掉 hidden。
// 只在锁定时动它 —— 新语义下这个节点一个属性都不碰(HTML 里默认 hidden)。
if (zoomLocked()) {
    const lockHint = $("footer-scale-lock");
    if (lockHint) lockHint.hidden = false;
}

// ============================================================================
// 缩放:10 秒防呆(契约 §1.28/§1.29;05 §1.2)
// setUiScale = 立即预览;10 秒内不点「保持」就回退到进入本次预览前的档位,
// 「保持」才 commitUiScale() 落盘系统级全局默认。取消 / 超时 / 关窗一律回退。
// ============================================================================
const scaleUi = {
    confirm: $("scale-confirm"),
    countdown: $("scale-confirm-countdown"),
    bodyPre: $("scale-confirm-body-pre"),
    bodyPost: $("scale-confirm-body-post"),
    keep: $("scale-confirm-keep"),
    revert: $("scale-confirm-revert"),
};
let scaleTimer = 0;
// hostEcho 徽标 / 灰显的退出定时器(批次停发后补一拍 render;见 scvb.params 订阅)。
// [SL-394] 只剩**一个**句柄:播放档窗口连同它那一拍(原 `hostEchoTimerWide`)一起删了。
// 播放中该不该亮改由**播放期闩锁**回答(不会到期,所以没有「到期那一刻要 render」),
// 而闩锁的开灯边沿本身就带着一帧 `scvb.params`(它自己会 requestRender)。
// SL-270 原话「两个句柄:短的按停走档、长的按播放档」已随之失效。
let hostEchoTimer = 0;
// [SL-356] 走带态去抖到期的那一拍 render(见 scvb.playhead 订阅的停走**边沿**分支)。
// 与上面两个句柄分开:那两个挂在「最后一帧 hostEcho:true」上,这个挂在「停走边沿」上,
// 两个锚点各走各的时间线,合用一个句柄会互相取消。
let hostEchoTimerTransport = 0;
// footer「打印结束」提示的 8 秒窗到点补一拍(见 renderFooter)。
let printDoneTimer = 0;
let scalePrev = 1;
let scaleLeft = 0;

function currentScale() {
    const ui = viewStore().state.ui;
    return ui && Number.isFinite(ui.scale) ? ui.scale : 1;
}

function stopScaleCountdown() {
    if (scaleTimer) clearInterval(scaleTimer);
    scaleTimer = 0;
    if (scaleUi.confirm) scaleUi.confirm.hidden = true;
}

/**
 * 确认框正文 = 词条 `scale.confirmBody`(带 {s} 占位符)按 {s} 切成前缀/数字/后缀三段。
 * 为什么不挂 data-t:applyI18n 写整串 textContent,会把中间那个倒计时 span 一并抹掉。
 * 切语言(refreshI18n → render)与每一拍倒计时都重写,故三语与秒数同时正确。
 */
function renderScaleConfirm() {
    const raw = dictNow["scale.confirmBody"];
    // 紧跟 {s} 的拉丁单位(en/fr 的「 s」)挪进倒计时 span,与数字一起走 .sc-v(#455);
    // 中文的「秒」不挪(中文界面 .sc-v 不改样式)。三页同一写法
    let unit = "";
    if (typeof raw === "string") {
        const [pre, post = ""] = raw.split("{s}");
        unit = valueUnitPrefix(post);
        if (scaleUi.bodyPre) scaleUi.bodyPre.textContent = pre;
        if (scaleUi.bodyPost) {
            scaleUi.bodyPost.textContent = post.slice(unit.length);
        }
    }
    // 没有倒计时在跑时不换那个数字(确认框此刻是 hidden 的,写个 0 进去只会让
    // 下次打开前的静态兜底值变成 0),只跟着语言换单位。
    if (scaleUi.countdown) {
        const n =
            scaleLeft > 0
                ? String(scaleLeft)
                : scaleUi.countdown.textContent.replace(/\D+$/, "");
        scaleUi.countdown.textContent = n ? n + unit : "";
    }
}

async function previewScale(f) {
    // 档位只负责**请求窗口尺寸**(原生 setUiScale → setSize(1180F, 780F));页面倍率
    // 由 installShellFit 从视口反算,故这里不需要、也不许再自己写一次 zoom —— 写了
    // 就成了两个真源,宿主真去改窗口尺寸时两边立刻分家([SL-380])。
    // **嵌套预览**:倒计时还在跑时再选一档,回退目标必须仍是「进入本次预览**前**」的档位。
    // currentScale() 此刻读到的是上一次预览值(state 已回推),重新采样会把回退终点钉在
    // 中途那一档 —— 05 §1.2「取消/超时/关窗都回退」说的是回到用户改档前的样子。
    if (!scaleTimer) scalePrev = currentScale();
    const res = await call("setUiScale", f);
    if (res && res.ok === false) return; // §1.28 拒绝态:不在档位表 → badArg
    scaleLeft = 10;
    if (scaleUi.confirm) scaleUi.confirm.hidden = false;
    renderScaleConfirm();
    if (scaleTimer) clearInterval(scaleTimer);
    scaleTimer = setInterval(() => {
        scaleLeft -= 1;
        renderScaleConfirm();
        if (scaleLeft <= 0) revertScale(); // 超时回退,与「取消」同一路径
    }, 1000);
}

function revertScale() {
    stopScaleCountdown();
    call("setUiScale", scalePrev);
}

// 两处下拉的开合、键盘、超屏灰显、选中 → onPick(= previewScale)都在 scale-select.js 里。
if (scaleUi.keep) {
    scaleUi.keep.addEventListener("click", () => {
        stopScaleCountdown();
        call("commitUiScale");
    });
}
if (scaleUi.revert) scaleUi.revert.addEventListener("click", revertScale);
addEventListener("pagehide", stopScaleCountdown); // 关窗回退,不污染新实例

// [SL-208] **这里故意没有 Ctrl +/-/0 的键盘入口**,别照直觉补。
// 用户报「必须 Ctrl+- 手动档、重开还记不住」:他按的是 WebView2 自带的浏览器缩放,那层
// 缩放插件收不到也存不了。直觉修法是在这里挂 keydown + preventDefault 转调 previewScale,
// **但 Chromium 把 Ctrl 加减/0 划为浏览器保留加速键,页面 preventDefault 压不住它** ——
// 真接上去会变成「插件档位 + 浏览器缩放」两层叠乘,固定设计盒直接溢出,比不接更糟。
// 正确修法是在 WebView2 控制器上关掉 IsZoomControlEnabled / AreBrowserAcceleratorKeysEnabled,
// 而 JUCE 的 WinWebView2 选项(withUserDataFolder / withDLLLocation / withStatusBarDisabled /
// withBuiltInErrorPageDisabled / withBackgroundColour)没有暴露这两个开关 —— 需要动 JUCE 侧
// 或拿原生控制器,已另开卡跟进。在那之前档位入口只有页脚下拉与设置页下拉:两者都走
// previewScale → 10 秒防呆 →「保持」落盘,记忆链路本身是通的(host 用例 SL-208 已钉住)。

// ============================================================================
// Header 版本区(契约 §1.9/§1.10/§1.11;05 §2.1 ③)
// ============================================================================
const verUi = {
    box: $("header-version"),
    chips: [$("header-version-chip-1"), $("header-version-chip-2")],
    rename: $("header-version-rename"),
    renameChip0: $("header-version-rename-chip0"),
    renameInput: $("header-version-rename-input"),
    renameCount: $("header-version-rename-count"),
    copyBtn: $("header-version-copy"),
    copyConfirm: $("header-version-copy-confirm"),
    copyOk: $("header-version-copy-ok"),
    copyCancel: $("header-version-copy-cancel"),
    armedConfirm: $("header-version-armed-confirm"),
    armedOk: $("header-version-armed-ok"),
    armedCancel: $("header-version-armed-cancel"),
};
let renamingVersion = 0;
let armedPendingVersion = 0;

function versionName(v) {
    const arr = viewStore().state.versions || [];
    const entry = arr[v - 1];
    return entry && entry.name ? entry.name : "V" + v;
}

/**
 * 契约 §1.9 拒绝态:PRINT 态 C++ 硬拒绝 → `{rejected:"printing"}`。
 * 能走到这里的只有「UI 以为不是 PRINT、引擎说是」的不同步场景(UI 半边的 disabled 在
 * §5.6 里是**双保险的另一半**,不是唯一防线)——此时把拒绝记进 store 并由 renderHeader
 * 统一渲染(chip 整组 disabled + tooltip),而不是就地 setAttribute 被下一拍抹掉。
 */
function noteRejectedPrinting() {
    store.session.rejectedPrintingUntil = Date.now() + REJECT_HINT_MS;
    setTimeout(requestRender, REJECT_HINT_MS + 50);
}

/**
 * [SL-460][SL-469] 撤销 / 重做 / 切版本**之前**把全页在飞的本地编辑收干净 —— 唯一入口。
 *
 * 两类在飞编辑,处置不同(每个模块的 flushPending() 各自按这条规矩做):
 *   · **防抖在飞**(用户已停手、提交还没到点):**当场冲刷**,并等它回来。
 *     曲线滚轮 / Q 滑杆 140ms、Tab2 音量卡箍方向键 / pan 旋钮滚轮与方向键 300ms
 *     (音量卡箍不接滚轮,[J117] SL-537)。
 *     此刻 undo / setVersionActive 都还没发 ⇒ 这一发落到它本来的那一版上,并先于
 *     undo 入栈。不冲刷的两种坏结局:丢弃(撤销撤多了 / 切版本后微调静默消失)与
 *     不处理(防抖晚于 undo 落地 ⇒ 撤错了别的、且作为新事务清空 redo 栈)。
 *   · **指针仍按着**(拖动中):编辑没有完成,**中止**(SL-450 ① 的既定语义 ——
 *     松手那一记不许把陈旧抄本写回去,也不许写进切换后的版本)。
 *     曲线拖点、Tab2 pan/vol 旋钮与卡箍拖动、Tab3 段检查器 PAN 旋钮 / VOL 滑杆。
 * ⚠ 新增任何「防抖提交」或「松手才发」的写面,都要在这里接上它的 flushPending(),
 * 否则它会重新长出 SL-469 / SL-460 那两种症状。
 */
function settlePendingEdits() {
    return Promise.all([
        curveEditor.flushPending(),
        tabTracks.flushPending(),
        tabWave.flushPending(),
        // [SL-536] Tab1 的 WIDTH / MS BALANCE 滑轨自本卡起入栈:按住拖动中按 Ctrl+Z ⇒ 中止
        // (回到抓握值并收束 gesture),与上面「指针仍按着 ⇒ 中止」同一条规矩。
        tabMaster.flushPending(),
    ]);
}

async function switchVersion(v) {
    // [SL-450 复审轮 1] **发出切换之前**先收掉在飞的曲线编辑。
    //
    // 为什么必须在**发之前**、不能只靠 curve-editor 的 render() 闸兜着:
    // 引擎收到 setVersionActive 是**同步**切的,而 `scvb.state` 回声**异步**到。
    // 这一窗口里 UI 的 `version_active` 还是旧值 —— 一份挂着 140ms 防抖的待提交抄本
    // 若在窗口内到点开火,UI 侧任何基于自己那个版本号的判据都比不出来它已过期
    // (实测过:滚轮 / Q 滑杆两条路各把 V1 的值写进过 V2)。[SL-451] 起提交带版本号,引擎会拒掉
    // 它(`staleVersion`)、不再写错版本 —— 但用户那一下也就丢了,所以仍要在发之前先落地。
    // 在源头掐掉,这一路(用户点 chip,最常见)就根本不存在那个窗口。
    // ⚠ 远端推来的切换掐不到源头 —— 那一路由 curve-editor 的 render() 闸在回声
    // 到达的那一刻兜;回声未到的那一档由引擎拒掉,见 curve-editor.js 里 commit() 的注释。
    //
    // [SL-460] 此处原先是 abortEdit():在飞的 140ms 防抖提交被**直接丢弃**(当时取的
    // 安全侧,冲刷方案「留作后续」)。现在走 settlePendingEdits():引擎此刻仍停在旧版本,
    // 那一发**按旧版本冲刷落地**后再发切换 —— 用户的微调落在它本来的那一版上。
    // 代价是 switchVersion 多等一次上行往返。
    await settlePendingEdits();
    const res = await call("setVersionActive", v);
    if (res && res.rejected === "printing") noteRejectedPrinting();
    requestRender();
}

verUi.chips.forEach((chip, i) => {
    if (!chip) return;
    const v = i + 1;
    chip.addEventListener("click", () => {
        if (chip.getAttribute("data-disabled") === "1") return;
        if (v === (store.state.global || {}).version_active) return;
        const phase = outputPhase(store.state, store.playhead);
        if (phase === "print") return; // 05 §2.1 ③:PRINT 不再弹确认,直接不可切
        if (phase === "armed") {
            // ARMED 轻确认(词条 master.versionArmedConfirm)
            armedPendingVersion = v;
            if (verUi.armedConfirm) verUi.armedConfirm.hidden = false;
            return;
        }
        switchVersion(v); // FOLLOW:直接切
    });
    // 双击 chip 就地重命名(行内 input,≤16 字符,Enter 提交,空值回落默认 "V{n}")
    chip.addEventListener("dblclick", () => {
        if (chip.getAttribute("data-disabled") === "1") return;
        // [SL-499] 只读观察态不进改名(native `setVersionName` 另有硬拒绝;不挡的话
        // 用户能打完一串名字、失焦后无声弹回)。chip 本身不置灰 —— 切版本不归本卡管。
        if (isReadOnly(viewStore())) return;
        renamingVersion = v;
        if (verUi.box) verUi.box.setAttribute("data-mode", "rename");
        if (verUi.renameChip0) verUi.renameChip0.textContent = "V" + v;
        if (verUi.renameInput) {
            verUi.renameInput.value = versionName(v);
            verUi.renameInput.focus();
            verUi.renameInput.select();
        }
        updateRenameCount();
    });
});

function updateRenameCount() {
    if (!verUi.renameCount || !verUi.renameInput) return;
    // 码点计数(与 §1.10 C++ 截断口径一致;.length 是 UTF-16 码元,增补平面字符会虚高)
    verUi.renameCount.textContent =
        Array.from(verUi.renameInput.value).length + "/16";
}

function endRename(commit) {
    const v = renamingVersion;
    renamingVersion = 0;
    if (verUi.box) verUi.box.setAttribute("data-mode", "normal");
    if (!commit || !v) return;
    const raw = verUi.renameInput ? verUi.renameInput.value : "";
    // 契约 §1.10:≤16 由 C++ 截断、空串/纯空白回落默认 "V{v}";返回回显实际落盘名。
    call("setVersionName", v, raw).then((res) => {
        // [rc-misc g] 改名入栈的证据只有回执(§2.8 不为改名发段表事件),判据见 historyAfterRename。
        store.session.history = historyAfterRename(store.session.history, res);
        if (res && typeof res.name === "string") {
            const versions = (store.state.versions || []).slice();
            if (versions[v - 1]) {
                versions[v - 1] = { ...versions[v - 1], name: res.name };
                store.state = { ...store.state, versions };
            }
        }
        requestRender();
    });
}

if (verUi.renameInput) {
    verUi.renameInput.addEventListener("input", updateRenameCount);
    verUi.renameInput.addEventListener("blur", () => endRename(true));
    verUi.renameInput.addEventListener("keydown", (e) => {
        if (e.key === "Enter") {
            e.preventDefault();
            verUi.renameInput.blur();
        } else if (e.key === "Escape") {
            e.preventDefault();
            endRename(false);
        }
    });
}

if (verUi.armedOk) {
    verUi.armedOk.addEventListener("click", () => {
        const v = armedPendingVersion;
        armedPendingVersion = 0;
        if (verUi.armedConfirm) verUi.armedConfirm.hidden = true;
        if (v) switchVersion(v);
    });
}
if (verUi.armedCancel) {
    verUi.armedCancel.addEventListener("click", () => {
        armedPendingVersion = 0;
        if (verUi.armedConfirm) verUi.armedConfirm.hidden = true;
    });
}

if (verUi.copyBtn) {
    verUi.copyBtn.addEventListener("click", () => {
        // 05 §2.1 ③:PRINT 态按钮 disabled + tooltip「打印中不可复制版本」(渲染在 renderHeader)。
        if (verUi.copyBtn.getAttribute("data-disabled") === "1") return;
        if (verUi.copyConfirm) verUi.copyConfirm.hidden = false;
        requestRender();
    });
}
if (verUi.copyCancel) {
    verUi.copyCancel.addEventListener("click", () => {
        if (verUi.copyConfirm) verUi.copyConfirm.hidden = true;
    });
}
if (verUi.copyOk) {
    verUi.copyOk.addEventListener("click", async () => {
        if (verUi.copyConfirm) verUi.copyConfirm.hidden = true;
        const src = (store.state.global || {}).version_active || 1;
        const dst = src === 1 ? 2 : 1;
        // 契约 §1.11(入撤销栈,确认框末句已写「可撤销(Ctrl+Z)」);
        // PRINT 态 C++ 硬拒绝 {rejected:"printing"} —— 与 setVersionActive 同款渲染,不静默。
        const res = await call("copyVersion", src, dst);
        if (res && res.rejected === "printing") noteRejectedPrinting();
        requestRender();
    });
}

// ============================================================================
// 加载守卫(横幅⑦ + 输出开关小锁;契约 §1.34 / §2.1 print_guard)
// ============================================================================
const guardBtn = $("banner-printGuard-confirm");
if (guardBtn) {
    guardBtn.addEventListener("click", async () => {
        const res = await call("confirmPrintGuard"); // 幂等;确认后经 scvb.state.print_guard 回推
        // 05 §2.0 横幅⑦逐字:与 §2.1 输出开关的 OFF→ON 一次性确认**互斥**——守卫已确认
        // 即不再补弹。守卫本身就是「输出 ON 且后果已被告知」的确认,此后再 OFF→ON 不该
        // 又弹一遍 write 确认条,故在这里把本窗口「确认过」一并置真。
        // [J166] 全仓只有两处置它:这里与 Tab1 确认条的「知道了,开始」(tab-master.js),都在
        // §1.34 **成功回执之后**。`call()` 在桥抛错时回 null —— 那时守卫可能还挂着,记了就会让
        // 下一次关再开不带 requireConfirm、开了就写,所以 null 不算确认。
        if (res && res.ok !== false) store.session.writeConfirmSeen = true;
        requestRender();
    });
}

// ============================================================================
// 首启引导页(05 §2.0;契约 §1.32 setGuideSeen)
// ============================================================================
const guideUi = {
    overlay: $("guide-overlay"),
    rules: $("guide-overlay-rules"),
    missing: $("guide-overlay-rules-missing"),
    dontShow: $("guide-overlay-dontshow"),
    start: $("guide-overlay-start"),
};
const GUIDE_RULE_KEYS = Array.from(
    { length: 9 },
    (_, i) => "guide.rule" + (i + 1),
);

/**
 * 九条红字 = scripts/gen-hard-rules.mjs 从 docs/USER_GUIDE.zh-CN.md#硬约束 生成的产物
 * (05 §0.1/§5:任何位置禁止手抄)。生成器归 T39b,当前字典没有这九个 key ——
 * 此时**不留空**,改渲染醒目占位注记,免得引导页看起来像坏页(差异已记 deviations)。
 */
function renderGuideRules() {
    if (!guideUi.rules) return;
    const have = GUIDE_RULE_KEYS.filter((k) =>
        Object.prototype.hasOwnProperty.call(dictNow, k),
    );
    if (have.length === GUIDE_RULE_KEYS.length) {
        guideUi.rules.replaceChildren(
            ...GUIDE_RULE_KEYS.map((k) => {
                const li = document.createElement("li");
                li.setAttribute("data-t", k);
                setRuleText(li, dictNow[k]);
                return li;
            }),
        );
        if (guideUi.missing) guideUi.missing.hidden = true;
    } else {
        guideUi.rules.replaceChildren();
        if (guideUi.missing) guideUi.missing.hidden = false;
    }
}

if (guideUi.start) {
    guideUi.start.addEventListener("click", () => {
        store.session.guideClosed = true;
        // params-v0 [J50]:guide_seen = 首启引导页「已读标记」——正常关闭即已读,
        // 必须落**工程位**,否则重开工程引导页又弹(PR #52 bot 开放项 1)。
        // 「不再显示」勾选才加写全局位(契约 §1.32 alsoGlobal;跨工程承诺)。
        const alsoGlobal = !!(guideUi.dontShow && guideUi.dontShow.checked);
        call("setGuideSeen", true, alsoGlobal);
        if (guideUi.overlay) guideUi.overlay.hidden = true;
        // J62:开始使用 → 询问步衔接(ui.tour_seen=false 且全局默认未置位时弹小卡)。
        if (
            tourAskUi.overlay &&
            shouldShowTourAsk(store.state, store.snapshot)
        ) {
            tourAskUi.overlay.hidden = false;
        }
    });
}

// ============================================================================
// tour 询问步(J62:红字页「开始使用」→ 询问步 → tour;契约 §1.33 setTourSeen)
// ============================================================================
const tourAskUi = {
    overlay: $("tour-ask"),
    start: $("tour-ask-start"),
    later: $("tour-ask-later"),
};

if (tourAskUi.start) {
    tourAskUi.start.addEventListener("click", () => {
        store.session.tourAnswered = true;
        if (tourAskUi.overlay) tourAskUi.overlay.hidden = true;
        if (tour) tour.start();
    });
}
if (tourAskUi.later) {
    tourAskUi.later.addEventListener("click", () => {
        // 暂不 = 婉拒 tour,同样置位(§2.6:完成与暂不都 setTourSeen(true, true))。
        store.session.tourAnswered = true;
        call("setTourSeen", true, true);
        if (tourAskUi.overlay) tourAskUi.overlay.hidden = true;
    });
}

// ============================================================================
// 撤销 / 重做(05 §1.3;契约 §1.25/§1.26)—— 键盘 + [D1] header 两钮
// ----------------------------------------------------------------------------
// 两条入口打**同一个** runHistory():键盘那条的行为逐字不变(同样的拦截判据、
// 同样的 preventDefault、同样的桥函数),只是把回执接住,好让两钮的置灰跟着走 ——
// 否则一路 Ctrl+Z 按到栈空,按钮还亮着,而按钮亮不亮本就该是同一个栈的同一件事。
// ============================================================================
const historyUi = { undo: $("header-undo"), redo: $("header-redo") };

/** 调 §1.25/§1.26 并把 `{ok:bool}` 回执喂给可用性 reducer。 */
async function runHistory(kind) {
    // 只读观察态下不发(契约 §1.x 拒绝态列「只读观察态下全 UI 写控件 disabled」)。
    // 判据放在这里而不是各入口:点击那条已被 `data-disabled` 拦住(renderHeader 里
    // 按 `!roNow` 写),但 Ctrl/Cmd+Z 那条根本不看按钮属性 —— 键盘能干成鼠标干不成的
    // 写操作。两个入口共用的这一层是唯一堵得住的地方。
    if (isReadOnly(store)) return;
    // [SL-450] 发 undo/redo **之前**先收掉在飞的本地编辑(规矩见 settlePendingEdits):
    // 拖动中 ⇒ 中止(否则那记松手把刚撤掉的那一笔整表写回去,撤销当场被抹掉);
    // [SL-460][SL-469] 防抖在飞 ⇒ 冲刷并等它落地,undo 才撤得到用户刚做的这一下。
    // ⚠ 只能堵在 web 侧:C++ 不知道有人正按着鼠标、也不知道 UI 里还挂着定时器。
    // 放在只读闸**之后**(只读态不发 undo)、`await call(kind)` **之前**(必须先于撤销落地)。
    await settlePendingEdits();
    const res = await call(kind);
    // call() 在「桥没接上 / 调用抛错」时回 null —— 那是**没有证据**,不是栈空,
    // 保持原样(置灰会把一次通信故障变成一个永久灰掉的按钮)。
    if (!res || typeof res.ok !== "boolean") return;
    store.session.history = historyAfterCall(
        store.session.history,
        kind,
        res.ok,
    );
    requestRender();
}

for (const kind of ["undo", "redo"]) {
    const btn = historyUi[kind];
    if (!btn) continue;
    btn.addEventListener("click", () => {
        // 置灰只写 data-disabled(sc-btn 族的置灰是 opacity + cursor,不吃事件),
        // 拦截照 header 版本 chip / 复制钮的先例做在这里。
        if (btn.getAttribute("data-disabled") === "1") return;
        runHistory(kind);
    });
}

document.addEventListener(
    "keydown",
    (e) => {
        if (!(e.ctrlKey || e.metaKey) || e.key.toLowerCase() !== "z") return;
        // 焦点在**可编辑文本**控件上时不拦截(05 §1.3)——那里的 Ctrl+Z 该撤销的是
        // 正在打的字,不是插件的上一笔编辑。
        //
        // [SL-450] 这道闸原先写作 `a.tagName === "INPUT" || "TEXTAREA" ||
        // a.isContentEditable`。**只看 tagName 太宽**:`<input type="range">`(曲线
        // 工具条的 Q 滑杆)与 `<input type="checkbox">`(自动停 / 导览「不再显示」)
        // 也是 INPUT ⇒ 焦点停在滑杆或勾选框上按 Ctrl+Z 会直接漏给**宿主撤销栈**,
        // 到不了插件。滑杆与勾选框上没有任何「文本撤销」可言,豁免它们纯属误伤。
        // 改走 context-menu.js 的既有白名单(本仓前一次解同一道题,[SL-207]):
        // 它按 `closest()` 匹配文本族选择器,顺带补上两件 tagName 版做不到的事 ——
        // 缺省无 type 的 `<input>` 算文本、`contenteditable="false"` **不**豁免。
        // ⚠ 用 `isEditableTextTarget`(不含 `select`)而不是 `isEditableTarget`
        // (含 `select`):下拉没有文本撤销语义,右键那一侧放行它是为了给宿主系统菜单
        // —— 两处用途正当不同,故白名单拆成两份、文本族仍只有一个真源。
        const a = document.activeElement;
        if (isEditableTextTarget(a)) return;
        e.preventDefault(); // 防止冒泡到宿主撤销栈
        runHistory(e.shiftKey ? "redo" : "undo");
    },
    true,
);

// ============================================================================
// 渲染:外壳(header / 横幅 / footer / 引导页)+ 当前激活 tab
// ----------------------------------------------------------------------------
// T33 性能批(t32/deviations §N「渲染性能批」)。改造前:每一次事件到达 / 每一次
// 本地态改变都**同步**跑一遍整页 —— 30Hz 的 §2.6 playhead、25Hz 的 §2.2 params、
// 拖动期按显示帧率触发的 onLocalChange 全都各跑一遍 header+横幅+footer+缩放+引导页
// +Tab1+Tab2 十五行+Tab3 十五泳道。改造后两条:
//   ① **rAF 合帧**:一律走 requestRender(),同一帧内 N 次请求只在下一帧跑一次
//      render()(事件风暴 → 每帧至多一次整页);
//   ② **按需**:四个面板同在 DOM,只有当前激活的那个逐帧重投影;切 tab 由
//      activateTab() 补一次 render。三个 tab 的 render 都是「store+本地态 → DOM」
//      的幂等纯投影,晚一帧投影与提前投影的结果逐字相同。
// 更细一档(拖动期只更新受影响的那一行,不跑整页)在 tab-tracks.js 的
// requestRowRender() —— 那条路径连整页 render 都不排。
// ============================================================================
/**
 * 重采集布防期的「输出开关被打开过」粘滞位(B-04)。
 *
 * **边沿判定必须逐 §2.1 事件做**,不能寄生在 render() 里:render 本波改成 rAF
 * 合帧,只跑每帧最后一次的 store 快照 —— 同一帧内 `output_enabled` ON→OFF 的成对
 * patch(契约 §0.4「值未变不发」不排除一帧两拍)会让 ON 那一拍不被观测到,footer
 * 琥珀警告就此漏挂(对抗校验 minor)。撤防(armed=false)复位。
 */
function trackRecapOutput() {
    const s = store.state || {};
    if (!(s.recapture && s.recapture.armed)) {
        store.session.recapOutputOpened = false;
    } else if ((s.global || {}).output_enabled) {
        store.session.recapOutputOpened = true;
    }
}

/**
 * [J125] toast③:「布防 → 撤防」那一跳逐 §2.1 事件判(理由同上面 B-04:render 是合帧的,
 * 同一帧里 armed 先落后起就看不见那一跳)。新到的一条与还开着的那条**合并**,不顶掉。
 */
function trackRecapDone() {
    const r = recapOnState(store.session.recapTracker, store.state);
    store.session.recapTracker = r.tracker;
    if (r.done) {
        store.session.recapDone = mergeRecapDone(
            store.session.recapDone,
            r.done,
        );
    }
}

/**
 * [J150] 宿主专属提示的打印边沿记账 —— 与上面 trackRecapOutput 同一条理由逐事件做。
 * PRINT 相位由两路事件共同决定(§2.1 的输出开关 / 加载守卫 + §2.6 的播放 / 在区间内),
 * 所以 scvb.state 与 scvb.playhead 两处各调一次,缺哪一处都会漏掉那一路带来的边沿。
 * 判据与三格语义见 host-hints.js。
 * 只写**真** store:导览期渲染的是 demo store,它的宿主是 "other",三条提示本来就不出。
 */
function trackHostHintEdges() {
    trackPrintEdges(
        store.session,
        outputPhase(store.state, store.playhead) === "print",
    );
}

/** 整页重渲染**请求**(rAF 合帧;高频路径一律走它,不要直呼 render())。 */
function requestRender() {
    if (renderQueued) return;
    renderQueued = true;
    const run = () => {
        renderQueued = false;
        render();
    };
    if (typeof requestAnimationFrame === "function") requestAnimationFrame(run);
    else run();
}

function render() {
    if (!tabsReady) return;
    renderHeader();
    renderBanners();
    renderFooter();
    renderScale();
    renderGuide();
    renderLangStart();
    syncTourAsk();
    // 只投影当前激活 tab(T33 渲染性能批):四面板同在 DOM,但每个 tab 的
    // render 都是「store + 本地态 → DOM」的幂等纯投影,切回来时 activateTab
    // 会补一次 requestRender(),晚一帧与提前一帧结果逐字相同。
    // 合并 T34/T35 后:曲线编辑器属 Tab1、设置页属 Tab4,各自归位。
    switch (content.getAttribute("data-tab")) {
        case "master":
            tabMaster.render();
            curveEditor.render();
            return undefined;
        case "tracks":
            return tabTracks.render();
        case "wave":
            // T41:Tab3 有两个视图。建议表开着时泳道整块被 CSS 藏起来了,
            // 再去投影它只是白跑一遍(它自己的脏位也会被清掉)。
            return tabSuggest.isOpen() ? tabSuggest.render() : tabWave.render();
        case "settings":
            return tabSettings.render();
        default:
            return undefined;
    }
}

/**
 * 只读观察态判据(契约 §1.x 拒绝态列「只读观察态下全 UI 写控件 disabled」)。
 * 单独成函数是因为它有**两个**消费点且渲染顺序不同:renderBanners 里算完写
 * `vs.readOnly` 供其后的各 tab 用,而 renderHeader 排在 renderBanners **之前**,
 * 读那个字段会晚一帧 —— header 两钮宁可当帧算一遍。
 */
function isReadOnly(vs) {
    return (
        !!vs.errors.get("secondOutput") ||
        !!(vs.conn && vs.conn.outputReadOnly === true)
    );
}

function renderHeader() {
    const s = viewStore().state;
    const g = s.global || {};
    const phase = outputPhase(s, viewStore().playhead);

    // [D1] 撤销/重做两钮:可用 = 回执驱动的本地位 ∧ 非只读观察态。
    // tour demo 期间 viewStore() 换成 demo 仓(它的 session 里没有 history)—— 回落
    // 起手值即可,demo 是纯展示层,不会有真回执。
    const hist = viewStore().session.history || HISTORY_AVAIL_INIT;
    const roNow = isReadOnly(viewStore());
    for (const kind of ["undo", "redo"]) {
        const btn = historyUi[kind];
        if (!btn) continue;
        const on = hist[kind] && !roNow;
        btn.setAttribute("data-disabled", on ? "0" : "1");
        btn.setAttribute("aria-disabled", String(!on));
        // tooltip 只解释「栈空」这一种灰:只读观察态已有横幅②整屏说明,
        // 每个控件再挂一遍同一句话是噪音。
        setTitle(
            btn,
            !on && !roNow
                ? dictNow[
                      kind === "undo" ? "header.undoEmpty" : "header.redoEmpty"
                  ]
                : "",
        );
    }

    // 连接摘要 pill:N/15 只统计 slotState=2 ∧ heartbeatFresh(契约 §2.3,J01)
    const n = connectedCount(viewStore().conn);
    const pill = $("header-conn-pill");
    const count = $("header-conn-count");
    if (count) count.textContent = n + "/" + CHANNEL_COUNT;
    if (pill) {
        // [rc-misc h] 模型见 tab-master.js 的 connPillModel(05 §2.0 第 1 行「· 采集中」后缀)。
        const pm = connPillModel(n, viewStore().state, viewStore().playhead);
        pill.setAttribute("data-tone", pm.tone);
        pill.setAttribute("data-pulse", pm.pulse ? "1" : "0");
        const label = pill.querySelector("[data-t]");
        if (label) fillKeyed(label, pm.key, {});
        const capSuffix = $("header-conn-capturing");
        if (capSuffix) capSuffix.hidden = !pm.capturing;
    }

    // 独立「组 {X}」badge(J71③)
    const letter = $("header-group-badge-letter");
    if (letter) letter.textContent = GROUP_IDS[(s.group_id || 1) - 1];

    // 版本 chip 五态:data-active / data-empty / data-disabled(+ 外层 data-mode="rename")
    // disabled 的两个来源:①UI 自己判定的 PRINT 态(05 §2.1 ③);②C++ 回的
    // `{rejected:"printing"}`(§5.6 双保险的另一半,UI 与引擎不同步时才命中)。
    const active = g.version_active || 1;
    const rejected = Date.now() < viewStore().session.rejectedPrintingUntil;
    const printLocked = phase === "print" || rejected;
    // [SL-490] 分析在途也不许切版本:引擎侧真切版本会**取消**这一趟(结果整份丢弃),
    // 这里在源头挡住,用户不会一点 chip 就丢掉进行中的分析。tooltip 复用「分析中…」。
    // 挡 chip 与 ARMED 确认框的「继续」([SL-526],见下);「复制到…」不在本卡范围。双击改名读的也是 data-disabled,
    // 所以分析中同样不能改名 —— 已知副作用,分析结束即恢复。
    const analysisBusy = !!(s.analysis_run && s.analysis_run.running);
    const switchLocked = printLocked || analysisBusy;
    // [SL-526] ARMED 轻确认框是 chip 之外的**第二个发起点**(「继续」直调 switchVersion),
    // 非模态 —— 弹出后用户可以去 master 页起分析、回来再点「继续」。闸只写在 chip 上的话,
    // 这一路照样切版本、引擎当场取消刚起的分析。锁住期间把框收起并清掉待切版本:
    // 用户看到的是框消失 + chip 置灰 + tooltip 说明原因,而不是一个点了没反应的「继续」。
    // 解锁后不自动弹回 —— 要切再点一次 chip。
    if (switchLocked && verUi.armedConfirm && !verUi.armedConfirm.hidden) {
        verUi.armedConfirm.hidden = true;
        armedPendingVersion = 0;
    }
    verUi.chips.forEach((chip, i) => {
        if (!chip) return;
        const v = i + 1;
        const entry = (s.versions || [])[i] || {};
        chip.setAttribute("data-active", v === active ? "1" : "0");
        chip.setAttribute("aria-pressed", String(v === active));
        chip.setAttribute("data-empty", entry.empty ? "1" : "0");
        chip.setAttribute("data-disabled", switchLocked ? "1" : "0");
        chip.setAttribute("aria-disabled", String(switchLocked));
        // 05 §2.1 ③ 逐字要求 disabled **+ tooltip**(title 不走 applyI18n,每次渲染重写)
        // PRINT 优先:两者同时成立时,「打印中」才是用户更需要知道的那一条。
        setTitle(
            chip,
            printLocked
                ? dictNow["master.printLock.version"]
                : analysisBusy
                  ? dictNow["master.analyzing"]
                  : "",
        );
        // 名字是 state 里的用户串,只能进 textContent(不拼 HTML)
        chip.childNodes[0].nodeValue = versionName(v);
    });
    // 「复制到…」同款:05 §2.1 ③「PRINT 态按钮 disabled + tooltip『打印中不可复制版本』」
    // [SL-499] 只读观察态同样 disabled(tooltip 不另写:横幅② 已整屏说明只读)。
    if (verUi.copyBtn) {
        const copyLocked = printLocked || roNow;
        verUi.copyBtn.setAttribute("data-disabled", copyLocked ? "1" : "0");
        verUi.copyBtn.setAttribute("aria-disabled", String(copyLocked));
        setTitle(
            verUi.copyBtn,
            printLocked ? dictNow["master.printLock.copy"] : "",
        );
    }
    if (verUi.box && renamingVersion === 0) {
        verUi.box.setAttribute("data-mode", "normal");
    }
    // 复制确认框正文的 {name} = 目标版本名(契约 §1.11:不复制 name,故显示目标现名)
    if (verUi.copyConfirm && !verUi.copyConfirm.hidden) {
        const dst = active === 1 ? 2 : 1;
        fill(
            verUi.copyConfirm.querySelector("[data-t]"),
            "master.copyConfirmWarn",
            {
                name: versionName(dst),
            },
        );
    }
}

/**
 * 横幅落点逐字照契约 §5.1「UI 落点」列。
 * 降级纪律(§5.1):①未知 code 不静默 —— 原样入 Tab4 诊断区;
 * ②持续性条件(①-⑥)不可手动关闭,`active:false` 才撤下(所以显隐一律从 store.errors 算)。
 *
 * [SL-373] ⑧⑨⑩ 三条**建议类**横幅带一枚 ✕(见 showDismissible)。这不与上面第 ② 条
 * 冲突,判据是**契约那句话点的是哪几条**:§5.1 写的是「持续性条件(横幅①-⑥)」——
 * 那是**本页的横幅编号**,不是错误码表的行号。①-⑥ 里 ②-⑥ 各对应错误码表一行
 * (secondOutput / srMismatch / newerState / sidecarMissing / noTimeline),
 * 而 ① 路由失准**不是 code**,它由 `scvb.conn` 的 misalignCount 派生(见 ① 自己那段注)——
 * 契约那句话按本页编号把它一并收进「持续性条件」,所以它同样不给 ✕。
 * [复审第 1 轮] 上一版把这一段写成「①-⑥ 正好是错误码表里有 UI 落点的那几个」,那是**错的**:
 * ① 不在表里。结论(①-⑥ 一条都不加 ✕)没变,但归因错了会误导后人判断「哪条能加 ✕」。
 * ⑦⑧⑨⑩ 则连本页那句话的编号范围都不在:⑦ 读 §2.1 `print_guard`、⑧ 读 §2.8
 * `segments.channels[].stale`、⑨⑩ 读 §2.1 的两个布尔位 —— 四条都不是 `scvb.error` 的
 * code,`active:false` 这条撤下机制对它们根本不适用。
 * ⑦ 同样不给 ✕:它自带一枚「继续写入自动化」的动作钮(§1.34),关掉横幅等于把一个
 * **待办**藏起来;⑧⑨⑩ 是纯提示,关掉只少一句话。
 * [SL-218] ⑪ `stateNotFullyRestored` 是 `scvb.error` 的 code,与 ②-⑥ 同一类:契约 §5.1
 * 降级纪律② 已把它写进「持续性条件」(横幅①-⑥、⑪),不给 ✕,收到 `active:false` 才撤下
 * (三个撤下时机见契约 §5.1 该行)。
 * [J150] ⑫⑬⑭ 宿主专属提示同属建议类(读 §1.1 快照 `host` + §2.1 / §2.6 派生的打印相位,
 * 都不是 `scvb.error` 的 code),与 ⑧⑨⑩ 一样带 ✕。
 */
function renderBanners() {
    const vs = viewStore();
    const s = vs.state;
    const err = vs.errors;
    const groupLetter = GROUP_IDS[(s.group_id || 1) - 1];

    // ① 路由失准(数据源 scvb.conn 的 misalignCount,非 error code)
    const mis = misalignedTracks(vs.conn);
    show($("banner-misaligned"), mis > 0);
    fill($("banner-misaligned-text"), "banner.misaligned", { m: mis }, ["m"]);

    // ② 组内只读观察 → 全 UI 写控件 disabled
    const second = err.get("secondOutput");
    const readOnly = isReadOnly(vs);
    vs.readOnly = readOnly;
    show($("banner-secondOutput"), readOnly);
    if (readOnly) {
        const gid =
            second && second.detail ? second.detail.groupId : s.group_id;
        fill(
            $("banner-secondOutput").querySelector("[data-t]"),
            "banner.secondOutput",
            { X: GROUP_IDS[(gid || 1) - 1] || groupLetter },
        );
    }

    // ③ 采样率不一致(轨级,detail = {inputSr, outputSr})
    const sr = err.get("srMismatch");
    show($("banner-srMismatch"), !!sr);
    if (sr)
        fill($("banner-srMismatch-text"), "banner.srMismatch", { n: sr.ch }, [
            "n",
        ]);

    // ④ 工程 state chunk 的 abi 高于本机 → 拒载
    const newer = err.get("newerState");
    show($("banner-versionMismatch"), !!newer);
    if (newer) {
        fill(
            $("banner-versionMismatch").querySelector("[data-t]"),
            "banner.versionMismatch",
            {
                a: (newer.detail || {}).localAbi,
                b: (newer.detail || {}).projectAbi,
            },
            ["a", "b"],
        );
    }

    // ⑤ 采集数据缺失/过期  ⑥ 宿主未提供时间线(后者同时 disable 输出开关,采集开关只挡「打开」[SL-509])
    //
    // [SL-415] **⑤ 的 `show()` 已摘掉** —— 用户 2026-09-14 裁定「sidecar 不上了」(B23/B25),
    // 统筹按最小改动落:**只收 UI,不删代码**。此处原为
    //     show($("banner-sidecarMissing"), err.has("sidecarMissing"));
    // 现在横幅在 `index.html` 里恒挂 `hidden`,这里不再把它翻上来 —— 所以
    // `scvb.error{code:"sidecarMissing"}` 到达也**不产生布局盒**(页面级判据:
    // `smoke-ui-layout-page.mjs` G 节)。
    // ⚠ **只摘了这一句,没有摘别的**:`sidecarMissing` 仍在下面 `KNOWN_CODES` 里(它仍是
    // §5.1 错误码之一),store.errors 也照旧收下它 —— 只是本版没有渲染出口。
    // **按事实读,别照本卡第 1 推那句旧话读**:统筹 2026-09-15 grep 更正 —— 这条 code 在
    // `src/` 里**没有任何生产者**(只有 `SidecarStore.h` 一条待接线注释),也就是说
    // **横幅⑤ 在本次之前也从来没有亮过**,不是「本来会提示、被我们收掉了」。将来谁在 `src/`
    // 里发出它,必须连同上面那行一起接回来(`smoke-tab4-settings.mjs` 的
    // 「`src/` 非注释命中数 == 0」那一格届时会红,那是设计好的)。
    // 契约面口径见 `docs/contract-changes/20260915-sl415-sidecar-ui-hidden.md` 与
    // `docs/SCVB_CONTRACT.md` §5.1 的 UI 落点列 / 降级纪律①。
    vs.noTimeline = err.has("noTimeline");
    show($("banner-noTimeline"), vs.noTimeline);

    // ⑪ [SL-218] 上次载入工程时段表没能恢复(§5.1 `stateNotFullyRestored`)。只提示,不挡任何控件:
    // 段表被保留、原始字节原样写回([SL-524][J122]),用户照常可以编辑或重新分析。
    // detail 的 missing / rejected 两张 fourcc 表不上屏(给诊断用),横幅只说那一句话。
    show($("banner-stateNotRestored"), err.has("stateNotFullyRestored"));

    // ⑦ 加载守卫(数据源 scvb.state.print_guard,不是 error code)
    // [J166] 只认「随工程恢复」那一种来由:首次开输出的守卫(reason === "firstEnable")由 Tab1 的
    // write 确认条承载,这里再亮一条「(随工程恢复)」就是两处说两套话,而且说错了来由。
    show($("banner-printGuard"), restoreGuardPending(s));

    // ⑧ 上游改动 → 采集数据过期(04 §4.5 fingerprint watchdog;数据源 = §2.8
    //    segments.channels[].stale,不是 error code)。只提示,不 disable 任何控件。
    const staleTracks = staleTrackCount(vs.segments);
    // [SL-373] 签名带上轨数:三条过期时关掉它、之后变成五条 ⇒ 这是**另一句话**,要再出来。
    showDismissible(
        "banner-staleCapture",
        staleTracks > 0,
        String(staleTracks),
    );
    if (staleTracks > 0)
        fill(
            $("banner-staleCapture-text"),
            "banner.staleCapture",
            { m: staleTracks },
            ["m"],
        );

    // ⑨ [SL-239] 采集开着 ⇒ 上面那条提示整条是哑的,而用户完全看不出来。
    //
    // 04 §4.5 的比对**只在采集 OFF 期间发生**(FeatRing::accumulateFp 末尾那道上报闸里的 capturing 条件
    //  —— 这一秒的特征正被写成新基线,拿它跟自己比毫无意义)。这本身不是缺陷;缺陷是
    // 它不可见:v5.6.2 实测里用户按终验清单做「改狠上游 EQ → 应出 ⚠」,采集还开着,
    // 于是既没有 ⚠、也没有任何线索说明为什么(SL-239 定谳)。更糟的是机会**一次性消耗** ——
    // 那一遍带采集的重播已经把基线刷成改后素材,事后再关采集也换不回那条 ⚠
    // (`HOST SL-239:采集 ON 期间提示是哑的,且机会一次性消耗` 把这两件事都钉住了)。
    //
    // 四个判据缺一不可,后三个都是**为了不说反话**(#158 三个 bot 各自独立揪出后两条):
    //
    //   · `capture_enabled` —— 比对被暂停的充要条件;
    //   · **已经有段表** —— 光看 capture_enabled 会在用户**第一遍采集**期间就把横幅摆出来,
    //     而那时他正按流程采集,「提示暂停」对他没有意义;
    //   · **没有任何 stale 轨** —— ⑨ 的职责只是解释「为什么没有 ⚠」。⚠ 已经在了就不需要它,
    //     而且此时两条会当场打架:⑧ 说「上游已不一致,建议重新采集」,⑨ 说「先关掉采集」。
    //     这个组合**真机可达**,不是理论情形:`stale` 是**闩住**的(撤销它的唯一路径是
    //     `FingerprintWatch::resetChannel` —— 拉到新特征 / 打洞 / 换组),`setCaptureEnabled`
    //     只写布尔位、不碰它。于是「看到 ⚠ → 打开采集准备重采 → 还没按播放」这一拍,
    //     stale 仍为真而采集已 ON。初版把这个组合从 mock 里排除掉了,等于把缝糊在了预览世界里;
    //   · **不在重采集布防期** —— `recaptureArm` 会在采集原为 false 时**替用户打开**采集
    //     (SCVB_CONTRACT §1.23 [J87] 裁定①)。此刻他正应当保持采集开着把那段播完,
    //     而 ⑨ 会叫他「先关掉采集」——**指令方向正好相反**;照做还会被记成「用户接管」
    //     (§1.23 裁定③),连撤防恢复原值都一并作废。
    //
    // **只读态(第二个 Output)不特殊处理**,有意的:那边关不了采集,但「为什么没有 ⚠」
    // 这个解释对他同样成立,而且坐在 DAW 前的往往就是他。把一条正确的解释藏起来,
    // 换来的只是「又一次说不清为什么」——这正是本卡要修的那件事。
    //
    // **而 `noTimeline`(⑥)在场时必须让位** —— 与只读态**不同类**,别把两者按同一口径处理
    // (#158 复审 deepseek 的观察,本卡采纳):
    //   · 只读态下「比对暂停是因为采集开着」**仍然为真**,只是他关不了 ⇒ ⑨ 照出无妨;
    //   · `noTimeline` 下比对停摆的真因是**没有时间线**,而 ⑨ 会把它归因到采集开关上。
    //     照做也换不回 ⚠:[SL-509] 之后采集开着时这把开关仍能关(无时间线只挡「打开」,
    //     `tab-master.js` 的 `isCaptureSwitchBlocked()`),可关掉之后没有时间线可播,⚠ 照样
    //     不会回来。⑥ 此刻已经在把真因说清楚了,⑨ 再说一遍反而是**把因果说反**,
    //     与本卡要修的「说不清为什么」是同一种毛病、只是换了一格。
    //   · 这一态可达:工程已有段表 + 换一个不给时间线的宿主打开。
    // `vs.noTimeline` 就在本函数上方(⑥ 那一段)刚赋过值,零额外读取。
    // [SL-373] 本条文案里没有占位符 ⇒ 签名恒为空串。它「关掉之后还能再出现」全靠
    // showDismissible 里「条件为假就删记录」那一半:关掉 ⇒ 用户去关采集(条件变假、
    // 记录清掉)⇒ 下次又忘了关采集,提示照常回来。
    showDismissible(
        "banner-fpPausedByCapture",
        !!(s.global && s.global.capture_enabled) &&
            !vs.noTimeline &&
            staleTracks === 0 &&
            !(s.recapture && s.recapture.armed) &&
            hasSegmentedMaterial(vs.segments),
        "",
    );

    // ⑩ [SL-247 / J92a] 布防还在、采集却已经关了 ⇒ **这次重采集不会记录任何东西**。
    //
    // 判据只用 §2.1 的两个**现成**字段(`recapture.armed` ∧ `!capture_enabled`),
    // 不新增契约字段 —— 这也是 J92a 选择「保留布防位、不自动撤防」的直接理由:
    // 撤了用户就丢了刚拖出来的工作选区且毫无痕迹,留着这个组合本身就是可观测的证据。
    //
    // **两条路都落到这一态,文案因此只说状态与出路、不说是谁关的**:
    //   ① 布防期用户手动开跟随引擎 —— J92a 互斥把采集关了(§1.3 副作用);
    //   ② 布防期用户手动关采集 —— §1.23 裁定③ 的「接管」。**这条早于本卡就存在**,
    //      而此前界面上一个字都没有,用户只会觉得「布防着却什么都没采到」。
    //
    // 醒目但**非阻塞**:不弹确认框、不 disable 任何控件(沿 [J85] 口径)。
    // [SL-373] 同 ⑨:无占位符 ⇒ 签名恒空,靠「条件为假就删记录」重新出现。
    showDismissible(
        "banner-recaptureVoided",
        !!(s.recapture && s.recapture.armed) &&
            !(s.global && s.global.capture_enabled),
        "",
    );

    // ⑫⑬⑭ [J150] 宿主专属提示(03 §4.2 REAPER / §4.4 Live)。宿主取 §1.1 快照的 `host`;
    // 三条的条件与「本会话」口径见 host-hints.js 头注。都是建议类 ⇒ 与 ⑧⑨⑩ 同走 showDismissible,
    // 文案里没有占位符 ⇒ 签名恒空串,「关过之后还能再出现」全靠「条件为假就删记录」那一半
    // (⑫:输出关掉再打开;⑬:本会话闩住、不再出;⑭:下一次打印结束)。
    // 导览期 `vs` 是 demo store,它的宿主是 "other" ⇒ 三条恒不出。
    const hints = hostHintFlags(
        snapshotHost(vs.snapshot),
        s,
        vs.session,
        vs.playhead,
    );
    showDismissible("banner-reaperKeepOpen", hints.reaperKeepOpen, "");
    showDismissible("banner-reaperPrintNote", hints.reaperPrintNote, "");
    showDismissible("banner-liveReEnable", hints.liveReEnable, "");
    // ⑭ 的压制只改显隐、**不经** showDismissible:那条路的 `on` 一假就删「关过」的记录
    // (#324 复审第 2 轮;理由见 host-hints.js 头注)。
    if (hints.liveReEnableHold) show($("banner-liveReEnable"), false);

    // [SL-415] **toast② 的 `show()` 已摘掉** —— 同横幅 ⑤(用户 2026-09-14 裁定
    // 「sidecar 不上了」)。此处原为
    //     show($("toast-sidecarSwitched"), err.has("sidecarSwitched"));
    // toast 本体与词条 `toast.sidecarSwitched` 都留着(`index.html` 里恒挂 `hidden`),
    // 开关真打开时把这一行接回来即可。`sidecarSwitched` 同样仍在 `KNOWN_CODES` 里。

    // [J125] toast③「已重采集 X.Xs,建议重分析该范围」+「立即重分析」(05 §2.0 / §2.3)。
    // 读 viewStore() 的 session:导览期那是 demo session(没有这一格)⇒ 收起,退出导览再回来。
    // 只有 ✕ 与「立即重分析」收它(新到的一条并进来,不另起一条)—— 带动作钮的提示不自己消失,
    // 否则用户还没读完「立即重分析」就没了(05 §2.0「可关闭/自动消失」取前者)。
    {
        // 只读观察态(第二个 Output)不显:那边「立即重分析」会被 isWriteBlocked() 挡回,
        // 钮点了没反应 —— 与本页其余写控件「只读态整块不给」同口径。记账照旧,
        // 只读位撤掉之后 toast 回来。
        const done = (vs.session || {}).recapDone || null;
        show($("toast-recaptured"), !!done && !vs.readOnly);
        if (done) {
            fill(
                $("toast-recaptured-text"),
                "toast.recaptured",
                { s: fmtRecapSeconds(done.seconds) },
                ["s"],
            );
        }
    }

    // 未知 code:原样显示并入 Tab4 诊断区(ADR-002 / ipc §5,UI 不静默)
    const diag = $("settings-diagnostics-list");
    if (diag && vs.unknownCodes.length) {
        diag.replaceChildren(
            ...vs.unknownCodes.map((code) => {
                const li = document.createElement("li");
                li.textContent = code;
                return li;
            }),
        );
    }
}

function show(node, on) {
    if (node) node.hidden = !on;
}

/**
 * [SL-373] 建议类横幅的**当前**内容签名 —— renderBanners 每帧写、✕ 的 handler 读。
 *
 * 为什么要这一格而不是让 handler 自己算:签名的成分(⑧ 的轨数)只在 renderBanners
 * 里算得出来;让 handler 重算就是把那几组判据抄第二份,两份必然漂。
 * 为什么不是读 DOM 里那句话:那句话跟着语言变 ⇒ 切个语言就把关掉的横幅弹回来。
 * 只活在本会话(与 store.session.dismissedBanners 成对),不入 state、不落盘、不进契约。
 */
const bannerSignature = new Map();

/**
 * [SL-373] 建议类横幅的显隐:条件之外再过一道「用户关过这一条没有」。
 *
 * @param {string} gb   横幅锚点名(同时是两个 Map 的 key)
 * @param {boolean} on  条件本身成不成立(与 show() 的第二参逐字同义)
 * @param {string} sig  **内容签名** —— 只放会改变这句话意思的量(⑧ 是轨数;⑨⑩ 文案里
 *                      没有占位符,传空串)。
 *
 * 三条分支,每条各有一格钉着(见 web-preview/tests/smoke-output-stale-page.mjs ⑥):
 *   · 条件不成立 ⇒ **连记录一起删**。这一句是「条件消失再出现要能再显示」的全部实现:
 *     ⑨⑩ 的签名恒空,不删的话它们一旦被关掉就永远不再出现;
 *   · 条件成立且签名与关掉那一刻**逐字相同** ⇒ 不显(用户已经把这句话打发过了);
 *   · 其余(含「签名变了」)⇒ 照常显。
 *
 * ⚠ [复审第 2 轮] **两个 store 不许混着用** —— 上一版读写分家,而「条件不成立」在导览期
 * 恒真,于是每帧都把真会话的记录删一条。判据 ⑦-tour 钉住它,理由见函数体内注。
 */
function showDismissible(gb, on, sig) {
    const node = $(gb);
    // [SL-373 复审第 2 轮] **记忆必须跟着「正在渲染的那份 store」走。**
    // 上一版读的是**真** `store.session`,而 `on`/`sig` 由调用方从 `viewStore()` 算 ——
    // 导览期那是 demo store,里面 ⑧⑨⑩ 三条**全部**不成立(`mock-data.js` 的
    // `stale:false` / `capture_enabled:false` / `recapture.armed:false`),于是每一帧都走
    // 下面 `!on` 那一支,把**真会话**里用户关掉的记录一条条删掉 ⇒ 开一次导览,
    // 关掉的横幅全部弹回来。上一轮我在头注里把这条写成了「今天走不到」,**正好写反**:
    // 条件不成立恰恰就是 `!on` 那一支,而它是有副作用的那一支。
    // 改成读 `viewStore().session` 之后,导览里的关闭写进 demo session、随导览一起丢掉,
    // 真会话一个字节不动 —— 这也正是 tour.js 那份 demo session 头注写的「与真 store 同形」。
    // 判据 = smoke-output-stale-page ⑦-tour(开一次导览再退出,横幅仍关着)。
    const sess = viewStore().session || {};
    const seen = sess.dismissedBanners;
    // 缺这一格 = 有人新造了一份 store 却没照「与真 store 同形」补上。退化成**不记忆**
    // (横幅照常显),不静默崩:关不掉比整页白掉好,而且横幅还在就看得出不对劲。
    if (!seen) {
        show(node, on);
        return;
    }
    if (!on) {
        seen.delete(gb);
        bannerSignature.delete(gb);
        show(node, false);
        return;
    }
    bannerSignature.set(gb, sig);
    show(node, seen.get(gb) !== sig);
}

// [SL-373] ✕ 的接线。只挂建议类:⑧⑨⑩ 三条 + [J150] 宿主专属提示 ⑫⑬⑭ 三条
// (理由见 renderBanners 头注:①-⑥ 是 §5.1 降级纪律② 明令不可手动关闭的持续性条件,
// ⑦ 自带一枚待办动作钮)。
// 记的是**这一帧 renderBanners 算出的签名**,不是 DOM 里那句话 —— 见 bannerSignature 头注。
// 钮只在横幅可见时点得到,所以走到这里 bannerSignature 一定有值;真取不到就记空串
// (与 ⑨⑩ 的常态签名同一个值,行为退化成「这一条关掉了」,不会误判成别的条)。
// 锚点名收成**一份**:接线循环与 moveFocusOffDismiss() 都读它,
// 两份名单迟早漂(而漂掉的那一条会静默失去焦点交接)。⑫⑬⑭ 的名字从 host-hints.js 取,
// 不在这里另抄。
const DISMISSIBLE_BANNERS = [
    "banner-staleCapture",
    "banner-fpPausedByCapture",
    "banner-recaptureVoided",
    ...HOST_HINT_BANNERS,
];
for (const gb of DISMISSIBLE_BANNERS) {
    const btn = $(gb + "-dismiss");
    if (!btn) continue;
    btn.addEventListener("click", () => {
        // 与 showDismissible 读同一份 —— 读写分家正是上一版那个缺陷的形状。
        const seen = (viewStore().session || {}).dismissedBanners;
        if (!seen) return;
        seen.set(gb, bannerSignature.has(gb) ? bannerSignature.get(gb) : "");
        // [SL-373 复审第 1 轮,统筹裁定] **先把焦点交出去,再让下一帧把横幅藏起来。**
        // 不交的话:下一帧 `showDismissible` 给横幅 `div` 挂 `hidden`,而焦点正落在它里面
        // 这枚钮上 ⇒ Chromium 把焦点丢回 `<body>`,键盘用户得从卡片开头重走一遍 Tab。
        // 与 `doReanalyzeFromAsk` 头注 ② 记的是同一类(隐藏/禁用一个正持焦的元素)。
        // 交给谁:优先**另一条仍开着的建议类横幅的 ✕**(用户多半接着关下一条);
        // 都没有就退到当前那枚 tab —— 它在 DOM 里紧跟横幅区、恒可见、恒可聚焦,
        // 是「横幅区之后的下一个可聚焦件」。两条都取不到就什么都不做(总比抛错强)。
        moveFocusOffDismiss(gb);
        requestRender();
    });
}

/**
 * [SL-373 复审第 1 轮] 把焦点从**即将被藏起来**的那枚 ✕ 上挪走。
 * 只在焦点确实在这枚钮上时动手 —— 用鼠标点的时候焦点未必在它身上(Chromium 对
 * `<button>` 会聚焦,但别的入口不保证),那种情形下抢焦点是平白打断用户。
 */
function moveFocusOffDismiss(gb) {
    const btn = $(gb + "-dismiss");
    const doc = btn && btn.ownerDocument;
    if (!btn || !doc || doc.activeElement !== btn) return;
    for (const other of DISMISSIBLE_BANNERS) {
        if (other === gb) continue;
        const banner = $(other);
        const b = $(other + "-dismiss");
        if (banner && !banner.hidden && b && typeof b.focus === "function") {
            b.focus({ preventScroll: true });
            return;
        }
    }
    const tab = doc.querySelector('[role="tab"][aria-selected="true"]');
    if (tab && typeof tab.focus === "function")
        tab.focus({ preventScroll: true });
}

/** disabled 类 tooltip:词条为空就移除 title(空 title 在部分 WebView 里仍弹空气泡)。 */
function setTitle(node, text) {
    if (!node) return;
    if (text) node.setAttribute("title", text);
    else node.removeAttribute("title");
}

function renderFooter() {
    const vs = viewStore();
    const s = vs.state;
    const g = s.global || {};
    const range = g.range || { mode: "follow", start_s: 0, end_s: 0 };
    const footer = $("footer");
    const printing = outputPhase(s, vs.playhead) === "print";

    // print → printDone 的一次性切换(打印结束提示只挂 8 秒,之后回默认提示行)
    if (vs.session.wasPrinting && !printing) {
        vs.session.printDoneUntil = Date.now() + 8000;
    }
    vs.session.wasPrinting = printing;

    let mode = "default";
    if (printing) mode = range.mode === "follow" ? "follow" : "print";
    else if (Date.now() < vs.session.printDoneUntil) mode = "printDone";
    if (footer) footer.setAttribute("data-mode", mode);
    // printDone 是**时间窗**,窗口到点必须补一拍才会回默认行 —— 契约 §0.4 是
    // 「值未变不发」,打印结束后走带停住、事件流随之安静,不能指望「下一帧事件」
    // 把它带下来(与 rejectedPrintingUntil / hostEcho 同款自带定时器)。
    if (mode === "printDone") {
        clearTimeout(printDoneTimer);
        printDoneTimer = setTimeout(
            requestRender,
            store.session.printDoneUntil - Date.now() + 50,
        );
    }

    // {x}/{y} 一律填 **mm:ss.mmm**(桥面单位,契约 §1.8/§0.2 第 3 条:UI 永不见样本、只收秒),
    // 与 Range 卡可编辑侧、write 确认条同一单位。词条 footer.printing 的 zh 写作
    // 「{x}–{y} 小节」/ en「BARS」/ fr「MESURES」—— 这里填的是秒,填裸秒数会读成「12–96 小节」
    // (明确错标),填时间码至少不撒谎。该单位词待统筹按 A17/A19 同款裁定(deviations A26)。
    // [J147] 起 scvb.playhead 带了宿主**当前位置**的速度 / 拍号 / 拍位置(不是整张速度表),
    // Tab1 手动范围已按它换算小节(host-tempo.js,含估算态)。**这里没跟着换**:J147 裁的只是
    // Tab1 手动范围;footer / 写入确认条改填小节(连同估算态标注,05 §2.0 Footer 行)另待裁定。
    const vName = versionName(g.version_active || 1);
    // {x}–{y} 合成一段包 .sc-v(#455);{v} 是用户起的版本名,照普通文字填
    fillKeyed(
        $("footer-print-status"),
        footerPrintKey(range.mode, false),
        {
            v: vName,
            x: secondsToTimecode(range.start_s),
            y: secondsToTimecode(range.end_s),
        },
        ["x", "y"],
    );
    fillKeyed(
        $("footer-print-done"),
        footerPrintKey(range.mode, true),
        {
            x: secondsToTimecode(range.start_s),
            y: secondsToTimecode(range.end_s),
        },
        ["x", "y"],
    );

    // 重采集布防警告③(05 §2.3 行 300 / B-04 裁定):触发 =「输出开关 ON
    // **或在布防期被打开**」—— 布防期内输出一旦 ON 过就置粘滞位,关回 OFF
    // 警告仍挂(引擎已按全局范围工作过);撤防才复位。
    // 粘滞位的**边沿判定不在这里**(见 trackRecapOutput):render 是 rAF 合帧的,
    // 只看得到每帧最后一份快照;本函数只读位、只投影。
    const armed = !!(s.recapture && s.recapture.armed);
    show(
        $("footer-recapture-warn"),
        armed && (!!g.output_enabled || !!store.session.recapOutputOpened),
    );

    // 版本号(§1.1 快照的 version.plugin;快照没到之前保持 HTML 里的原样 —— 空的,
    // [SL-558] 起那里不写版本占位)
    const ver = $("footer-version");
    if (ver && vs.snapshot && vs.snapshot.version) {
        ver.textContent = "v" + vs.snapshot.version.plugin;
    }
}

function renderScale() {
    const f = currentScale();
    // [M09] 锁定时宿主若按别的档位开了窗(用户存过 1.5),经 setUiScale 请回 1;
    // 没锁时这一句什么都不做。
    enforceZoomLock(f, (one) => call("setUiScale", one));
    // [Z1] 原生 pageZoom 下档位要算进后备存储倍率。这一句必须在 tab 渲染之前:Tab1 / Tab3 的
    // render 比对 backingFitFactor() 决定要不要重建画布,而 renderScale 排在它们前面。
    noteNativeScale(f);
    renderScaleConfirm(); // 切语言后确认框正文跟着换(倒计时进行中也照刷)
    // 右下角与设置页两处下拉同一个当前档(触发钮读数 + 当前档标记 + 三语注记)
    for (const sel of scaleSelects) sel.setValue(f);
}

function renderGuide() {
    if (!guideUi.overlay) return;
    renderGuideRules();
    // 首启判定归 tab-master.js 的 shouldShowGuide()(纯函数,node 侧可断言)。
    guideUi.overlay.hidden = !shouldShowGuide(
        viewStore().state,
        viewStore().ready ? viewStore().snapshot : null,
        viewStore().session.guideClosed,
    );
}

// 首启语言选择卡(独立 overlay,先于红字九条页;T36b 第四轮)。
// 判据与 shouldShowGuide 同构 + 本会话已选标记;guide 已见(重看引导/兜底)不显示。
function renderLangStart() {
    if (!langStart) return;
    langStart.setShown(
        shouldShowLangStart(
            viewStore().state,
            viewStore().ready ? viewStore().snapshot : null,
            viewStore().session.guideClosed,
            viewStore().session.langChosen,
        ),
    );
}

/**
 * 询问步启动兜底(05 §2.6 首启顺序 + 真实世界边角)。
 * 正常路径 guide 未看 → 红字页 → 「开始使用」→ 询问步;但若某会话已过红字页却
 * 没答询问步(guide_seen=true ∧ tour_seen=false ∧ 全局默认未置位),红字页不再弹、
 * 没有「开始使用」可点,询问步将永远无入口 —— 故每次 render 时直接把它显示出来。
 * 与「开始使用」处理器共用 shouldShowTourAsk;tour 进行中不重弹(问询只在 tour 前一次)。
 */
function syncTourAsk() {
    if (!tourAskUi.overlay) return;
    if (tour && tour.isActive()) return;
    if (
        shouldAutoShowTourAsk(
            store.state,
            store.snapshot,
            store.session.tourAnswered,
        )
    ) {
        tourAskUi.overlay.hidden = false;
    }
}

// ============================================================================
// 事件订阅(契约 §2 十个事件;名字逐字照 BRIDGE_EVENTS.output)
// ============================================================================
if (bridge) {
    bridge.on("scvb.state", (s) => {
        // §2.1 字段纪律:full:true = 全量快照;full:false = 增量(只含变化子树,UI 做深合并)
        store.state =
            s && s.full ? stripFull(s) : deepMerge(store.state, stripFull(s));
        trackRecapOutput(); // B-04 粘滞位:逐事件做边沿判定(render 是合帧的)
        trackRecapDone(); // [J125] 同理:撤防那一跳必须逐事件看,合帧会吞掉它
        trackHostHintEdges(); // [J150] 同上:打印边沿逐事件记账
        syncUiFromState();
        tabMaster.refreshPreview();
        requestRender();
    });

    bridge.on("scvb.params", (p) => {
        // ⚠ 必须在下面整体重写 `store.params` **之前**取:重写后 `hostEchoAt` 已是本帧的
        // 时间戳,再去算间隔恒得 ≈0,那条调试读数就成了永不触发的死代码(#164 复审【重要】)。
        const prevHostEchoAt = store.params.hostEchoAt || 0;
        // §2.2:values 是稀疏 diff;full:true 时整批替换(切版本后 C++ 全量重发)
        const values =
            p && p.full
                ? { ...p.values }
                : { ...store.params.values, ...(p && p.values) };
        store.params = {
            values,
            hostEcho: !!(p && p.hostEcho),
            // hostEcho 是「最近一批」的标志,批次停发后不会再有帧把它翻回 false(§0.4
            // 值未变不发)—— 灰显必须按**批次新鲜度**退出:记时间戳,25Hz 批次不断续命,
            // 停发 HOST_ECHO_FRESH_MS 后由下面的定时器补一拍 render 清灰。
            hostEchoAt:
                p && p.hostEcho ? Date.now() : store.params.hostEchoAt || 0,
            full: !!(p && p.full),
            versionActive: (p && p.versionActive) || store.params.versionActive,
        };
        if (p && p.hostEcho) {
            // [SL-251/J93 裁定③] 调试读数,**不进设置页 UI**:hostEcho:true 两帧之间的间隔
            // 一旦超过闩锁的释放窗口,徽标就会灭一下再亮 —— 也就是用户看得见的那一次眨眼。
            // [SL-270] 释放窗口按走带态分**两档**(停走 900 / 播放 2500);两个数都是按
            // 「宿主自动化按曲线事件写、间隔秒级」**估的**,真机的间隔分布本机测不出来
            // (mock 只有慢通道)。所以把超窗的那几次原样打到 console:用户真机若仍见眨眼,
            // 拿这几行就能直接把窗口调对,不用再猜 —— 这行读数是这两个数**唯一的收数口**。
            // (原文写「释放窗口取 2000ms」,那是 SL-270 之前一个窗口打天下的口径;拆档之后
            //  它与下面两行自相矛盾,且会让人以为停走时 1000ms 不打印 —— 实际会。)
            const gap = prevHostEchoAt ? Date.now() - prevHostEchoAt : 0;
            // [SL-270] 门限取**当时那一档**窗口:播放中是 2500ms、停走是 900ms。
            // 写死一个数的话,播放中 1200ms 的间隔会被报成一次眨眼(它不是),而停走时
            // 1000ms 的间隔会被漏掉(它是)—— 两个方向都会把用户贴回来的读数带偏。
            // [SL-356] 「当时那一档」现在含走带态去抖(刚停走还没满 500ms 仍算宽档),
            // 与徽标实际用的是同一次调用的同一条判据 —— 读数与所见继续对得上。
            const releaseMs = hostEchoReleaseMs(hostEchoUseWideWindow(store));
            // [SL-394] 这行读数原先说的是「这个间隔会让徽标灭一下再亮」—— 播放期闩锁
            // 生效时它**不会**灭,那句话成了假话。**措辞改真**,但**不加门**:
            // 我第一版给它加了 `&& !latched`,结果这行在 mock 上**永远不可达**
            // (停走时打印头不写 ⇒ 根本没有 hostEcho 帧来触发它),等于把它变回死代码
            // —— 而 smoke-output-dist-page ⑩(g) 正是为「它别再变成死代码」立的那一格,
            // 首跑当场红。所以照旧无条件打印,只把话说准:间隔本身是有用的读数,
            // 至于「会不会灭」分播放/停走两种,一句写清。
            if (prevHostEchoAt && gap >= releaseMs) {
                // ⚠ 标签保持  不变:页面级冒烟 ⑩(g) 按这个前缀抓它,
                // 而且用户被告知过「把这几行贴回来」—— 换标签会同时打断判据与那条指引。
                // 变的只有措辞(见上一段)。
                // 纯 ASCII:①它只进开发者控制台,不上屏;②`scripts/check-font-coverage.py`
                // 扫的是 web/ 下**全部 .js 的字符串字面量**,这里写中文会把新字形塞进字体
                // 子集(实测「徽/灭/眨/隔」四个字四款字体都没有,gate 3h 直接红);
                // ③用户要把这几行贴回来给我们,ASCII 复制粘贴不会乱码。
                console.debug(
                    `[SCVB][SL-251] hostEcho gap ${gap}ms >= release window ${releaseMs}ms. While the transport is playing the playback latch keeps the badge lit across this gap; while stopped the badge goes dark before the next write.`,
                );
            }
            // ⚠ 定时器必须跟着**释放窗口**走,不是新鲜度窗口:闩锁到 RELEASE_MS 才熄,
            // 而 650ms 那一拍 render 时它还亮着、且不会再排下一次 —— 于是「停播 + 宿主停写」
            // 这条最常见的收尾路径上没有任何东西再触发 render,徽标与 Tab2 灰显会一直挂着
            // (旧注释提防的「永久滞留 55% 透明」原样复活,只是原因换成了「没人来 render」)。
            // [SL-270] **两档各排一拍**,短的管停走、长的兜播放。
            // 上一版只排了停走档那一拍,论证是「播放中 `scvb.playhead` 常推、`timeS` 每帧
            // 在走 ⇒ 下面那条订阅每帧 requestRender,长窗口到期那一刻必然有 render」。
            // 这条论证有一个**本仓自己代码里的反例**([PR 178 复审【重要】2]):
            // `OutputEditor::emitPlayhead` 算 `timeS` 是
            // `pod.timeSamples >= 0 ? samplesToSeconds(...) : 0.0` —— 宿主给了 `isPlaying`
            // 却**没给 `timeInSamples`** 时 `timeS` 恒 0.0,`inRange` / loop 字段也不动,
            // 载荷逐帧逐字相同;native 的 `emitIfChanged` 与页面侧的 `samePlayhead` 两道
            // 去重于是都判「没变」⇒ **整个播放期一次 render 都不排**。此时停走档那一拍
            // (950ms)render 时闩锁还亮着(950 < 2500),之后再没有东西来 render,
            // 徽标与 Tab2 灰显**永久滞留** —— 正是本段提防的那一幕,只是原因从「宿主停写」
            // 换成了「没人来 render」。
            // 补的这一拍在正常路径上只是一次空 render(闩锁那时已熄,投影不变),
            // 换掉的是「宿主一定会推变化的 playhead 载荷」这条隐含假设。
            // 两拍都要:走带态可能在这段窗口里翻转,哪一档到期都得有人来 render。
            clearTimeout(hostEchoTimer);
            hostEchoTimer = setTimeout(
                requestRender,
                HOST_ECHO_RELEASE_STOPPED_MS + 50,
            );
        }
        // 本地乐观值让位给引擎回推(必须排在 render 之前;规则见 tab-master.js nextParamEcho):
        // 少了这一步,任一次本地拖动都会把该 ParamID 的显示**永久遮蔽**——
        // 宿主自动化回吐(hostEcho)与切版本的全量重发(full:true)都再进不了 UI。
        tabMaster.onParams(p);
        // Tab2 同款让位 + 冻结位 1→0 的解冻提示判定(05 §2.2 R2)
        tabTracks.onParams(p);
        requestRender();
    });

    // §2.5 30 Hz:**只喂 Tab2 的 rAF 弹道,不触发 render** —— 15 行 × 30 Hz 的
    // 整页重渲染扛不住,而液柱/峰线本来就由 canvas/meter.js 逐帧直写三个属性。
    bridge.on("scvb.meters", (m) => {
        tabTracks.onMeters(m);
    });

    bridge.on("scvb.conn", (c) => {
        store.conn = c;
        // [SL-535] 分析的干跑预览只数已连接的轨:连接集合一变,两页的预览数都得重取
        // (两边各自按「已连接轨号」比对,集合没变就不发请求)。
        tabMaster.refreshPreview();
        tabWave.onConn(c);
        requestRender();
    });

    // §2.4:事件缺失时绿点全灭、零报错 —— 故默认值 0 且此处不做任何字段校验
    bridge.on("scvb.groups", (g) => {
        store.groups = (g && g.groups_online) || 0;
        requestRender();
    });

    bridge.on("scvb.playhead", (p) => {
        // 契约 §0.4「值未变不发」的 UI 侧防御(T33 空闲零 rAF):与上一帧**逐字相同**
        // 的 30Hz 事件不排整页重渲染 —— 投影只由载荷字段派生,同样的输入必然渲染出
        // 同样的输出。走带停住而宿主照旧按 30Hz 重发同一位置时,这一条把 30 次/秒的
        // 空转整页渲染削成 0。
        const same = samePlayhead(store.playhead, p);
        // [SL-356] 停走**边沿**判定要在覆写之前取上一帧的走带态(与上面 scvb.params 里
        // `prevHostEchoAt` 同一个坑:整体覆写之后再去比,永远比不出边沿)。
        // [SL-394 复审 —— 行为错] **上一帧只能在覆写之前捞一次,捞出来存成局部变量。**
        // 上一版把第三实参写成 `store.playhead`,而 `store.playhead = p` 就在它**上面**
        // 几行 —— 传进去的其实是**本帧**。于是 `prevPlayhead === playhead`,而函数第一句
        // 已经把「本帧明确停走」早退掉了,走到 `wasStopped` 那一步它必然不是明确停走
        // ⇒ `wasStopped` **恒 false** ⇒ 起点一个会话只写一次,闩锁退化成
        // 「自第一段播放起一直亮」:停走再播、整段没有任何宿主写,徽标照样亮。
        // (更糟的是当时那句注释还写着「这一行紧挨着下面那句 `store.playhead = p`」——
        //  那句 `store.playhead = p` 在**上面**,注释与代码打对台,而没有任何东西会红。)
        const prevPlayhead = store.playhead;
        const wasStopped = !!prevPlayhead && prevPlayhead.isPlaying === false;
        store.playhead = p;
        // [J125] toast③ 的秒数:相邻两帧的播放头位移(上一帧同样必须取覆写前的那个局部量)。
        store.session.recapTracker = recapOnPlayhead(
            store.session.recapTracker,
            store.state,
            prevPlayhead,
            p,
        );
        // [J150] 打印边沿逐事件记账(PRINT 三与条件里的「播放 ∧ 在区间内」只在本事件里变)。
        // 逐字相同的一帧不带新信息,跳过 —— 与真桥同形:native 侧 diff-then-emit(§0.4)
        // 根本不会发这样的帧。于是「走带位置冻住」的宿主上,输出开关带来的边沿**只**
        // 由 scvb.state 那一处接住;smoke-host-hints-page 的 ⑤ 靠这一点把那一处钉住。
        // ⚠ 这个 `!same` **不是正确性闸**:trackPrintEdges 对同值幂等,去掉它结果不变、
        // 也没有任何一格会红;它只负责让 ⑤ 分得清两路来源(#324 复审)。
        if (!same) trackHostHintEdges();
        // [SL-394] **顺序有讲究**:本次播放起点要拿**覆写前**的 `playingAt` 与
        // **覆写前**的 `playhead` 一起算 ——
        //   · `playingAt` 先覆写再算 ⇒ `prevPlayingAt` 永远是本帧时刻,「停满去抖窗」恒不成立;
        //   · `playhead` 先覆写再算 ⇒ 上一帧丢了,「停走 → 播放」这个**转换**永远看不出来。
        // 两者都与本文件里 `prevHostEchoAt` / `wasStopped` 是同一个坑。
        // 所以这里用的是上面那个 `prevPlayhead` 局部变量,**不是** `store.playhead`。
        store.playbackStartedAt = playbackStartedAt(
            store.playbackStartedAt,
            store.playingAt,
            prevPlayhead,
            p,
        );
        // [SL-356] 走带态去抖的记账(判据与理由见 host-echo.js 的 transportPlayingAt)。
        store.playingAt = transportPlayingAt(store.playingAt, p);
        // [J147] 速度字段进模型。不影响下面的 render 判定:速度字段变了,载荷就变了,
        // `samePlayhead` 自然判「不同」;没变就不用重画。
        store.tempo = observeTempo(store.tempo, p);
        const nowStopped = !!p && p.isPlaying === false;
        if (nowStopped && !wasStopped) {
            // 停走边沿:排一拍 render 到去抖窗到期之后。**停走之后没有事件会来 render**
            // —— `scvb.playhead` 逐帧逐字相同(timeS 不再走)被上面的 `samePlayhead`
            // 挡掉、`scvb.conn`/`scvb.groups` 走 emitIfChanged、`scvb.meters` 那条订阅
            // 本来就不排 render、打印头停了就不再发 `scvb.params` ⇒ 只剩这几拍定时器。
            // 而窄档要到去抖窗到期才生效,那一刻正是徽标该熄的时刻之一
            // (另一种是 `hostEchoAt + 900` 更晚,由上面 hostEchoTimer 那一拍接住)。
            // 少了这一拍,「宿主先停写、用户后停走」这条路上就没有任何东西来 render,
            // 徽标与 Tab2 灰显会一直挂到下一次偶然的 render —— SL-270 ① 的
            // 「停播后挂着近两秒」原样复活。删除式见 smoke-output-dist-page ⑪(b)。
            // ⚠ [SL-394] 原文说的是「退到播放档那一拍(`hostEchoTimerWide`,排在
            // `hostEchoAt + 2550`),实测 630ms → 1947ms」—— 那个句柄与播放档窗口
            // 都已删除,数字不再成立;这一拍现在是停走后**唯一**的熄灭触发。
            // ⚠ 只在**边沿**排:每一帧停走都重排的话,30Hz 会把它无限推后、永不触发。
            clearTimeout(hostEchoTimerTransport);
            hostEchoTimerTransport = setTimeout(
                requestRender,
                HOST_ECHO_TRANSPORT_HOLD_MS + 50,
            );
        }
        // §2.6:循环区经 loopStartS/loopEndS 出现,缺字段 = 此刻没有可用循环区。
        // 循环区一旦回来,同时解除 setRange 的 noLoop 置灰 —— 否则档位会一直卡在不可选。
        const hasLoop =
            !!p && Number.isFinite(p.loopStartS) && Number.isFinite(p.loopEndS);
        store.loopStale = !hasLoop;
        if (hasLoop) store.loopMissing = false;
        // Tab3:播放头 rAF 插值层直接吃 30Hz 事件(canvas/playhead.js;
        // render() 只管其余投影,不逐帧驱动播放头)
        tabWave.onPlayhead(p);
        // Tab1 轨迹图([J75] T43):同款分工 —— 竖线与跟随模式的滚动都在插值层里,
        // 不经整页 render。视图切走时组件自己不画(isVisible)。
        tabMaster.onPlayhead(p);
        if (!same) requestRender();
    });

    bridge.on("scvb.segments", (seg) => {
        // [D1] 新事务入栈的第二手证据(reason ∈ tab-master.js 的 UNDOABLE_REASONS ——
        // edit/trackManual/copyVersion,[J89] 起加 analyze;那张白名单是唯一真源,别在这里另抄一份)。
        // **必须排在下面的版本闸之前**:撤销栈挂在处理器上、是整个工程一条(03 §5.3),
        // 不分版本;而 `copyVersion` 的段表事件带的正是**目标**版本号,拿去和
        // `version_active` 比必然不等 —— 放在闸后就等于「复制到非激活版本」这一类
        // 入栈操作永远看不见,undo 钮误灰在一次真实可撤销的操作上。
        store.session.history = historyAfterSegments(
            store.session.history,
            seg,
        );
        // 版本闸(§2.8 载荷 `version`):非当前激活版本的段表整帧丢弃 —— 既不进
        // store,也不转发给三个 tab(转发同样有害:tabWave.onSegments 会按它撤
        // 倒计时条、弹 diff、作废检查器乐观值与进行中的边界拖拽)。判据与理由
        // 见 tab-master.js `segmentsEventApplies` 头注(含 native 侧待确认项)。
        if (
            !segmentsEventApplies(
                seg,
                (store.state.global || {}).version_active,
            )
        ) {
            requestRender(); // 上面刚可能翻了 undo 位,得让 header 跟上
            return;
        }
        store.segments = applySegmentsEvent(store.segments, seg);
        tabMaster.onSegments(seg);
        // Tab2:手动常值的乐观显示让位给回推的段表(§1.16 的写入结果经本事件回来)
        tabTracks.onSegments(seg);
        // Tab3:段角标/曲线/边界层标脏(渲染在 store 合并之后的 render() 里)
        tabWave.onSegments(seg);
        // Tab4:全量分析完成 → 清「改后需重分析」标志(03 §6.3 applied.* 同步)
        tabSettings.onSegments(seg);
        // J69 stale:任一轨 stale → tab 导航「波形与分段」挂琥珀点。
        // 读 **store.segments**(合并后的全量视图)而不是本次事件的 channels —— §2.8 的
        // channels 只含受影响轨,一次单轨段编辑会把其余轨的 stale 一起当成「不存在」(04 §4.5)。
        show($("tabnav-wave-stale-dot"), staleTrackCount(store.segments) > 0);
        requestRender();
    });

    bridge.on("scvb.captureProgress", (cp) => {
        // §2.7 是增量事件:`coveragePct` 是该轨在 range 内的当前覆盖率(直接覆盖),
        // `addedRanges` 是本帧新增区间 —— Tab1 只消费前者(泳道底部的 2px 覆盖条归 T33)。
        for (const c of (cp && cp.channels) || []) {
            store.coverage[c.ch] = c.coveragePct;
            if (c.coveragePct > 0) store.coverageSeen[c.ch] = true; // [J152] 见 store 头注
        }
        // Tab3:该轨波形块缓存失效 + 轨头覆盖率重投影(2px 覆盖条归 T33)
        tabWave.onCaptureProgress(cp);
        // [SL-535] 有覆盖的轨号集合变了(首次采集)⇒ Tab1 重取 dry-run;集合没变在指纹比对处早退。
        tabMaster.refreshPreview();
        requestRender();
    });

    // [J146] §2.10 拖动档 VAD/边界预览:只归 Tab3(虚影 + 刷 VAD 着色),不进 store ——
    // 它是瞬态显示件,不是段数据(段数据唯一来源仍是 §2.8)。
    bridge.on("scvb.vadPreview", (pv) => {
        tabWave.onVadPreview(pv);
    });

    bridge.on("scvb.error", (e) => {
        if (!e || !e.code) return;
        // §2.9:active 缺省视为 true;false = 条件已解除(持续性横幅据此撤下)。
        if (e.active === false) store.errors.delete(e.code);
        else store.errors.set(e.code, e);
        if (!KNOWN_CODES.has(e.code) && !store.unknownCodes.includes(e.code)) {
            store.unknownCodes.push(e.code);
        }
        requestRender();
    });
}

/** §5.1 八码;表外一律进诊断区(UI 不静默)。 */
const KNOWN_CODES = new Set([
    "srMismatch",
    "secondOutput",
    "channelConflict",
    "newerState",
    "sidecarMissing",
    "noTimeline",
    "sidecarSwitched",
    "stateNotFullyRestored",
]);

/**
 * §2.6 载荷是**扁平的标量集**(`timeS` / `isPlaying` / `loopStartS?` / `loopEndS?` /
 * `inRange`,[J147] 起另有 `bpm?` / `timeSigNum?` / `timeSigDen?` / `ppq?`)—— 逐键严格相等
 * 即可断定「由它派生的一切投影都相同」。
 * 键集不同、出现非标量(引用不等)时一律判不同,宁可多渲染一帧也不漏。
 */
function samePlayhead(a, b) {
    // 两侧都缺(null/undefined)= 同样的「没有播放头」,派生投影一模一样;
    // 原来一律判不同,连发 null 会每次都排一次整页渲染(pr-agent)。
    if (!a && !b) return true;
    if (!a || !b) return false;
    const ka = Object.keys(a);
    if (ka.length !== Object.keys(b).length) return false;
    for (const k of ka) {
        if (!Object.prototype.hasOwnProperty.call(b, k)) return false;
        if (a[k] !== b[k]) return false;
    }
    return true;
}

/** `full` 是事件专用标志,不属 state 树,合并前摘掉免得污染快照字段集(§1.1 语义行)。 */
function stripFull(s) {
    if (!s) return {};
    const out = { ...s };
    delete out.full;
    return out;
}

/** state 里的 UI 面(语言 / tab)回推到页面本地态 —— 回推不再往上行,避免自激。 */
function syncUiFromState() {
    const ui = store.state.ui || {};
    if (ui.language && ui.language !== lang && LANGS.includes(ui.language)) {
        setLang(ui.language, { push: false });
    }
    syncTabFromState();
}

function syncTabFromState() {
    const ui = store.state.ui || {};
    // tour 期间 tab 为 UI 本地态,真实 state 的 active_tab 不回推(§2.6)。
    if (tour && tour.isActive()) return;
    if (tabHold) {
        if (!tabHold.acked || ui.active_tab !== tabHold.name) return;
        clearTimeout(tabHold.timer);
        tabHold = null;
    }
    if (ui.active_tab && content.getAttribute("data-tab") !== ui.active_tab) {
        activateTab(ui.active_tab, { push: false });
    }
}

// ============================================================================
// 首帧:§0.6 mBridgeReady 门控由页面掌握 —— 装载时调一次 requestInitialState()。
// ============================================================================
refreshI18n();

// [SL-207] 原生右键菜单抑制**挂在 try 之外**:首帧链路炸掉时露出来的是兜底面板,
// 那上面右键冒出「查看网页源代码」比正常界面更穿帮。它不依赖桥、不会抛,先挂上。
disableNativeContextMenu(document);
// [SL-227] 裸 Alt 会激活 Windows 的菜单模式、把焦点从 WebView 内容上挪走 ——
// 而 Alt+滚轮的手势天然以裸 Alt 的 keyup 收尾,于是「Alt 用过之后 Ctrl 横缩放
// 概率失效」。同样挂在 try 之外:它不依赖桥、不会抛。
suppressBareAltMenu(document);

(async function boot() {
    try {
        await bootInner();
    } catch (e) {
        // 首帧链路炸掉 = 界面起不来。显式上报,免得 native 侧只能等看门狗超时,
        // 且兜底面板还写着「加载太慢」这种误导文案(守卫装在 index.html 的 <head>)。
        if (typeof window.__scvbReportBootError === "function") {
            window.__scvbReportBootError("output-boot", (e && e.stack) || e);
        }
        throw e;
    }
})();

async function bootInner() {
    if (!bridge) {
        requestRender();
        return;
    }
    const snap = await call("requestInitialState");
    if (snap) {
        store.snapshot = snap;
        // §1.1:快照 = state 子树 + 五个快照专属键(session_guid / version /
        // guide_seen_global / tour_seen_global / conn)。只把 state 子树并入
        // store.state,元数据留在 store.snapshot 旁路 —— 混入会让后续 §2.1
        // 增量深合并把它们当 state 字段拖着走(PR #52 bot 建议)。
        // [J150] `host` 同属快照专属键(宿主标识,读法见 host-hints.js 的 snapshotHost),
        // 同样留在 store.snapshot 旁路、不进 state 子树。
        const {
            session_guid: _sg,
            version: _ver,
            guide_seen_global: _gg,
            tour_seen_global: _tg,
            host: _host,
            conn: snapConn,
            ...stateFields
        } = snap;
        store.state = deepMerge(store.state, stripFull(stateFields));
        trackRecapOutput(); // 快照落地也算一拍(布防中打开着输出重开面板)
        trackRecapDone(); // [J125] 同上:布防中重开面板 ⇒ 从这一拍起计时
        // [J150] 宿主提示的打印边沿**不在这里**记一拍:此刻还没有任何 §2.6 帧(§0.6 门控),
        // store.playhead 为 null ⇒ 相位不可能是 PRINT,记了也是空转。打印中重开面板时,
        // 第一帧 scvb.playhead 就会把「进过 PRINT」记上。
        store.conn = snapConn || store.conn;
        store.ready = true;
        syncUiFromState();
        tabMaster.refreshPreview();
    }
    render();
}

// 测试面:web-preview 的页面级冒烟要能在页内读到分布图补间的诊断值(不经私有闭包)。
// **只读快照,不暴露任何写入口** —— 与 Monitor 侧 `__SCVB_MONITOR__` 同一口径。
// 为什么需要它:补间是不是 rAF 驱动的,只能从「循环跑了几帧」看出来 ——
// 事件驱动的实现里那个数恒为 0。靠采样撞动画中段的覆盖等于没有覆盖(SL-192 教训)。
window.__SCVB_OUTPUT__ = {
    distMotion: () => tabMaster.distDiag(),
    // [SL-450] 曲线编辑器的在飞编辑态 + **提交尝试计数**。为什么需要它:本卡要断的是
    // 「Ctrl+Z 之后那一记 pointerup **没有**提交陈旧抄本」—— 一件**没有发生**的事,
    // 页外量不到。看画面不行:曲线长什么样还受 store 回显影响,分辨不出「没提交」
    // 与「提交了但回显还没到」。计数一格就能分辨,而且配得上一个「本该 +1」的对照臂
    // (同样的拖动**不按** Ctrl+Z ⇒ commits 必须 +1,否则这套测的是它自己的哑火)。
    curve: () => curveEditor.diag(),
    // [SL-492][SL-496][SL-497] Tab3 检查器回声 / 滑杆键盘档计时 / 在飞写的只读快照。
    // 与上面同一口径:要断的是「回声没被清掉」「脏位没卡死」这类内部态,画面分辨不出。
    wave: () => tabWave.syncDiag(),
    // [SL-356] hostEcho 闩锁的只读快照。为什么需要它:页面级冒烟要断「快速起停时徽标
    // 全程不灭」,而这条断言只有在**采样窗真的跨过了停走档 900ms** 时才有牙 —— 不然
    // 修前修后都绿。窗口跨没跨过去取决于「最后一帧 hostEcho:true 到底什么时候来的」,
    // 那个时刻页外量不到(只能拿 CDP 往返去估,本仓记过好几次「按帧率/节奏判红」的假红)。
    // 有了这一格,非空绿就是**测出来的**而不是估出来的。
    // 只读、零写入口,与上面 distMotion 同一口径。
    hostEcho: () => {
        const s = viewStore();
        // [#236 复审] `wide` 与 `on` 必须按**同一个** now 结算:两次 `Date.now()` 之间
        // 跨过去抖窗或释放窗边界的话,这份快照会自相矛盾(`wide` 是旧那一刻的、`on` 是
        // 新那一刻的),而 smoke-output-dist-page ⑪(a) 正是拿它当权威读数去对齐徽标属性的。
        const now = Date.now();
        const wide = hostEchoUseWideWindow(s, now);
        return {
            at: (s.params && s.params.hostEchoAt) || 0,
            playingAt: s.playingAt || 0,
            // [SL-394 复审] 这里原先还报 `playbackStartedAt` 与 `latched` 两格。
            // **两格都删掉**:①全仓零消费者(冒烟一条都没读);②`latched` 是把
            // `hostEchoVisible` 的 ① 分支**又抄了一遍**——第二份分叉实现,正是这一族
            // 缺陷反复复发的形状,而且它抄的那一版已经与真判据不同步(缺 `- 宽限`那一项)。
            // 真要分辨「亮是因为闩锁还是因为窗口」,该加的是判据自己导出的一个理由值,
            // 不是在探针里重算一份。
            // 页面此刻手上的走带态是不是「**明确**停走」(与 hostEchoUseWideWindow 第一条
            // 分支同一条判据)。冒烟拿它证明「采样窗里真的出现过停走帧」——
            // 靠「我刚发了 setTransport(false)」推断的话,那一帧到没到页面并不知道。
            stopped: !!(s.playhead && s.playhead.isPlaying === false),
            wide,
            on: hostEchoVisible(s, now),
        };
    },
};
