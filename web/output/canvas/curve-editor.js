// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB Output · Tab1 pan 角度域增益曲线编辑器(T34)
// -----------------------------------------------------------------------------
// 目标:与 scvb_core 同一条插值算法的可视编辑器(02 §7 / 契约 §1.17;拖动实时预览 §1.37,[J157])。
// 职责边界:
//   • 本文件只管**曲线窗内部**(加点/拖拽/Q/shape/删除/a11y/side 三段选 + 手柄方向指示
//      + MS 等效增益叠加线)。窗外的 eyebrow / 图例 / X/Y 刻度 / 空态 DOM 仍是
//     index.html + tab-master.js 的既有结构,本文件不重建它们。
//   • 两段导出:**纯函数**(无 DOM,node 可直接 import 断言)+ createCurveEditor()
//     (DOM 接线)。模块顶层零副作用、零 document 触碰。
//
// 数学真源(与 src/core/analysis/PanCurve.{h,cpp} 逐字同构):
//   G(P) = clamp( Σ_k Shape_k(P), −24, +12 )   [dB]
//   半宽 Δ = 100 / Q;bell u=(P−P₀)/Δ;A·2^(−u²)
//   shelf:u 由 side 决定 —— right→(P−P₀)/Δ、left→(P₀−P)/Δ、
//          out→P₀≥0 按 right / P₀<0 按 left(对任意 P₀ 确定性求值,无未定义区)
//   shelf:A·0.5·(1+tanh(2u))
//   cut:slope 模型 —— d = 侧向距离(right→P−P₀、left→P₀−P、out→sign(P₀) 定),
//        d=max(|d|,d0)(d0=1°),u=log2(d/d0),u_b=|A|/s(q 承载 slope),
//        G=A·smoothstep(u/u_b) clamp 到 [A,0];d≤0(保留侧)→0
//   LUT = 32769 点(−100..+100,步长 ≈0.0061,奇数保证 0° 恰为格点;见 LUT_SIZE);
//        gainDb(P)=clamp + 线性插值。
//   MS 等效增益(02 §8.4,J68 纯显示层):
//        t=ms_balance/100;g_M=1−max(t,0);g_S=1−max(−t,0);θ=(P+100)/200·(π/2)
//        g_eq(P)=10·log10(max(½·[g_M²(1+sin2θ)+g_S²(1−sin2θ)], 1e−12))
//
// 纪律:状态一律写 data-* 属性;词条一律走 web/shared/i18n.js 的 curve.* key;
// 不改 tab-master.js / canvas/meter.js 的既有逻辑;模块顶层零副作用。
// =============================================================================

// =============================================================================
// 一、纯函数(无 DOM;node 侧断言面 + 对拍脚本共用)
// =============================================================================

/** 点数上限(契约 §1.17 整表提交 ≤16 点)。 */
export const MAX_POINTS = 16;

/**
 * [J157] 拖动预览的桥面节流间隔(ms):≤ 20 Hz(契约 §1.37;用户裁定「拖动中预览限速(≤20Hz)
 * 不逐帧提交」)。C++ 侧另有同值的限速与回收闸,**权威在那边**;这里节流是让桥面不逐帧下发。
 */
export const PREVIEW_MIN_INTERVAL_MS = 50;

/**
 * 触控板滑一下是几十记小位移,每记都算一格的话 Q 一下就到头,所以攒够 WHEEL_STEP_PX 才算一格。
 * 鼠标的一格不能靠位移大小认:Windows 一格 100 px,Mac 上慢慢拨一格只有约 4 px(系统按速度放大)。
 * 改按间隔认:触控板每 8–16 ms 一记,手拨滚轮的两格隔得比 WHEEL_GAP_MS 久,隔开的每一记都算一格;
 * 拨得比这还快时,系统已经把每格放大到 WHEEL_STEP_PX 以上。手指在触控板上挪得很慢时也会隔开,
 * 那时每记只有 1–3 px,比鼠标的一格小,照样攒着算。
 */
const WHEEL_STEP_PX = 30;
const WHEEL_GAP_MS = 50;
const WHEEL_NOTCH_PX = 3.5;

/** 单调时钟(ms);节流只看差值。node 冒烟与浏览器都有 performance。 */
function nowMs() {
    return typeof performance !== "undefined" && performance.now
        ? performance.now()
        : Date.now();
}

/** Q 值域(02 §7:Q ∈ [0.5, 10])。 */
export const Q_RANGE = Object.freeze({ min: 0.5, max: 10 });

/** 加点默认 Q(05 §6.2 交互表:双击空白新增默认 q=1)。 */
export const DEFAULT_Q = 1;

/** 加点默认 shape / side(05 §6.2 + 契约 §1.17)。 */
export const DEFAULT_SHAPE = "bell";
export const DEFAULT_SIDE = "out";

/** cut 斜率档位(dB/oct;02 §7.1 修订 / 契约 §1.17)。 */
export const SLOPES = Object.freeze([6, 12, 18, 24]);
/** cut 默认斜率(dB/oct)。 */
export const DEFAULT_SLOPE = 12;

/** cut slope 模型侧向距离地板 d0 = 1.0(度)。 */
export const CUT_D0 = 1;

/** shape / side 枚举(契约 §1.17;side 默认 out,J07)。 */
export const SHAPES = Object.freeze(["bell", "shelf", "cut"]);
export const SIDES = Object.freeze(["out", "left", "right"]);

/** 角度域(契约 §1.17:angle −100..100)。 */
export const ANGLE_MIN = -100;
export const ANGLE_MAX = 100;

/** UI 编辑/显示域(05 §6.2:「y 夹显示范围(建议 ±12dB)」)。 */
export const GAIN_DB_MIN = -12;
export const GAIN_DB_MAX = 12;

/** DSP 整体 clamp 边界(02 §7.1 / PanCurve.h)。 */
export const CURVE_DB_MIN = -24;
export const CURVE_DB_MAX = 12;

/** LUT 点数(32769;PanCurve.h kPanCurveLutSize,cut slope 窄斜坡提密后口径)。 */
export const LUT_SIZE = 32769;

/** side=out 中心区阈值(02 §7.1:UI 在 |angle|<5 时强制改选 left/right)。 */
export const CENTER_SIDE_THRESHOLD = 5;

/** 画布逻辑尺寸(与 index.html 曲线窗 SVG viewBox 同源)。 */
export const PLOT_W = 660;
export const PLOT_H = 214;
/** 0 dB 的 y 坐标 / +12 dB 的 y 坐标(设计稿网格 y=109 / y=35)。 */
export const PLOT_ZERO_Y = 109;
export const PLOT_TOP_Y = 35;

export function clamp(lo, hi, v) {
    return v < lo ? lo : v > hi ? hi : v;
}

/** 占位符求值(与 tab-master.js 的 format 同口径;i18n 只发字典,不做模板求值)。 */
export function format(text, vals) {
    return String(text).replace(/[{](\w+)[}]/g, (m, k) =>
        Object.prototype.hasOwnProperty.call(vals, k) ? String(vals[k]) : m,
    );
}

// ---------------------------------------------------------------- DSP 数学
/** 半宽 Δ = 100/Q(02 §7.1)。 */
export function halfWidth(q) {
    return 100 / q;
}

/** 单点形状求值(dB,不 clamp)。与 PanCurve.cpp bellValue/shelfValue/cutValue 同构。 */
export function evalShape(pt, pan) {
    if (pt.shape === "shelf" || pt.shape === "cut") {
        // 侧向距离 d(带号,切除侧为正):right→(P−P₀)、left→(P₀−P)、out→sign(P₀)。
        let d;
        if (pt.side === "left") d = pt.angle - pan;
        else if (pt.side === "right") d = pan - pt.angle;
        else d = pt.angle >= 0 ? pan - pt.angle : pt.angle - pan;
        if (pt.shape === "shelf") {
            const u = d / halfWidth(pt.q);
            return pt.gain_db * 0.5 * (1 + Math.tanh(2 * u));
        }
        // cut:slope 模型(q 承载 slope dB/oct);无谐振凸起 R。
        if (d <= 0) return 0; // 保留侧:只切该侧,切点自身不受影响
        const a = pt.gain_db; // A(cut 恒 ≤0)
        const s = pt.q; // slope(dB/oct)
        if (!(s > 0)) return 0;
        const dd = Math.max(d, CUT_D0);
        const u = Math.log2(dd / CUT_D0);
        const ub = Math.abs(a) / s;
        if (!(ub > 0)) return 0; // A=0 → 无切除(避免 0/0 = NaN)
        const w = clamp(0, 1, u / ub);
        const ss = w * w * (3 - 2 * w);
        const lo = Math.min(a, 0);
        const hi = Math.max(a, 0);
        return clamp(lo, hi, a * ss); // clamp 到 [A, 0]
    }
    const u = (pan - pt.angle) / halfWidth(pt.q);
    return pt.gain_db * Math.pow(2, -(u * u));
}

function clampDb(db) {
    return db < CURVE_DB_MIN
        ? CURVE_DB_MIN
        : db > CURVE_DB_MAX
          ? CURVE_DB_MAX
          : db;
}

/** 整条曲线解析求值:Σ 各点 + clamp 到 [−24, +12] dB(02 §7.1)。 */
export function evalCurve(points, pan) {
    let db = 0;
    for (const pt of points) db += evalShape(pt, pan);
    return clampDb(db);
}

/**
 * 32769 点 LUT(与 PanCurveLut::rebuild 同构)。返回 Float32Array —— C++ 侧
 * m_lut 是 std::array<float,32769>,(float)clampDb(db) 的 float32 取整与 Float32Array
 * 存储天然一致。网格 pan = −100 + 200·i/32768 是二进制有理数,float/double 均精确。
 */
export function buildLut(points) {
    const lut = new Float32Array(LUT_SIZE);
    for (let i = 0; i < LUT_SIZE; i++) {
        const pan = -100 + (200 * i) / (LUT_SIZE - 1);
        let db = 0;
        for (const pt of points) db += evalShape(pt, pan);
        lut[i] = clampDb(db);
    }
    return lut;
}

/** clamp + 线性插值(与 PanCurveLut::gainDb 同构)。 */
export function lutGainDb(lut, pan) {
    const clamped = clamp(-100, 100, Number.isFinite(pan) ? pan : 0);
    const x = (clamped * (LUT_SIZE - 1)) / 200 + (LUT_SIZE - 1) / 2;
    const i = Math.floor(x);
    const frac = x - i;
    const i0 = Math.max(0, Math.min(i, LUT_SIZE - 1));
    const i1 = Math.min(i0 + 1, LUT_SIZE - 1);
    return lut[i0] + (lut[i1] - lut[i0]) * frac;
}

/**
 * MS Balance 等效增益曲线 g_eq(P)(02 §8.4,J68;纯显示层,不写入任何数据)。
 * @returns {number} dB
 */
export function eqGainDb(msBalance, pan) {
    const t = clamp(-100, 100, Number(msBalance) || 0) / 100;
    const gM = 1 - Math.max(t, 0);
    const gS = 1 - Math.max(-t, 0);
    const th = ((clamp(-100, 100, pan) + 100) / 200) * (Math.PI / 2);
    const sin2 = Math.sin(2 * th);
    const energy = 0.5 * (gM * gM * (1 + sin2) + gS * gS * (1 - sin2));
    return 10 * Math.log10(Math.max(energy, 1e-12));
}

// ---------------------------------------------------------------- side 逻辑
/**
 * shelf/cut 手柄/求值方向的**有效 side**(02 §7.1)。bell 忽略 side;
 * out 的方向恒由 sign(angle) 决定(angle≥0→right、angle<0→left)。
 */
export function resolveSide(pt) {
    if (pt.shape !== "shelf" && pt.shape !== "cut") return "out";
    if (pt.side === "left" || pt.side === "right") return pt.side;
    return pt.angle >= 0 ? "right" : "left";
}

/** 是否需要「中心点请选择方向」浮条(05 §6.2 R2)。 */
export function needsSideHint(pt) {
    return (
        (pt.shape === "shelf" || pt.shape === "cut") &&
        pt.side === "out" &&
        Math.abs(pt.angle) < CENTER_SIDE_THRESHOLD
    );
}

// ---------------------------------------------------------------- 点操作(纯函数)
/** 夹取/回填默认值,产出可提交的点(不改入参)。 */
export function normalizePoint(pt) {
    const p = pt || {};
    const shape = SHAPES.includes(p.shape) ? p.shape : DEFAULT_SHAPE;
    const qRaw = Number.isFinite(p.q)
        ? p.q
        : shape === "cut"
          ? DEFAULT_SLOPE
          : DEFAULT_Q;
    const q =
        shape === "cut"
            ? qRaw // cut:q 承载 slope(dB/oct),不受 Q 值域夹取
            : clamp(Q_RANGE.min, Q_RANGE.max, qRaw);
    return {
        angle: clamp(
            ANGLE_MIN,
            ANGLE_MAX,
            Number.isFinite(p.angle) ? p.angle : 0,
        ),
        gain_db: clamp(
            GAIN_DB_MIN,
            GAIN_DB_MAX,
            Number.isFinite(p.gain_db) ? p.gain_db : 0,
        ),
        shape,
        q,
        side: SIDES.includes(p.side) ? p.side : DEFAULT_SIDE,
    };
}

/** 加点(默认 bell / q=1 / gain 取双击 y);达 16 点上限返回 null。纯函数,不改入参。 */
export function addPoint(points, angle, db) {
    const list = points || [];
    if (list.length >= MAX_POINTS) return null;
    const next = list.slice();
    next.push(
        normalizePoint({
            angle,
            gain_db: db,
            shape: DEFAULT_SHAPE,
            q: DEFAULT_Q,
            side: DEFAULT_SIDE,
        }),
    );
    next.sort((a, b) => a.angle - b.angle);
    return next;
}

/** 删点(下标越界则原样返回新数组)。纯函数。 */
export function removePoint(points, index) {
    const list = points || [];
    if (!Number.isInteger(index) || index < 0 || index >= list.length)
        return list.slice();
    const next = list.slice();
    next.splice(index, 1);
    return next;
}

/** 改点(整字段 patch 后重新 normalize)。纯函数。 */
export function updatePoint(points, index, patch) {
    const list = points || [];
    if (!Number.isInteger(index) || index < 0 || index >= list.length)
        return list.slice();
    const next = list.slice();
    next[index] = normalizePoint({ ...next[index], ...(patch || {}) });
    return next;
}

/**
 * 两份点表是不是同一份。引擎里的数是 float32,状态带回来的值和提交时差在末位,
 * 所以数值留一点容差(远小于界面上最小的一步)。纯函数。
 */
export function samePoints(a, b) {
    const near = (x, y) => Math.abs(x - y) < 1e-4;
    return (
        a.length === b.length &&
        a.every(
            (p, i) =>
                p.shape === b[i].shape &&
                p.side === b[i].side &&
                near(p.angle, b[i].angle) &&
                near(p.gain_db, b[i].gain_db) &&
                near(p.q, b[i].q),
        )
    );
}

/** 拖拽改 angle/gain(夹取;shape/q/side 保持)。纯函数。 */
export function movePointTo(points, index, angle, db) {
    const list = points || [];
    if (!Number.isInteger(index) || index < 0 || index >= list.length)
        return list.slice();
    const next = list.slice();
    next[index] = normalizePoint({ ...next[index], angle, gain_db: db });
    return next;
}

// ---------------------------------------------------------------- 几何(画布逻辑坐标)
/** angle → x(逻辑 660)。 */
export function angleToX(angle) {
    return ((clamp(ANGLE_MIN, ANGLE_MAX, angle) + 100) / 200) * PLOT_W;
}

/** x → angle。 */
export function xToAngle(x) {
    return (x / PLOT_W) * 200 - 100;
}

/** dB → y(逻辑 214;y=109 为 0 dB,+12 在 y=35)。 */
export function dbToY(db) {
    return (
        PLOT_ZERO_Y -
        clamp(GAIN_DB_MIN, GAIN_DB_MAX, db) *
            ((PLOT_ZERO_Y - PLOT_TOP_Y) / GAIN_DB_MAX)
    );
}

/** y → dB。 */
export function yToDb(y) {
    return clamp(
        GAIN_DB_MIN,
        GAIN_DB_MAX,
        (PLOT_ZERO_Y - y) * (GAIN_DB_MAX / (PLOT_ZERO_Y - PLOT_TOP_Y)),
    );
}

// ---------------------------------------------------------------- 工具条定位
/** 工具条离卡片上缘、离左右缘的距离(px)。 */
export const TOOLBAR_TOP = 16;
export const TOOLBAR_EDGE = 10;

/**
 * 工具条放在卡片的什么位置(px)。横向跟着点走,按它最宽时的宽度夹在卡片里;默认靠上,会盖住点时
 * 挪到绘图区的底边。box 里都是布局尺寸(offset* / client*,不含 CSS zoom),和 left / top 同一个单位。
 * @param {{angle:number, gain_db:number}} pt 选中的点
 * @param {{cardW:number, plotTop:number, plotH:number, barW:number, barH:number}} box
 */
export function toolbarPlace(pt, box) {
    const x = ((angleToX(pt.angle) - 150) / PLOT_W) * box.cardW;
    const maxLeft = box.cardW - box.barW - TOOLBAR_EDGE;
    const y = box.plotTop + (dbToY(pt.gain_db) / PLOT_H) * box.plotH;
    const upper = TOOLBAR_TOP + box.barH; // 靠上时,工具条的下缘
    const lower = box.plotTop + box.plotH - box.barH; // 靠下时,工具条的上缘
    // 点的四周留出 12 px(命中半径)。折成两行时可能上下都盖得到,选离点远的那一处。
    const atBottom = y - 12 < upper && lower - y > y - upper;
    return {
        left: Math.max(TOOLBAR_EDGE, Math.min(maxLeft, x)),
        top: atBottom ? lower : TOOLBAR_TOP,
        atBottom,
    };
}

// ---------------------------------------------------------------- 读数/播报
/** 一位小数并去尾 .0(角度:整数形 −35、半度形 2.5)。 */
export function trim1(v) {
    const r = Math.round(v * 10) / 10;
    return Number.isInteger(r) ? String(r) : r.toFixed(1);
}

/** 带号 dB(正 +、负 U+2212,零不带号,一位小数)。 */
export function signedDb(v) {
    const r = Math.round(v * 10) / 10;
    if (r === 0) return "0.0";
    return (r > 0 ? "+" : "−") + Math.abs(r).toFixed(1);
}

/** Q 读数(一位小数,mono 显示)。 */
export function qLabel(q) {
    return (Math.round(q * 10) / 10).toFixed(1);
}

/** 角度读数(aria-live 用;负号统一 U+2212)。 */
export function angleLabel(a) {
    const v = Math.round(a * 10) / 10;
    return (v < 0 ? "−" : "") + trim1(Math.abs(v));
}

/**
 * 选中点状态播报文本(05 §6.2 a11y:「点 2:角度 -35,+2.5 dB,bell,Q 1.4;
 * shelf/cut 时追加方向」)。纯函数,取 i18n 字典 t 与 1 基序号。
 */
export function announcePoint(index, pt, t) {
    const vals = {
        n: index + 1,
        angle: angleLabel(pt.angle),
        gain: signedDb(pt.gain_db),
        shape: t["curve.shape." + pt.shape] || pt.shape,
        q: qLabel(pt.q),
    };
    const needsDir = pt.shape === "shelf" || pt.shape === "cut";
    const key = needsDir ? "curve.announcePointDir" : "curve.announcePoint";
    if (needsDir)
        vals.side = t["curve.side." + resolveSide(pt)] || resolveSide(pt);
    return format(t[key] || key, vals);
}

// =============================================================================
// 二、DOM 接线
// =============================================================================

/**
 * @param {{
 *   canvas: HTMLCanvasElement,
 *   root: Document|Element,
 *   bridge: object|null,
 *   getStore: () => object,
 *   getT: () => object,
 *   onLocalChange: () => void
 * }} opts
 *   canvas —— index.html 的 [data-gb="master-pancurve-canvas"] 锚点(本卡接管);
 *   getStore() —— app.js 事件仓(读 state.versions[active].pan_curve 与
 *                  params.values.ms_balance);getT() —— 当前语言字典。
 */
export function createCurveEditor(opts) {
    const o = opts || {};
    const canvas = o.canvas;
    const root = o.root || (canvas && canvas.ownerDocument) || null;
    const bridge = o.bridge;
    const getStore = o.getStore || (() => ({}));
    const getT = o.getT || (() => ({}));
    const onLocalChange =
        typeof o.onLocalChange === "function" ? o.onLocalChange : () => {};
    // [rc-misc g] setPanCurve 的回执回调(外壳据此点亮撤销钮;缺省空操作)。
    const onPanCurveCommitted =
        typeof o.onPanCurveCommitted === "function"
            ? o.onPanCurveCommitted
            : () => {};

    if (!canvas || typeof canvas.getContext !== "function") {
        // [SL-450] 这份空壳也要有 abortEdit / flushPending / diag:app.js 的
        // settlePendingEdits() 在每次撤销 / 切版本前无条件调 flushPending(),
        // 画布缺席时少一个方法就是 Ctrl+Z 当场抛 TypeError。
        return {
            mount() {},
            render() {},
            draw() {},
            push() {},
            abortEdit() {
                return false;
            },
            flushPending() {
                return Promise.resolve();
            },
            diag: () => ({
                dragging: false,
                hasPreview: false,
                pendingVersion: 0,
                activeVersion: 0,
                curveSig: "",
                crossVersionDrops: 0,
                commits: 0,
                aborts: 0,
                flushes: 0,
                livePreviews: 0,
                livePreviewCancels: 0,
                livePreviewPending: false,
                readOnly: false,
            }),
        };
    }

    const ctx = canvas.getContext("2d");
    const card =
        root && root.querySelector
            ? root.querySelector('[data-gb="master-pancurve"]')
            : null;
    // 隐藏 T31 的 SVG 网格/折线占位层:曲线 + 网格一律由本 canvas 接管(窗底 .sc-dark 透出)。
    const svgLayer = card ? card.querySelector("svg") : null;

    const local = {
        selected: -1,
        dragging: false,
        dragIndex: -1,
        // 画面上的本地点表(null = 画 store 里的)。拖动 / 滚轮 / Q 滑杆 / 工具条 / 键盘都写它;
        // 交上去之后也留着,等状态带着这次改动回来才放掉(见 reconcile)。
        dragPoints: null,
        // 按下的位置,和按下之后有没有真的拖动过:没拖过就松手只算选中,不提交。
        dragDownX: 0,
        dragDownY: 0,
        dragMoved: false,
        // 已交给引擎、还没在状态里看到的提交 [{ points, acked }],先后有序;acked = 已受理。
        sent: [],
        // 上次对账时 store 里的曲线,用来认出「曲线变了」。
        seen: { version: 0, curve: null, points: [] },
        // [SL-450] pointerdown 时记下的 pointerId,releasePointerCapture 的唯一实参
        // 来源(捕获是按 pointerId 发的)。
        dragPointerId: null,
        // [SL-450 复审轮 1] **这份在飞编辑属于哪一版**。原名 dragVersion、只在
        // pointerdown 写 —— 那是错的:在飞编辑**不只拖动一种**,滚轮与 Q 滑杆也会
        // 造出一份挂着 140ms 防抖的待提交抄本,而它们当初根本没记版本,于是
        // render() 那道闸(只看 dragging)对它们视而不见。泛化成 pendingVersion,
        // 三类写者(拖动 / 滚轮 / Q 滑杆)一律在**推出抄本的那一刻**写它;工具条按钮 / 键盘 /
        // 加删点当场就提交,也经 hold() 写它 —— 交上去之后、状态回来之前同样算在飞。
        // ⚠ 跨版本覆盖今天由**三层**挡,不是一层 —— 别只看这一个字段就以为判据在某一处:
        //   ① `app.js::switchVersion()` 在**发出切换之前** settlePendingEdits() → flushPending()
        //      (本地那一路,源头关死:防抖那一发按旧版本冲刷落地、拖动中止;[SL-460]);
        //   ② 本文件 `render()` 的回声闸(远端那一路,回声到达那一刻;代码在 reconcile());
        //   ③ `commit()` 里的消费点守卫(唯一落地点上的最后一道)。
        // 删掉任意一层都不等价,各自的可达路径与删除式见 smoke-undo-scope-page.mjs 头注。
        pendingVersion: 0,
        shift: false,
        commitTimer: 0,
        // [SL-460] 防抖在飞的那一发**提交什么、属于哪一版**({next, srcVersion} | null)。
        // 定时器的闭包里也有这两样,但闭包拿不出来 —— 冲刷要在定时器之外**按原样**提交
        // 同一发。**「在飞」只以 commitTimer 为准**:本字段只在 armCommit 写、从不清;
        // 定时器开火 / 被冲刷 / 被 abortEdit 清掉之后它留着旧值,而 flushPending 先看
        // commitTimer 再读它(与 tab-tracks 的 manualQueued 同一口径)。
        pendingCommit: null,
        // [SL-499] 上一次 render() 看到的只读位;翻转时给卡片换禁用态。
        readOnlySeen: false,
        hintTimer: 0,
        wheelAt: -Infinity,
        wheelAcc: 0,
        lutCache: { key: "", lut: null },
        // [SL-450] 只读诊断计数。页面级冒烟要断的是「那一次提交**没有发生**」——
        // 观测计数,不观测画面:曲线画成什么样还受 store 回显影响,分辨不出
        // 「没提交」与「提交了但回显还没到」。零写入口,与 __SCVB_OUTPUT__ 同口径。
        commits: 0,
        aborts: 0,
        // [SL-450 复审轮 1] 消费点守卫丢掉的跨版本提交次数。判据要能断「守卫**真的**
        // 开过火」,而不是「什么都没发生」—— 这两者在 V2 指纹上长得一模一样。
        crossVersionDrops: 0,
        // [SL-460] flushPending() 真的冲刷掉一发防抖提交的次数(空跑不计)。
        flushes: 0,
        // [J157 / SL-447] 拖动实时预览(契约 §1.37 `previewPanCurve`)。与上面的 `dragPoints`
        // (**本地**画出来的那份)不是一回事:这里管的是**送去音频链**的那份。
        //   previewTimer —— 节流窗里的末发定时器(在转 = 还有一份没发);
        //   previewNext  —— 待发的最新一份 {next, srcVersion};
        //   previewAt    —— 上一份发出的时刻(nowMs());
        //   previewLive  —— 本次在飞编辑发过预览、还没被提交或撤回收掉(撤回时据此补发 null);
        //   previewVersion —— 发出去的那份属于哪一版(补发 null 时带它)。
        previewTimer: 0,
        previewNext: null,
        previewAt: -Infinity,
        previewLive: false,
        previewVersion: 0,
        // 只读诊断计数(页面级冒烟读):发出的预览份数 / 补发 null 的次数。
        livePreviews: 0,
        livePreviewCancels: 0,
    };

    /**
     * [SL-499] 只读观察态:本编辑器**不接受任何写入**。口径同 Tab2/Tab3 的
     * `isWriteBlocked()`(读 app.js 在 renderBanners 里写的 `readOnly`)。
     * native 侧 `handleSetPanCurve` 另有硬拒绝,这一道管的是「别让用户拖出一条
     * 松手后无声弹回的曲线」—— 挂在四个输入入口(拖拽 / 双击 / 滚轮 / 键盘)
     * 与工具条的显隐上。
     */
    function isWriteBlocked() {
        return !!getStore().readOnly;
    }

    /**
     * 有没有**尚未落地**的本地编辑。
     *
     * ⚠ 三条缺一不可,而且 render() 的版本闸与 abortEdit() 的早退**必须共用这一个**
     * 函数 —— 两处各写一份条件的话,会出现「闸认为有在飞、早退认为没有」的错位:
     * 闸调了 abortEdit,abortEdit 当场早退什么也没做,而**两边都不会报错**。
     *   · dragging    —— 指针拖动在飞;
     *   · dragPoints  —— 画面上是本地点表:还没交的,或交了、状态还没回来的;
     *   · commitTimer —— 防抖定时器还挂着。抄本可能已被别的路径放掉,
     *                    而定时器仍拿着**闭包里的** next —— 只看前两条会漏掉它。
     */
    function hasPendingEdit() {
        return (
            local.dragging || local.dragPoints !== null || !!local.commitTimer
        );
    }

    /** 当前激活版本号(UI 所知的那一份:引擎切版本之后要等 `scvb.state` 回声才跟上)。 */
    function activeVersion() {
        const s = getStore().state || {};
        return (s.global && s.global.version_active) || 1;
    }

    /** store 里当前版本的曲线对象。引擎每推一次状态它就是新的一个,可以拿来认「状态到了」。 */
    function storedCurve() {
        const s = getStore().state || {};
        const version = (s.versions || [])[activeVersion() - 1];
        return (version && version.pan_curve) || null;
    }

    function points() {
        const curve = storedCurve();
        return (curve && curve.points) || [];
    }

    /**
     * 编辑的底:先对账,再取眼前这份点表。不能直接用 points():前一次编辑的状态还没回来时
     * 它是旧的,从旧表推出整表再提交,前一次改动就被盖掉了。
     */
    function editBase() {
        reconcile();
        return local.dragPoints || points();
    }

    function msBalance() {
        const prm = getStore().params || {};
        const v = Number(prm.values && prm.values.ms_balance);
        return Number.isFinite(v) ? v : 0;
    }

    // ---- 画布尺寸 + 缩放(05 §6.1:canvas.width=cssW·k,k=uiScale·dpr)----------
    let sx = 1;
    let sy = 1;
    function resize() {
        const rect = canvas.getBoundingClientRect();
        const dpr =
            (typeof window !== "undefined" && window.devicePixelRatio) || 1;
        const w = Math.max(1, Math.round(rect.width * dpr));
        const h = Math.max(1, Math.round(rect.height * dpr));
        if (canvas.width !== w) canvas.width = w;
        if (canvas.height !== h) canvas.height = h;
        sx = w / PLOT_W;
        sy = h / PLOT_H;
        draw();
        placeToolbar();
    }

    // ---- CSS token 读取(零裸 hex;token 真源 = web/shared/tokens.css)----------
    function cssVar(name, fallback) {
        if (!card || typeof getComputedStyle !== "function") return fallback;
        const v = getComputedStyle(card).getPropertyValue(name);
        return v && v.trim() ? v.trim() : fallback;
    }
    function colors() {
        const acc = cssVar("--acc", "181, 172, 201");
        return {
            grid: cssVar("--dark-grid", "rgba(255,255,255,0.08)"),
            axis: cssVar("--dark-grid-axis", "rgba(255,255,255,0.2)"),
            accent: cssVar("--acc-strong", "rgba(181,172,201,0.95)"),
            handle: cssVar("--txt-dark-1", "rgba(237,234,244,0.95)"),
            overlay: cssVar("--txt-dark-1", "rgba(237,234,244,0.72)"),
            fill: "rgba(" + acc.trim() + ", 0.12)",
        };
    }

    // ---- 绘制 -------------------------------------------------------------
    function drawGrid(c) {
        ctx.strokeStyle = c.grid;
        ctx.lineWidth = 1;
        ctx.beginPath();
        for (const y of [PLOT_TOP_Y, 72, PLOT_ZERO_Y, 146, 183]) {
            ctx.moveTo(0, y);
            ctx.lineTo(PLOT_W, y);
        }
        for (const x of [0, 165, 330, 495, 660]) {
            ctx.moveTo(x, 0);
            ctx.lineTo(x, PLOT_H);
        }
        ctx.stroke();
        ctx.strokeStyle = c.axis;
        ctx.beginPath();
        ctx.moveTo(0, PLOT_ZERO_Y);
        ctx.lineTo(PLOT_W, PLOT_ZERO_Y);
        ctx.moveTo(330, 0);
        ctx.lineTo(330, PLOT_H);
        ctx.stroke();
    }

    /** 采样 661 列画一条 dB 曲线(主曲线走 LUT 插值,叠加线走解析 g_eq)。 */
    function traceCurve(getDb) {
        ctx.beginPath();
        for (let px = 0; px <= PLOT_W; px++) {
            const pan = xToAngle(px);
            const y = dbToY(getDb(pan));
            if (px === 0) ctx.moveTo(px, y);
            else ctx.lineTo(px, y);
        }
    }

    function draw() {
        if (!ctx) return;
        ctx.setTransform(sx, 0, 0, sy, 0, 0);
        ctx.clearRect(0, 0, PLOT_W, PLOT_H);
        const c = colors();
        const pts = local.dragPoints || points();
        // LUT 缓存:仅点集变化才重建;MS 叠加线拖动时主曲线 LUT 复用,不逐事件重建
        const lutKey = pts
            .map(
                (p) =>
                    p.angle +
                    "," +
                    p.gain_db +
                    "," +
                    p.shape +
                    "," +
                    p.q +
                    "," +
                    p.side,
            )
            .join("|");
        let lut;
        if (local.lutCache.key === lutKey && local.lutCache.lut) {
            lut = local.lutCache.lut;
        } else {
            lut = buildLut(pts);
            local.lutCache.key = lutKey;
            local.lutCache.lut = lut;
        }
        drawGrid(c);

        // 主曲线 G(P):accent 2px + 半透明填充(填充到窗底 −12 dB 线)
        traceCurve((pan) => lutGainDb(lut, pan));
        ctx.strokeStyle = c.accent;
        ctx.lineWidth = 2;
        ctx.stroke();
        ctx.lineTo(PLOT_W, PLOT_H);
        ctx.lineTo(0, PLOT_H);
        ctx.closePath();
        ctx.fillStyle = c.fill;
        ctx.fill();

        // MS 等效增益叠加线(恰为一条;J68/J71④ 纯显示层,不写任何数据)
        const ms = msBalance();
        ctx.strokeStyle = c.overlay;
        ctx.lineWidth = 1.6;
        ctx.setLineDash([5, 4]);
        traceCurve((pan) => eqGainDb(ms, pan));
        ctx.stroke();
        ctx.setLineDash([]);

        // 手柄(圆=bell、方=shelf、三角=cut;shelf/cut 追加方向指示)
        pts.forEach((pt, i) => drawHandle(pt, i, c));
    }

    function drawHandle(pt, i, c) {
        const x = angleToX(pt.angle);
        const y = dbToY(pt.gain_db);
        const sel = i === local.selected;
        const size = sel ? 6.5 : 5;
        ctx.save();
        ctx.shadowColor = "rgba(181,172,201,0.8)";
        ctx.shadowBlur = sel ? 12 : 8;
        ctx.fillStyle = c.handle;
        ctx.strokeStyle = c.accent;
        ctx.lineWidth = sel ? 1.5 : 1;
        ctx.beginPath();
        if (pt.shape === "cut") {
            ctx.moveTo(x, y - size);
            ctx.lineTo(x - size, y + size * 0.8);
            ctx.lineTo(x + size, y + size * 0.8);
            ctx.closePath();
        } else if (pt.shape === "shelf") {
            ctx.rect(x - size, y - size, size * 2, size * 2);
        } else {
            ctx.arc(x, y, size, 0, Math.PI * 2);
        }
        ctx.fill();
        ctx.stroke();

        // shelf/cut 方向指示(三角朝有效 side)
        if (pt.shape === "shelf" || pt.shape === "cut") {
            const dir = resolveSide(pt) === "left" ? -1 : 1;
            const ax = x + dir * (size + 6);
            ctx.shadowBlur = 0;
            ctx.fillStyle = c.overlay;
            ctx.beginPath();
            ctx.moveTo(ax, y);
            ctx.lineTo(ax - dir * 5, y - 3.5);
            ctx.lineTo(ax - dir * 5, y + 3.5);
            ctx.closePath();
            ctx.fill();
        }
        ctx.restore();
    }

    // ---- 命中测试(命中半径 ≥12 设计 px,CSS 坐标换算)------------------------
    function logicalFromEvent(e) {
        const rect = canvas.getBoundingClientRect();
        return {
            x: ((e.clientX - rect.left) / rect.width) * PLOT_W,
            y: ((e.clientY - rect.top) / rect.height) * PLOT_H,
        };
    }
    function hitTest(e) {
        const lp = logicalFromEvent(e);
        const rect = canvas.getBoundingClientRect();
        const rx = 12 * (PLOT_W / rect.width);
        const ry = 12 * (PLOT_H / rect.height);
        let best = -1;
        let bestD = Infinity;
        editBase().forEach((pt, i) => {
            const dx = angleToX(pt.angle) - lp.x;
            const dy = dbToY(pt.gain_db) - lp.y;
            const d = (dx / rx) * (dx / rx) + (dy / ry) * (dy / ry);
            if (d < 1 && d < bestD) {
                bestD = d;
                best = i;
            }
        });
        return best;
    }

    // ---- 上行提交(契约 §1.17:pointerup/工具条变更后整表提交)---------------
    /**
     * @param {Array} next 整表
     * @param {number} srcVersion **这份点表是从哪一版的 `points()` 推出来的**。
     *   **必传,没有默认值** —— 默认值早晚有人搞错:同步路径传 `activeVersion()` 恒等,
     *   而延迟路径若被默认成「现在」,守卫当场失效且没有任何东西会红。
     *   新增调用点必须自己决定这个值,这正是要它显式的理由。
     *
     * 调用前 next 必须已经写进 `local.dragPoints`(见 hold):画面当场就是新的,一直留到状态
     * 带着它回来(reconcile);没受理就退回真实状态。
     */
    async function commit(next, srcVersion) {
        // [SL-450] 计数排在最前面:连「桥没接上」那条早退也算一次**提交尝试**。
        // 判据要的是「abortEdit 之后那一次提交压根没发起」,不是「发起了但没成功」。
        local.commits++;
        // 防抖还挂着的那一发不用再交:整表是从眼前这份推出来的,已经带着它。留着它会在稍后
        // 用一份更旧的整表把这次盖掉。
        // [SL-450 复审轮 2] 防抖自己到点也走这里,同样要清零:setTimeout 返回正整数,不清的话
        // `!!local.commitTimer` 从第一次防抖提交起**恒真** => hasPendingEdit() 永久为真
        // => abortEdit() 的早退再也挡不住空跑,aborts 变成「按了几次 undo」而不是「中止了几次」。
        clearTimeout(local.commitTimer);
        local.commitTimer = 0;
        // [J157] 提交即收掉拖动预览:停掉节流窗里还没发的那一份(不然它会在提交**之后**才发出,
        // 把音频拽回一份旧的点表,而再也没有松手来收它)。**不补发 null**:setPanCurve 在引擎侧
        // 会顺带撤掉预览(点表与最后一份预览相同时沿用那张表、音频零变化),先发 null 反而让音频
        // 先弹回旧曲线再跳到新的。提交没被受理时另行补发,见下面 finally。
        const hadLivePreview = local.previewLive;
        const livePreviewVersion = local.previewVersion;
        stopPreview(false);
        // =====================================================================
        // [SL-450 复审轮 1] **跨版本落地守卫 —— 最后一道,不是唯一一道**
        // ---------------------------------------------------------------------
        // §1.17 的 setPanCurve 写「当前激活版本」,一份从 V1 推出来的点表落到 V2 上就是
        // **整表覆盖 V2**(丢的是另一个版本的整条曲线)。
        //
        // ⚠ 闸放在**消费点**而不是各个**触发点**,这是本轮改的:第一版把闸放在
        // `render()` 里(理由是「一个钩子盖住全部触发路径」),结果它只盖住了
        // `local.dragging` 那一条 —— 而 `dragPoints` 有**三类**能跨版本在飞的写者
        // (拖动 / 滚轮 140ms 防抖 / Q 滑杆 140ms 防抖)。按触发点补,补一处漏一处;
        // 而 `commit()` 是这份抄本**唯一**落地的地方(全仓 `bridge.setPanCurve` 只此
        // 一处调用),在这里核一次,**所有写者按构造全被覆盖**,不必各补一道。
        //
        // 同步路径(addAt / deleteAt / onKeyDown / setShape / setSide / setSlope)推表
        // 与提交在**同一个 tick**,版本不可能中途变 —— 这道闸对它们恒真,零行为改变。
        //
        // ⚠⚠ **这道守卫今天没有确定性可达的测试输入,而它挡不住的那一档也真实存在** ——
        // 两句都要说清楚,别让后人以为它是主力:
        //   · **挡不住哪一档**:引擎切版本是**同步**的,而 `scvb.state` 回声**异步**。
        //     在「切换已发出、回声还没到」这一窗口里,UI 的 `activeVersion()` 仍是旧值,
        //     本守卫比出来相等、照样放行,而引擎已经在新版本上。
        //     **任何基于 UI 版本号的判据在这一窗口里都失灵**,补第三处触发点也没用。
        //     实测证据:滚轮 / Q 滑杆两臂曾在此处把 V1 的值写进 V2,而本计数器为 0。
        //     这一档由**引擎**挡(#272 / SL-451):下面提交时带上 `srcVersion`,引擎与自己的
        //     当前版本不符就回 `staleVersion`、什么都不写(§1.17,与 §1.37 预览同一口径)。
        //   · **为什么还留着**:真正关死那两路的是 `switchVersion()` 的发前冲刷 / 中止(本地)
        //     与 `render()` 的回声中止(远端)—— 两者都**依赖 UI 状态与时序**。本守卫
        //     在唯一的落地点上再核一次,是它们失效时的最后一道。删掉它今天不会有用例变红
        //     (上面两道会先拦住),这一点如实写在这里,而不是假装它被钉住了。
        // =====================================================================
        if (srcVersion !== activeVersion()) {
            local.crossVersionDrops++;
            // 抄本已过期(它属于别的版本),丢掉。引用守卫同下面的 finally:
            // 只清「仍是当前这批」,免得把之后新起的一批误清。
            if (local.dragPoints === next) {
                local.dragPoints = null;
                local.pendingVersion = 0;
            }
            syncToolbar();
            draw();
            return;
        }
        if (!bridge || typeof bridge.setPanCurve !== "function") {
            local.dragPoints = null;
            local.pendingVersion = 0;
            return;
        }
        const entry = { points: next, acked: false };
        local.sent.push(entry);
        let accepted = false;
        try {
            const res = await bridge.setPanCurve(next, srcVersion);
            // [rc-misc g] 回执交给外壳点亮撤销钮(判据在 tab-master.js 的 historyAfterPanCurve)。
            onPanCurveCommitted(res);
            accepted = !!(res && res.ok === true); // [J157] 见 finally:没受理就补发 null
        } catch (e) {
            console.warn(
                "SCVB curve-editor:setPanCurve() 调用失败 —— " + e.message,
            );
        } finally {
            // [J157] 提交没被受理(只读观察 `{observer:true}` / badArg / staleVersion / 桥抛错)⇒ 引擎那边不会替我们
            // 撤预览,补发 null:否则那份预览会一直留在音频里,而界面与存盘是已提交的曲线。
            if (!accepted && hadLivePreview)
                sendPreviewClear(livePreviewVersion);
            if (accepted) {
                // 受理了也先不放本地点表:状态要晚一拍才到,现在放掉,曲线和工具条会先跳回旧值。
                // 先把回执之前到的状态对掉,之后再来的状态就一定带着这次提交。
                reconcile();
                entry.acked = true;
            } else {
                dropRefused(entry);
            }
        }
    }

    /** 本地改动先上屏:从这一刻起画布和工具条都读它。 */
    function hold(next, srcVersion) {
        local.dragPoints = next;
        local.pendingVersion = srcVersion;
    }

    /**
     * 同步路径的提交(加点 / 删点 / 方向键 / 工具条按钮):推表、上屏、提交在同一个 tick。
     * 和眼前这份一样就不交:引擎每受理一次都记一步撤销,空提交就是一步空撤销。
     */
    function submit(next) {
        if (samePoints(next, local.dragPoints || points())) return;
        const srcVersion = activeVersion();
        hold(next, srcVersion);
        commit(next, srcVersion);
    }

    /**
     * 延迟路径(松手 / 防抖到点)的提交。和已经交上去的、或者 store 里的一样就不交,理由同 submit():拖出去又
     * 拖回来、卡在边界上、滚轮滚上去又滚回来都会走到这里。这时放掉本地点表,音频上的预览一并撤回。
     */
    function commitIfChanged(next, srcVersion) {
        const last = local.sent[local.sent.length - 1];
        if (!samePoints(next, last ? last.points : points()))
            return commit(next, srcVersion);
        clearTimeout(local.commitTimer);
        local.commitTimer = 0;
        local.dragPoints = last ? last.points : null;
        if (!hasPendingEdit()) local.pendingVersion = 0;
        stopPreview(true);
        return Promise.resolve();
    }

    /** 没受理的提交:退回真实状态 —— 前面还有已交未回的就退到那一份,没有就是 store。 */
    function dropRefused(entry) {
        local.sent = local.sent.filter((s) => s !== entry);
        if (local.dragPoints !== entry.points) return;
        const last = local.sent[local.sent.length - 1];
        local.dragPoints = last ? last.points : null;
        if (!hasPendingEdit()) local.pendingVersion = 0;
        // 加点 / 删点没成:下标对不上了,取消选中,免得接着改到别的点。
        if ((local.dragPoints || points()).length !== entry.points.length)
            local.selected = -1;
        syncToolbar();
        draw();
    }

    /**
     * 拿 store 里的曲线对一次账。render() 每次调;要在眼前这份点表上接着改的入口也先调
     * (store 先换、render 晚一帧,中间那一下不能落在过期的点表上)。曲线换了新的一份时:
     *   · 是自己最后交的那份 ⇒ 放掉本地点表,从此画 store;
     *   · 是自己更早交的一份 ⇒ 最新那份还在路上,继续画本地的;
     *   · 都不是 ⇒ 别处改了曲线(撤销 / 载入工程):已受理的不再等;还没交的丢掉,
     *     照旧交上去会用旧底子把别处的改动整表盖掉。还没拿到回执的留着,等回执定。
     */
    function reconcile() {
        // =====================================================================
        // [SL-450] **远端换版本**:回声一到就取消**任何**在飞编辑。
        // ---------------------------------------------------------------------
        // 为什么这一道非有不可(它不是 commit() 守卫的重复):
        // `version_active` 未必由本地点 chip 改 —— ARMED 轻确认、另一侧实例、以及
        // §2.1 `scvb.state` 下行推过来的增量,都从这一个口进。本地那一路已由
        // `app.js::switchVersion()` 在**发出切换之前**调 settlePendingEdits() 关死
        // ([SL-460] 起防抖那一发是按旧版本冲刷落地,不再丢弃);
        // **远端那一路只能在这里、在回声到达的那一刻**关。
        // 条件必须是 hasPendingEdit(),不能只看 `local.dragging`:
        //   ① 它与 abortEdit() 的早退**必须共用同一组条件**(见 hasPendingEdit 注释),
        //      各写一份会出现「闸认为有在飞、早退认为没有」的错位;
        //   ② 两类 140ms 防抖(滚轮 / Q 滑杆),以及交了、状态还没回来的那一窗,也该被收掉。
        // =====================================================================
        if (hasPendingEdit() && local.pendingVersion !== activeVersion())
            abortEdit();
        const version = activeVersion();
        const curve = storedCurve();
        const seen = local.seen;
        if (seen.version === version && seen.curve === curve) return;
        const pts = points();
        local.seen = { version, curve, points: pts };
        if (seen.version !== version) {
            local.sent = []; // 都是上一个版本的
            return;
        }
        let k = local.sent.length - 1;
        while (k >= 0 && !samePoints(local.sent[k].points, pts)) k--;
        if (k >= 0) {
            local.sent.splice(0, k + 1);
        } else {
            local.sent = local.sent.filter((s) => !s.acked);
            if (
                (local.dragging || local.commitTimer) &&
                !samePoints(seen.points, pts)
            )
                abortEdit();
        }
        // 本地点表已经不在等候之列 ⇒ 放掉。正在拖的、防抖还没到点的不动。
        if (
            !local.dragMoved &&
            !local.commitTimer &&
            !local.sent.some((s) => s.points === local.dragPoints)
        ) {
            local.dragPoints = null;
            if (!local.dragging) local.pendingVersion = 0;
        }
    }

    // ---- 浮条 + aria-live -------------------------------------------------
    let _hintEl = null;
    let _liveEl = null;
    function hintEl() {
        if (!_hintEl && card && typeof document !== "undefined") {
            _hintEl = document.createElement("div");
            _hintEl.className = "curve-toast";
            _hintEl.setAttribute("role", "status");
            _hintEl.hidden = true;
            card.appendChild(_hintEl);
        }
        return _hintEl;
    }
    function liveEl() {
        if (!_liveEl && card && typeof document !== "undefined") {
            _liveEl = document.createElement("div");
            _liveEl.className = "sr-only";
            _liveEl.setAttribute("aria-live", "polite");
            _liveEl.setAttribute("aria-atomic", "true");
            card.appendChild(_liveEl);
        }
        return _liveEl;
    }
    function showHint(text) {
        const el = hintEl();
        if (!el) return;
        el.textContent = text;
        el.hidden = false;
        clearTimeout(local.hintTimer);
        local.hintTimer = setTimeout(() => {
            el.hidden = true;
        }, 2600);
    }
    function announce(text) {
        const el = liveEl();
        if (!el) return;
        el.textContent = "";
        if (typeof requestAnimationFrame === "function") {
            requestAnimationFrame(() => {
                el.textContent = text;
            });
        } else {
            el.textContent = text;
        }
    }

    function select(i) {
        local.selected = i;
        syncToolbar();
        if (i >= 0) {
            const pt = (local.dragPoints || points())[i];
            announce(announcePoint(i, pt, getT()));
        }
        draw();
    }

    // ---- 加点/删点 ---------------------------------------------------------
    function addAt(lp) {
        const cur = editBase();
        if (cur.length >= MAX_POINTS) {
            showHint(getT()["curve.maxPoints"] || "curve.maxPoints");
            return;
        }
        const angle = xToAngle(lp.x);
        const db = yToDb(lp.y);
        // 预先归一化出「即将插入的点」,addPoint 内部对同一组入参做同样归一化,
        // 故 next 里必有一项与 newPt 逐字段相等;据此回找真实下标(按 angle 排序后
        // 新点未必在末尾,旧写法 next.length-1 会选中最右旧点,让工具条/方向键/aria 落错)。
        const newPt = normalizePoint({
            angle,
            gain_db: db,
            shape: DEFAULT_SHAPE,
            q: DEFAULT_Q,
            side: DEFAULT_SIDE,
        });
        const next = addPoint(cur, newPt.angle, newPt.gain_db);
        if (!next) return;
        submit(next);
        const idx = next.findIndex(
            (p) =>
                p.angle === newPt.angle &&
                p.gain_db === newPt.gain_db &&
                p.shape === newPt.shape &&
                p.q === newPt.q &&
                p.side === newPt.side,
        );
        local.selected = idx >= 0 ? idx : 0;
        syncToolbar();
        if (local.selected >= 0 && local.selected < next.length) {
            announce(
                announcePoint(local.selected, next[local.selected], getT()),
            );
        }
        draw();
    }

    function deleteAt(i) {
        const cur = editBase();
        if (i < 0 || i >= cur.length) return;
        submit(removePoint(cur, i));
        local.selected = -1;
        syncToolbar();
        draw();
    }

    // ---- 中止在飞编辑([SL-450])--------------------------------------------
    /**
     * 丢掉本地点表(没交的,和交了、状态还没回来的),让下一帧 draw()/render() 直接退回 store。
     *
     * 为什么非有不可:拖动把点集抄进 `local.dragPoints`,pointerup 提交的是
     * **那份抄本**。于是「按住不放 → Ctrl+Z → 松手」会走成:undo 把上一笔编辑撤了,
     * 紧接着那一记 pointerup 又把陈旧抄本整表写回去 —— **撤销当场被抹掉**。
     * 拖动期本来就没有声音变化,所以这件事在界面上察觉不到。
     * ⚠ 这一层**只能落在 web 侧**:C++ 不知道有人正按着鼠标。
     *
     * **五件事**缺一不可(此前写作「三件事」而下面列了四项,已订正;[J157] 起加了第⑤件):
     *   ① `clearTimeout(commitTimer)` —— `dragPoints` 不只被拖动写:**Q 滑杆(`buildToolbar`
     *      里那个 `input` 监听)与滚轮(`onWheel`)**也写它,并各挂一个 140ms 防抖提交。
     *      ⚠ 此前这句写的是「Q 滑杆与**键盘微调**」——**错的**:键盘微调(`onKeyDown`)走
     *      **同步**路径,推表与提交在同一个 tick、既不写 `dragPoints` 也不挂防抖。
     *      挂防抖的第三个写者是**滚轮**。留着那句错话,下一个人会去键盘路径找第三处
     *      `commitTimer = 0`,而真正的写者是 `onWheel` 与 `buildToolbar` —— [SL-460] 起
     *      两者共用 `armCommit()`,`commitTimer = 0` 只剩那一处(复审轮 2 的 C11 当年
     *      就是漏在「两处各写一份」上)。
     *      只把 `dragPoints` 置空、不停表,那个定时器照样会拿着**闭包里捕获的** next
     *      提交(它不读 `local.dragPoints`)。[SL-460] 起撤销 / 本地切版本会**先**经
     *      flushPending() 把这一发冲刷掉,走到这里时定时器已清;仍靠这一行的是 render()
     *      的**远端换版本**闸 —— 那时引擎已在新版本上,只能丢弃;
     *   ② `releasePointerCapture` —— 捕获不放掉,指针事件会一直被这块 canvas 吃住;
     *   ③ `dragging=false` —— 随后那记 pointerup 由它挡住(onPointerUp 首行早退),
     *      这才是「不再提交那份陈旧抄本」的落点;
     *   ④ `dragPoints = null`(连同 `pendingVersion = 0`)—— 丢掉**本地**预览态,下一帧
     *      draw()/render() 直接退回 store;
     *   ⑤ [J157] `stopPreview(true)` —— 撤回**音频链上**的拖动预览(补发 `previewPanCurve(v, null)`)。
     *      ④ 只管画面;拖动期间音频已经按预览在响,只撤画面的话音频会停在拖到一半的那份点表上。
     *
     * @returns {boolean} 本次是否真的中止了一段在飞**拖动**(纯诊断用,生产路径不看)。
     *   ⚠ 口径与下面的 `local.aborts++` **不同**,别读成同一个:返回值只认拖动,
     *   **防抖路径的中止(滚轮 / Q 滑杆)返回 `false`**;而 `aborts` 计的是**所有真正
     *   做了事的中止**(早退已在函数开头挡掉空跑)。判据读的是 `aborts`,不是返回值。
     */
    function abortEdit() {
        const wasDragging = local.dragging;
        // [SL-450 复审轮 1【建议】] 无条件调用 ⇒ 每次 undo/redo 都白跑一遍
        // syncToolbar()+draw()。没有在飞的东西就直接返回。
        // 条件走 hasPendingEdit() —— 与 render() 那道版本闸**同一个函数**,见它的注释。
        if (!hasPendingEdit()) return false;
        clearTimeout(local.commitTimer); // ①
        local.commitTimer = 0;
        if (
            local.dragPointerId !== null &&
            canvas.releasePointerCapture &&
            canvas.hasPointerCapture &&
            canvas.hasPointerCapture(local.dragPointerId)
        ) {
            // ② 捕获可能已被浏览器隐式释放(pointercancel / 元素离开文档),
            // 那时再放一次会抛 NotFoundError —— 先问 hasPointerCapture。
            canvas.releasePointerCapture(local.dragPointerId);
        }
        local.dragging = false; // ③
        local.dragMoved = false;
        local.dragIndex = -1;
        local.dragPointerId = null;
        local.pendingVersion = 0;
        local.dragPoints = null;
        // ⑤ [J157] 音频链上的拖动预览一并撤回(补发 null ⇒ 回到已提交曲线)。中止 = 这一下不算数,
        // 不撤的话:Ctrl+Z 中止拖动后,音频停在拖到一半的那份点表上,而界面已经退回 store。
        stopPreview(true);
        if (local.selected >= points().length) local.selected = -1;
        // [SL-450 复审轮 1] 计**所有真正做了事的中止**,不只拖动那一种。
        // 原本写的是 `if (wasDragging)` —— 那会让「取消一发在飞的 140ms 防抖提交」
        // 计数为 0,而那恰恰是本轮新增的两条路径要观测的东西:判据会读到 0,
        // 看起来像「什么都没发生」,与「真的没中止」分不开。早退已在函数开头挡掉
        // 空跑,所以能走到这里就一定处理了点什么。
        local.aborts++;
        syncToolbar();
        draw();
        return wasDragging;
    }

    // ---- 冲刷在飞编辑([SL-460][SL-469])-------------------------------------
    /**
     * 撤销 / 切版本**之前**由 app.js 的 `settlePendingEdits()` 调。两类在飞编辑处置不同:
     *   · **防抖在飞**(滚轮 / Q 滑杆的 140ms)—— 用户已经停手,这一发是**完成了的编辑**,
     *     只是还没到点。**当场按原样提交**(同一份 next、同一个 srcVersion),并等它回来。
     *     此刻引擎仍停在旧版本(`setVersionActive` 还没发)、undo 也还没发 ⇒ 它落到
     *     它本来的那一版上、并先于 undo 入栈。改前这里是 abortEdit() 直接丢弃:
     *     撤销前 = 「Q 值弹回去 + 更早那笔也被撤了」,切版本前 = 这次微调静默消失。
     *   · **指针仍按着**(拖动)—— 编辑没有完成,仍走 abortEdit() 中止(SL-450 ① 的既定
     *     语义:松手那一记不许把陈旧抄本写回去)。
     * 先冲刷、后中止:abortEdit() 会清 commitTimer,顺序反了防抖那一发就没了。
     * @returns {Promise<void>} 冲刷的那一发落地(或失败)后 resolve;没有在飞防抖时立即 resolve。
     */
    function flushPending() {
        reconcile();
        let landed = Promise.resolve();
        const p = local.pendingCommit;
        if (local.commitTimer && p) {
            clearTimeout(local.commitTimer);
            local.commitTimer = 0;
            local.flushes++;
            landed = commitIfChanged(p.next, p.srcVersion);
        }
        if (local.dragging) abortEdit();
        // 接下来的撤销可能正好回到自己更早那次提交的样子。那不是「更早一份的回声」,
        // 不能接着等,所以只留最后一份。
        local.sent = local.sent.slice(-1);
        return landed;
    }

    /**
     * 上屏并挂一发 140ms 防抖提交(滚轮 / Q 滑杆两处共用)。**延迟路径**:把推表那一刻的版本
     * 一起捕获,同时写进 local.pendingVersion —— render() 的版本闸靠它认出「这份在飞
     * 编辑属于旧版本」,回声一到就把还没开火的这一发取消掉。
     */
    function armCommit(next, srcVersion) {
        hold(next, srcVersion);
        local.pendingCommit = { next, srcVersion };
        clearTimeout(local.commitTimer);
        local.commitTimer = setTimeout(() => {
            reconcile(); // 曲线刚被别处改了、还没轮到 render():这一发在这里作废
            if (local.commitTimer) commitIfChanged(next, srcVersion);
        }, 140);
        // [J157] 滚轮 / Q 滑杆:提交仍是这发 140ms 防抖(滚轮没有手势终点、Q 滑杆的 change 在方向键下
        // 每步都触发,防抖就是它们的「松手」);等防抖的这段时间里,音频先按预览跟上。
        schedulePreview(next, srcVersion);
    }

    // ---- 拖动实时预览([J157] / SL-447;契约 §1.37 `previewPanCurve`)--------------
    /**
     * 把「正在拖的这份点表」送去**实时生效**,**不是提交**:不进撤销栈、不写 state、不落盘;
     * 撤销步仍由松手那一次 `commit()` 产生(一次手势一步,与改前相同)。
     *
     * 节流 ≤ 20 Hz(PREVIEW_MIN_INTERVAL_MS):窗口空着就**立刻发**(拖动第一下零额外延迟);
     * 窗口里再来的只记最新一份,到点**必发**最后那份 —— 手指停在半路就不会再有 pointermove,
     * 丢了末发,停手前那一下就永远听不到。C++ 侧另有同值的限速与回收闸(权威在那边)。
     * @param {Array} next 整表
     * @param {number} srcVersion 这份点表**捕获时**的版本(与 commit() 同一口径):引擎拿它与
     *   当前版本比,不等即回 `staleVersion`、不应用 —— 预览因此不会在「切版本已发出、回声未到」
     *   的窗口里串到新版本上。
     */
    function schedulePreview(next, srcVersion) {
        local.previewNext = { next, srcVersion };
        if (local.previewTimer) return; // 末发那一拍会取最新一份
        sendOrArmPreview();
    }

    /** 窗口空着就发;没空就按剩余时间挂末发定时器。 */
    function sendOrArmPreview() {
        const wait = local.previewAt + PREVIEW_MIN_INTERVAL_MS - nowMs();
        if (wait <= 0) {
            sendPreview();
            return;
        }
        local.previewTimer = setTimeout(() => {
            local.previewTimer = 0;
            // 回到这里再判一次:浏览器按整毫秒排程,定时器可能比 performance.now() 早零点几毫秒
            // 到(实测相邻两份间隔 49.4 ms)。早了就补挂剩下那一点,保证间隔真的 ≥ 50 ms。
            sendOrArmPreview();
        }, Math.ceil(wait));
    }

    function sendPreview() {
        const p = local.previewNext;
        local.previewNext = null;
        if (!p || !bridge || typeof bridge.previewPanCurve !== "function")
            return;
        local.previewAt = nowMs();
        local.previewLive = true;
        local.previewVersion = p.srcVersion;
        local.livePreviews++;
        // 不 await:预览是「尽力而为」,回执不影响任何本地状态(`staleVersion` / `observer`
        // 都是预期内的竞态结果,不报错)。只有桥本身抛错才记一笔。
        Promise.resolve(bridge.previewPanCurve(p.srcVersion, p.next)).catch(
            (e) =>
                console.warn(
                    "SCVB curve-editor:previewPanCurve() 调用失败 —— " +
                        (e && e.message),
                ),
        );
    }

    function sendPreviewClear(version) {
        if (!bridge || typeof bridge.previewPanCurve !== "function") return;
        local.livePreviewCancels++;
        // 版本号只为满足参数形态(§1.37:null 也要带合法 v);引擎对 null **不比**版本,
        // 回到已提交曲线永远是安全方向。
        Promise.resolve(
            bridge.previewPanCurve(version || activeVersion(), null),
        ).catch((e) =>
            console.warn(
                "SCVB curve-editor:previewPanCurve(null) 调用失败 —— " +
                    (e && e.message),
            ),
        );
    }

    /**
     * 收掉预览:停掉节流窗里还没发的那一份;`cancel=true` 且这次编辑发过预览 ⇒ 补发 null
     * (音频回到已提交曲线)。提交路径传 false —— 见 commit() 开头那段。
     */
    function stopPreview(cancel) {
        clearTimeout(local.previewTimer);
        local.previewTimer = 0;
        local.previewNext = null;
        if (cancel && local.previewLive) sendPreviewClear(local.previewVersion);
        local.previewLive = false;
        local.previewVersion = 0;
    }

    // ---- 拖拽 -------------------------------------------------------------
    function onPointerDown(e) {
        if (isWriteBlocked()) return; // [SL-499] 入口 ①:拖拽(连选中也不进 —— 工具条在只读态收起)
        const i = hitTest(e);
        if (i >= 0) {
            if (local.dragging) abortEdit(); // 上一次拖动没等到松手
            local.dragging = true;
            local.dragMoved = false;
            local.dragDownX = e.clientX;
            local.dragDownY = e.clientY;
            local.dragIndex = i;
            // 点表的抄本等真的拖动才造(onPointerMove):只点一下不该动任何东西。
            // [SL-450] 抄本属于**哪个版本**要一起记下来:§1.17 的 setPanCurve 写的是
            // 「当前激活版本」,拖到一半换了版本再提交 = 把 V1 的点集整表写进 V2。
            // ⚠ 判据**不在这一处、也不只一处** —— UI 侧由下面**三层**挡,删掉任意一层都不等价;
            //   三层都看不见的那一档(引擎已切、回声未到)由引擎比对提交所带的版本号挡(SL-451):
            //   ① `app.js::switchVersion()` 在**发出切换之前** settlePendingEdits()
            //      → flushPending() 中止拖动(本地那一路,用户点 chip 是最常见的路径,
            //      在源头关死);
            //   ② 本文件 `render()` 的回声闸(**远端**那一路 —— 换版本不一定由本地点击
            //      发起,`version_active` 也会经 §2.1 `scvb.state` 推过来);
            //   ③ `commit()` 里的消费点守卫(唯一落地点上的最后一道)。
            // 详见 `pendingVersion` 字段声明处的注释(本文件搜 `pendingVersion:`)。
            // ⚠ 此处早期版本把这件事说成「只由 render() 那一道闸管、一个钩子盖住全部
            // 触发路径」—— 那版认知在复审轮 1 就被推翻了(那道闸当时只看 `local.dragging`,
            // 两条 140ms 防抖路径根本看不见),留着会让人照错的模型改代码。
            local.dragPointerId = e.pointerId;
            local.pendingVersion = activeVersion();
            select(i);
            if (canvas.setPointerCapture) canvas.setPointerCapture(e.pointerId);
            e.preventDefault();
        } else {
            select(-1);
        }
    }

    function onPointerMove(e) {
        if (!local.dragging || local.dragIndex < 0) return;
        // 位置没变的 pointermove 不算拖动(按下之后浏览器可能补发一记)。
        if (
            !local.dragMoved &&
            e.clientX === local.dragDownX &&
            e.clientY === local.dragDownY
        )
            return;
        const cur = editBase();
        if (!local.dragging) return; // 对账时发现曲线被别处改了,这次拖动作废
        const lp = logicalFromEvent(e);
        let angle = clamp(ANGLE_MIN, ANGLE_MAX, xToAngle(lp.x));
        let db = yToDb(lp.y);
        if (local.shift) {
            angle = Math.round(angle * 2) / 2;
            db = Math.round(db * 10) / 10;
        }
        const next = movePointTo(cur, local.dragIndex, angle, db);
        local.dragMoved = true;
        local.dragPoints = next;
        draw();
        // [J157] 拖动中实时生效(节流 ≤ 20 Hz);版本取 pointerdown 那一刻记下的那一版。
        schedulePreview(next, local.pendingVersion);
    }

    function onPointerUp() {
        // [SL-450] 这一行同时是「在飞拖动已被 abortEdit() 中止」的落点:中止后
        // `dragging` 已是 false,这记松手就不会再把陈旧抄本提交上去。
        if (!local.dragging) return;
        const cur = editBase();
        if (!local.dragging) return; // 对账时发现曲线被别处改了,这次拖动作废
        const moved = local.dragMoved;
        // [SL-450] 取走**这份抄本所属的版本**(pointerdown 那一刻的 activeVersion),
        // 消费点守卫要拿它去核。
        // ⚠ [复审轮 5 订正] 此前这句写的是「要在下面把 **dragVersion** 清零**之前**取走」——
        // 两处都过时了:字段自复审轮 1 起已更名 `pendingVersion`;而复审轮 3 把
        // 「在 onPointerUp 里清零」整个删掉了(哨兵 0 会让版本闸在在途窗里恒真),
        // 现在它与 `dragPoints` 一起清(reconcile / dropRefused)⇒ **不存在「下面那次清零」**,
        // 这里取值也就没有时序上的先后要求了。留着旧理由会让人去找一个已经不在的清零点。
        const pendingVersionAtDown = local.pendingVersion;
        local.dragging = false;
        local.dragMoved = false;
        const idx = local.dragIndex;
        local.dragIndex = -1;
        local.dragPointerId = null;
        // [SL-450 复审轮 3【红旗】] 这里**不能**清 pendingVersion —— 它必须与
        // `dragPoints` **同生共死**。原先在此清成哨兵 0,而 commit() 在途期间
        // `dragPoints` 仍非空 ⇒ hasPendingEdit() 为真、且 `0 !== activeVersion()`
        // (后者恒 >= 1)**恒真** ⇒ render() 的版本闸在**每一次松手后的在途窗**里开火,
        // 版本一个字都没变。后果正是 commit() 的 finally 那句注释要防的那件事:
        // 曲线先弹回旧形状、约一拍后再跳成新的。改为跟 dragPoints 一起清
        // (状态回来时在 reconcile(),没受理时在 dropRefused())。
        if (!moved) {
            // 只点了一下:选中就够了。提交一份没变的点表会多出一步空撤销。
            if (!hasPendingEdit()) local.pendingVersion = 0;
            return;
        }
        if (idx < 0 || idx >= cur.length) {
            local.dragPoints = null;
            local.pendingVersion = 0; // 这条路不会走到 commit(),就地清
            stopPreview(true); // [J157] 同理:没有提交来收预览,就地撤回
            draw();
            return;
        }
        const target = cur[idx];
        const next = cur.slice();
        // side=out 且 |angle|<5 → 自动改选 left/right 并浮条提示(05 §6.2 R2)
        if (needsSideHint(target)) {
            next[idx] = { ...target, side: resolveSide(target) };
            showHint(getT()["curve.centerSide"] || "curve.centerSide");
        }
        // next 是 .slice() 出的新数组,必须先把 dragPoints 重新指向它:放掉本地点表靠引用认
        // 「交上去的就是眼前这份」,不重指就认不出来,拖后 draw() 一直读旧数组
        // (切版本不刷新 / side 改向显示错 / 键盘微调不可见)。
        local.dragPoints = next;
        // [SL-450] **延迟路径**:这份抄本是 pointerdown 那一刻从 `pendingVersion` 记下的
        // 那一版推出来的(旧名 dragVersion,复审轮 1 已更名),中间可能已经换过版本
        // —— 必须传**捕获时**的版本,不是现在的。
        commitIfChanged(next, pendingVersionAtDown);
        local.selected = idx;
        syncToolbar();
        if (idx >= 0) announce(announcePoint(idx, next[idx], getT()));
        draw();
    }

    // ---- 滚轮:bell/shelf 调 Q,cut 步进斜率档 ----------------------------------
    /** 这一记滚轮走几格:1 = 往上一格,-1 = 往下一格,0 = 还没攒够。 */
    function wheelStep(dy) {
        const now = nowMs();
        const notch =
            now - local.wheelAt > WHEEL_GAP_MS && Math.abs(dy) > WHEEL_NOTCH_PX;
        local.wheelAt = now;
        if (!dy) return 0; // 横向滚动
        if (notch || local.wheelAcc * dy < 0) local.wheelAcc = 0;
        local.wheelAcc += dy;
        if (!notch && Math.abs(local.wheelAcc) < WHEEL_STEP_PX) return 0;
        local.wheelAcc = 0;
        return dy < 0 ? 1 : -1;
    }

    function onWheel(e) {
        if (isWriteBlocked()) return; // [SL-499] 入口 ③:滚轮(不 preventDefault,滚轮照常滚页面)
        const cur = editBase();
        if (local.selected >= cur.length) local.selected = -1;
        if (local.selected < 0) return;
        e.preventDefault();
        const dir = wheelStep(e.deltaY);
        if (dir === 0) return;
        const idx = local.selected;
        const pt = cur[idx];
        let next;
        if (pt.shape === "cut") {
            const i = SLOPES.indexOf(Math.round(pt.q));
            const ni = clamp(
                0,
                SLOPES.length - 1,
                i < 0 ? (dir > 0 ? 0 : SLOPES.length - 1) : i + dir,
            );
            next = updatePoint(cur, idx, { q: SLOPES[ni] });
        } else {
            const factor = dir > 0 ? 1.12 : 1 / 1.12;
            const q = clamp(Q_RANGE.min, Q_RANGE.max, pt.q * factor);
            next = updatePoint(cur, idx, { q });
        }
        if (samePoints(next, cur)) return; // 已经到头
        armCommit(next, activeVersion()); // [SL-450] 延迟路径,见 armCommit
        syncToolbar();
        draw();
    }

    // ---- 键盘 -------------------------------------------------------------
    function onKeyDown(e) {
        const cur = editBase();
        const n = cur.length;

        // Esc:取消选中(键盘可退出编辑态)
        if (e.key === "Escape") {
            if (local.selected >= 0) {
                local.selected = -1;
                syncToolbar();
                draw();
            }
            return;
        }
        // [SL-499] 入口 ④:键盘。只读态只留 Esc(退出选中);选点导航也不放 ——
        // 选中点在只读态没有可用的工具条,放行只会让方向键「看起来能动」。
        if (isWriteBlocked()) return;

        // Enter/Space:加点到默认位(角度 0、0 dB)。pan 曲线是角度域,无「播放位置」维度,
        // 故取中性默认位;达 16 点上限时浮条提示。
        if (e.key === "Enter" || e.key === " ") {
            e.preventDefault();
            if (n >= MAX_POINTS) {
                showHint(getT()["curve.maxPoints"] || "curve.maxPoints");
                return;
            }
            addAt({ x: PLOT_W / 2, y: PLOT_ZERO_Y });
            return;
        }

        // Shift+←/→:在点间移动选中(循环;无选中时从首/末进入)。
        // 普通方向键按 05 §6.2「方向键微调」保留给选中点微调,故导航走 Shift 修饰。
        if (e.shiftKey && (e.key === "ArrowLeft" || e.key === "ArrowRight")) {
            e.preventDefault();
            if (n === 0) return;
            let idx = local.selected;
            if (idx < 0) idx = e.key === "ArrowRight" ? 0 : n - 1;
            else
                idx =
                    e.key === "ArrowRight" ? (idx + 1) % n : (idx - 1 + n) % n;
            select(idx);
            return;
        }

        // 无选中时的普通方向键:选中首个点(键盘选点入口)
        if (local.selected < 0) {
            if (n === 0) return;
            if (e.key.startsWith("Arrow")) {
                e.preventDefault();
                select(0);
            }
            return;
        }

        // selected 越界防御(版本切换/删除后 store 可能先于 render 变化)
        if (local.selected >= n) {
            local.selected = -1;
            return;
        }

        const idx = local.selected;
        const pt = cur[idx];
        let angle = pt.angle;
        let db = pt.gain_db;
        if (e.key === "ArrowLeft") angle -= 0.5;
        else if (e.key === "ArrowRight") angle += 0.5;
        else if (e.key === "ArrowUp") db += 0.1;
        else if (e.key === "ArrowDown") db -= 0.1;
        else if (e.key === "Delete" || e.key === "Backspace") {
            e.preventDefault();
            deleteAt(idx);
            return;
        } else {
            return;
        }
        e.preventDefault();
        const next = movePointTo(cur, idx, angle, db);
        submit(next);
        local.selected = idx;
        syncToolbar();
        draw();
        announce(announcePoint(idx, next[idx], getT()));
    }

    // ---- 工具条(深色玻璃,选中点弹出)---------------------------------------
    let _toolbar = null;

    /**
     * 按钮的读屏名,带上组名(「斜率 12 dB/oct」)。组名只挂在外层 group 上不够:
     * VoiceOver 逐个移到按钮时不一定念分组。
     */
    function nameWithGroup(groupKey, fallback, text) {
        return (getT()[groupKey] || fallback) + " " + text;
    }

    function buildToolbar() {
        if (!card || typeof document === "undefined") return null;
        const bar = document.createElement("div");
        bar.className = "curve-toolbar";
        bar.setAttribute("data-gb", "master-pancurve-toolbar");
        bar.setAttribute("role", "toolbar");
        bar.hidden = true;

        const shapeGroup = document.createElement("div");
        shapeGroup.className = "curve-toolbar__group";
        shapeGroup.setAttribute("role", "group");
        // [rc-misc i] 组名走词条(此前写死英文 "shape",中/法界面下读屏念英文);
        // 换语言时在 render() 里随按钮文字一起重刷。
        shapeGroup.setAttribute("data-curve-group", "shape");
        shapeGroup.setAttribute(
            "aria-label",
            getT()["curve.shapeGroup"] || "shape",
        );
        for (const s of SHAPES) {
            const b = document.createElement("button");
            b.type = "button";
            b.className = "curve-toolbar__opt";
            b.setAttribute("data-curve-shape", s);
            b.textContent = getT()["curve.shape." + s] || s;
            b.setAttribute(
                "aria-label",
                nameWithGroup("curve.shapeGroup", "shape", b.textContent),
            );
            b.addEventListener("click", () => setShape(s));
            shapeGroup.appendChild(b);
        }
        bar.appendChild(shapeGroup);

        const sideGroup = document.createElement("div");
        sideGroup.className = "curve-toolbar__group";
        sideGroup.setAttribute("role", "group");
        sideGroup.setAttribute("data-curve-group", "side");
        sideGroup.setAttribute(
            "aria-label",
            getT()["curve.sideGroup"] || "side",
        );
        sideGroup.setAttribute("data-curve-side-group", "1");
        for (const s of SIDES) {
            const b = document.createElement("button");
            b.type = "button";
            b.className = "curve-toolbar__opt";
            b.setAttribute("data-curve-side", s);
            b.textContent = getT()["curve.side." + s] || s;
            b.setAttribute(
                "aria-label",
                nameWithGroup("curve.sideGroup", "side", b.textContent),
            );
            b.addEventListener("click", () => setSide(s));
            sideGroup.appendChild(b);
        }
        const sideInfo = document.createElement("span");
        sideInfo.className = "curve-toolbar__info";
        sideInfo.setAttribute("data-curve-side-info", "1");
        sideInfo.textContent = "ⓘ";
        sideInfo.title = getT()["curve.sideTooltip"] || "";
        sideInfo.setAttribute("aria-label", getT()["curve.sideTooltip"] || "");
        sideGroup.appendChild(sideInfo);
        bar.appendChild(sideGroup);

        const slopeGroup = document.createElement("div");
        slopeGroup.className = "curve-toolbar__group curve-toolbar__slope";
        slopeGroup.setAttribute("role", "group");
        // 组名交给 applyI18n:建工具条时字典还是空的,首帧与切语言都由它刷。
        slopeGroup.setAttribute("data-t-aria", "curve.slopeLabel");
        slopeGroup.setAttribute("data-curve-slope-group", "1");
        const slopeLabelEl = document.createElement("span");
        slopeLabelEl.className = "curve-toolbar__slope-label";
        slopeLabelEl.textContent = getT()["curve.slopeLabel"] || "slope";
        slopeGroup.appendChild(slopeLabelEl);
        for (const s of SLOPES) {
            const b = document.createElement("button");
            b.type = "button";
            b.className = "curve-toolbar__opt";
            b.setAttribute("data-curve-slope", s);
            // 紧凑纯数字标签;全称 "N dB/oct" 走 title(hover 提示),读屏名再加上组名
            const full = getT()["curve.slope.opt" + s] || s + " dB/oct";
            b.textContent = String(s);
            b.title = full;
            b.setAttribute(
                "aria-label",
                nameWithGroup("curve.slopeLabel", "slope", full),
            );
            b.addEventListener("click", () => setSlope(s));
            slopeGroup.appendChild(b);
        }
        bar.appendChild(slopeGroup);

        const qWrap = document.createElement("div");
        qWrap.className = "curve-toolbar__q";
        const qLabelEl = document.createElement("span");
        qLabelEl.className = "curve-toolbar__q-label";
        qLabelEl.textContent = getT()["curve.qLabel"] || "Q";
        const qSlider = document.createElement("input");
        qSlider.type = "range";
        qSlider.min = String(Q_RANGE.min);
        qSlider.max = String(Q_RANGE.max);
        qSlider.step = "0.1";
        qSlider.setAttribute("data-curve-q", "1");
        qSlider.setAttribute("aria-label", getT()["curve.qLabel"] || "Q");
        qSlider.addEventListener("input", () => {
            const v = Number(qSlider.value);
            const cur = editBase();
            if (!Number.isFinite(v) || !cur[local.selected]) return;
            const next = updatePoint(cur, local.selected, { q: v });
            if (samePoints(next, cur)) return;
            armCommit(next, activeVersion()); // [SL-450] 延迟路径,同滚轮
            // ① 立即写 qRead(不等 syncToolbar、不等 store 回显)
            if (_toolbar && _toolbar.qRead) {
                _toolbar.qRead.textContent = qLabel(v);
            }
            syncToolbar();
            draw();
        });
        const qRead = document.createElement("span");
        qRead.className = "curve-toolbar__q-read sc-num";
        qRead.setAttribute("data-curve-q-read", "1");
        qWrap.append(qLabelEl, qSlider, qRead);
        bar.appendChild(qWrap);

        const del = document.createElement("button");
        del.type = "button";
        del.className = "curve-toolbar__delete";
        del.setAttribute("aria-label", getT()["curve.deleteLabel"] || "Delete");
        del.innerHTML =
            '<svg width="12" height="12" viewBox="0 0 14 14" fill="none" stroke="rgba(216,140,140,.9)" stroke-width="1.6" stroke-linecap="round" aria-hidden="true"><path d="M3 4h8M5.5 4V2.8h3V4M4.4 4l.5 7.2h4.2L9.6 4"></path></svg>';
        del.addEventListener("click", () => {
            if (local.selected >= 0) deleteAt(local.selected);
        });
        bar.appendChild(del);

        card.appendChild(bar);
        _toolbar = {
            bar,
            shapeGroup,
            sideGroup,
            slopeGroup,
            sideInfo,
            qWrap,
            qSlider,
            qRead,
        };
        return _toolbar;
    }

    function setShape(s) {
        const cur = editBase();
        const idx = local.selected;
        const pt = cur[idx];
        if (!SHAPES.includes(s) || !pt) return;
        const patch = { shape: s };
        // shape 切换时回填默认档:→cut 用默认斜率 12;→bell/shelf 用默认 Q 1。
        // cut 的 q 是斜率,6 两边都合法,所以要看换之前是不是 cut,不能只看数值。
        if (
            s === "cut" &&
            (pt.shape !== "cut" || !SLOPES.includes(Math.round(pt.q)))
        )
            patch.q = DEFAULT_SLOPE;
        else if (
            s !== "cut" &&
            (pt.shape === "cut" || pt.q < Q_RANGE.min || pt.q > Q_RANGE.max)
        )
            patch.q = DEFAULT_Q;
        if (s === pt.shape && patch.q === undefined) return; // 已经是这个形状
        const next = updatePoint(cur, idx, patch);
        // shape→shelf/cut 且 side=out 且 |angle|<5 → 自动改选方向 + 浮条
        if (needsSideHint(next[idx])) {
            next[idx] = { ...next[idx], side: resolveSide(next[idx]) };
            showHint(getT()["curve.centerSide"] || "curve.centerSide");
        }
        submit(next);
        syncToolbar();
        draw();
        announce(announcePoint(idx, next[idx], getT()));
    }

    function setSide(s) {
        const cur = editBase();
        const idx = local.selected;
        if (!SIDES.includes(s) || !cur[idx]) return;
        const next = updatePoint(cur, idx, { side: s });
        submit(next);
        syncToolbar();
        draw();
        announce(announcePoint(idx, next[idx], getT()));
    }

    function setSlope(s) {
        const cur = editBase();
        const idx = local.selected;
        if (!SLOPES.includes(s) || !cur[idx]) return;
        const next = updatePoint(cur, idx, { q: s });
        submit(next);
        syncToolbar();
        draw();
        announce(announcePoint(idx, next[idx], getT()));
    }

    function syncToolbar() {
        const tb = _toolbar || buildToolbar();
        if (!tb) return;
        const idx = local.selected;
        // [SL-499] 工具条五组按钮 + Q 滑杆全是写面:只读态整条收起(一处盖住六个控件)。
        tb.bar.hidden = idx < 0 || isWriteBlocked();
        if (tb.bar.hidden) return;
        const cur = local.dragPoints || points();
        const pt = cur[idx];
        if (!pt) return;
        for (const b of tb.bar.querySelectorAll("[data-curve-shape]")) {
            const on = b.getAttribute("data-curve-shape") === pt.shape;
            b.setAttribute("data-active", on ? "1" : "0");
            b.setAttribute("aria-pressed", on ? "true" : "false");
        }
        const directed = pt.shape === "shelf" || pt.shape === "cut";
        tb.sideGroup.hidden = !directed;
        for (const b of tb.bar.querySelectorAll("[data-curve-side]")) {
            const on = b.getAttribute("data-curve-side") === pt.side;
            b.setAttribute("data-active", on ? "1" : "0");
            b.setAttribute("aria-pressed", on ? "true" : "false");
        }
        // cut → 斜率分段钮;bell/shelf → Q 滑杆(二者互斥)
        const isCut = pt.shape === "cut";
        if (tb.slopeGroup) tb.slopeGroup.hidden = !isCut;
        if (tb.qWrap) tb.qWrap.hidden = isCut;
        if (isCut) {
            for (const b of tb.bar.querySelectorAll("[data-curve-slope]")) {
                const on =
                    Number(b.getAttribute("data-curve-slope")) ===
                    Math.round(pt.q);
                b.setAttribute("data-active", on ? "1" : "0");
                b.setAttribute("aria-pressed", on ? "true" : "false");
            }
        } else {
            tb.qSlider.value = String(Math.round(pt.q * 10) / 10);
            tb.qRead.textContent = qLabel(pt.q);
        }
        placeToolbar();
    }

    /**
     * 三种形状里工具条最大能有多宽。定位按它算,不按此刻这种形状算:换形状会增减按钮组,
     * 按此刻的宽度夹,靠右时整条会横着挪开,连点两下的第二下就落到别的按钮或画布上。
     * 在一份看不见的副本上量,不去动用户正按着的那份。量过的留着,语言、卡片宽或此刻的宽度变了才重量。
     */
    let _barSize = null;
    function widestBar() {
        const { bar } = _toolbar;
        const lang = document.documentElement.lang;
        const w = bar.offsetWidth;
        const cardW = card.clientWidth;
        if (
            _barSize &&
            _barSize.lang === lang &&
            _barSize.cardW === cardW &&
            _barSize.seen.has(w)
        )
            return _barSize.w;
        const probe = bar.cloneNode(true);
        probe.style.visibility = "hidden";
        const slope = probe.querySelector("[data-curve-slope-group]");
        const q = probe.querySelector(".curve-toolbar__q");
        const side = probe.querySelector("[data-curve-side-group]");
        bar.after(probe);
        const size = {
            lang,
            cardW,
            w,
            seen: new Set([w]),
        };
        for (const shape of SHAPES) {
            side.hidden = shape === "bell";
            slope.hidden = shape !== "cut";
            q.hidden = shape === "cut";
            size.seen.add(probe.offsetWidth);
            size.w = Math.max(size.w, probe.offsetWidth);
        }
        probe.remove();
        _barSize = size;
        return size.w;
    }

    /**
     * 定位:工具条沿选中点附近,夹在窗内(设计稿 L508 深色玻璃浮条)。语言、字体都会改它的宽度,
     * 所以除了 syncToolbar(),卡片和工具条自己的尺寸一变也要调(见 mount)。
     */
    function placeToolbar() {
        const bar = _toolbar && _toolbar.bar;
        const pt = (local.dragPoints || points())[local.selected];
        if (!bar || bar.hidden || !pt) return;
        if (local.dragMoved) return; // 拖动中不挪,松手后再定位
        const plot = canvas.parentElement;
        if (!plot || !(bar.offsetWidth > 0)) return; // 页签没显示时量不到
        const at = toolbarPlace(pt, {
            cardW: card.clientWidth,
            plotTop: plot.offsetTop,
            plotH: plot.offsetHeight,
            barW: widestBar(),
            barH: bar.offsetHeight,
        });
        bar.style.left = at.left.toFixed(1) + "px";
        bar.style.top = at.top.toFixed(1) + "px";
        bar.setAttribute("data-at", at.atBottom ? "bottom" : "top");
    }

    // ---- 挂载 -------------------------------------------------------------
    function mount() {
        if (svgLayer) svgLayer.style.display = "none";
        canvas.removeAttribute("aria-hidden");
        canvas.setAttribute("role", "application");
        canvas.setAttribute("tabindex", "0");
        // 无障碍名不在这里写:挂载时字典还是空的。它走 HTML 的 data-t-aria,
        // 由 applyI18n 在字典就绪和每次切换语言时刷新(#460)。
        canvas.addEventListener("pointerdown", onPointerDown);
        canvas.addEventListener("pointermove", onPointerMove);
        canvas.addEventListener("pointerup", onPointerUp);
        canvas.addEventListener("pointercancel", onPointerUp);
        canvas.addEventListener("dblclick", (e) => {
            if (isWriteBlocked()) return; // [SL-499] 入口 ②:双击加点 / 删点
            const i = hitTest(e);
            if (i >= 0) deleteAt(i);
            else addAt(logicalFromEvent(e));
        });
        canvas.addEventListener("wheel", onWheel, { passive: false });
        canvas.addEventListener("keydown", onKeyDown);
        if (typeof window !== "undefined") {
            window.addEventListener("keydown", trackShiftDown);
            window.addEventListener("keyup", trackShiftUp);
        }
        if (typeof ResizeObserver !== "undefined" && card) {
            new ResizeObserver(resize).observe(card);
        }
        resize();
        buildToolbar();
        if (typeof ResizeObserver !== "undefined" && _toolbar) {
            new ResizeObserver(placeToolbar).observe(_toolbar.bar);
        }
        syncToolbar();
        draw();
    }

    function trackShiftDown(e) {
        if (e.key === "Shift") local.shift = true;
    }
    function trackShiftUp(e) {
        if (e.key === "Shift") local.shift = false;
    }

    // ---- 对外 render(app.js 每次 render() 时调;读 store 后重绘)-------------
    function render() {
        reconcile();
        // [SL-499] 只读位翻转:给卡片挂禁用态(光标 + aria)。工具条的收起在 syncToolbar()。
        const ro = isWriteBlocked();
        if (ro !== local.readOnlySeen) {
            local.readOnlySeen = ro;
            if (card) card.setAttribute("data-readonly", ro ? "1" : "0");
            canvas.setAttribute("aria-disabled", String(ro));
        }
        if (local.selected >= (local.dragPoints || points()).length)
            local.selected = -1;
        if (_toolbar) {
            for (const b of _toolbar.bar.querySelectorAll(
                "[data-curve-shape]",
            )) {
                const s = b.getAttribute("data-curve-shape");
                b.textContent = getT()["curve.shape." + s] || s;
                b.setAttribute(
                    "aria-label",
                    nameWithGroup("curve.shapeGroup", "shape", b.textContent),
                );
            }
            for (const b of _toolbar.bar.querySelectorAll(
                "[data-curve-side]",
            )) {
                const s = b.getAttribute("data-curve-side");
                b.textContent = getT()["curve.side." + s] || s;
                b.setAttribute(
                    "aria-label",
                    nameWithGroup("curve.sideGroup", "side", b.textContent),
                );
            }
            // [rc-misc i] 两组的 aria-label 与按钮文字同一时机重刷(切语言即生效)。
            for (const g of _toolbar.bar.querySelectorAll(
                "[data-curve-group]",
            )) {
                const k = g.getAttribute("data-curve-group");
                g.setAttribute(
                    "aria-label",
                    getT()["curve." + k + "Group"] || k,
                );
            }
            const ql = _toolbar.bar.querySelector(".curve-toolbar__q-label");
            if (ql) ql.textContent = getT()["curve.qLabel"] || "Q";
            const sl = _toolbar.bar.querySelector(
                ".curve-toolbar__slope-label",
            );
            if (sl) sl.textContent = getT()["curve.slopeLabel"] || "slope";
            for (const b of _toolbar.bar.querySelectorAll(
                "[data-curve-slope]",
            )) {
                const s = b.getAttribute("data-curve-slope");
                const full = getT()["curve.slope.opt" + s] || s + " dB/oct";
                b.title = full;
                b.setAttribute(
                    "aria-label",
                    nameWithGroup("curve.slopeLabel", "slope", full),
                );
            }
            const si = _toolbar.bar.querySelector("[data-curve-side-info]");
            if (si) {
                const tip = getT()["curve.sideTooltip"] || "";
                si.title = tip;
                si.setAttribute("aria-label", tip);
            }
            const del = _toolbar.bar.querySelector(".curve-toolbar__delete");
            if (del)
                del.setAttribute(
                    "aria-label",
                    getT()["curve.deleteLabel"] || "Delete",
                );
        }
        // 工具条跟着点表走,撤销 / 重做 / 换版本之后也不例外:这些路径只会走到这里。
        // 放在上面刷完按钮文字之后:定位要量宽度,量到的得是这种语言的字。
        syncToolbar();
        draw();
    }

    return {
        mount,
        render,
        draw,
        push() {},
        // [SL-450] 远端换版本等「只能丢弃」的场合;撤销 / 切版本走下面的 flushPending。
        abortEdit,
        // [SL-460][SL-469] app.js 的 settlePendingEdits() 在发 undo/redo / setVersionActive 之前调。
        flushPending,
        /** 只读诊断快照(页面级冒烟用;零写入口,与 `__SCVB_OUTPUT__` 同口径)。 */
        diag: () => ({
            dragging: local.dragging,
            hasPreview: local.dragPoints !== null,
            pendingVersion: local.pendingVersion,
            activeVersion: activeVersion(),
            crossVersionDrops: local.crossVersionDrops,
            // [SL-450] **当前激活版本**点集的指纹。计数(commits)只说得出「有没有
            // 发起提交」,说不出「那一版的数据有没有被改掉」—— 而「拖到一半换版本」
            // 的真实后果是后者(V1 的抄本整表落进 V2)。两者是**不同的失效面**:
            // onPointerUp 里 `idx >= cur.length` 那道早退会在目标版本点数不足时
            // 顺手挡掉提交,于是只看计数的判据在那种夹具上**根本分辨不出**版本闸在不在。
            curveSig: points()
                .map((p) =>
                    [p.angle, p.gain_db, p.shape, p.q, p.side].join(":"),
                )
                .join("|"),
            commits: local.commits,
            aborts: local.aborts,
            flushes: local.flushes,
            // [J157] 拖动实时预览:发出去几份、补发过几次 null、节流窗里还有没有一份没发。
            livePreviews: local.livePreviews,
            livePreviewCancels: local.livePreviewCancels,
            livePreviewPending: !!local.previewTimer,
            readOnly: isWriteBlocked(),
        }),
    };
}
