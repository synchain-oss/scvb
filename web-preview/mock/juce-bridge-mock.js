// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB web-preview —— mock 后端(T28 交付)
// =============================================================================
// 定位(06 §6.2 硬约束 2 / 契约 §0.7):
//   本文件是 `window.__JUCE__.backend` 的**同形替身**——把冻结契约
//   docs/SCVB_CONTRACT.md 的**全部** native function 与 event 用假数据实现一遍,
//   交给 `web/shared/bridge.js` 的 `createBridge({role, mockBackend})` 接线。
//   同形 = ①`BRIDGE_FUNCTIONS[role]` 的每个名字一个方法;②一个
//   `addEventListener(evtName, cb)`。缺一个,createBridge 就在运行期 throw。
//
// 纪律(逐条对应任务卡与 06 §6.2):
//   • **零 UI 代码**:本文件只产数据与状态,不碰 DOM、不引用 web/output|input 的任何东西。
//   • **数据一律走生成器**:载荷形状全部来自 `web/shared/mock-data.js` 的 make*(),
//     本文件只做「用生成器的产物组装契约登记的容器」,不自造字段名、不自造形状。
//   • **返回形状照「返回」行**:契约 §0.8 第 5 条规定每个函数的「返回」行是
//     **可枚举的完整并集**;本文件只返回该行登记过的形状,不发明新形状
//     (含拒绝态——例如 `setGroupId` 只可能回 `{ok:true}` 或 `{observer:true}`,
//     故非法 g 走夹取而不是 badArg)。
//   • **写函数回推状态**:写入 → 改内部 state → emit 增量事件,让单向渲染链路可预演;
//     但**不实现算法**(analyze 只在 800ms 后用生成器重算段表,不做真分析)。
//   • **不夹参数值域**([SL-398] 记账):`setSegmentation` **不夹取** `min_segment_ms`
//     (只查有限性),而真桥夹 `[50, 2000]`(`OutputEditor.cpp`)。这条 deviation 今天够不着 ——
//     UI 侧 `clampMinSegMs` 先夹过一道,mock 收不到越界值;别据此以为 mock 也夹。
//   • **`mBridgeReady` 门控**(§0.6):`requestInitialState()` 之前 emit 一律丢弃。
//   • **range.mode 三值枚举**(J04):`follow | daw_loop | manual`,默认 follow;
//     v0 的「全曲 = 起止哨兵」约定已废除,本文件不得残留任何哨兵式全曲判断。
//
// 重分析语义已按 J34 建模(§1.6 / §1.18 / §1.19 / §2.8):
//   `analyze()` 与 VAD/分段的松手档重算段表时**保护用户段**,不是拿生成器产物整表覆盖 ——
//   • `clearManual:false`(默认):只覆盖 `origin="auto"` 且未 `locked` 的段(ADR-008 v1.1);
//     `origin≠"auto"` **或** `locked===true` 的段逐字节原样留在表里;
//   • `clearManual:true`:未锁定的用户段 `origin` 重置为 auto 后参与重算,
//     **`locked===true` 段仍免疫**(契约「locked 免疫,须先逐段解锁」,04 §4.4);
//   • [SL-242] scope 带 `startS`/`endS` 时是**局部**重算:完全落在范围外的既有段逐字节
//     保留(不看 origin/locked),新段只取完全落在范围内的 —— 与真桥 applyAnalysisSegments
//     的 `outsideRange` 同口径。缺省(不给范围)= 整轨,行为与此前一致;
//   • 保留段与新算出的 auto 段合并后按 `t0S` 排序、`segIdx` 0 基重编号;新段若与保留段
//     时间重叠则整段丢弃(保留段优先),`diff.kept` = 本次保留的、**与范围相交的**用户/
//     锁定段数(§2.8 的 {k})。
//   反例(本文件早前的写法):重算 = `model.segByCh.set(ch, 生成器产物)` —— 用户刚编辑或
//   锁定的段会在下一次重分析里凭空消失,而契约的 locked 保护恰恰要靠这条建模在 UI 侧预演。
//
// 场景化拒绝(fixture 定义见 state-driver.js,`caps` 由 world 传入):
//   • `second-output`:`caps.readOnly=true` → **七个**写函数一律回 `{observer:true}` 且不改
//     state —— setChannelConfig(§1.15)/ setTrackManual(§1.16)/ **setAnalysisConfig(§1.21)** /
//     editSegment(§2.8)/ clearCoverage(§1.24)/ **setCaptureEnabled(§1.2)/
//     setOutputEnabled(§1.3)**([SL-478] 起,与真桥同款);`recaptureArm` 回 `reason:"readOnly"`(§1.23)。
//     **`setGroupId` 不在这一族里**([SL-381]):契约 §5.6 把 `{observer:true}` 的两种出处
//     并列写,它那一种的判据在**目标组**(§1.4 返回行:「新组 OutputSlot 已被占」),
//     不是「本实例当下是不是观察者」。所以它**先落地** `group_id`,再按
//     `caps.occupiedOutputGroup` 判目标组回 `{ok}` / `{observer:true}` —— 详见 §1.4 那段。
//     ⚠ 这张枚举**两次都数错过**,而且没有任何东西会让它变红,所以改它先 grep 一遍实现:
//     初版把 `setGroupId` 列了进来(错在**多一个**,那是修复前的行为);[SL-381] 删掉它时
//     又没发现初版**同时少列了** `setAnalysisConfig`(错在**少一个**)。它是全仓唯一一处
//     这份枚举的出处:照它把 `if (readOnly()) return OBSERVER();` 加回 `setGroupId`,
//     SL-381 用户报的「界面全锁死、无法切成别的组」原样复发;照它少读一个,则会得出
//     「`setAnalysisConfig` 本来就不该有 readOnly 闸」—— 同一形状的错读,换个落点。
//     现在 `smoke-mock.mjs` 的 second-output 那族逐个断言这七个,枚举第一次有判据看着它。
//   • `channel-conflict`:Input `setChannelId(n)` 命中 `caps.occupiedMask` 的位 →
//     `{conflict:true}` + 推 `scvb.error{code:"channelConflict"}`。
//   • [SL-463 / J156] `claim-unavailable` / `claim-abi-mismatch`(`caps.claimFailure`):Input
//     `setChannelId` / `setGroupId` 回非冲突失败 `{ok:false, reason:"unavailable"|"abiMismatch"}`,
//     不推 `scvb.error`(§4.5 没有对应 code;真桥同样只靠回执 + `scvb.state`)。
//   • `stereo-mixed&loop=none`:`caps.loopAvailable=false` → `setRange("daw_loop", …)`
//     回 `{ok:false, reason:"noLoop"}`(灰模 Range 档的「宿主未提供循环区」disabled 占位)。
//
// 依赖方向:web-preview/ → web/(单向)。**web/ 永不反向依赖本文件**(06 §6.2)。
// =============================================================================

import {
    BRIDGE_FUNCTIONS,
    BRIDGE_EVENTS,
    PENDING_FUNCS,
} from "../../web/shared/bridge.js";
import { DESIGN } from "../../web/shared/design-box.js";
import { T } from "../../web/shared/i18n.js";
import {
    CHANNEL_COUNT,
    VERSION_COUNT,
    ENUMS,
    makeError,
    makeParams,
    makeSegments,
    makeWaveformTile,
    coverageRangesOf,
    vadPreviewOf,
    CHART_MODES,
    localizeDemoChannels,
} from "../../web/shared/mock-data.js";

// -----------------------------------------------------------------------------
// 0. 小工具(纯计算,不含任何契约形状)
// -----------------------------------------------------------------------------

/**
 * 过一次 JSON —— 真桥面本来就是 JSON 传输,mock 照做:
 * 返回值与事件载荷都不是内部对象的引用,UI 改了也污染不到 mock 的 state。
 */
function clone(v) {
    return v === undefined ? undefined : JSON.parse(JSON.stringify(v));
}

function isPlainObject(v) {
    return v !== null && typeof v === "object" && !Array.isArray(v);
}

/**
 * 自有键判定 —— 一律走 `Object.prototype.hasOwnProperty.call`。
 * 用 `key in obj` / `obj[key]` 会把原型链上的键当成命中:UI 传来的 id 与查询串是**外部输入**,
 * `setParam("constructor", …)`、`?scenario=toString` 这类值就能骗过「表里有没有这个名字」的判断。
 */
function hasOwn(obj, key) {
    return Object.prototype.hasOwnProperty.call(obj, key);
}

/** 深合并:普通对象递归,数组与标量整体替换(与 mock-data 的 mergeDeep 同口径)。 */
function mergeDeep(base, patch) {
    if (!isPlainObject(patch)) return base;
    for (const key of Object.keys(patch)) {
        const v = patch[key];
        if (isPlainObject(v) && isPlainObject(base[key]))
            mergeDeep(base[key], v);
        else base[key] = v;
    }
    return base;
}

function clamp(x, lo, hi) {
    return x < lo ? lo : x > hi ? hi : x;
}

function isFiniteNumber(v) {
    return typeof v === "number" && Number.isFinite(v);
}

/** 夹取成整数(契约 §0.8 第 2 条:越界一律夹取或拒绝,绝不崩溃)。 */
function clampInt(v, lo, hi, fallback) {
    if (!isFiniteNumber(v)) return fallback;
    return clamp(Math.round(v), lo, hi);
}

function round(x, n = 2) {
    const p = 10 ** n;
    return Math.round(x * p) / p;
}

/** u16 位图 → 通道号数组(bit0=ch1 … bit14=ch15,bit15 保留,契约 §0.2 第 5 条)。 */
export function channelsOfMask(mask) {
    const out = [];
    for (let ch = 1; ch <= CHANNEL_COUNT; ch++) {
        if ((mask >>> (ch - 1)) & 1) out.push(ch);
    }
    return out;
}

/** 通道号数组 → u16 位图。 */
export function maskOfChannels(list) {
    let mask = 0;
    for (const ch of list) mask |= 1 << (ch - 1);
    return mask >>> 0;
}

// -----------------------------------------------------------------------------
// 0b. 覆盖区间代数(coverage 预览缓存的纯计算面;T33 Wave 2 / T32 遗留批)
// -----------------------------------------------------------------------------
// `{startS, endS}[]`(升序、互不重叠)上的并集/差集/求交 —— 供 §1.5 affectedOf
// 的「range ∩ coverage」口径、§1.24 clearCoverage 的真扣除、§1.27 requestWaveform
// 的 covered 位与 §2.7 captureProgress 增量共用同一份缓存讲同一个故事。

/** 并入一批区间(captureProgress.addedRanges 的缓存写入)。 */
export function unionRanges(ranges, added) {
    const all = [...(ranges || []), ...(added || [])]
        .filter((r) => r && isFiniteNumber(r.startS) && r.endS > r.startS)
        .sort((a, b) => a.startS - b.startS);
    const out = [];
    for (const r of all) {
        const last = out[out.length - 1];
        if (last && r.startS <= last.endS) {
            last.endS = Math.max(last.endS, r.endS);
        } else {
            out.push({ startS: r.startS, endS: r.endS });
        }
    }
    return out;
}

/** 扣掉 `[startS, endS)`(clearCoverage 的真扣除)。 */
export function subtractRange(ranges, startS, endS) {
    const out = [];
    for (const r of ranges || []) {
        if (r.endS <= startS || r.startS >= endS) {
            out.push({ ...r });
            continue;
        }
        if (r.startS < startS) out.push({ startS: r.startS, endS: startS });
        if (r.endS > endS) out.push({ startS: endS, endS: r.endS });
    }
    return out;
}

/** `[startS, endS)` 与区间表有无交集(affectedOf 的段级判定)。 */
export function overlapsRanges(ranges, startS, endS) {
    for (const r of ranges || []) {
        if (r.endS > startS && r.startS < endS) return true;
    }
    return false;
}

/** 区间表覆盖总长(秒;coveragePct 重算)。 */
function coveredLenOf(ranges) {
    let sum = 0;
    for (const r of ranges || []) sum += Math.max(r.endS - r.startS, 0);
    return sum;
}

// -----------------------------------------------------------------------------
// 1. ParamID 面(契约 §1.12-§1.14)
// -----------------------------------------------------------------------------
//
// 可**读**的 id 全集直接取 `makeParams()` 造出来的 values 键集 —— 不在本文件里
// 重抄一遍 `v{v}_t{tt}_*` 的拼法(那就成了第二真源)。可**写**的子集按契约的
// 「不在本通道」行剔除每轨 pan/vol:它们由引擎打印头驱动,UI 只读不写。

const PAN_OR_VOL_ID = /_(pan|vol)$/;

/** 每轨 id 的前缀(`v{v}_t{tt}_`);剥掉它就得到「哪个旋钮」。 */
const PER_TRACK_PREFIX = /^v\d+_t\d{2}_/;

/**
 * params-v0 的「范围」列(§1.12-§1.14 可驱动 ParamID 全集逐字):
 * 全局三件 + 每轨两件。`int:true` = step 1 的整数档,先取整再夹取。
 * 轨 `pan`/`vol` 不在此表 —— 它们根本不进 gesture 通道(`isWritableParamId` 已挡在前面)。
 */
const GLOBAL_PARAM_RANGE = Object.freeze({
    width: { lo: 0, hi: 150 },
    ms_balance: { lo: -100, hi: 100 },
    lead_select: { lo: 0, hi: 15, int: true },
});
const PER_TRACK_PARAM_RANGE = Object.freeze({
    width: { lo: 0, hi: 100 },
    freeze: { lo: 0, hi: 3, int: true }, // bit0=pan / bit1=vol(J65)
});

/**
 * [SL-241] 全局参数 id(= 上表的键集,不另抄一份):**与版本无关**,没有 `v{n}_` 前缀。
 * `setVersionActive` 按版本换参数面时要把它们盖回去,见那里的注释。
 */
const kGlobalParamIds = Object.freeze(Object.keys(GLOBAL_PARAM_RANGE));

/** 该 id 是否属于 gesture 三段式可驱动的参数面(否则一律 `{ok:false, reason:"badArg"}`)。 */
function isWritableParamId(values, id) {
    return (
        typeof id === "string" && hasOwn(values, id) && !PAN_OR_VOL_ID.test(id)
    );
}

/**
 * 按 params-v0 的范围夹取(契约 §0.8 第 2 条:越界**夹取或拒绝**,绝不静默照收)。
 * 表外的 id 原样返回 —— 调用方已用 `isWritableParamId` 把 id 限死在上面两张表里,
 * 这条只是不让将来新增 id 时悄悄走到 undefined 上。
 */
function clampParamValue(id, value) {
    const knob = id.replace(PER_TRACK_PREFIX, "");
    const spec = hasOwn(GLOBAL_PARAM_RANGE, id)
        ? GLOBAL_PARAM_RANGE[id]
        : hasOwn(PER_TRACK_PARAM_RANGE, knob)
          ? PER_TRACK_PARAM_RANGE[knob]
          : null;
    if (!spec) return value;
    return spec.int
        ? clamp(Math.round(value), spec.lo, spec.hi)
        : clamp(value, spec.lo, spec.hi);
}

/**
 * 出厂默认参数一帧:键集仍取生成器(不手写 id),只把值换成契约默认档
 * (width 100 / ms_balance 0 / lead_select 0 / 每轨 width 100、freeze 0、pan 0、vol 0 dB)。
 * 供 `empty` fixture 用——空工程不该显示 15 轨的画像值。
 */
export function makeDefaultParams(versionActive = 1) {
    const frame = makeParams({ versionActive });
    for (const id of Object.keys(frame.values)) {
        frame.values[id] = /(^|_)width$/.test(id) ? 100 : 0;
    }
    return frame;
}

// -----------------------------------------------------------------------------
// 2. 事件通道 + 内部模型
// -----------------------------------------------------------------------------

function makeContext(role, world) {
    const snapshot = clone(
        role === "output" ? world.output.snapshot : world.input.snapshot,
    );

    // demo 轨名本地化(仅 mock 构建层;真实插件数据不经过这里 → 零误伤):
    // 把 demo 快照 channels[].label 换成当前语言的 demo.ch* 词条,四消费面
    // (轨列表 / wave 泳道轨头 / Lead Select / 改名框)读同一份,渲染层直接读 label。
    if (role === "output" && Array.isArray(snapshot.channels)) {
        snapshot.channels = localizeDemoChannels(
            snapshot.channels,
            (snapshot.ui && snapshot.ui.language) || "zh",
            T,
        );
    }

    const model = {
        role,
        fixture: world.fixture,
        // [SL-274] 场景名:目前只有 `diff-flood` 用它(见 recompute 的 makeSegments 调用),
        // 让重算那一帧的 `changed[]` 顶到封顶,页面的「N+」分支才可达。
        scenario: world.scenario ?? null,
        caps: clone(world.caps),
        durationS: world.durationS,
        /** §0.6:requestInitialState() 之前不推送任何事件。 */
        ready: false,
        transport: {
            timeS: world.transport.timeS,
            isPlaying: world.transport.isPlaying,
        },
        // [SL-270/PR 178] **宿主给不给走带位置**。默认 true = 正常宿主。
        // 置 false 复现的是 native 那条真实分支:`OutputEditor::emitPlayhead` 算
        // `timeS` 用 `pod.timeSamples >= 0 ? samplesToSeconds(...) : 0.0` —— 宿主给了
        // `isPlaying` 却**没给 `timeInSamples`** 时 `timeS` 恒 0.0,整个播放期
        // `scvb.playhead` 的载荷逐帧逐字相同,页面侧的 `samePlayhead` 于是一次
        // `requestRender` 都不排。只有 `ctl.setHostTimeAvailable` 写它(见那一条),
        // 页面与契约面一个字节都不知道它存在。
        hostTimeAvailable: true,
        // [J147] **宿主报的速度 / 拍号**(契约 §2.6 `bpm` / `timeSigNum` / `timeSigDen` / `ppq`)。
        // null = 宿主不给(页面按秒显示)。初值取 world.caps.hostTempo(`?tempo=` 可覆写,
        // 见 state-driver 的 parsePreviewQuery);运行中只有 `ctl.setHostTempo` 写它。
        // 拍位置按一张两段的速度表造:可选的 `pre: {untilS, bpm}` = 「untilS 秒之前是另一个速度」,
        // 缺省即「从 0 秒起恒速」(ppq = 秒 × bpm / 60)。停着时用 `setHostTempo` 换一张表 =
        // 用户在宿主里改了速度表(同一时刻的拍位置 / 速度变了,页面据此作废旧观察)。
        hostTempo: world.caps.hostTempo ? { ...world.caps.hostTempo } : null,
        // [J157] §1.37 拖动预览此刻在「音频」里的那份({version, points} | null)。只有
        // previewPanCurve / setPanCurve 写它;页面与契约面不读(预览不回推任何事件)。
        panCurvePreview: null,
        snapshot,
        // conn / config 与快照共用同一对象,写一处两处同步(契约 §1.1/§3.1 语义行:
        // 快照的 conn/config 子树与事件载荷不得各自漂移)。
        conn: snapshot.conn,
        config: role === "input" ? snapshot.config : null,
        // claim 只在 §4.1 `scvb.state` 里,**不在 §3.1 快照字段集**(A-30 对齐后仍是两个
        // 字段集:快照给 channel_id/group_id/role/conn/config/ui/version)。所以它单独存,
        // 绝不写进 model.snapshot —— 否则 requestInitialState() 会多回一个契约没登记的键。
        claim: role === "input" ? world.input.claim || "unassigned" : null,
        // §4.1 `abi_remote`:探测不到对端就**没有这个字段**(不发哨兵)。
        abiRemote: role === "input" ? world.input.abiRemote : undefined,
        params: role === "output" ? clone(world.output.params) : null,
        // [SL-241] 参数面是**按版本**分开的一份份,不是「切到哪一版就现造一帧画像值」。
        // 契约:`copyVersion` **零参数写入**(03 §5.3;生产路径由 `tests/host/test_host_harness.cpp`
        // 的 `HOST SL-510`「参数面逐位不变」钉),而引擎打印头只驱动**当前激活
        // 版本**那 63 个 id。于是一个刚复制出来、还没播过的版本,它的 pan/vol 就是出厂
        // 默认(pan 居中 / vol 0dB)—— 这正是用户实测「复制版本切进去 15 轨齐刷刷居中,
        // 一播放又全对」的数据面成因。
        // 原先 `setVersionActive` 每次都 `makeParams({versionActive})` 现造一帧带 DEMO_TRACKS
        // 画像值的参数面,于是 preview 里这一幕**根本重现不出来**,SL-211/SL-229 两卡的
        // 验收都是在一个不会犯病的 mock 上做的 —— mock 盖住真机的第五次(前四次:
        // intervals / vadP / locked / timing)。这张表把它对齐:只有 fixture 那一版
        // (= 世界给的 world.output.params)带值,其余版本未被驱动过就是出厂默认。
        paramsByVersion: new Map(),
        groupsOnline: world.groupsOnline,
        segVersion: role === "output" ? world.output.segments.version : 1,
        segByCh: new Map(),
        coveragePct: new Map(),
        // coverage 预览缓存(T32 遗留批,T33 Wave 2 落地):ch → {startS,endS}[]。
        // 初值 = fixture 覆盖画像;captureProgress 的 addedRanges 增量并入;
        // clearCoverage 真扣除。affectedOf(§1.5「range ∩ coverage」)与
        // requestWaveform 的 covered 位都从这里读,三处讲同一个故事。
        coverageRanges: new Map(),
        errors: clone(world.errors[role] || []),
        timers: new Set(),
        // [J87] 布防时是不是**由我们**替用户打开的 01 采集(与真桥
        // `OutputRuntimeState::recaptureAutoEnabledCapture` 同名同义)。撤防只在这一位为真
        // 且采集仍开着时才关回去 —— 布防前本来就开着的保持开。
        recaptureAutoEnabledCapture: false,
        // [J146] 当前拖动档预览(null = 不在预览中):{startS, endS, byCh: ch → {mask, spans}}。
        vadPreview: null,
        // [J146] 上一次**落地**的分析用的 VAD 参数(null = 还没分析过 ⇒ vad 列取 fixture 原样)。
        // native 的 vad 列读的是分析写下的 vadP,它随那一趟的参数走;mock 原先恒按 fixture 乐句画,
        // 于是「松手落地后 VAD 列 = 拖动时预览的那一份」在 preview 里不成立(落地那一下会跳回去)。
        analyzedVad: null,
    };

    if (role === "output") {
        for (const entry of clone(world.output.segments.channels)) {
            model.segByCh.set(entry.ch, entry);
        }
        for (const entry of world.output.coverage || []) {
            model.coveragePct.set(entry.ch, entry.coveragePct);
            // 覆盖率 >0 的轨才有区间画像;empty fixture(0%)保持空表
            model.coverageRanges.set(
                entry.ch,
                entry.coveragePct > 0
                    ? coverageRangesOf(entry.ch, model.durationS)
                    : [],
            );
        }
    }

    // ---- 事件分发(与 window.__JUCE__.backend.addEventListener 同形)-------------
    const listeners = new Map();
    const lastSent = new Map();
    const readyCbs = [];
    const allowedEvents = new Set(BRIDGE_EVENTS[role]);

    function addEventListener(name, cb) {
        if (typeof cb !== "function") {
            throw new TypeError("mockBackend.addEventListener:cb 必须是函数");
        }
        let list = listeners.get(name);
        if (!list) {
            list = [];
            listeners.set(name, list);
        }
        list.push(cb);
    }

    function emit(name, payload) {
        if (!allowedEvents.has(name)) {
            throw new RangeError(
                `mock 后端:事件名 ${JSON.stringify(name)} 不在 ${role} 侧名表内(契约 §7)`,
            );
        }
        // §0.6 门控:UI 调 requestInitialState() 之前一个事件都不发。
        if (!model.ready) return false;
        if (name === "scvb.captureProgress") {
            for (const entry of payload.channels || []) {
                model.coveragePct.set(entry.ch, entry.coveragePct);
                // 预览缓存:本帧新增覆盖并入区间表(affectedOf / requestWaveform 同源)
                if ((entry.addedRanges || []).length) {
                    model.coverageRanges.set(
                        entry.ch,
                        unionRanges(
                            model.coverageRanges.get(entry.ch),
                            entry.addedRanges,
                        ),
                    );
                }
            }
        }
        const list = listeners.get(name);
        if (!list || list.length === 0) return false;
        // 直发的一帧也记账,与 `emitIfChanged` 的「值未变不发」(§0.4)对齐:写函数刚经
        // emit 推过一份 conn/params,driver 的周期 diff-then-emit 就不该在 250ms 后把
        // 同一份载荷再推一次。记账**必须**在上面的 §0.6 门控之后 —— 门控期记账会把
        // 门控解除后的「首帧必发」(§0.4 第 3 条)自己抑制掉(见 emitIfChanged 的注释)。
        const json = JSON.stringify(payload);
        const frozen = json === undefined ? undefined : JSON.parse(json);
        lastSent.set(name, json);
        for (const cb of list.slice()) cb(frozen);
        return true;
    }

    /** §0.4「值未变不发」——params/conn/groups 等周期事件走这一口。 */
    function emitIfChanged(name, payload) {
        // §0.6 门控期**不记账**。driver 的周期定时器在页面调 requestInitialState() 之前
        // 就已经在跑(灰模现状:页面根本不调,靠 driver 1.5s 后兜底代调),那几拍一个都
        // 发不出去;若照样写进 lastSent,门控解除后的「首帧必发」(§0.4 第 3 条)会被
        // 自己那几拍的记账悄悄抑制 —— 实测症状:Input 侧只剩 scvb.state,conn/config/groups
        // 三个首帧全丢,Output 侧丢 conn/groups(连接 pill 与状态灯永远点不亮)。
        if (!model.ready) return false;
        const key = JSON.stringify(payload);
        if (lastSent.get(name) === key) return false;
        lastSent.set(name, key);
        return emit(name, payload);
    }

    function later(ms, fn) {
        const id = setTimeout(() => {
            model.timers.delete(id);
            fn();
        }, ms);
        model.timers.add(id);
        return id;
    }

    function markReady() {
        if (model.ready) return;
        model.ready = true;
        // 首帧必发(§0.4 第 3 条)由 driver 负责编排;这里只广播「可以发了」。
        for (const cb of readyCbs.slice()) cb();
    }

    // ---- range / PRINT 判定(契约 §5.3 / §2.6)---------------------------------

    /**
     * 宿主循环区 —— 「有没有」的唯一判据。
     * 不只看 `loopAvailable` 开关:world 组装出错或宿主瞬态给了半个窗口时,`caps.loop`
     * 可能缺失/不是有限数,读 `loop.startS` 就成了 undefined 顺着 patchState 写进 state。
     * 拿不到完整窗口一律当「宿主没提供」(调用方据此回 `{ok:false,reason:"noLoop"}`)。
     */
    function loopWindow() {
        const loop = model.caps.loopAvailable ? model.caps.loop : null;
        if (!isPlainObject(loop)) return null;
        return isFiniteNumber(loop.startS) && isFiniteNumber(loop.endS)
            ? loop
            : null;
    }

    /** 播放头是否落在 `global.range` 内。follow 恒 true(§5.3:follow 无界)。 */
    function inRangeAt(tS) {
        if (role !== "output") return true;
        const range = model.snapshot.global.range;
        if (range.mode === "follow") return true;
        if (range.mode === "daw_loop") {
            const loop = loopWindow();
            if (!loop) return true; // 宿主 loop 瞬态缺失:保持最后有效值,不回退档位
            return tS >= loop.startS && tS < loop.endS;
        }
        return tS >= range.start_s && tS < range.end_s;
    }

    /** PRINT 三与条件(§1.9/§5.6):输出 ON ∧ 播放中 ∧ 在 range 内。 */
    function isPrinting() {
        if (role !== "output") return false;
        return (
            model.snapshot.global.output_enabled === true &&
            model.transport.isPlaying === true &&
            inRangeAt(model.transport.timeS)
        );
    }

    // ---- state 回推 -----------------------------------------------------------

    /** Output/Input 快照 → `scvb.state` 全量帧(去掉快照专属键,补 `full`)。 */
    function fullStatePayload() {
        const s = clone(model.snapshot);
        if (role === "output") {
            delete s.session_guid;
            delete s.version;
            delete s.guide_seen_global;
            delete s.tour_seen_global;
            delete s.host; // [J150] 快照专属(§1.1),真桥的 §2.1 事件里没有它
            delete s.conn;
            return { full: true, ...s };
        }
        // §4.1 载荷 = 快照的部分字段 + claim(claim 不在快照里,见 model.claim 注释)。
        // `abi_remote` 探测不到时**字段不存在**(不发哨兵)。
        return {
            channel_id: s.channel_id,
            group_id: s.group_id,
            claim: model.claim,
            abi: s.version.abi,
            ...(model.abiRemote === undefined
                ? {}
                : { abi_remote: model.abiRemote }),
            ui: s.ui,
        };
    }

    /** 写内部 state 并推增量帧(Output 带 `full:false`;Input 无 full 字段)。 */
    function patchState(patch) {
        if (role === "input" && ("claim" in patch || "abi_remote" in patch)) {
            // claim 与 abi_remote 都只在 §4.1 事件里、不属 §3.1 快照字段集:记在 model 上,不并进快照。
            if ("claim" in patch) model.claim = patch.claim;
            if ("abi_remote" in patch) model.abiRemote = patch.abi_remote;
            const rest = { ...patch };
            delete rest.claim;
            delete rest.abi_remote;
            mergeDeep(model.snapshot, rest);
        } else {
            mergeDeep(model.snapshot, patch);
        }
        const frame = role === "output" ? { full: false, ...patch } : patch;
        // [SL-357] **默认异步** —— 与真桥同形:写的回执先到,状态由后续的 `scvb.state`
        // 帧带回来。`caps.syncStateEcho`(scenario=sync-state-echo)是逃生口,给确实要旧
        // 语义的套用,禁忌写在 state-driver.js 那个 cap 旁边。(SL-354 时默认是同步、
        // 上一版靠 `slowStateEcho` 才异步 —— 本卡把默认翻过来并删掉了那个开关。)真桥同形的含义:
        // 延后走本文件统一的定时器入口 `later(…)`(受 driver 的时钟控制),
        // 不用 queueMicrotask:微任务会在同一个 await 链里跑完,差就又没了。
        if (model.caps && !model.caps.syncStateEcho) {
            // 延时取 **250ms = 4Hz 的一帧**,不是 0。app.js 的 `requestRender()` 是 rAF
            // 合帧的,`later(0)` 会**赶在那一帧之前**把新值送到 —— 那样「UI 在
            // 收到写回执时读到的是旧值」这个差就不存在了,①② 又复现不出来。本卡实测:
            // 用 0 时删除式全绿(判据看着接住了,其实是缺陷压根没被造出来)。
            later(250, () => emit("scvb.state", frame));
            return;
        }
        emit("scvb.state", frame);
    }

    // ---- 段表(§2.8)-----------------------------------------------------------

    function segmentsOf(ch) {
        const entry = model.segByCh.get(ch);
        return entry ? entry.segments : [];
    }

    /** 重排 segIdx —— 契约 §2.8:每次事件后 0 基重新编号。 */
    function renumber(list) {
        list.forEach((seg, i) => {
            seg.segIdx = i;
        });
        return list;
    }

    /**
     * [J152] §2.7 的**全量例外帧**(mBridgeReady 后首帧 / clearCoverage 受理后):不看走带,
     * 15 轨全带。与 native `captureProgressFrame(…, forceFull=true)` 同形:
     *   · `addedRanges` = 该轨当前的全部覆盖区间(native 在这两个时刻基线都是空的,增量 = 全部);
     *   · `coveragePct` = 该轨当前覆盖率;没采过的轨报 0,不是缺席。
     * 覆盖率的分母沿用 mock 自己的口径(fixture 画像;clearCoverage 按 durationS 重算),
     * 不复刻 native 的分母窗口 —— 那一半由 `HOST J152` 在真 processor 上钉。
     */
    function fullCaptureProgressPayload() {
        return {
            channels: allChannels().map((ch) => ({
                ch,
                addedRanges: clone(model.coverageRanges.get(ch) || []),
                coveragePct: model.coveragePct.get(ch) ?? 0,
            })),
        };
    }

    /**
     * 用内部段表拼一帧 `scvb.segments`。
     * 容器与字段全部照 §2.8;段对象本身一律是生成器造的(或生成器产物的就地编辑),
     * 本函数不新造段字段。
     */
    function segmentsPayload(reason, chList, keptOverride) {
        const channels = chList
            .map((ch) => model.segByCh.get(ch))
            .filter(Boolean)
            .map((entry) => clone(entry));
        let kept = 0;
        let total = 0;
        for (const entry of channels) {
            total += entry.segments.length;
            for (const seg of entry.segments) {
                // §2.8 词条:kept = 「手动编辑/**锁定**段已保留」计数 —— `set_locked` 把
                // 一条 auto 段锁上后它同样免疫重分析,故判据是「用户段 ∪ 锁定段」。
                if (isProtectedSegment(seg)) kept++;
            }
        }
        // 重算类事件由调用方给准确的「本次保留了几段」(上面这份是全表口径的计数)。
        if (Number.isInteger(keptOverride)) kept = keptOverride;
        // 首帧快照/切版本是「全量给到」而非「改了多少」(与 mock-data 的 isFullDump 同口径)
        const isFullDump = reason === "snapshot" || reason === "versionActive";
        return {
            version: model.segVersion,
            reason,
            channels,
            diff: {
                kept,
                changed: [],
                added: isFullDump ? total : 0,
                removed: 0,
            },
        };
    }

    /**
     * 重分析免疫判定(J34 / ADR-008 v1.1):用户段与锁定段都不被重算结果覆盖。
     * `clearManual:true` 只把**未锁定**的用户段 `origin` 重置后交给重算,
     * `locked===true` 段照旧免疫(契约 §1.6:「须先逐段解锁」)。
     */
    function isProtectedSegment(seg, clearManual = false) {
        if (seg.locked === true) return true;
        return clearManual ? false : seg.origin !== "auto";
    }

    /**
     * 重算结果 ← 旧段表的合并(重分析语义,见文件头「重分析语义已按 J34 建模」)。
     *
     * [SL-242] **范围是这条建模的一部分**,此前整个缺席:mock 不论 scope 给没给
     * `startS`/`endS`,一律拿生成器的整轨产物去合并 —— 也就是「每次 analyze 都是全轨
     * 重算」。真桥那一侧 `applyAnalysisSegments` 一直有 `outsideRange` 那一支(局部
     * 重分析只对「轨 × 时间区间」失效,范围外的既有段逐字节保留)。两侧口径分叉的后果
     * 不是「mock 少建模了一件事」,而是**段级/选区级 clearManual 的作用域回归在冒烟里
     * 恒绿** —— 这正是 SL-242 那条路上冒烟没拦住的原因(mock 说谎第 5 次)。
     *
     * 口径逐条对齐 native:
     *   · 保留 = 受保护(用户段 ∪ 锁定段)**或**完全落在范围外(`t1S <= startS ||
     *     t0S >= endS`,半开区间,与 native 的 `sg.t1 <= rangeStart || sg.t0 >= rangeEnd`
     *     逐字同形);
     *   · 新段只取**完全落在范围内**的那些。[SL-399 后**已知 deviation**] native 现在按**写回窗裁切**
     *     跨窗的产出段(`OutputProcessor.cpp` 的 `clippedT0/clippedT1`),而这里只收
     *     **完全落在范围内**的整段、跨窗的整段丢弃 ⇒ 选区边缘那一小截 preview 与真桥**不同形**
     *     (preview-only;要同形得在这里也裁,连带 `smoke-mock` 的段数期望一起动,末推不开,
     *     登记为已知差异)。生成器不知道范围,所以这道夹取仍然必要。
     *   · `kept` 计数只算**与范围相交的受保护段**:§2.8 的 {k} 是「本次保留了几个手动/
     *     锁定段」,范围外的段压根不在本次作用面里,算进去会让预览行的数与事后 diff 对不上
     *     (`affectedOf` 的 `manualKept` 也是按相交算的)。
     *
     * @param {number} startS 范围起(秒);缺省 -Infinity = 不限
     * @param {number} endS   范围止(秒);缺省 +Infinity = 不限
     * @returns {{merged:object[], kept:number}} `kept` = 本次保留的、与范围相交的用户/锁定段数。
     */
    function mergeReanalyzed(
        oldList,
        freshList,
        clearManual,
        startS = -Infinity,
        endS = Infinity,
    ) {
        const outside = (s) => s.t1S <= startS || s.t0S >= endS;
        const kept = oldList.filter(
            (s) => isProtectedSegment(s, clearManual) || outside(s),
        );
        // 重算产物一律是**分析产出**:origin 归 auto、locked 归 false。
        // (生成器为了让首帧好看会掺几条 user_edited/user_created,那是「上次留下的用户段」
        //  的画像,不该被当成本次算出来的东西二次冒充成保留段。)
        const fresh = freshList
            .filter((s) => s.t0S >= startS && s.t1S <= endS)
            .map((s) => ({
                ...s,
                origin: "auto",
                locked: false,
            }));
        // 重叠处理:保留段优先,与之相交的新段**整段丢弃**。
        // (裁掉重叠部分会造出生成器没产过的半截段——边界、响度、diff 三处都要跟着补算;
        //  丢弃只需一次相交判定,且时间轴上不会出现两段抢同一区间,故取丢弃。)
        const survivors = fresh.filter(
            (s) => !kept.some((k) => s.t0S < k.t1S && k.t0S < s.t1S),
        );
        const merged = kept
            .concat(survivors)
            .sort((a, b) => a.t0S - b.t0S || a.t1S - b.t1S);
        return {
            merged: renumber(merged),
            kept: kept.filter((s) => !outside(s)).length,
        };
    }

    /**
     * 用生成器重算给定轨的段表(analyze / VAD/分段松手档 / 版本切换 / 版本复制共用)。
     * `store:false` 用于「结果不属当前激活版本」的情形(copyVersion 到非激活版本):
     * 事件照发(载荷带 `version`),但内部显示用的段表不被换掉。
     * `reanalysis:true` 走上面的合并(保护用户段);版本切换/复制**不走** —— 那是「换出
     * 另一版本的曲线真身」,不是在同一版本上重算,整表替换才是对的(§1.9/§1.11)。
     * 返回的 `frame.diff.kept` 在合并档被改写成本次真实保留数(§2.8 的 {k})。
     */
    function regenerateSegments(
        version,
        reason,
        chList,
        {
            store = true,
            reanalysis = false,
            clearManual = false,
            // [SL-242] 局部重分析的范围(秒)。缺省 ±∞ = 不限 —— 松手档(vad /
            // segmentation)与版本切换/复制走的就是这一档,行为与修复前逐字相同。
            startS = -Infinity,
            endS = Infinity,
            // [SL-399] **写回集**(= 请求的 `tracksMask`)。缺省 null = chList 全体都写。
            // 传了它而某轨不在里面时,该轨**只进帧、不写回**:真桥的 `applyAnalysisSegments`
            // 按 `inWriteMask` 跳过它,但分析帧仍以 `kAllTracksMask` 全量推
            // (`OutputEditor.cpp` 的 `emitSegments(…, kAllTracksMask)`),载荷里带的是它
            // **当时那一份**段表。本参数就是为了让 preview 与那条同形(#256 复审第 6 轮记账)。
            writeChannels = null,
        } = {},
    ) {
        // [SL-274] `diff-flood` 场景下让 `changed[]` 顶到封顶(200):常态素材只出 29 条,
        // 页面那条「顶到封顶就印 N+」的分支到不了(#179 复审【重要】)。默认档零影响 ——
        // 不开这个场景时第四个实参是 `{ diffFillToCap: false }`,与不传逐字等价。
        const frame = makeSegments(version, reason, chList, {
            diffFillToCap: model.scenario === "diff-flood",
        });
        if (store) {
            let kept = 0;
            for (const entry of frame.channels) {
                if (reanalysis) {
                    if (writeChannels && !writeChannels.includes(entry.ch)) {
                        // 上下文轨:段表一个字节不动。载荷取自 `segByCh`(`segmentsPayload` 按
                        // ch 现取),所以这里**跳过写入即等价** —— 帧里带的就是它既有那一份,
                        // 与真桥「计算集里的非写回轨照旧下发」同形。
                        continue;
                    }
                    const merged = mergeReanalyzed(
                        segmentsOf(entry.ch),
                        clone(entry.segments),
                        clearManual,
                        startS,
                        endS,
                    );
                    kept += merged.kept;
                    model.segByCh.set(entry.ch, {
                        ...clone(entry),
                        segments: merged.merged,
                    });
                } else {
                    model.segByCh.set(entry.ch, clone(entry));
                }
            }
            model.segVersion = version;
            if (reanalysis) {
                frame.diff.kept = kept;
                // [R1] 帧轨集恒全量(与真桥同形),但 diff 的**三件套只算写回集**。
                // 真桥那侧 `emitSegments(…, kAllTracksMask)` 走的是真 diff
                // (`SegmentDiff::changedAtDisplayPrecision`):上下文轨一个字节没动 ⇒ 一条都不报。
                // 原先只对齐了「帧轨集」这一半,窄 scope 下每一帧都会为**没被写回**的上下文轨
                // 报出改动条目,而 `added`/`removed` 是 `total`(帧内段数)的哈希 ⇒ 跟着一起变大。
                // 那是「preview 与真机同形」修好一半、另一半反向拉大的回归,受影响的是工具栏那个
                // 「N 处改动」的读数。判据见 `smoke-mock.mjs` 的分析帧一节(删掉本段即红)。
                if (writeChannels) {
                    frame.diff.changed = frame.diff.changed.filter((c) =>
                        writeChannels.includes(c.ch),
                    );
                    // ⚠ **只对齐了轨维;范围维没有**(deepseek 复审①,已知 deviation、不做区间过滤):
                    // `changed[]` 是 `mock-data.js` 在**整条时间线**上按 `(ch*3+i)%17` 登记的
                    // (那里没有 `startS/endS` 的概念)⇒ 写回轨落在 scope **窗外**的段照样在
                    // `changed[]` 里;真桥那侧窗外段两侧逐字节相同,`diffTrackInto` 天然不产条目。
                    // 上面这两行只保证「被点名的轨都在写回集内」,不保证「被点名的段都在窗内」。
                    // 影响面仅 preview(`web-preview/` 不参与构建),要真对齐得按段 `t0S/t1S`
                    // 与 `[startS,endS)` 求交后再过滤(计数断言会跟着动)—— 本卡只记账。
                    //
                    // `added`/`removed` 拿**只含写回集**的那一趟生成器重算,而不是在这里自己
                    // 拼一个哈希 —— 那两个数的唯一真源是 `mock-data.js` 里对 `total` 的
                    // `hash32(0x8201/0x8202, …)`,复刻一份就是第二把尺子。
                    if (writeChannels.length > 0) {
                        const writeFrame = makeSegments(
                            version,
                            reason,
                            writeChannels,
                            { diffFillToCap: model.scenario === "diff-flood" },
                        );
                        frame.diff.added = writeFrame.diff.added;
                        frame.diff.removed = writeFrame.diff.removed;
                    } else {
                        // 写回集为空(理论上受理不了,`affectedOf` 空轨即回 {ok:false}):
                        // 没有轨会被改 ⇒ 三个数都是 0,不发「看不见的改动」。
                        frame.diff.added = 0;
                        frame.diff.removed = 0;
                    }
                }
            }
        }
        return frame;
    }

    /**
     * 重算类事件的一帧:段表取**内部模型**(合并后的后置状态),
     * diff 的增删改明细沿用生成器算出的那份,`kept` 用本次真实保留数。
     */
    function emitRecomputedSegments(reason, chList, frame) {
        const payload = segmentsPayload(reason, chList, frame.diff.kept);
        payload.diff.changed = frame.diff.changed;
        payload.diff.added = frame.diff.added;
        payload.diff.removed = frame.diff.removed;
        emit("scvb.segments", payload);
    }

    function allChannels() {
        return Array.from({ length: CHANNEL_COUNT }, (_, i) => i + 1);
    }

    // [SL-400] 上一次**真的下发出去**的那一帧里 `hostEcho` 是什么(与 native 的
    // `OutputEditor::lastHostEchoSent_` 同名同义)。判据见 `printedParamsDiff`。
    let lastHostEchoSent = false;

    const ctl = {
        role,
        fixture: model.fixture,
        model,
        emit,
        emitIfChanged,
        addEventListener,
        isReady: () => model.ready,
        onReady(cb) {
            readyCbs.push(cb);
            if (model.ready) cb();
        },
        /** driver 每帧同步走带位置;mock 据此算 inRange 与 PRINT。 */
        setTransport({ timeS, isPlaying }) {
            if (isFiniteNumber(timeS)) model.transport.timeS = timeS;
            if (typeof isPlaying === "boolean")
                model.transport.isPlaying = isPlaying;
        },
        isPrinting,
        inRangeAt,
        /**
         * [SL-270/PR 178] **预览专用**开关,不在桥面契约里(它挂在 `ctl` 上,不在 mock
         * 的契约函数表上,与 `setTransport` 同一层)。关掉 = 复现「宿主给 isPlaying
         * 却不给 timeInSamples」的那类宿主,见 `model.hostTimeAvailable` 的头注。
         * 页面级用例靠它把「播放期一次 render 都不排」变成可复现的一幕。
         */
        setHostTimeAvailable(on) {
            model.hostTimeAvailable = on !== false;
        },
        /**
         * [J147] **预览专用**开关(同 `setHostTimeAvailable`,不在桥面契约里):
         * `{bpm, num, den, pre?: {untilS, bpm}}` = 宿主从下一帧起按这张速度表报;`null` = 宿主不报。
         */
        setHostTempo(t) {
            model.hostTempo =
                t && Number.isFinite(t.bpm)
                    ? {
                          bpm: t.bpm,
                          num: t.num,
                          den: t.den,
                          pre: t.pre
                              ? { untilS: t.pre.untilS, bpm: t.pre.bpm }
                              : null,
                      }
                    : null;
        },
        /** §2.6 的可选字段:宿主提供 loop 才出现,缺失即字段不存在(不发哨兵)。 */
        playheadOverrides(tS) {
            // 宿主不给走带位置时,native 侧 timeS 恒 0.0 —— 连同 inRange 一起按 0 算,
            // 载荷才真的逐帧逐字相同(只改 timeS 而 inRange 还跟着真位置走的话,
            // `samePlayhead` 照旧判不同,那就不是要复现的那一幕了)。
            // ⚠ 开关**开着**时一个字节都不许改:`timeS` 的四舍五入归 `makePlayhead`,
            // 这里再写一次会把未取整的累加值盖回去(逐字节对拍当场漂)。
            const t = model.hostTimeAvailable ? tS : 0;
            const loop = loopWindow();
            const extra = { inRange: inRangeAt(t) };
            if (!model.hostTimeAvailable) extra.timeS = 0;
            if (loop) {
                extra.loopStartS = loop.startS;
                extra.loopEndS = loop.endS;
            }
            // [J147] 与 native `hostTempoOf` 同口径:bpm 与拍号同进同出;ppq 另要求本帧有
            // 时间线(没有时 timeS 是填的 0,不能与它配对)。
            const ht = model.hostTempo;
            if (ht) {
                // 与载荷里的 timeS 配对:makePlayhead 把 timeS 取整到毫秒,这里用同一个值算,
                // 否则「拍位置 − 秒 × bpm / 60」会带上取整残差。
                const tMs = Math.round(t * 1000) / 1000;
                const pre = ht.pre || null;
                const before = !!pre && tMs < pre.untilS;
                extra.bpm = before ? pre.bpm : ht.bpm;
                extra.timeSigNum = ht.num;
                extra.timeSigDen = ht.den;
                if (model.hostTimeAvailable) {
                    extra.ppq = !pre
                        ? (tMs * ht.bpm) / 60
                        : before
                          ? (tMs * pre.bpm) / 60
                          : (pre.untilS * pre.bpm) / 60 +
                            ((tMs - pre.untilS) * ht.bpm) / 60;
                }
            }
            return extra;
        },
        fullStatePayload,
        segmentsPayload,
        fullCaptureProgressPayload,
        connPayload: () => clone(model.conn),
        configPayload: () => clone(model.config),
        paramsFullPayload() {
            return {
                ...clone(model.params),
                full: true,
                hostEcho: false,
                versionActive: model.snapshot.global.version_active,
            };
        },
        groupsPayload: () => ({ groups_online: model.groupsOnline }),
        /** fixture 的条件类事件(§0.4 第 3 条:不发空 error,只在条件成立时发)。 */
        pendingErrors: () => clone(model.errors),
        connectedChannels() {
            if (role !== "output") return [];
            return model.conn.channels
                .map((c, i) => ({ ch: i + 1, c }))
                .filter((x) => x.c.slotState === 2 && x.c.heartbeatFresh)
                .map((x) => x.ch);
        },
        /**
         * PRINT 态的引擎打印头 —— 用当前播放位置在段表上取值,回一帧
         * `scvb.params` 稀疏 diff(`hostEcho:true`,§0.5:UI 只更新显示、绝不回写)。
         *
         * [SL-400] **判据与 native 同一条**:值变了 **或** 回声位翻转 ⇒ 这一帧有内容
         * (`BridgeArgs.h` 的 `planParamsFrame()`;**上升沿** —— 真→假那半见下面那条 deviation,
         * mock 不发)。原先只看 `values`,于是「宿主在写、
         * 但写进去的值与当前相同」这一档(Cubase 起播 chase)在预览里**永远发不出帧** ——
         * 页面那把播放期闩锁也就永远武装不起来,而 E3 要断的正是「起播这一下徽标就该亮」。
         * 回声位在这里等价于「打印态」(native 那 600ms 新鲜窗在 mock 里的替身),所以
         * **离开打印态时归假** —— 否则第二次起播时它不是翻转,而是一直为真。
         */
        printedParamsDiff() {
            if (role !== "output") return null;
            if (!isPrinting()) {
                // ⚠ **已知 deviation(claude 复审③ / pr-agent ①,不补)**:native 的
                // `planParamsFrame` 在回声位**真→假**时照发一帧(`hostEcho:false`、
                // `values:{}`),mock 在这里只把记账位归假、**不发那一帧**。
                // 逐条核过下游:徽标/灰显的唯一消费入口 `hostEchoVisible()`
                // (`web/shared/host-echo.js`)只看 `hostEchoAt` 时间戳与播放期闩锁,
                // 而 `web/output/app.js` 的 `hostEchoAt` **只在 true 帧推进**(false 帧不重置)
                // ⇒ 熄灭靠窗口/闩锁,不靠这一帧。所以这是**保真度**差异、**无页面可见后果**;
                // 补发一帧反而会在 preview 里造出一条 native 有、页面零消费者的通路
                // (SL-357 的「时序同形」要的是同形,不是给死帧凑数)。
                lastHostEchoSent = false;
                return null;
            }
            const v = model.snapshot.global.version_active;
            const tS = model.transport.timeS;
            const values = {};
            for (const ch of allChannels()) {
                const seg = segmentsOf(ch).find(
                    (s) => tS >= s.t0S && tS < s.t1S,
                );
                if (!seg) continue;
                const p = `v${v}_t${String(ch).padStart(2, "0")}_`;
                if (model.params.values[`${p}pan`] !== seg.pan) {
                    values[`${p}pan`] = seg.pan;
                    model.params.values[`${p}pan`] = seg.pan;
                }
                if (model.params.values[`${p}vol`] !== seg.volDb) {
                    values[`${p}vol`] = seg.volDb;
                    model.params.values[`${p}vol`] = seg.volDb;
                }
            }
            // 值一个都没变**且**回声位没翻转 ⇒ 这一帧没内容(去重仍在)。
            if (Object.keys(values).length === 0 && lastHostEchoSent)
                return null;
            lastHostEchoSent = true;
            return { values, hostEcho: true, full: false, versionActive: v };
        },
        /** 停掉所有内部定时器(node 冒烟/页面卸载用)。 */
        dispose() {
            for (const id of model.timers) clearTimeout(id);
            model.timers.clear();
        },
    };

    return {
        role,
        model,
        ctl,
        emit,
        addEventListener,
        markReady,
        patchState,
        fullStatePayload,
        segmentsPayload,
        fullCaptureProgressPayload,
        regenerateSegments,
        emitRecomputedSegments,
        isProtectedSegment,
        segmentsOf,
        renumber,
        later,
        isPrinting,
        inRangeAt,
        loopWindow,
        allChannels,
    };
}

// -----------------------------------------------------------------------------
// 3. Output 后端 —— 契约 §1 的 35 个函数(顺序照 §7 manifest)
// -----------------------------------------------------------------------------

function buildOutputBackend(ctx) {
    const {
        model,
        ctl,
        emit,
        markReady,
        patchState,
        segmentsPayload,
        fullCaptureProgressPayload, // [J152] clearCoverage 受理后的全量例外帧
        regenerateSegments,
        emitRecomputedSegments,
        isProtectedSegment,
        segmentsOf,
        renumber,
        later,
        isPrinting,
        loopWindow,
        allChannels,
        // [SL-354] 真机时序场景要发一帧「过期的全量快照」,所以这里要拿得到它。
        // ⚠ 漏掉这一项的表现是**静默的**:`fullStatePayload is not defined` 在桥函数里抛,
        // 被 `call()` 的 try/catch 吞成 `console.warn` + 返回 null,UI 早退 —— 页面级冒烟
        // 只断 console.error 与未捕获异常,warn 不算,于是「写根本没落地」看起来像
        // 「判据没接住」。本卡实测栽过一次。
        fullStatePayload,
    } = ctx;

    const OK = () => ({ ok: true });
    const BAD_ARG = () => ({ ok: false, reason: "badArg" });
    const OBSERVER = () => ({ observer: true });

    /** §1.17 / §1.37 共用的点表校验(native 侧同样只有一份:BridgeArgs.h parsePanCurvePointsArg)。 */
    function panCurvePointsOk(points) {
        if (!Array.isArray(points) || points.length > 16) return false;
        for (const p of points) {
            if (
                !isPlainObject(p) ||
                !isFiniteNumber(p.angle) ||
                p.angle < -100 ||
                p.angle > 100 ||
                !isFiniteNumber(p.gain_db) ||
                !["bell", "shelf", "cut"].includes(p.shape) ||
                !isFiniteNumber(p.q) ||
                p.q <= 0 ||
                !["out", "left", "right"].includes(p.side ?? "out")
            ) {
                return false;
            }
        }
        return true;
    }

    /** 只读观察态(`second-output`):§5.6 的 `{observer:true}`。 */
    function readOnly() {
        return model.caps.readOnly === true;
    }

    /**
     * 宿主未提供时间线(§5.1 `noTimeline`):采集/输出开关在 observer 之外的拒绝分支。
     * [SL-509] 采集开关那一支只拒「打开」([J107]),见 `setCaptureEnabled`;输出开关两向都拒。
     */
    function noTimeline() {
        return model.caps.noTimeline === true;
    }

    /**
     * 分析 dry-run:只数 `range ∩ coverage` 内的段(§1.5,纯只读、不写 state)。
     * T33 Wave 2(T32 遗留批):补齐 §1.5 的 coverage 口径 —— 段除了与 scope
     * 相交,还必须与该轨 coverage 预览缓存(model.coverageRanges)相交才计数;
     * 没采到的区间里没有可重算的对象,`range ∩ coverage = ∅ ⇒ {0,0,0}`。
     *
     * 【SL-193】`tracks` 与 `intervals` 是**两个不同的量**,此前 mock 把它们绑在了
     * 同一个 `hit.length` 上(段一个都没有 ⇒ tracks 也是 0)。可 §1.5/§1.6 里:
     *   · `tracks`    = 范围内**有覆盖**的轨数 —— 这才是 §1.6 拒绝态「range ∩ coverage
     *                   = ∅」的承载量,与有没有段无关;
     *   · `intervals` = 会被重画的**已有段**数 —— 刚采完还没分析过时**本就该是 0**。
     * 绑在一起的后果:刚采完的素材 tracks=0 ⇒ UI 判 disabled ⇒ 首次分析永远点不动
     * (鸡生蛋),而 native 那侧 `tracks` 一直是照覆盖数的 —— 两边对不齐。
     * 拆开后与 `OutputProcessor::previewAnalysis` 逐条同口径。
     */
    function affectedOf(scope) {
        const mask =
            scope === "all" || scope === undefined || scope === null
                ? maskOfChannels(allChannels())
                : Number(scope.tracksMask) || 0;
        const chList = channelsOfMask(mask);
        let intervals = 0;
        let manualKept = 0;
        let tracks = 0;
        // ⚠ 与真桥的**已知**口径差(PR #112 评审建议②,登记在案、本卡不动):
        // 真桥对缺省 startS/endS 走 `analyzeAllRange`(rangeMode 显式档跟 global.range,
        // follow 档取 [0, 已采集末端]);这里取 ±∞ 且完全不看 range 档位。有覆盖时两侧
        // 受理结果一致,「一帧都没采到」与「manual 档窄范围」两种情形会分叉。
        // 要消掉它得连 `"all"` 字符串形一起按 range 档位重推,牵动多套冒烟,另开卡。
        //
        // [SL-242 复审【建议】⑤] 同一族再登记一条:**mock 不建模 hop 量化**。真桥的
        // `analyzeHopWindow` 把范围向内取整到 10ms 的 hop 网格,窄于一个 hop 的范围判空窗
        // ⇒ `{ok:false, affected:{0,0,0}}`;这里只按秒值 `overlapsRanges` 判有没有覆盖,
        // 窄范围照样受理。当前够不着(最小分段入参被 `OutputEditor.cpp` 夹在 [50,2000],
        // 下界 50ms 也比一个 hop 大五倍),但那个夹取一旦再放宽(下界那一侧),冒烟就会重演
        // 「预览绿、真跑拒」。
        // **不在 mock 里实现量化**是有意的:hop 网格是分析引擎的几何(kFeatHopMs),不是
        // 桥面契约的一部分,把这个 native 常量搬进来是本文件的第一处几何泄漏;而它能藏住的
        // 只有两端各 <10ms 的边角,藏不住作用域回归(那一层由 outsideRange 的建模守着)。
        //
        // 同一族的另一条(**先于** SL-190 就在,不是这次引入):`{tracksMask:0, startS, endS}`
        // 在真桥是「不限轨 + 显式范围」照单全收,在这里 `channelsOfMask(0)` 得空轨 → {ok:false}。
        // 而 `{tracksMask:0}`(连范围也不给)两侧现在**是对齐的** —— 真桥由 analyzeScopeRange
        // 的 tracksMask 守卫判空,这里由空轨判空。
        //
        // [SL-535] 再登记一条:真桥只数**此刻已连接**(`slotState === 2 ∧ heartbeatFresh`)的轨,
        // 没连上 Input 的轨即使有覆盖也不计(没有别的轨时落 §1.6 既有拒绝态)。这里**不建模**:
        // mock 的默认世界本身就是「有覆盖、但 15 轨全空闲」(`makeConn()` 的默认),照搬这条判据会让
        // 预览里所有分析一律被拒、牵动多套冒烟。拒绝态的**形状**两侧相同,差的只是触发条件。
        // 代价(#292 复审):「有数据但没连上」这一态在预览里**不可达**,它的 UI 面(拒回执文案、
        // 原因句、连接变化后重取预览)**没有页面级冒烟覆盖**;判据本身只有 host 用例与 Tab1 的纯函数格。
        const startS = isFiniteNumber(scope?.startS) ? scope.startS : -Infinity;
        const endS = isFiniteNumber(scope?.endS) ? scope.endS : Infinity;
        for (const ch of chList) {
            const cov = model.coverageRanges.get(ch) || [];
            // 该轨在本范围内到底有没有采到东西 —— 与段表无关的独立判据。
            if (!overlapsRanges(cov, startS, endS)) continue;
            tracks++;
            const hit = segmentsOf(ch).filter(
                (s) =>
                    s.t1S > startS &&
                    s.t0S < endS &&
                    overlapsRanges(
                        cov,
                        Math.max(s.t0S, startS),
                        Math.min(s.t1S, endS),
                    ),
            );
            intervals += hit.length;
            // dry-run 的「将保留」判据必须与真跑一致(否则预览行报的数和事后 diff.kept 对不上):
            // 默认档保护用户段 ∪ 锁定段,与 `regenerateSegments({reanalysis:true})` 同一口径。
            manualKept += hit.filter((s) => isProtectedSegment(s)).length;
        }
        // [SL-242] 范围一并回给调用方:`analyze` 要拿它去做**局部**重算
        // (mergeReanalyzed 的 startS/endS),而不是每次都全轨重算。
        return {
            intervals,
            tracks,
            manualKept,
            channels: chList,
            startS,
            endS,
        };
    }

    /**
     * 这一轮「全部」重算覆盖**整条时间线**吗 —— `analysis.applied.*`(§1.21)前移的判据,
     * 与 native 的 `AnalyzeRange::wholeTimeline`(`src/output/AnalyzeScopeMath.h`)同一条:
     * follow 档才是整条;`daw_loop`/`manual` 有**有效**范围时只重算范围内,范围外仍是旧口径,
     * 前移基线会把徽标灭掉 ⇒ 那是漏报(SL-279 复审第 5 轮裁定)。范围空/无效时 native 落回
     * `[0, 已采集末端]` 那条分支,这里跟着回 true。
     *
     * ⚠ 这只对齐**前移判据**这一条,不是把 `affectedOf` 内登记的那张「与真桥的**已知**口径差」
     * 清单里「mock 不按 range 档重推 all 范围」那一笔消掉 —— 那笔仍在,仍另开卡。
     * (原文写的是行号,而插一段代码就把它指废了 —— 注释里记别处的行号没有任何机器会红。)
     */
    function wholeTimelineNow() {
        const range = model.snapshot.global.range;
        if (range.mode === "follow") return true;
        const w =
            range.mode === "daw_loop"
                ? loopWindow()
                : { startS: range.start_s, endS: range.end_s };
        if (!w) return true; // 宿主 loop 瞬态缺失:与 inRangeAt 同口径,当无界处理
        return !(w.endS > w.startS);
    }

    /** 基线前移到当前档(§1.21):stale 归假、徽标灭。两条前移路径共用这一处。 */
    function advanceAppliedAnalysis() {
        patchState({
            analysis: {
                applied: {
                    loudness_mode: model.snapshot.analysis.loudness_mode,
                    center_slot_policy:
                        model.snapshot.analysis.center_slot_policy,
                },
            },
        });
    }

    function pushSegments(reason, chList) {
        emit("scvb.segments", segmentsPayload(reason, chList));
    }

    /**
     * 松手档 300ms 防抖(§1.18/§1.19):停止调用后才跑「流水线」。
     * 抑制条件**只有** PRINT 态或分析进行中(J47,契约 §1.18 语义行):
     * 抑制时不自动应用(计时器不排/到点不跑),UI 侧退回显式
     * 「应用到分段(重分析)」按钮 = analyze(scope)。
     */
    let debounceId = null;
    function debounceAnalysisPipeline(reason) {
        if (debounceId !== null) clearTimeout(debounceId);
        if (isPrinting() || model.snapshot.analysis_run.running) {
            debounceId = null;
            return;
        }
        debounceId = later(300, () => {
            debounceId = null;
            if (isPrinting() || model.snapshot.analysis_run.running) return;
            const v = model.snapshot.global.version_active;
            // §1.18/§1.19 语义行:松手档**仅改写 `origin=auto` 且未 `locked` 的段**,
            // 用户段逐字节不动 —— 所以走合并档(clearManual 与本路径无关,恒 false)。
            const frame = regenerateSegments(v, reason, allChannels(), {
                reanalysis: true,
            });
            emitRecomputedSegments(reason, allChannels(), frame);
            model.analyzedVad = clone(model.snapshot.analysis.vad); // [J146] vadP 随这一趟的参数走
            endVadPreview(); // [J146] 落地即收尾(native:finishAnalysis → dropVadPreviewLocked)
            // [SL-279] 松手档是全轨重算,与 native 的 `tickResegmentDebounce` 对齐:那边传的
            // 是 `r.wholeTimeline`,所以这里也读同款判据 —— follow 档前移,范围档不前移。
            // 漏了前移这一半,mock 里会出现「整表按新档重算完、徽标还亮着」;漏了范围档
            // 这一半,则是范围外还没重算就把徽标灭掉。两个方向都是真桥产不出来的组合。
            if (wholeTimelineNow()) advanceAppliedAnalysis();
        });
    }

    // ---- [J146] 拖动档预览(契约 §2.10 `scvb.vadPreview`)---------------------------
    // 与 native `previewVadSegmentation` 同形的**时序与生命周期**:setVadParams / setSegmentation
    // 每次调用当场发一帧 active:true;预览在三种时刻结束(发一帧 active:false):
    //   ① 任何一趟分析落地(松手防抖那一趟 / 点「分析」那一趟);② 丢弃事件(mock 里只有
    //   「真切版本」这一件 —— undo/redo 恒回 ok:false、栈没动,按 native「动了栈才丢」天然不丢);
    //   ③ 空闲 1.5s 且没有已排的防抖、没有在跑的分析(抑制态松手)。
    // 预览**内容**是 mock 近似(`vadPreviewOf`,见其头注),不对拍 native 的 VAD 数值。
    let vadPreviewSeq = 0;
    let vadPreviewIdleId = null;
    const VAD_PREVIEW_IDLE_MS = 1500; // 与 native `kVadPreviewIdleMs` 同值

    /** 写回窗:follow 档 = 已采集时间线;范围档 = 用户设的区间(与松手档那一趟同一把尺子)。 */
    function vadPreviewWindow() {
        const range = model.snapshot.global.range;
        let extent = 0;
        for (const cov of model.coverageRanges.values()) {
            for (const r of cov || []) extent = Math.max(extent, r.endS);
        }
        if (range.mode !== "follow") {
            const w =
                range.mode === "daw_loop"
                    ? loopWindow()
                    : { startS: range.start_s, endS: range.end_s };
            if (w && w.endS > w.startS) {
                return {
                    startS: Math.max(0, w.startS),
                    endS: Math.min(extent, w.endS),
                };
            }
        }
        return { startS: 0, endS: extent };
    }

    function emitVadPreview() {
        const win = vadPreviewWindow();
        const byCh = new Map();
        const channels = [];
        if (win.endS > win.startS) {
            for (let ch = 1; ch <= CHANNEL_COUNT; ch++) {
                const cfg = model.snapshot.channels[ch - 1] || {};
                if (cfg.enabled === false) continue;
                const cov = model.coverageRanges.get(ch) || [];
                // 写回集 = 启用且写回窗内有采集数据。native 还要「此刻已连接」([SL-535]);这里**不建模**,
                // 理由与 affectedOf 里 [SL-535] 那条登记相同(mock 默认世界 15 轨全空闲,照搬会让预览恒空)。
                const inWin = cov.some(
                    (c) =>
                        Math.min(c.endS, win.endS) >
                        Math.max(c.startS, win.startS),
                );
                if (!inWin) continue;
                const pv = vadPreviewOf(
                    ch,
                    model.snapshot.analysis.vad,
                    model.snapshot.analysis.segmentation,
                    win,
                    cov,
                );
                byCh.set(ch, pv);
                channels.push({ ch, spans: clone(pv.spans) });
            }
        }
        if (!channels.length) {
            endVadPreview(); // 写回集为空:没有可预览的东西(若原本在预览中则收尾)
            return;
        }
        model.vadPreview = { startS: win.startS, endS: win.endS, byCh };
        vadPreviewSeq++;
        emit("scvb.vadPreview", {
            seq: vadPreviewSeq,
            active: true,
            startS: win.startS,
            endS: win.endS,
            channels,
        });
        armVadPreviewIdle();
    }

    function endVadPreview() {
        if (vadPreviewIdleId !== null) {
            clearTimeout(vadPreviewIdleId);
            vadPreviewIdleId = null;
        }
        if (!model.vadPreview) return;
        model.vadPreview = null;
        vadPreviewSeq++;
        emit("scvb.vadPreview", {
            seq: vadPreviewSeq,
            active: false,
            channels: [],
        });
    }

    function armVadPreviewIdle() {
        if (vadPreviewIdleId !== null) clearTimeout(vadPreviewIdleId);
        vadPreviewIdleId = later(VAD_PREVIEW_IDLE_MS, () => {
            vadPreviewIdleId = null;
            // 还有人要接手(防抖已排 / 分析在跑):由它落地时收尾;这里再等一拍,与 native
            // `tickVadPreviewExpiry` 的「有人接手就不收」同口径。
            if (debounceId !== null || model.snapshot.analysis_run.running) {
                armVadPreviewIdle();
                return;
            }
            endVadPreview();
        });
    }

    const backend = {
        // ---- §1.1 -------------------------------------------------------------
        requestInitialState() {
            const snap = clone(model.snapshot);
            markReady();
            return snap;
        },

        // ---- §1.2 -------------------------------------------------------------
        setCaptureEnabled(on) {
            // [SL-478] 判序与真桥逐条同款:observer → noTimeline(§1.2 拒绝态行)。
            // [SL-509] noTimeline **只拒「打开」**([J107] 允许关、拒绝开),与真桥
            // `noTimelineRejectsCaptureSwitch` 同口径:严格布尔且为真(true 或非 0 整数)才拒。
            // 关采集不需要时间线 —— 采集开着时宿主丢了时间线,用户必须还能关掉它。
            if (readOnly()) return OBSERVER();
            const opening = on === true || (Number.isInteger(on) && on !== 0);
            if (noTimeline() && opening)
                return { ok: false, reason: "noTimeline" };
            // 判序最后一支 badArg:与真桥 `strictBool` 同口径,只收布尔与整数。少了这一支,
            // noTimeline 下传一个非严格布尔会绕过上面那道(opening 为假)再被 `!!on` 当成
            // 打开 —— 真桥回 badArg、不改 state,预览里却把采集打开了。
            if (typeof on !== "boolean" && !Number.isInteger(on))
                return BAD_ARG();
            // [J87] 用户**显式**拧过这把闸 = 他接管了,撤防时不再替他动(与真桥
            // `ScvbOutputAudioProcessor::setCaptureEnabled` 同款)。
            model.recaptureAutoEnabledCapture = false;
            // [J92a] 手动开采集 ⇒ 关跟随引擎(§1.2 语义行的副作用)。**必须与真桥同契约**
            // (CLAUDE.md §10):少了这两行,预览世界里就存在「采集 ON ∧ 输出 ON」这个
            // 真机上不可能的组合,而靠预览截图核对两页一致性的人会被它骗过去。
            // **布防豁免天然成立**:`recaptureArm` 替用户开采集走的是下面那条 `patchState`
            // 直写路,不经过本函数 —— 与真桥「互斥只写在桥面 setter」同一个结构。
            // [J166] 连带关输出时写入守卫随之解除:真桥走的是 applyOutputEnabled(false),它清守卫
            // (两种来由都清)。少了这一支,预览里就有「输出关 ∧ 守卫待确认」这个真机上不可能的组合,
            // 之后再开输出时页面按「守卫还挂着」渲染,确认条讲的「点开始前不写」在预览里恒成立,
            // 真机上却已经在写 —— 冒烟 ⑥b-f 因此测不出它该抓的那一族。
            const disablesOutput =
                !!on && !!model.snapshot.global.output_enabled;
            patchState({
                global: {
                    capture_enabled: !!on,
                    ...(on ? { output_enabled: false } : {}),
                },
                ...(disablesOutput ? { print_guard: { pending: false } } : {}),
            });
            return OK();
        },

        // ---- §1.3 -------------------------------------------------------------
        setOutputEnabled(on, opts) {
            if (readOnly()) return OBSERVER(); // [SL-478] 同 setCaptureEnabled
            if (noTimeline()) return { ok: false, reason: "noTimeline" };
            // [J166] 第二参 opts.requireConfirm(真桥 BridgeArgs.h parseSetOutputEnabledArgs 同口径):
            // 缺席 / null ⇒ 默认;在席必须是对象,requireConfirm 在席必须是布尔(真桥的 strictBool
            // 另收整数,UI 不这么传,这里不复刻)。传歪了整次 badArg,不按「没要确认」照开。
            let requireConfirm = false;
            if (opts !== undefined && opts !== null) {
                if (typeof opts !== "object" || Array.isArray(opts))
                    return { ok: false, reason: "badArg" };
                if (opts.requireConfirm !== undefined) {
                    if (typeof opts.requireConfirm !== "boolean")
                        return { ok: false, reason: "badArg" };
                    requireConfirm = opts.requireConfirm;
                }
            }
            // [J92a] 反方向互斥:手动开跟随引擎 ⇒ 关采集,并视为用户**接管**采集闸
            // (清 recaptureAutoEnabledCapture,与真桥 §1.3 副作用逐条对应)。
            // 布防期这样做 = 本次重采集作废,但**布防位保留** —— 于是
            // `armed ∧ !capture_enabled` 这个组合可达,横幅 ⑩ 才有得测。
            if (on && model.snapshot.global.capture_enabled) {
                model.recaptureAutoEnabledCapture = false;
            }
            // [J166] 首次开输出:与「开」同一帧置写入守卫(来由 firstEnable);已有守卫(加载守卫)
            // 就留着它的来由 —— 与真桥 OutputProcessor::setOutputEnabled 的 compare_exchange 同款。
            const pg = model.snapshot.print_guard || {};
            const armFirst = !!on && requireConfirm && !pg.pending;
            patchState({
                global: {
                    output_enabled: !!on,
                    ...(on ? { capture_enabled: false } : {}),
                },
                // [加载守卫] 与真桥同款:输出一关守卫即解除(OutputProcessor::applyOutputEnabled);
                // 开输出不算确认,确认入口只有 §1.34 confirmPrintGuard。
                ...(on
                    ? armFirst
                        ? {
                              print_guard: {
                                  pending: true,
                                  reason: "firstEnable",
                              },
                          }
                        : {}
                    : { print_guard: { pending: false } }),
            });
            return OK();
        },

        // ---- §1.4(返回行只有 {ok} | {observer:true} ⇒ 非法 g 走夹取,不发 badArg)--
        //
        // [SL-381] `{observer:true}` 在本函数是**改组的结果播报**,不是拒绝 —— 三条依据:
        //   ① §1.4「返回」行括号里写的是「**新组** OutputSlot 已被占」,判据落在目标组;
        //   ② §1.4「拒绝态」行只列 PRINT(且注明那是 UI 侧整组 disabled、C++ 不加 rejected 码);
        //   ③ §5.6 把两种出处**并列**写:「Output `setGroupId`(新组已有主 Output)」与
        //      「只读观察态下的一切写函数」—— 前者不属于后者。
        // 真桥 `OutputEditor::handleSetGroupId` 正是这个顺序:先 `processor_.setGroupId(g)`
        // 落地(它自己不查 `isReadOnly()`),再按新组的 claim 结果回 `{ok}` / `{observer:true}`。
        //
        // 修复前这里第一行是 `if (readOnly()) return OBSERVER();` —— 一进只读观察就再也
        // 改不了组,连 `group_id` 都不写。于是 SL-381 的用户症状(同组第二个 Output 之后
        // 无路可退)在 preview 上**既重现不出来、也验不了修法**:仓内「mock 说谎」一族。
        setGroupId(g) {
            const next = clampInt(g, 1, 8, model.snapshot.group_id);
            // 目标组已有主 Output ⇒ 本实例(继续)只读观察;否则接管为主实例。
            // `occupiedOutputGroup` 0 = 全机没有别的主 Output(健康满配默认)。
            const occupied = model.caps.occupiedOutputGroup || 0;
            const observer = occupied > 0 && next === occupied;
            patchState({ group_id: next });
            // §1.4 语义行:「成功后 `scvb.state.group_id` 与 `scvb.conn` 一并刷新」——
            // **不带条件**,所以这一帧无条件推(#252 复审:原先只在只读位翻转时推,
            // 空组 → 另一个空组时一帧 conn 都不发。今天载荷确实没别的字段会变、无观测差,
            // 但「同形」值这一行:条件留给下面的 `scvb.error`,别拿它兼管 conn)。
            const wasReadOnly = readOnly();
            model.caps.readOnly = observer;
            mergeDeep(model.conn, { outputReadOnly: observer });
            emit("scvb.conn", clone(model.conn));
            if (wasReadOnly !== observer) {
                // §2.9:持续性条件解除走 `active:false`(横幅② 据此撤下);
                // 重新成立时按 §5.1 带上新组号的 detail。
                //
                // **两处都要改**(#252 复审【建议】3):`emit` 只喂给 UI,而 mock 自己的
                // `model.errors` 是 `pendingErrors()` 的数据源,`state-driver.js` 的
                // `firstFrames()` 在 ready 时把它逐条重放。只发事件不改它,就是
                // 「世界的事实」存了两份且对不上 —— 今天不暴雷仅因 `markReady()` 幂等、
                // `firstFrames` 只跑一次;将来加「重连 / 二次 requestInitialState」的场景,
                // 一条已经撤下的横幅会凭空回来。那正是本卡要根除的「mock 说谎」同族。
                const idx = model.errors.findIndex(
                    (e) => e && e.code === "secondOutput",
                );
                if (observer) {
                    const err = makeError("secondOutput", {
                        detail: { groupId: next },
                    });
                    if (idx >= 0) model.errors[idx] = err;
                    else model.errors.push(err);
                    emit("scvb.error", err);
                } else {
                    if (idx >= 0) model.errors.splice(idx, 1);
                    // 撤下事件**不走 `makeError()`**:那个生成器按 §5.1 给每个 code 配一份
                    // `detail` 默认值,而 §2.9 的解除帧只需要 `{code, active:false}` ——
                    // 塞一份 detail 进去反而是在说「条件仍成立且组号是 X」。代价是绕过了
                    // `assertEnum(code)`,所以 code 在这里是字面量,与上面那次 `makeError`
                    // 用的是同一个串(改名要一起改)。
                    emit("scvb.error", {
                        code: "secondOutput",
                        active: false,
                    });
                }
            }
            // ⚠ **已知简化,别当成真机**(#252 复审【建议】3):真机按 §1.4 语义行还要
            // 「释放旧组 OutputSlot → Unmap 旧组全部段 → 新组 claim」,所以接管一个空组之后
            // `conn.channels` 应当回到全空闲、段表应当为空。这里只翻了 `group_id` 与只读位,
            // 15 轨连接与旧组段表原样留着。本卡的判据面(锁面 / 只读位 / 横幅②)不碰这两样,
            // 而把它们做真要连带 `segByCh` / `coveragePct` 一起按组重置,超出本卡范围 ——
            // 已记 **SL-459**。**拿本 fixture 截图或验收「改组后的连接数 / 段表」时,那是假的。**
            return observer ? OBSERVER() : OK();
        },

        // ---- §1.5 -------------------------------------------------------------
        previewAnalyze(scope) {
            const a = affectedOf(scope);
            return {
                intervals: a.intervals,
                tracks: a.tracks,
                manualKept: a.manualKept,
            };
        },

        // ---- §1.6 -------------------------------------------------------------
        analyze(scope, opts) {
            if (model.snapshot.analysis_run.running) {
                return { ok: false, reason: "busy" };
            }
            const a = affectedOf(scope);
            const affected = {
                intervals: a.intervals,
                tracks: a.tracks,
                manualKept: a.manualKept,
            };
            // range ∩ coverage = ∅ ⇒ 受理失败(UI 侧同条件按钮 disabled)。
            // [SL-193] 判据由 `intervals === 0` 改为 `tracks === 0`:§1.6 的拒绝态逐字是
            // 「range ∩ coverage = ∅」,承载它的是 tracks(有覆盖的轨数),不是 intervals
            // (会被重画的已有段数)。刚采完还没分析过的素材 intervals 本就是 0,按旧判据
            // **首次分析永远受理不了** —— 而 native 的 startAnalysis 一直是按 `tracks == 0`
            // 拒的,这条同时把 mock 与真桥对齐。
            if (a.tracks === 0) return { ok: false, affected };

            const version = model.snapshot.global.version_active;
            const clearManual = !!(opts && opts.clearManual);
            patchState({ analysis_run: { running: true, progress: 0 } });
            // [W] 线程的秒级流水线在 mock 里退化成 4 拍进度 + 一次段表重算:
            // 本卡不实现算法(brief「mock 后端行为」),只保证事件时序与 UI 消费面真实。
            for (let step = 1; step <= 3; step++) {
                later(200 * step, () => {
                    if (!model.snapshot.analysis_run.running) return;
                    patchState({
                        analysis_run: { running: true, progress: step / 4 },
                    });
                });
            }
            later(800, () => {
                if (!model.snapshot.analysis_run.running) return;
                // 合并档:用户段/锁定段原样保留,只有 auto 未锁定的位置换成重算结果;
                // `clearManual:true` 让未锁定的用户段 origin 重置后参与重算,locked 仍免疫
                // (语义与边界见文件头「重分析语义已按 J34 建模」)。
                // [SL-399] **帧轨集 = 全量,写回集 = 请求 mask** —— 与真桥同形:
                // `OutputProcessor::startAnalysis` 的计算集是「整条时间线 × 全部 enabled 且
                // 有覆盖的轨」,而 `applyAnalysisSegments` 只写 `inWriteMask` 内那些;
                // `OutputEditor` 那一侧则恒以 `kAllTracksMask` 发帧。preview 原先按请求 mask
                // 推帧,于是单轨请求下这一帧里根本没有「其余轨」可比 —— ⑦ 的逐字段比对集恒空
                // (#256 复审第 6 轮记账),本卡把它对齐。
                const frame = regenerateSegments(
                    version,
                    "analyze",
                    allChannels(),
                    {
                        reanalysis: true,
                        clearManual,
                        // [SL-242] scope 的范围要真的作用到重算面上:范围外的既有段
                        // 逐字节保留(与 native 的 applyAnalysisSegments 同口径)。
                        startS: a.startS,
                        endS: a.endS,
                        writeChannels: a.channels,
                    },
                );
                emitRecomputedSegments("analyze", allChannels(), frame);
                model.analyzedVad = clone(model.snapshot.analysis.vad); // [J146] 同上
                endVadPreview(); // [J146] 任何一趟分析落地都收尾(与 native 同口径)
                // [SL-279] 一次**全量**分析完成 ⇒ 基线前移到当前档(stale 归假、徽标灭)。
                // 「全量」两个维度都要满足,与 native 的 `fullScope` 逐条对应:
                //   · 轨维:scope 不是对象形 ⇒ 全轨(见下);
                //   · 时间维:`wholeTimelineNow()` ⇒ 覆盖整条时间线(范围档下为假)。
                // 只重分析一部分时基线不动 —— 没算到的段仍按旧口径。
                //
                // 轨维的判据是**「不是对象形」**,不是「等于这三个值之一」:真桥
                // `parseAnalyzeScope`(`src/output/OutputEditor.cpp`)的分支条件逐字是
                // `a.size() > 0 && a[0].isObject()`,**否则**一律走 "all" 档 —— 所以不只
                // `analyze()` / `analyze(null)` / `analyze(undefined)`,连字面 `"all"` 之外的
                // 字符串、数字也都走全量。原先在这里列三个值是把「否则」抄成了枚举,少一格
                // 就造出一个真桥产不出来的组合:全轨全范围重算、基线却不前移(复审第 5 轮)。
                // (JS 的 `typeof null === "object"`,所以 null 要单独排除。)
                const objectForm = scope !== null && typeof scope === "object";
                if (!objectForm && wholeTimelineNow()) {
                    advanceAppliedAnalysis();
                }
                patchState({ analysis_run: { running: false, progress: 1 } });
            });
            return { ok: true, affected };
        },

        // ---- §1.7 -------------------------------------------------------------
        cancelAnalyze() {
            if (!model.snapshot.analysis_run.running) return { ok: false };
            patchState({ analysis_run: { running: false, progress: 0 } });
            return { ok: true };
        },

        // ---- §1.8(J04 三值枚举;follow 忽略起止,无哨兵约定)---------------------
        setRange(mode, startS, endS) {
            if (!ENUMS.rangeMode.includes(mode)) return BAD_ARG();
            const current = model.snapshot.global.range;
            if (mode === "manual") {
                if (
                    !isFiniteNumber(startS) ||
                    !isFiniteNumber(endS) ||
                    !(startS < endS)
                ) {
                    return BAD_ARG();
                }
                patchState({
                    global: { range: { mode, start_s: startS, end_s: endS } },
                });
                return OK();
            }
            if (mode === "daw_loop") {
                // 「宿主提供了完整循环区」是本档的唯一前置(§1.8 拒绝态 `noLoop`)。
                // 判据统一走 loopWindow():只看 caps.loopAvailable 开关的话,窗口缺失时
                // 下面会把 undefined 的起止写进 state。
                const loop = loopWindow();
                if (!loop) return { ok: false, reason: "noLoop" };
                patchState({
                    global: {
                        range: {
                            mode,
                            start_s: loop.startS,
                            end_s: loop.endS,
                        },
                    },
                });
                return OK();
            }
            // follow:起止被忽略(C++ 不解释调用方传的值),故原样保留既有值。
            patchState({
                global: {
                    range: {
                        mode,
                        start_s: current.start_s,
                        end_s: current.end_s,
                    },
                },
            });
            return OK();
        },

        // ---- §1.9 -------------------------------------------------------------
        setVersionActive(v) {
            if (isPrinting()) return { rejected: "printing" };
            const next = clampInt(
                v,
                1,
                VERSION_COUNT,
                model.snapshot.global.version_active,
            );
            const cur = model.snapshot.global.version_active;
            // [SL-490] 与 native `setVersionActive` 同形:分析在途时**真**切版本 ⇒ 取消这一趟,
            // 结果整份丢弃(`analyze` 那条 later(800) 看见 running=false 就早退)。不取消的话
            // mock 会按起跑时捕获的版本写回,与 native「写回时刻取消」两边不同形。
            if (next !== cur && model.snapshot.analysis_run.running) {
                patchState({ analysis_run: { running: false, progress: 0 } });
            }
            // [SL-531] 与 native 同形:真切版本 ⇒ 丢弃已排未到点的松手档重分段防抖,
            // 否则它到点时读的是新版本号,把旧版本上拖的那一下重分段进新版本。
            // (undo/redo 这里恒回 ok:false、栈上什么都没动,按 native「动了栈才丢」天然不丢。)
            if (next !== cur && debounceId !== null) {
                clearTimeout(debounceId);
                debounceId = null;
            }
            // [J146] 同一件事结束拖动档预览(native:discardPendingResegment → dropVadPreviewLocked)。
            if (next !== cur) endVadPreview();
            patchState({ global: { version_active: next } });
            // 切版本:全量重发 params + 全量重发 segments(§1.9 语义行)。
            // [SL-241] params 取**那一版自己的**那一份:切出去的先存回表里(打印头/手动
            // 接管在它上面写过的值不能丢),切进来的没存过就是出厂默认 —— 与 native 的
            // 「copyVersion 零参数写入 + 打印头只驱动激活版」逐条对齐,详见 paramsByVersion。
            // ⚠ 只有**版本内**那 60 个 id 按版本走。全局三件(width / ms_balance /
            // lead_select)没有 `v{n}_` 前缀、与版本无关(native:`OutputParams.cpp:172/179`;
            // 打印头也明说不落打印面、host 恒权威),整帧按版本存会造出一个真机没有的往返:
            // V1 上把「最大角度」拧到 130 → 切 V2 打回 100 → 切回 V1 又变回 130,
            // 全局量看起来「跟着版本走」。那会是 mock 自己造的第六次假象,而且正好长在
            // 这次专门用来对齐真机的机制上(#159 复审【重要】1)。
            const globals = {};
            for (const id of kGlobalParamIds) {
                globals[id] = model.params.values[id];
            }
            model.paramsByVersion.set(cur, model.params);
            model.params =
                model.paramsByVersion.get(next) || makeDefaultParams(next);
            Object.assign(model.params.values, globals);
            model.paramsByVersion.set(next, model.params);
            emit("scvb.params", ctl.paramsFullPayload());
            emit(
                "scvb.segments",
                regenerateSegments(next, "versionActive", allChannels()),
            );
            return OK();
        },

        // ---- §1.10 ------------------------------------------------------------
        setVersionName(v, name) {
            const idx =
                clampInt(
                    v,
                    1,
                    VERSION_COUNT,
                    model.snapshot.global.version_active,
                ) - 1;
            const raw = typeof name === "string" ? name : "";
            const trimmed = raw.trim();
            const settled =
                trimmed === ""
                    ? `V${idx + 1}`
                    : Array.from(raw).slice(0, 16).join("");
            const versions = clone(model.snapshot.versions);
            versions[idx].name = settled;
            patchState({ versions });
            return { ok: true, name: settled };
        },

        // ---- §1.11 ------------------------------------------------------------
        copyVersion(src, dst) {
            if (isPrinting()) return { rejected: "printing" };
            if (
                !Number.isInteger(src) ||
                !Number.isInteger(dst) ||
                src < 1 ||
                dst < 1 ||
                src > VERSION_COUNT ||
                dst > VERSION_COUNT ||
                src === dst
            ) {
                return BAD_ARG();
            }
            const versions = clone(model.snapshot.versions);
            // 深拷贝曲线与 pan_curve,**不复制 name**(§1.11)
            versions[dst - 1].pan_curve = clone(versions[src - 1].pan_curve);
            versions[dst - 1].empty = versions[src - 1].empty;
            patchState({ versions });
            // 结果属 dst 版本;dst 不是当前激活版本时只发事件、不换内部显示用段表。
            const store = dst === model.snapshot.global.version_active;
            emit(
                "scvb.segments",
                regenerateSegments(dst, "copyVersion", allChannels(), {
                    store,
                }),
            );
            return OK();
        },

        // ---- §1.12 ------------------------------------------------------------
        beginParamGesture(id) {
            return isWritableParamId(model.params.values, id)
                ? OK()
                : BAD_ARG();
        },

        // ---- §1.13 ------------------------------------------------------------
        setParam(id, value) {
            if (!isWritableParamId(model.params.values, id)) return BAD_ARG();
            // §0.8 第 2 条「夹取或拒绝」:非有限值没有可夹取的语义 → 拒绝;
            // 越界的有限值按 params-v0 的「范围」列夹取,并把**夹取后的值**回推
            // (回推原值会让 UI 显示的和引擎里的两份不一致)。
            if (!isFiniteNumber(value)) return BAD_ARG();
            const next = clampParamValue(id, value);
            model.params.values[id] = next;
            emit("scvb.params", {
                values: { [id]: next },
                hostEcho: false,
                full: false,
                versionActive: model.snapshot.global.version_active,
            });
            return OK();
        },

        // ---- §1.14 ------------------------------------------------------------
        endParamGesture(id) {
            return isWritableParamId(model.params.values, id)
                ? OK()
                : BAD_ARG();
        },

        // ---- §1.15 ------------------------------------------------------------
        setChannelConfig(ch, patch) {
            if (readOnly()) return OBSERVER();
            if (!Number.isInteger(ch) || ch < 1 || ch > CHANNEL_COUNT) {
                return BAD_ARG();
            }
            if (!isPlainObject(patch)) return BAD_ARG();
            // 不可写字段(§1.15「不可写字段」行):source_channels 是 Input 实测值,
            // auto_pan/auto_vol 已按 J65 删除。
            for (const forbidden of [
                "source_channels",
                "auto_pan",
                "auto_vol",
            ]) {
                if (forbidden in patch) return BAD_ARG();
            }
            const next = {};
            if ("enabled" in patch) next.enabled = !!patch.enabled;
            if ("label" in patch) {
                if (typeof patch.label !== "string") return BAD_ARG();
                next.label = Array.from(patch.label).slice(0, 24).join("");
            }
            if ("priority" in patch) {
                if (!Number.isInteger(patch.priority)) return BAD_ARG();
                next.priority = clamp(patch.priority, 0, 10);
            }
            if ("lead_lock" in patch) next.lead_lock = !!patch.lead_lock;
            if ("lead_vol_exempt" in patch)
                next.lead_vol_exempt = !!patch.lead_vol_exempt;
            if ("participate_in_auto_pan" in patch)
                next.participate_in_auto_pan = !!patch.participate_in_auto_pan;
            if ("pair_id" in patch) {
                if (!Number.isInteger(patch.pair_id)) return BAD_ARG();
                next.pair_id = clamp(patch.pair_id, 0, 7);
            }
            const channels = clone(model.snapshot.channels);
            mergeDeep(channels[ch - 1], next);
            // 广播区整体版本号 +1(§1.15/§4.3 写侧纪律)
            patchState({
                channels,
                config_seq: model.snapshot.config_seq + 1,
            });
            return OK();
        },

        // ---- §1.16 ------------------------------------------------------------
        setTrackManual(ch, panOrVol, value) {
            if (readOnly()) return OBSERVER();
            if (
                !Number.isInteger(ch) ||
                ch < 1 ||
                ch > CHANNEL_COUNT ||
                (panOrVol !== "pan" && panOrVol !== "vol") ||
                !isFiniteNumber(value)
            ) {
                // 契约 §1.16「返回」行**已登记 badArg**([J85] 起):`ch`/`panOrVol` 非法,
                // 或 `value` 非有限(NaN/±Inf),一律拒绝而不是静默夹取 —— 冻结维度上这个数
                // 就是音频目标值,夹取会把「JS 侧算出了 NaN」这件事藏起来。真桥
                // `OutputEditor::handleSetTrackManual` 同款(两侧同改,CLAUDE.md §10)。
                return BAD_ARG();
            }
            const v = model.snapshot.global.version_active;
            const prefix = `v${v}_t${String(ch).padStart(2, "0")}_`;
            const applied =
                panOrVol === "pan"
                    ? clamp(round(value, 1), -100, 100)
                    : clamp(round(value, 1), -24, 12);
            // 落一次参数面 —— 冻结维度的取值仲裁与打印器读的都是那里(真桥 #87 起同款)。
            //
            // **发送时序与真桥逐拍对齐**([J85] / #106 复审重要3):真桥的
            // `handleSetTrackManual` 在 `emitSegments` **之前**同步补一次 `emitParams(false)`,
            // 让参数面帧与段表帧同拍到达 —— 否则 UI 收到段表帧就丢乐观值,而冻结维度的新值
            // 还挂在 25Hz tick 上没发,旋钮会先弹回旧值。mock 这里同样是「先 params、后 segments、
            // 都在同一拍」。**改任何一侧都必须同改另一侧**,否则这类顺序 bug 会被 mock 盖住。
            const setParamPlane = () => {
                const id = prefix + panOrVol;
                if (model.params.values[id] === applied) return;
                model.params.values[id] = applied;
                emit("scvb.params", {
                    values: { [id]: applied },
                    hostEcho: false,
                    full: false,
                    versionActive: v,
                });
            };
            // [J85] 冻结通道与手动接管通道分家(真桥 OutputProcessor::setTrackManual 同款):
            // 该维度**已冻结** → 静态值只落参数面,曲线真身一个字节不动(解冻即回引擎曲线,
            // 不留常值段);**未冻结** → 用户主动接管,把每段的这一维改写成常值、另一维保留
            // ([J131];空表才落全时限单段常值)。
            // 解码口径与 native 的 `scvb::engine::freezeBitsOf`(`src/core/engine/FreezeBits.h`)
            // 及 UI 的 `freezeBits`(`web/output/tab-tracks.js`)**三侧逐条一致**:
            // 四舍五入 → 钳到 [0,3];非有限值回 0 = 未冻结。旧写法 `Math.trunc(x) & bit` 在
            // 小数与越界上与 native 分叉(1.9 截成 1 而 native 进位成 2;4 按位截成 0 =「都没冻」
            // 而 native 钳成 3 =「都冻」)。**改一侧必须同改另两侧**(#106 终轮复审建议)。
            const frzRaw = Number(model.params.values[`${prefix}freeze`]) || 0;
            const frzBits = Number.isFinite(frzRaw)
                ? Math.min(3, Math.max(0, Math.round(frzRaw)))
                : 0;
            const dimFrozen = (frzBits & (panOrVol === "pan" ? 1 : 2)) !== 0;
            if (dimFrozen) {
                setParamPlane();
                // 段表没变,§2.8 仍按契约回推该轨(reason 枚举闭合;UI 据此清乐观值)。
                pushSegments("trackManual", [ch]);
                return { ok: true, replacedSegments: 0, replacedLocked: 0 };
            }

            const old = segmentsOf(ch);
            const replacedSegments = old.length;
            const replacedLocked = old.filter((s) => s.locked).length;
            // [J131] / SL-180:段表非空 ⇒ **只改被拖的那一维**,段边界与另一维逐段保留
            // (真桥 `scvb::output::makeManualDimSegments` 同款)。此前压成单段、另一维取首段,
            // 拖一下音量卡箍整条 pan 曲线就被压平。每段 origin=user_edited、locked=false
            // (理由见下面空表那一支的 [SL-230] 注释,两支同口径)。
            // [SL-548 / J162] 同时给每段置上**被拖那一维**的标记(§2.8 `manualPan` / `manualVol`),
            // 另一维的标记逐段原样保留(真桥 `makeManualDimSegments` 的 flags bit3/bit4 同款)。
            if (old.length) {
                const next = old.map((s) => {
                    const n = clone(s);
                    if (panOrVol === "pan") n.pan = applied;
                    else n.volDb = applied;
                    n.origin = "user_edited";
                    n.locked = false;
                    n.manualPan = n.manualPan === true || panOrVol === "pan";
                    n.manualVol = n.manualVol === true || panOrVol === "vol";
                    return n;
                });
                model.segByCh.set(ch, { ch, segments: next, stale: false });
                setParamPlane();
                pushSegments("trackManual", [ch]);
                return { ok: true, replacedSegments, replacedLocked };
            }
            // 空表:没有曲线可保留,照旧落单段全时限常值。
            // 段对象形状取生成器产物为原型(不自造字段),只改该改的几个键。
            const seed = makeSegments(model.segVersion, "snapshot", [ch])
                .channels[0].segments[0];
            if (!seed) {
                return { ok: true, replacedSegments, replacedLocked };
            }
            const proto = clone(seed);
            proto.segIdx = 0;
            proto.t0S = 0;
            proto.t1S = model.durationS;
            proto.origin = "user_edited";
            // [SL-230] **locked = false,与真桥一致**。真桥的
            // `scvb::output::makeManualDimSegments`(src/output/SegmentEditService.h)
            // 写的是 `makeSegmentFlags(SegmentOrigin::UserEdited, false)` —— 手动接管产生的
            // 常值段**不上锁**。mock 这里原先写 true,后果不是「多锁一下」那么轻:
            // `clearManual` 按契约对 locked 段免疫(§1.6「须先逐段解锁」),于是在 web-preview 里
            // 「恢复自动 / 重新识别轨 {n}」对**它自己刚造出来的**手动常值完全无效 ——
            // 点了没反应,而真机上是有效的。又一处 mock 说谎、真机没病的对不齐。
            proto.locked = false;
            if (panOrVol === "pan") proto.pan = applied;
            else proto.volDb = applied;
            // [SL-548 / J162] 空表只标被拖的那一维(另一维不是用户固定的值)。
            proto.manualPan = panOrVol === "pan";
            proto.manualVol = panOrVol === "vol";
            model.segByCh.set(ch, { ch, segments: [proto], stale: false });
            setParamPlane();
            pushSegments("trackManual", [ch]);
            return { ok: true, replacedSegments, replacedLocked };
        },

        // ---- §1.17 ------------------------------------------------------------
        // [#272 / SL-451] 尾部可选 v = 点表捕获时的版本号(真桥 BridgeArgs.h parseSetPanCurveArgs
        // 同口径):不传 ⇒ 写当前版本;传了就必须合法(null / undefined 也算传歪 ⇒ badArg);
        // 与当前版本不符 ⇒ staleVersion,什么都不写。
        setPanCurve(points, ...rest) {
            if (!panCurvePointsOk(points)) return BAD_ARG();
            const active = model.snapshot.global.version_active;
            if (rest.length > 0) {
                const v = rest[0];
                if (!Number.isInteger(v) || v < 1 || v > VERSION_COUNT)
                    return BAD_ARG();
                if (v !== active) return { ok: false, reason: "staleVersion" };
            }
            const versions = clone(model.snapshot.versions);
            versions[active - 1].pan_curve = { points: clone(points) };
            versions[active - 1].empty = points.length === 0;
            patchState({ versions });
            // [J157] 松手提交顺带撤掉拖动预览(native:setPanCurve 之后 cancelPanCurvePreview)。
            model.panCurvePreview = null;
            return OK();
        },

        // ---- §1.37([J157] 拖动预览)-------------------------------------------
        // 不写 state、不发事件、不入栈 —— 与 native 一样只换「音频用的那张表」;preview 里没有
        // 音频,于是只把「此刻在预览的是什么」记在 model.panCurvePreview 上(冒烟可读,页面不读)。
        // 判序与 native `handlePreviewPanCurve` 逐条同款:参数形态 → null 撤回(只读也放行)→
        // 只读 observer → 版本号不是当前版本 staleVersion → 受理。
        previewPanCurve(v, points) {
            if (!Number.isInteger(v) || v < 1 || v > VERSION_COUNT)
                return BAD_ARG();
            if (points === null || points === undefined) {
                model.panCurvePreview = null;
                return OK();
            }
            if (!panCurvePointsOk(points)) return BAD_ARG();
            if (readOnly()) return OBSERVER();
            if (v !== model.snapshot.global.version_active)
                return { ok: false, reason: "staleVersion" };
            model.panCurvePreview = { version: v, points: clone(points) };
            return OK();
        },

        // ---- §1.18 ------------------------------------------------------------
        setVadParams(p) {
            const keys = [
                "threshold_db",
                "hysteresis_db",
                "hangover_ms",
                "padding_pre_ms",
                "padding_post_ms",
            ];
            if (!isPlainObject(p)) return BAD_ARG();
            for (const k of keys) {
                if (!isFiniteNumber(p[k])) return BAD_ARG();
            }
            patchState({ analysis: { vad: clone(p) } });
            debounceAnalysisPipeline("vad");
            emitVadPreview(); // [J146] 拖动档:每次调用当场回发预览(§1.18 / §2.10)
            return OK();
        },

        // ---- §1.19 ------------------------------------------------------------
        setSegmentation(p) {
            if (
                !isPlainObject(p) ||
                typeof p.mode !== "string" ||
                !isFiniteNumber(p.sensitivity) ||
                !isFiniteNumber(p.min_segment_ms)
            ) {
                return BAD_ARG();
            }
            patchState({ analysis: { segmentation: clone(p) } });
            debounceAnalysisPipeline("segmentation");
            emitVadPreview(); // [J146] 同 setVadParams
            return OK();
        },

        // ---- §1.20(越界夹取到 [20,300] 并回推夹取后的值)------------------------
        setTransitionRamp(ms) {
            const next = isFiniteNumber(ms)
                ? clamp(ms, 20, 300)
                : model.snapshot.analysis.transition_ramp_ms;
            patchState({ analysis: { transition_ramp_ms: next } });
            return OK();
        },

        // ---- §1.21 ------------------------------------------------------------
        setAnalysisConfig(patch) {
            if (readOnly()) return OBSERVER(); // 只读观察态(§5.6)
            if (!isPlainObject(patch)) return BAD_ARG();
            const next = {};
            if ("loudness_mode" in patch) {
                if (!ENUMS.analysisLoudnessMode.includes(patch.loudness_mode))
                    return BAD_ARG();
                next.loudness_mode = patch.loudness_mode;
            }
            if ("center_slot_policy" in patch) {
                if (
                    !ENUMS.analysisCenterSlotPolicy.includes(
                        patch.center_slot_policy,
                    )
                )
                    return BAD_ARG();
                next.center_slot_policy = patch.center_slot_policy;
            }
            if (Object.keys(next).length === 0) return BAD_ARG();
            // [SL-354] 真机时序模型(仅 `scenario=slow-state-echo`)。默认路径一个字节不变。
            //
            // 复现用户 v5.6.7 报的第 ② 条「弹窗出来一下就闪现消失了」:4Hz 的全量快照里,
            // 总有一帧**内容在这次写落地之前组装、送达在之后** —— 它带的 `loudness_mode`
            // 与 `applied.loudness_mode` 都是旧值,两者相等 ⇒ UI 派生的 stale 当场为假。
            // 旧实现在那一帧上关框 + 清闸,于是「闪一下没了,而且之后不再弹」。
            // 这不是契约违规、也不需要 `applied` 缺席 —— 它是正常节奏下必然出现的一帧。
            //
            // 编排:延后一拍的增量帧(新值,由 patchState 发)→ 过期全量帧(旧值)→
            // 追平的全量帧(新值)。中间那一帧就是 ② 的扳机。
            // [SL-357] 增量帧的延后由 `patchState` 统一做(默认异步),这里只管**过期全量帧**
            // 那一档:它是偶发的,按 `staleFullEchoEvery` 每 N 次写插一帧。
            // 计数放在这一处而不是 `patchState` 里 —— 这一档的扳机是「写分析设置」,
            // 不是「任何一次 patch」;放宽到每次 patch 会把它变成比真桥更严苛的节奏。
            const every = model.caps ? model.caps.staleFullEchoEvery : 0;
            model.staleEchoWrites = (model.staleEchoWrites || 0) + 1;
            const injectStale =
                every > 0 && model.staleEchoWrites % every === 0;
            if (injectStale && !(model.caps && model.caps.syncStateEcho)) {
                const staleFull = fullStatePayload(); // ← 取在 patchState **之前**:旧值
                patchState({ analysis: next }); // 增量帧延后 250ms(见 patchState)
                later(300, () => emit("scvb.state", staleFull)); // 过期全量帧
                later(350, () => emit("scvb.state", fullStatePayload())); // 追平
                return OK();
            }
            // [SL-354] 缺字段模型(仅 `scenario=applied-echo-drop`)。默认路径同样不受影响。
            //
            // 这一条**不是**真桥形态(真桥恒发 `analysis.applied`),它是 UI 侧那道兜底闸
            // 的夹具:全量帧在 UI 侧是整体替换,一帧不带 applied 就把 store 里的 applied
            // 抹掉了,于是 UI 派生基线时回落到当前值、stale 假装归假。
            //
            // ⚠ [SL-357] 这一档**必须走同步**:它测的是「缺字段那一帧到达之前,徽标是亮的」
            //   这个**对照点**,而默认异步会让写落地本身也晚一拍 —— 前置就不成立
            //   (实测:`smoke-ui-layout-page` 的 C10f 前置格当场红)。所以这里显式同步,
            //   不吃默认那条异步路。这是「那一格测的就是同步语义本身」的**唯一一例** ——
            //   它造的是缺字段、不是造时序;时序得让位,否则两刀混在一格里,红了分不清。
            if (model.caps && model.caps.dropAppliedEcho) {
                // [SL-357] 显式同步(默认已异步),理由见上面那条 ⚠。
                const wasSync = model.caps.syncStateEcho;
                model.caps.syncStateEcho = true;
                patchState({ analysis: next }); // 同步:store 立刻是新值,框正常弹
                model.caps.syncStateEcho = wasSync;
                later(300, () => {
                    const bare = fullStatePayload();
                    // 只摘 applied 这一支,其余字段照旧 —— 摘多了红的就可能是别的原因。
                    if (bare.analysis) delete bare.analysis.applied;
                    emit("scvb.state", bare);
                });
                return OK();
            }
            // [SL-279] **只改当前值,不动 applied.\*** —— 「上次分析所用」只由一次覆盖整条
            // 时间线的全轨重算前移,今天两条路:`analyze` 的全量档(见 analyze() 收尾处)与
            // 松手自动重分段(见 debounce 那处),两条都读 `wholeTimelineNow()`。这正是 stale
            // 的来处:改档 ⇒ 两者不等 ⇒ 设置页亮琥珀徽标。与 native 的 setAnalysisConfig 同口径。
            patchState({ analysis: next });
            return OK();
        },

        // ---- §1.22(五 op,payload 逐 op 见 §5.4)-------------------------------
        editSegment(ch, op, payload) {
            if (readOnly()) return OBSERVER();
            if (
                !Number.isInteger(ch) ||
                ch < 1 ||
                ch > CHANNEL_COUNT ||
                !ENUMS.editSegmentOp.includes(op) ||
                !isPlainObject(payload)
            ) {
                return BAD_ARG();
            }
            const list = segmentsOf(ch);
            const inBounds = (i) =>
                Number.isInteger(i) && i >= 0 && i < list.length;
            // [SL-548 / J162] 值 / 边界编辑清掉**被编辑段**的手动标记(真桥 `SegmentEdit.cpp` 整字
            // 改写 flags 同款);`set_locked` 不清(锁不改段值,固定的那一维仍是常值)。
            const unmark = (s) => {
                s.manualPan = false;
                s.manualVol = false;
            };

            if (op === "move_boundary") {
                const { segIdx, edge, tS } = payload;
                if (!inBounds(segIdx) || !isFiniteNumber(tS)) return BAD_ARG();
                if (edge !== "t0" && edge !== "t1") return BAD_ARG();
                const seg = list[segIdx];
                if (edge === "t0") {
                    const lo = segIdx > 0 ? list[segIdx - 1].t0S + 0.05 : 0;
                    const next = clamp(tS, lo, seg.t1S - 0.05);
                    seg.t0S = round(next, 3);
                    if (segIdx > 0) list[segIdx - 1].t1S = seg.t0S;
                } else {
                    const hi =
                        segIdx < list.length - 1
                            ? list[segIdx + 1].t1S - 0.05
                            : model.durationS;
                    const next = clamp(tS, seg.t0S + 0.05, hi);
                    seg.t1S = round(next, 3);
                    if (segIdx < list.length - 1)
                        list[segIdx + 1].t0S = seg.t1S;
                }
                seg.origin = "user_edited";
                seg.locked = true;
                unmark(seg); // 只清 segIdx 那一段,随之收缩的邻段不动(真桥同款)
            } else if (op === "split") {
                const { segIdx, tS } = payload;
                if (!inBounds(segIdx) || !isFiniteNumber(tS)) return BAD_ARG();
                const seg = list[segIdx];
                if (!(tS > seg.t0S && tS < seg.t1S)) return BAD_ARG();
                // 两子段继承原值(§5.4 split 行)
                const right = clone(seg);
                right.t0S = round(tS, 3);
                seg.t1S = round(tS, 3);
                for (const s of [seg, right]) {
                    s.origin = "user_edited";
                    s.locked = true;
                    unmark(s);
                }
                list.splice(segIdx + 1, 0, right);
            } else if (op === "merge") {
                const { segIdxA, segIdxB } = payload;
                if (!inBounds(segIdxA) || !inBounds(segIdxB)) return BAD_ARG();
                if (Math.abs(segIdxA - segIdxB) !== 1) {
                    return { ok: false, reason: "notAdjacent" };
                }
                const a = list[Math.min(segIdxA, segIdxB)];
                const b = list[Math.max(segIdxA, segIdxB)];
                const da = a.t1S - a.t0S;
                const db = b.t1S - b.t0S;
                const total = da + db || 1;
                // 合并值按时长加权(§5.4 merge 行)
                a.pan = round((a.pan * da + b.pan * db) / total, 1);
                a.volDb = round((a.volDb * da + b.volDb * db) / total, 1);
                a.loudnessLufs = round(
                    (a.loudnessLufs * da + b.loudnessLufs * db) / total,
                    1,
                );
                a.t1S = b.t1S;
                a.origin = "user_edited";
                a.locked = true;
                unmark(a);
                list.splice(list.indexOf(b), 1);
            } else if (op === "set_values") {
                const { segIdx, pan, volDb } = payload;
                if (!inBounds(segIdx)) return BAD_ARG();
                if (pan === undefined && volDb === undefined) return BAD_ARG();
                const seg = list[segIdx];
                if (pan !== undefined) {
                    if (!isFiniteNumber(pan)) return BAD_ARG();
                    seg.pan = clamp(round(pan, 1), -100, 100);
                }
                if (volDb !== undefined) {
                    if (!isFiniteNumber(volDb)) return BAD_ARG();
                    seg.volDb = clamp(round(volDb, 1), -24, 12);
                }
                seg.origin = "user_edited";
                seg.locked = true;
                unmark(seg);
            } else {
                // set_locked:单纯切 locked,**不改 origin**(§5.4),也不动手动标记([SL-548])
                const { segIdx, locked } = payload;
                if (!inBounds(segIdx) || typeof locked !== "boolean") {
                    return BAD_ARG();
                }
                list[segIdx].locked = locked;
            }

            renumber(list);
            pushSegments("edit", [ch]);
            return OK();
        },

        // ---- §1.23 ------------------------------------------------------------
        recaptureArm(tracksMask, startS, endS, autoStop) {
            // [J87] 布防带一个副作用:**自动打开 01 采集**,撤防再把它恢复成布防前的值
            // (只有「是我们替用户开的」才关回去)。真桥落在 `armRecapture`/`disarmRecapture`
            // (OutputProcessor),这里必须同款 —— CLAUDE.md §10「mock 桥必须与真桥同契约」。
            // 两侧分叉的代价刚在 SL-190 上付过一次:冒烟测的是宽松那一侧,真桥的洞漏出去了。
            // `& 0x7fff` 与真桥同口径:bit15 是 §9.2 保留位,掩完为 0 要走 noTracks,不能变成
            // 「不限轨」(那会让轨维门控整个失效)。
            const mask = Number.isInteger(tracksMask)
                ? (tracksMask >>> 0) & 0x7fff
                : 0;
            const s = isFiniteNumber(startS) ? startS : 0;
            const e = isFiniteNumber(endS) ? endS : 0;
            const echo = { tracksMask: mask, startS: s, endS: e };
            const disarm = () => {
                // state 里一律归零(与真桥 `disarmRecaptureLocked` 同款:runtime 的
                // recaptureTracksMask 置 0)。**回执**另说 —— 拒绝态要把用户传进来的三个值
                // 原样回显,那是 §1.23 的回执形状,不是 state。
                const patch = {
                    recapture: {
                        armed: false,
                        tracksMask: 0,
                        startS: 0,
                        endS: 0,
                        autoStop: false,
                    },
                };
                // 恢复布防前的采集态:只有我们开的才关回去,且现在得还开着
                // (布防期间用户自己关过 = 他接管了,不再替他动)。
                if (
                    model.recaptureAutoEnabledCapture &&
                    model.snapshot.global.capture_enabled
                ) {
                    patch.global = { capture_enabled: false };
                }
                model.recaptureAutoEnabledCapture = false;
                patchState(patch);
            };
            // 撤销布防(§1.23 语义行的显式约定;与 range 的哨兵无关)
            if (mask === 0 && s === 0 && e === 0) {
                disarm();
                return { armed: false, ...echo };
            }
            // 拒绝态也走 disarm():真桥的 handleRecaptureArm 在 reason 分支上调的是
            // `processor_.disarmRecapture()`,两侧必须同款。只把 armed 抹成 false 的话,
            // 上一次布防若是我们替用户开的采集,这一发被拒之后采集会一直开着、
            // `recaptureAutoEnabledCapture` 也留成 true —— mock 内部状态自相矛盾,而且
            // 这就是「同一份清位逻辑留了第二份」的经典起点(PR #131 评审重要-1)。
            const reject = (reason) => {
                disarm();
                return { armed: false, ...echo, reason };
            };
            // 判序与真桥对齐:`handleRecaptureArm` 是 noTracks → noSelection → readOnly。
            // §1.23 没规定优先级,两边随便排都不违约 —— 但既然这轮在收「同款」,顺手对齐,
            // 免得将来某个用例同时满足两条时两侧报出不同的 reason(评审建议④)。
            // noTimeline 排在最后([SL-478] 起真桥 `handleRecaptureArm` 也有这一支,同序)。
            if (mask === 0) return reject("noTracks");
            if (!(s < e)) return reject("noSelection");
            if (readOnly()) return reject("readOnly");
            if (model.caps.noTimeline) return reject("noTimeline");
            // 只在 false→true 那一跳记「是不是我们开的」:中途改选区会再发一次布防
            // (04 §4.2 ②),那时重记就会把「布防前」的账冲掉,撤防后再也关不回去。
            const patch = {
                recapture: { armed: true, ...echo, autoStop: !!autoStop },
            };
            if (!model.snapshot.recapture || !model.snapshot.recapture.armed) {
                model.recaptureAutoEnabledCapture =
                    !model.snapshot.global.capture_enabled;
            }
            if (!model.snapshot.global.capture_enabled) {
                patch.global = { capture_enabled: true };
            }
            patchState(patch);
            return { armed: true, ...echo };
        },

        // ---- §1.24 ------------------------------------------------------------
        clearCoverage(tracksMask, startS, endS) {
            if (readOnly()) return OBSERVER();
            const mask = Number.isInteger(tracksMask) ? tracksMask >>> 0 : 0;
            if (
                mask === 0 ||
                !isFiniteNumber(startS) ||
                !isFiniteNumber(endS) ||
                !(startS < endS)
            ) {
                return BAD_ARG();
            }
            const chList = channelsOfMask(mask);
            // 从 coverage 预览缓存里**真扣除**(T33 Wave 2):波形侧 covered 位、
            // affectedOf 的 §1.5 口径与 coveragePct 三处随之一致。
            let clearedS = 0;
            for (const ch of chList) {
                const before = model.coverageRanges.get(ch) || [];
                const after = subtractRange(before, startS, endS);
                clearedS += coveredLenOf(before) - coveredLenOf(after);
                model.coverageRanges.set(ch, after);
                const pct = round(
                    clamp(
                        (coveredLenOf(after) / model.durationS) * 100,
                        0,
                        100,
                    ),
                    1,
                );
                model.coveragePct.set(ch, pct);
            }
            // [J152] 例外②:受理后补发一次**全量**(15 轨全带,不看走带),与 native 同形 ——
            // native 清除后作废增量基线,补发那一帧的增量 = 剩余的全部覆盖(见
            // fullCaptureProgressPayload 头注)。mock 是同步发的,native 在下一拍(≤40ms)发。
            emit("scvb.captureProgress", fullCaptureProgressPayload());
            return { ok: true, clearedS: round(clearedS, 2) };
        },

        // ---- §1.25 / §1.26(brief:栈空即可)------------------------------------
        undo() {
            return { ok: false };
        },
        redo() {
            return { ok: false };
        },

        // ---- §1.27(request/response,绝不进事件流)------------------------------
        requestWaveform(ch, startS, endS, cols) {
            if (
                !Number.isInteger(ch) ||
                ch < 1 ||
                ch > CHANNEL_COUNT ||
                !Number.isInteger(cols) ||
                cols < 1 ||
                cols > 4096 ||
                !isFiniteNumber(startS) ||
                !isFiniteNumber(endS) ||
                !(startS < endS)
            ) {
                return BAD_ARG();
            }
            const tile = makeWaveformTile(ch, startS, endS, cols);
            // 用 coverage 预览缓存把 covered 位收敛到当前真覆盖,**双向**:
            //  · `clearCoverage` 扣掉的 → 变未覆盖哨兵(§1.27 未覆盖列纪律);
            //  · `captureProgress.addedRanges` 新增的 → 从哨兵补回可画值。
            // 只做单向(pr-agent)会让新采区永远画成未覆盖斜纹,而同一份 mock 的
            // `coveragePct` / `affectedOf` 已经把它算作覆盖 —— mock 自己不自洽。
            // ⚠ 补值 -80 是**占位近似**,不是真降采样结果:本 mock 的 fixture 波形
            // 由 makeWaveformTile 按固定种子生成,采集时段之外没有"真实素材"可降,
            // 故只保证「可画且不像静音」。真引擎从特征流降采样,不走这条路。
            const cov = model.coverageRanges.get(ch);
            if (cov) {
                const colW = (endS - startS) / cols;
                for (let i = 0; i < cols; i++) {
                    const c0 = startS + i * colW;
                    const inCov = overlapsRanges(cov, c0, c0 + colW);
                    if (inCov === !!tile.covered[i]) continue;
                    if (!inCov) {
                        tile.covered[i] = 0;
                        tile.minDb[i] = -160;
                        tile.maxDb[i] = -160;
                        tile.vad[i] = 0;
                        tile.stale[i] = 0;
                        tile.passId[i] = 0;
                    } else {
                        tile.covered[i] = 1;
                        tile.minDb[i] = -80;
                        tile.maxDb[i] = -80;
                        tile.passId[i] = 1;
                    }
                }
                // 吸附候选也只保留仍在覆盖内的:否则边界拖拽会吸到已被
                // clearCoverage 清掉的区域里去(那里根本没有能量谷可言)。
                tile.valleys = (tile.valleys || []).filter((v) =>
                    overlapsRanges(cov, v, v + 0.01),
                );
            }
            // [J146] vad 列的后验来源(§1.27 口径补写):拖动档预览期间,写回窗内取预览着色罩
            // (native 读覆盖层);其余时候取**上一次落地的分析**所用参数下的着色罩(native 读 vadP)。
            // 默认参数下着色罩 = fixture 乐句原样,所以没分析过 / 按默认分析过的 preview 与改动前逐列相同。
            const pv = model.vadPreview && model.vadPreview.byCh.get(ch);
            const colW = (endS - startS) / cols;
            const paintMask = (mask, w0, w1) => {
                for (let i = 0; i < cols; i++) {
                    if (!tile.covered[i]) continue;
                    const tMid = startS + (i + 0.5) * colW;
                    if (tMid < w0 || tMid >= w1) continue;
                    tile.vad[i] = mask.some(
                        (m) => tMid >= m.t0S && tMid < m.t1S,
                    )
                        ? 1
                        : 0;
                }
            };
            if (model.analyzedVad) {
                const covNow = model.coverageRanges.get(ch) || [];
                paintMask(
                    vadPreviewOf(
                        ch,
                        model.analyzedVad,
                        model.snapshot.analysis.segmentation,
                        { startS: 0, endS: Number.MAX_VALUE }, // 整条时间线(vadPreviewOf 只收有限窗)
                        covNow,
                    ).mask,
                    -Infinity,
                    Infinity,
                );
            }
            if (pv) {
                paintMask(
                    pv.mask,
                    model.vadPreview.startS,
                    model.vadPreview.endS,
                );
            }
            return tile;
        },

        // ---- §1.28 / §1.29 ----------------------------------------------------
        setUiScale(f) {
            if (!DESIGN.output.presets.includes(f)) return BAD_ARG();
            patchState({ ui: { scale: f } });
            return OK();
        },
        commitUiScale() {
            return OK();
        },

        // ---- §1.30(未知 code 回退 zh 并回推实际值)------------------------------
        setLang(code) {
            const next = ENUMS.language.includes(code) ? code : "zh";
            // 调到这个桥口就等于「用户显式选过语言」——首启语言卡据此不再问(随工程 +
            // 跨工程各一位,与 guide_seen/guide_seen_global 同构)。web 启动时的语言回填
            // 走 setLang(..., {push:false}) 不经桥,不会误置位。
            patchState({
                ui: { language: next, lang_chosen: true },
                // demo 轨名随语言重定位(仅 mock;用户改过的 label 不在 demo 词条内 → 不动)
                channels: localizeDemoChannels(
                    model.snapshot.channels,
                    next,
                    T,
                ),
            });
            model.snapshot.lang_chosen_global = true;
            return OK();
        },

        // ---- §1.31 ------------------------------------------------------------
        setActiveTab(tab) {
            if (!ENUMS.activeTab.includes(tab)) return BAD_ARG();
            patchState({ ui: { active_tab: tab } });
            return OK();
        },

        // ---- §1.32 / §1.33(alsoGlobal 只写全局默认位,不回写 state)-------------
        setGuideSeen(seen, alsoGlobal = true) {
            patchState({ ui: { guide_seen: !!seen } });
            if (alsoGlobal !== false) model.snapshot.guide_seen_global = !!seen;
            return OK();
        },
        setTourSeen(seen, alsoGlobal = true) {
            patchState({ ui: { tour_seen: !!seen } });
            if (alsoGlobal !== false) model.snapshot.tour_seen_global = !!seen;
            return OK();
        },

        // ---- §1.34(幂等)------------------------------------------------------
        confirmPrintGuard() {
            patchState({ print_guard: { pending: false } });
            return OK();
        },

        // ---- §1.35([J75] T43)------------------------------------------------
        // 形制照 §1.31 setActiveTab:枚举外的值回 badArg,合法值写 state 子树后经
        // scvb.state 回推。字段定义/默认值/迁移语义见
        // docs/contract-changes/20260825-master-chart-mode.md。
        setMasterChartMode(mode) {
            if (!CHART_MODES.includes(mode)) return BAD_ARG();
            patchState({ ui: { master_chart_mode: mode } });
            return OK();
        },

        // ---- §1.36 exportSuggestions(scope)(T41)---------------------------------
        // **已在冻结契约里**:§1.36 定义齐全、§7 manifest 收录、§5.6 的
        // cancelled / noData / ioError 三值也已登记(随 [J81] 修宪转正,变更文档
        // docs/contract-changes/20260825-export-suggestions.md),PENDING_FUNCS.output 现已为空。
        // [SL-256] 起真宿主的 OutputEditor 也挂上了 handler(保存对话框 +
        // src/core/export/SuggestionExport 落盘),mock 与真宿主现在都全功能。
        //
        // 本方法扮演的是 **C++ 侧**:从自己这份 state 真相(段表 + 版本名)独立数出行数,
        // 而不是把 UI 算好的数字收回来 —— 于是「UI 那张表的行数」与「导出报回的行数」是
        // 两条独立算路,冒烟里对上了才说明两侧口径一致(smoke-t41-suggestions.mjs ⑤)。
        // 真落盘不做(浏览器里没有保存对话框),只回一个可展示的 path;预览页里能打开的
        // CSV 由 UI 用同一份行集另存(tab-suggestions.js 的 downloadForPreview)。
        //
        // scope:{versions?:"active"|"all", tracksMask?:u16, startS?, endS?}
        //        缺省 = 当前激活版本 + 全 15 轨 + 全时间线。
        exportSuggestions(scope) {
            const sc = isPlainObject(scope) ? scope : {};
            const versions = sc.versions === undefined ? "active" : sc.versions;
            if (versions !== "active" && versions !== "all") return BAD_ARG();

            const mask = Number.isInteger(sc.tracksMask)
                ? sc.tracksMask & 0x7fff // bit15 保留 0(契约 §9.2)
                : 0x7fff;
            const startS = isFiniteNumber(sc.startS) ? sc.startS : -Infinity;
            const endS = isFiniteNumber(sc.endS) ? sc.endS : Infinity;
            if (!(endS > startS)) return BAD_ARG();

            const chList = channelsOfMask(mask);
            // 与窗口有重叠的段整段计一行(段值不裁剪,与 C++ 侧 inWindow 同口径)
            const countIn = (segments) =>
                segments.filter((s) => s.t1S > startS && s.t0S < endS).length;

            let rows = 0;
            for (const ch of chList) rows += countIn(segmentsOf(ch));
            if (versions === "all") {
                // 非激活版本的段表不在 model 里(§2.8 一次只下发一个版本),照
                // setVersionActive 的同款做法用生成器现取;C++ 侧则直接读 CRVS 真身。
                for (let v = 1; v <= VERSION_COUNT; v++) {
                    if (v === model.segVersion) continue;
                    for (const entry of makeSegments(v, "snapshot", chList)
                        .channels) {
                        rows += countIn(entry.segments);
                    }
                }
            }
            if (rows === 0) return { ok: false, reason: "noData" };

            const active = model.snapshot.global.version_active;
            const meta = model.snapshot.versions[active - 1] || {};
            const tag = versions === "all" ? "all" : meta.name || "V" + active;
            return {
                ok: true,
                rows,
                path:
                    "C:\\Users\\<preview>\\Documents\\SCVB-suggestions-" +
                    String(tag).replace(/[\\/:*?"<>|\s]+/g, "_") +
                    ".csv",
            };
        },
    };

    return backend;
}

// -----------------------------------------------------------------------------
// 4. Input 后端 —— 契约 §3 的 7 个函数
// -----------------------------------------------------------------------------

function buildInputBackend(ctx) {
    const { model, emit, markReady, patchState, later } = ctx;

    const OK = () => ({ ok: true });

    /** claim 结果 → §5.2 六态。 */
    function claimStateFor(channelId) {
        if (channelId === 0) return "unassigned";
        // §5.2:active 需「被本组 Output 健康读取」(connected_mask 本位=1);
        // outputOnline 在线但 maskBit=0(等待 Output/passthrough)应归 idle,不得归 active。
        return model.conn.outputOnline && model.conn.maskBit
            ? "active"
            : "idle";
    }

    const backend = {
        // ---- §3.1 -------------------------------------------------------------
        requestInitialState() {
            const snap = clone(model.snapshot);
            markReady();
            return snap;
        },

        // ---- §3.2 ---------------------------------------------------------------
        // 返回并集([J156]):{ok} | {conflict:true} | {ok:false, reason:"abiMismatch"|"unavailable"|"badArg"}。
        // mock 只产前四种:非法 n 走夹取、不产 badArg(返回行登记的形状,mock 可以只产其中一部分)。
        setChannelId(n) {
            const next = clampInt(
                n,
                0,
                CHANNEL_COUNT,
                model.snapshot.channel_id,
            );
            // [SL-463 / J156] 场景 claim-abi-mismatch(`caps.claimFailure="abiMismatch"`):本组 registry
            // 由另一 abi 的 SCVB 建。真桥上这一支在**打开 registry** 时就失败(首次选通道 / 换组才会打开),
            // 先于占用判定,所以排在冲突前面;一个 slot 也没持住 ⇒ channel_id 报 0(§3.1)。
            // 已绑定通道时(同组换通道不重开 registry)真桥走不到这一支 —— 该场景开箱就是未分配。
            if (next > 0 && model.caps.claimFailure === "abiMismatch") {
                patchState({
                    channel_id: 0,
                    claim: "abiMismatch",
                    abi_remote: model.snapshot.version.abi + 1,
                });
                return { ok: false, reason: "abiMismatch" };
            }
            const occupiedByOthers =
                next > 0 &&
                ((model.caps.occupiedMask >>> (next - 1)) & 1) === 1 &&
                next !== model.snapshot.channel_id;
            if (occupiedByOthers) {
                // [SL-446 mock 补齐] 真桥的补偿式回滚:已经绑定着某个通道时,转移被拒不会把
                // 会话打回"未分配"——它会把原通道抢回来,claim 如实报**实际状态**(通常是
                // active),不是冻结在 "conflict" 上。红 toast 来自这次 RPC 的返回值
                // ({conflict:true},下面照样返回),不是 scvb.error——真桥的 scvb.error 是
                // 按 tick 采样的 claim 边沿触发的,回滚在同一次调用内同步完成,claim 从未在
                // 任意一次采样时刻停留在 "conflict" 上,边沿检测**根本捕捉不到这次冲突**,
                // 所以真桥这条路径不发 scvb.error。只有从未绑定过(channel_id 当前是 0,没有
                // 旧通道可回滚)才会真的停在 "conflict"——这种硬失败场景下 claim 确实持续
                // 停在 "conflict"(不会自己变回别的态),边沿检测能捕捉到,scvb.error 才会发。
                // ⚠ [已知限制,未被任何夹具验证] `hadPreviousChannel === true` 这条分支
                // 今天**没有任何夹具能走到**——`state-driver.js` 的 `channel-conflict` 夹具把
                // `caps.occupiedMask` 设成 `ALL_CHANNELS_MASK`(全部 15 个通道都标记占用),
                // 用户在这个夹具下永远无法先成功绑定任何一个通道,`model.snapshot.channel_id`
                // 因此恒为 0,这个分支恒走不到。**这条分支改错了也不会红**——谁动它都得手工
                // 核对真桥行为(见上面注释),不能靠跑一遍 web-smoke 判断。要钉住它需要一个
                // 新夹具:先给用户留一个未占用的通道能成功绑定,再让他点一个别的、已占用的
                // 通道触发这条分支;`ALL_CHANNELS_MASK` 被 6-7 个不同夹具共用,不能为了这
                // 一条直接改掉,需要新增专门的夹具/URL 参数(已记 **SL-456**,工具链卡,默认不派工)。
                const hadPreviousChannel = model.snapshot.channel_id > 0;
                const claim = hadPreviousChannel
                    ? claimStateFor(model.snapshot.channel_id)
                    : "conflict";
                patchState({ claim });
                if (!hadPreviousChannel) {
                    emit(
                        "scvb.error",
                        makeError("channelConflict", {
                            ch: next,
                            detail: { groupId: model.snapshot.group_id },
                        }),
                    );
                }
                return { conflict: true };
            }
            // [SL-463 / J156] 场景 claim-unavailable(`caps.claimFailure="unavailable"`):通道抢到了、
            // 但建段失败(真桥在 claimInput 之后的 createSegments 那一步 ⇒ 排在冲突判定之后)。
            // 已绑定着别的通道:补偿式回滚,会话留在原通道,state 一个字段都不变(与冲突那支同形);
            // 首次选通道:没有可回滚的,一个 slot 也没持住 ⇒ channel_id 0 + claim "idle"(§5.2 ② 支)。
            // 回执两种情况都是失败 —— 这正是本卡要修的:真桥此前在这里回 {ok:true}。
            if (
                next > 0 &&
                next !== model.snapshot.channel_id &&
                model.caps.claimFailure === "unavailable"
            ) {
                if (model.snapshot.channel_id === 0) {
                    patchState({ channel_id: 0, claim: "idle" });
                }
                return { ok: false, reason: "unavailable" };
            }
            const claim = claimStateFor(next);
            patchState({ channel_id: next, claim });
            // 本实例占的位也算进 occupiedMask(§4.2 字段纪律),并同步音频路径。
            const own = next > 0 ? 1 << (next - 1) : 0;
            mergeDeep(model.conn, {
                maskBit: claim === "active",
                passthrough: claim !== "active",
                capturing: claim === "active" && model.conn.capturing,
                occupiedMask: (model.caps.occupiedMask | own) >>> 0,
            });
            emit("scvb.conn", clone(model.conn));
            return OK();
        },

        // ---- §3.3 -------------------------------------------------------------
        setGroupId(g) {
            const next = clampInt(g, 1, 8, model.snapshot.group_id);
            if (model.caps.groupConflict) {
                patchState({ claim: "conflict" });
                emit(
                    "scvb.error",
                    makeError("channelConflict", {
                        ch: model.snapshot.channel_id || 1,
                        detail: { groupId: next },
                    }),
                );
                return { conflict: true };
            }
            // [SL-463 / J156] 场景 claim-unavailable:新组里建段失败。组号**已经**换过去(真桥的
            // changeGroup 失败也不退回旧组),本实例在新组一个 slot 也没持住 ⇒ channel_id 0 + "idle"。
            // 真桥另有一支「新组 ctrl 段打不开 ⇒ 组号不变」,mock 不造(界面反馈两支同形:抖胶囊 + toast)。
            // 未选通道时改组不 claim 任何 slot,真桥不会失败 —— 这里同样只在 channel_id>0 时失败。
            if (
                next !== model.snapshot.group_id &&
                model.snapshot.channel_id > 0 &&
                model.caps.claimFailure === "unavailable"
            ) {
                patchState({ group_id: next, channel_id: 0, claim: "idle" });
                return { ok: false, reason: "unavailable" };
            }
            patchState({
                group_id: next,
                claim: claimStateFor(model.snapshot.channel_id),
            });
            return OK();
        },

        // ---- §3.4(经 ctrl 命令环投递;Input 侧只做乐观显示,以 scvb.config 回执为准)
        remoteSetPriority(n) {
            if (model.snapshot.channel_id === 0) {
                return { queued: false, reason: "unassigned" };
            }
            if (!model.conn.outputOnline) {
                return { queued: false, reason: "outputOffline" };
            }
            if (model.caps.ringFull) {
                return { queued: false, reason: "ringFull" };
            }
            const value = clampInt(n, 0, 10, model.config.priority);
            // Output [M] 消费后落 state 再经 config_seq 变化回执(mock 用 120ms 模拟往返)
            later(120, () => {
                mergeDeep(model.config, {
                    priority: value,
                    config_seq: model.config.config_seq + 1,
                });
                emit("scvb.config", clone(model.config));
            });
            return { queued: true };
        },

        // ---- §3.5 / §3.6 / §3.7 ------------------------------------------------
        setUiScale(f) {
            if (!DESIGN.input.presets.includes(f)) {
                return { ok: false, reason: "badArg" };
            }
            patchState({ ui: { scale: f } });
            return OK();
        },
        commitUiScale() {
            return OK();
        },
        setLang(code) {
            const next = ENUMS.language.includes(code) ? code : "zh";
            patchState({ ui: { language: next } });
            return OK();
        },

        // ---- §3.8 setGuideSeen([J80] T48 Input 首启轻量引导)---------------------
        // **已在冻结契约里**:§3.8 定义齐全、§7 manifest.input 收录(Input 函数表 8 个),
        // `PENDING_FUNCS.input` 现已为空(随 [J81] 修宪转正,变更文档
        // docs/contract-changes/20260825-input-guide-seen.md);[SL-258] 起真宿主的
        // InputEditor 也挂上了 handler,mock 与真宿主现在都全功能。
        // 形制逐字照 Output 侧 §1.32:工程位写 state.ui.guide_seen 并经 scvb.state 回推;
        // alsoGlobal 只写系统级全局默认位(**不回写 state**,故不进 patchState)。
        setGuideSeen(seen, alsoGlobal = true) {
            patchState({ ui: { guide_seen: !!seen } });
            if (alsoGlobal !== false) model.snapshot.guide_seen_global = !!seen;
            return OK();
        },
    };

    return backend;
}

// -----------------------------------------------------------------------------
// 5. 出厂 + 结构化 parity 自检
// -----------------------------------------------------------------------------

/**
 * 结构化自检(契约 §0.7 的运行期兜底,比 createBridge 的校名早一步):
 * 实现集合与 `BRIDGE_FUNCTIONS[role]` **双向**相等 —— 少一个是漏实现,
 * 多一个说明写手自造了契约外的名字(§0.1 第 4 条:不得出现语义重复的双入口)。
 *
 * **唯一豁免 = `PENDING_FUNCS`**:走冻结契约变更流程、native 侧尚未落地的名字
 * (见 bridge.js 里那张表的头注)。豁免只放行「在名单上」的名字 —— 随手自造一个
 * 契约外的方法仍然当场炸,双向相等这条纪律没有被削弱。
 */
function assertParity(role, backend) {
    const want = BRIDGE_FUNCTIONS[role];
    const pending = PENDING_FUNCS[role] || [];
    const have = Object.keys(backend).filter((k) => k !== "addEventListener");
    const missing = want.filter((n) => typeof backend[n] !== "function");
    const extra = have.filter((n) => !want.includes(n) && !pending.includes(n));
    if (missing.length > 0 || extra.length > 0) {
        throw new Error(
            `juce-bridge-mock:${role} 侧与契约 §7 manifest 不等 —— ` +
                `缺 ${missing.length} 个 [${missing.join(", ")}];` +
                `多 ${extra.length} 个 [${extra.join(", ")}]`,
        );
    }
}

/**
 * 造一个 mock 后端。
 *
 * @param {{role:"output"|"input", world:object}} options
 *   world 由 `state-driver.js` 的 `buildWorld()` 组装(fixture 初始状态 + caps 场景开关)。
 * @returns {{backend:object, ctl:object}}
 *   backend —— 直接喂给 `createBridge({role, mockBackend})`(= window.__SCVB_MOCK__);
 *   ctl     —— 给 driver 用的控制面(emit / 首帧编排 / 走带同步),**不挂在 backend 上**,
 *              以保证 backend 的键集恰好是「契约函数 + addEventListener」。
 */
export function createMockBackend(options = {}) {
    const { role, world } = options;
    if (role !== "output" && role !== "input") {
        throw new TypeError(
            `createMockBackend:role 必须是 "output" 或 "input",实得 ${JSON.stringify(role)}`,
        );
    }
    if (!world || !world.caps) {
        throw new TypeError(
            "createMockBackend:缺少 world(由 state-driver.js 的 buildWorld() 组装)",
        );
    }
    const ctx = makeContext(role, world);
    const backend =
        role === "output" ? buildOutputBackend(ctx) : buildInputBackend(ctx);
    backend.addEventListener = ctx.addEventListener;
    assertParity(role, backend);
    return { backend, ctl: ctx.ctl };
}
