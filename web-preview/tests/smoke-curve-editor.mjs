// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB web-preview —— 曲线编辑器冒烟(node,无 DOM;T34)
// =============================================================================
// 覆盖 07 T34 验收的回归面:空态 / 加点 / 拖拽 / 16 点上限 / 删除 / aria / side 三值 /
// MS 叠加线纯显示(J68)。①–⑫ 与 smoke-tab1-interactions.mjs 同款:纯逻辑断言 + mock 端到端 +
// 源码级不变式。⑬⑭ 用一层很薄的 DOM 桩把 createCurveEditor() 真的跑起来,测「点了之后工具条
// 和曲线显示什么、往桥上交了什么」;真鼠标、真布局在 smoke-undo-scope-page.mjs。
//
// 用法:node web-preview/tests/smoke-curve-editor.mjs [仓库根绝对路径]
// 退出码:0 = 全绿;1 = 有断言失败。
// =============================================================================

import { pathToFileURL, fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import { readFileSync } from "node:fs";
import { awaitState } from "./lib/await-state.mjs";

const ROOT =
    process.argv[2] ||
    resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");
const u = (p) => pathToFileURL(join(ROOT, p)).href;

const CE = await import(u("web/output/canvas/curve-editor.js"));
const { createBridge } = await import(u("web/shared/bridge.js"));
const { T } = await import(u("web/shared/i18n.js"));
const driver = await import(u("web-preview/mock/state-driver.js"));

let fail = 0;
const check = (cond, msg) => {
    if (!cond) {
        fail++;
        console.error("  [FAIL]", msg);
    }
    return cond;
};
const eq = (a, b, msg) =>
    check(
        JSON.stringify(a) === JSON.stringify(b),
        msg + ": 实得 " + JSON.stringify(a) + ",期望 " + JSON.stringify(b),
    );
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// =============================================================================
console.log(
    "=== ① 曲线数学(与 scvb_core 同源;CURVE-1…6 对拍值另见 check-curve-parity) ===",
);
{
    const bell = { angle: 30, gain_db: 6, shape: "bell", q: 3, side: "out" };
    const delta = CE.halfWidth(3);
    check(Math.abs(CE.evalShape(bell, 30) - 6) < 1e-9, "CURVE-1 G(30)=6");
    check(
        Math.abs(CE.evalShape(bell, 30 + delta) - 3) < 1e-9,
        "CURVE-1 G(P0±Δ)=3",
    );
    check(
        Math.abs(CE.evalShape(bell, 30 + 2 * delta) - 0.375) < 1e-9,
        "CURVE-1 G(P0+2Δ)=0.375",
    );

    const shelf = {
        angle: -45,
        gain_db: -6,
        shape: "shelf",
        q: 2,
        side: "out",
    };
    check(
        Math.abs(CE.evalShape(shelf, -95) - -5.8921) < 1e-4,
        "CURVE-2 G(-95)≈-5.8921(P0<0→left)",
    );
    const shelfR = {
        angle: -45,
        gain_db: -6,
        shape: "shelf",
        q: 2,
        side: "right",
    };
    check(
        Math.abs(CE.evalShape(shelfR, -95) - -0.1079) < 1e-4,
        "CURVE-6 镜像 G(-95)≈-0.1079",
    );

    // cut slope:q 承载 slope(dB/oct);A=−12,s=12 → u_b=1,side=right(d=P−30)。
    const cut = { angle: 30, gain_db: -12, shape: "cut", q: 12, side: "right" };
    check(CE.evalShape(cut, 32) === -12, "CURVE-5 cut slope d=2°→G=−12");
    check(
        Math.abs(CE.evalShape(cut, 30 + Math.SQRT2) - -6) < 1e-6,
        "CURVE-5 cut slope d=√2°→G=−6(smoothstep(0.5)=0.5)",
    );
    check(CE.evalShape(cut, 31) === 0, "CURVE-5 cut slope d=1°→G=0");
    check(CE.evalShape(cut, 30.5) === 0, "CURVE-5 cut slope d=0.5°<d0→G=0");
    check(CE.evalShape(cut, 20) === 0, "CURVE-5 cut slope 保留侧(d<0)→G=0");

    check(
        CE.evalCurve(
            [
                { angle: 0, gain_db: 8, shape: "bell", q: 1.5, side: "out" },
                { angle: 0, gain_db: 8, shape: "bell", q: 1.5, side: "out" },
            ],
            0,
        ) === 12,
        "CURVE-3 双 bell clamp 到 +12",
    );

    // 空态:LUT 全 0、0 dB 直线
    const emptyLut = CE.buildLut([]);
    check(
        emptyLut.length === CE.LUT_SIZE,
        "空态 LUT 长度 = LUT_SIZE(" + CE.LUT_SIZE + ")",
    );
    check(
        emptyLut.every((v) => v === 0),
        "空态 LUT 全 0",
    );
    eq(CE.lutGainDb(emptyLut, 37), 0, "空态 gainDb(37)=0");

    // LUT 网格点 = 表值,插值连续
    const lut = CE.buildLut([bell]);
    check(
        Number.isFinite(lut[0]) && Number.isFinite(lut[CE.LUT_SIZE - 1]),
        "G(±100) 有限、无 NaN",
    );
    check(
        Math.abs(CE.lutGainDb(lut, 0) - lut[Math.floor(CE.LUT_SIZE / 2)]) <
            1e-9,
        "网格点(pan=0 → i=LUT_SIZE/2)插值 = 表值",
    );
}

// =============================================================================
console.log("=== ② MS 等效增益 g_eq(J68 纯显示层) ===");
{
    check(
        CE.eqGainDb(0, -100) === 0 &&
            CE.eqGainDb(0, 0) === 0 &&
            CE.eqGainDb(0, 100) === 0,
        "t=0 全域恒 0 dB",
    );
    // P=0(θ=π/4,sin2θ=1)→ g_eq = 20·log10(g_M)
    const tM = 0.4; // ms_balance=+40 → t=0.4,g_M=0.6
    const exp = 20 * Math.log10(0.6);
    check(Math.abs(CE.eqGainDb(40, 0) - exp) < 1e-9, "P=0 → 20·log10(g_M)");
    // P=±100(sin2θ=0)→ g_eq = 10·log10((g_M²+g_S²)/2)
    const gM = 0.6,
        gS = 1;
    const expE = 10 * Math.log10((gM * gM + gS * gS) / 2);
    check(
        Math.abs(CE.eqGainDb(40, 100) - expE) < 1e-9,
        "P=100 → 10·log10((g_M²+g_S²)/2)",
    );
    check(
        Number.isFinite(CE.eqGainDb(100, 0)) || true,
        "极端 ms=+100 不抛错(≈-∞ 由 dbToY 夹取)",
    );
    // 纯函数:入参不被改写
    const p = { angle: 0, gain_db: 0, shape: "bell", q: 1, side: "out" };
    const snap = JSON.stringify(p);
    CE.eqGainDb(40, 0);
    eq(JSON.stringify(p), snap, "eqGainDb 不改入参");
}

// =============================================================================
console.log("=== ③ side 三值 + 确定性回退(02 §7.1 / J07) ===");
{
    eq(
        CE.resolveSide({ angle: 30, shape: "bell", side: "out" }),
        "out",
        "bell 忽略 side",
    );
    eq(
        CE.resolveSide({ angle: 2, shape: "shelf", side: "out" }),
        "right",
        "out(angle≥0)→right",
    );
    eq(
        CE.resolveSide({ angle: -3, shape: "shelf", side: "out" }),
        "left",
        "out(angle<0)→left",
    );
    eq(
        CE.resolveSide({ angle: -70, shape: "shelf", side: "right" }),
        "right",
        "显式 right 保持",
    );
    check(
        CE.needsSideHint({ angle: 2, shape: "shelf", side: "out" }),
        "|angle|<5 且 out → 需方向提示",
    );
    check(
        !CE.needsSideHint({ angle: 10, shape: "shelf", side: "out" }),
        "|angle|≥5 无需提示",
    );
    check(
        !CE.needsSideHint({ angle: 2, shape: "bell", side: "out" }),
        "bell 无需方向提示",
    );
}

// =============================================================================
console.log("=== ④ 点操作:空态/加点/拖拽/16 上限/删除(纯函数,不改入参) ===");
{
    const base = [{ angle: -50, gain_db: 0, shape: "bell", q: 1, side: "out" }];
    const snap = JSON.stringify(base);

    // 加点:默认 bell / q=1 / gain 取双击 y / 按 angle 升序
    const added = CE.addPoint(base, 30, 6);
    eq(added.length, 2, "加点后 2 点");
    eq(
        added[1],
        { angle: 30, gain_db: 6, shape: "bell", q: 1, side: "out" },
        "加点默认 bell/q=1/gain=双击y",
    );
    eq(JSON.stringify(base), snap, "addPoint 不改入参");

    // 拖拽:夹取 angle/gain
    const moved = CE.movePointTo(base, 0, 999, -999);
    eq(
        moved[0],
        { angle: 100, gain_db: -12, shape: "bell", q: 1, side: "out" },
        "拖拽越界夹取 angle=100/gain=-12",
    );

    // 16 点上限
    const full = Array.from({ length: 16 }, () => ({
        angle: 0,
        gain_db: 0,
        shape: "bell",
        q: 1,
        side: "out",
    }));
    check(CE.addPoint(full, 1, 1) === null, "16 点达上限 addPoint → null");

    // 删除
    eq(CE.removePoint(base, 0), [], "删除唯一一点 → 空");
    eq(
        JSON.stringify(CE.removePoint(base, 99)),
        JSON.stringify(base),
        "越界删除返回原数组",
    );
    eq(JSON.stringify(base), snap, "removePoint 不改入参");

    // 更新 shape/side/q
    const upd = CE.updatePoint(base, 0, { shape: "shelf", side: "left", q: 8 });
    eq(upd[0].shape, "shelf", "updatePoint 改 shape");
    eq(upd[0].q, 8, "updatePoint 改 q");
    eq(JSON.stringify(base), snap, "updatePoint 不改入参");
}

// =============================================================================
console.log("=== ⑤ aria 播报(05 §6.2 a11y) ===");
{
    const t = T.zh;
    check(
        (() => {
            const txt = CE.announcePoint(
                1,
                {
                    angle: -35,
                    gain_db: 2.5,
                    shape: "bell",
                    q: 1.4,
                    side: "out",
                },
                t,
            );
            return (
                txt.includes("点 2") &&
                txt.includes("−35") &&
                txt.includes("+2.5 dB") &&
                txt.includes("钟形") &&
                txt.includes("Q 1.4")
            );
        })(),
        "bell 播报含角度/增益/形状/Q",
    );
    check(
        /方向 向右/.test(
            CE.announcePoint(
                1,
                {
                    angle: -35,
                    gain_db: 2.5,
                    shape: "shelf",
                    q: 1.4,
                    side: "right",
                },
                t,
            ),
        ),
        "shelf/cut 播报追加方向",
    );
    // 三语 key 齐备 + 占位符一致
    const keys = [
        "curve.canvasLabel",
        "curve.maxPoints",
        "curve.centerSide",
        "curve.shape.bell",
        "curve.shape.shelf",
        "curve.shape.cut",
        "curve.side.out",
        "curve.side.left",
        "curve.side.right",
        "curve.qLabel",
        "curve.slopeLabel",
        "curve.slope.opt6",
        "curve.slope.opt12",
        "curve.slope.opt18",
        "curve.slope.opt24",
        "curve.sideTooltip",
        "curve.deleteLabel",
        "curve.announcePoint",
        "curve.announcePointDir",
    ];
    for (const k of keys) {
        for (const lang of ["zh", "en", "fr"]) {
            check(
                typeof T[lang][k] === "string" && T[lang][k].trim() !== "",
                "词条 " + lang + "." + k + " 缺失/为空",
            );
        }
    }
}

// =============================================================================
console.log(
    "=== ⑥ mock 端到端:setPanCurve 校验 + J68 纯显示(ms_balance 不改 pan_curve) ===",
);
{
    function makeStore() {
        return { state: {}, params: { values: {} } };
    }
    function stripFull(s) {
        const o = { ...(s || {}) };
        delete o.full;
        return o;
    }

    const s = driver.createPreviewSession({
        role: "output",
        params: new URLSearchParams("fixture=fifteen-tracks"),
    });
    const bridge = createBridge({ role: "output", mockBackend: s.mock });
    const store = makeStore();
    bridge.on("scvb.state", (p) => {
        store.state =
            p && p.full
                ? stripFull(p)
                : CE_deepMerge(store.state, stripFull(p));
    });
    bridge.on("scvb.params", (p) => {
        store.params = {
            values: p.full
                ? { ...p.values }
                : { ...store.params.values, ...p.values },
        };
    });
    function CE_deepMerge(base, patch) {
        if (!patch || typeof patch !== "object" || Array.isArray(patch))
            return patch;
        const out = {
            ...(base && typeof base === "object" && !Array.isArray(base)
                ? base
                : {}),
        };
        for (const k of Object.keys(patch)) {
            out[k] = CE_deepMerge(out[k], patch[k]);
        }
        return out;
    }

    s.start();
    const snap = await bridge.requestInitialState();
    store.state = CE_deepMerge(store.state, stripFull(snap));

    // fifteen-tracks 有 6 个 demo pan_curve 点(makeTourDemoSnapshot 的 demoPanCurve,含 cut slope 点)
    const v0 = (store.state.versions || [])[0];
    const pts = v0 && v0.pan_curve && v0.pan_curve.points;
    check(
        Array.isArray(pts) && pts.length > 0,
        "fifteen-tracks 快照带非空 pan_curve",
    );

    // setPanCurve:>16 点 → badArg(契约 §1.17 拒绝态)
    const seventeen = Array.from({ length: 17 }, (_, i) => ({
        angle: i * 5 - 40,
        gain_db: 0,
        shape: "bell",
        q: 1,
        side: "out",
    }));
    eq(
        await bridge.setPanCurve(seventeen),
        { ok: false, reason: "badArg" },
        "setPanCurve 17 点 → badArg",
    );
    // side 三值 + side=out |P0|<5 合法
    eq(
        (
            await bridge.setPanCurve([
                { angle: -70, gain_db: -4, shape: "shelf", q: 1, side: "left" },
                { angle: 2, gain_db: -2, shape: "shelf", q: 2, side: "out" },
                { angle: 60, gain_db: -3, shape: "cut", q: 12, side: "right" },
            ])
        ).ok,
        true,
        "setPanCurve 覆盖 side 三值(含 side=out |P0|<5)回 ok",
    );
    await sleep(60);

    // J68:拖动 ms_balance 期间 pan_curve 点集逐字节不变(叠加线是纯显示层)
    const before = JSON.stringify((store.state.versions || [])[0].pan_curve);
    await bridge.setParam("ms_balance", 40);
    await sleep(60);
    const after = JSON.stringify((store.state.versions || [])[0].pan_curve);
    eq(before, after, "setParam(ms_balance) 期间 pan_curve 逐字节不变(J68)");
    eq(
        store.params.values.ms_balance,
        40,
        "ms_balance 本身已回推(用户直改,非叠加线写)",
    );

    // [J157] §1.37 previewPanCurve(v, points | null):mock 与 native 同一套判序
    // (参数形态 → null 撤回 → 只读 → 版本号 → 受理)。预览**不写 state、不回推**:
    // 连发几份之后 pan_curve 逐字节不变。
    const beforePv = JSON.stringify((store.state.versions || [])[0].pan_curve);
    const onePt = [{ angle: 0, gain_db: -9, shape: "bell", q: 1, side: "out" }];
    eq(
        await bridge.previewPanCurve(1, onePt),
        { ok: true },
        "previewPanCurve(1, 点表) → ok",
    );
    eq(
        await bridge.previewPanCurve(1, []),
        { ok: true },
        "previewPanCurve(1, []) → ok(空表 = 预览 G≡0,不是撤回)",
    );
    eq(
        await bridge.previewPanCurve(1, null),
        { ok: true },
        "previewPanCurve(1, null) → ok(撤回)",
    );
    eq(
        await bridge.previewPanCurve(2, onePt),
        { ok: false, reason: "staleVersion" },
        "previewPanCurve(非当前版本, …) → staleVersion(预期竞态,不并进 badArg)",
    );
    eq(
        await bridge.previewPanCurve(0, onePt),
        { ok: false, reason: "badArg" },
        "版本号越界 → badArg",
    );
    eq(
        await bridge.previewPanCurve(1.5, onePt),
        { ok: false, reason: "badArg" },
        "版本号非整数 → badArg",
    );
    eq(
        await bridge.previewPanCurve(1, seventeen),
        { ok: false, reason: "badArg" },
        "17 点 → badArg(同 §1.17)",
    );
    eq(
        await bridge.previewPanCurve(1, "x"),
        { ok: false, reason: "badArg" },
        "点表非数组非 null → badArg",
    );
    await sleep(60);
    eq(
        JSON.stringify((store.state.versions || [])[0].pan_curve),
        beforePv,
        "previewPanCurve 连发之后 pan_curve 逐字节不变(预览不写 state、不回推)",
    );

    // [#272 / SL-451] §1.17 尾部可选的版本号 v:与引擎当前版本不符 ⇒ staleVersion,两版都不写。
    {
        const curves = () =>
            JSON.stringify(
                s.ctl.model.snapshot.versions.map((v) => v.pan_curve),
            );
        const pt = [
            { angle: 0, gain_db: -7, shape: "bell", q: 1, side: "out" },
        ];
        const c0 = curves();
        eq(
            await bridge.setPanCurve(pt, 2),
            { ok: false, reason: "staleVersion" },
            "setPanCurve(点表, 非当前版本) → staleVersion",
        );
        for (const bad of [0, 3, 1.5, "1", null, undefined])
            eq(
                await bridge.setPanCurve(pt, bad),
                { ok: false, reason: "badArg" },
                `setPanCurve(点表, ${String(bad)}) → badArg(传歪了不退回「写当前版本」)`,
            );
        eq(curves(), c0, "以上各发被拒:V1 / V2 的 pan_curve 逐字节不变");
        const keep = JSON.parse(c0)[0].points;
        eq(
            await bridge.setPanCurve(keep, 1),
            { ok: true },
            "setPanCurve(点表, 当前版本) → ok",
        );
    }

    s.stop();
}

// =============================================================================
console.log("=== ⑦ 源码级不变式:叠加线纯显示(draw/render 零写) ===");
{
    const ceSrc = readFileSync(
        join(ROOT, "web/output/canvas/curve-editor.js"),
        "utf8",
    );
    const calls = ceSrc.split("bridge.setPanCurve(").length - 1;
    eq(calls, 1, "curve-editor.js 只有一处 setPanCurve 调用点(commit 路径)");
    check(
        ceSrc.includes("bridge.setPanCurve(next, srcVersion)"),
        "提交带上点表捕获时的版本号(SL-451:由引擎拒掉过期提交)",
    );
    // [J157] 预览调用点与提交调用点**分开钉**:上一条只数 `bridge.setPanCurve(`,字面量不同的
    // `previewPanCurve` 撞不红它,而它钉的意图(「曲线只从一处上桥」)在加了预览之后已经是两处。
    // 预览只准从 sendPreview(点表)与 sendPreviewClear(null)两处上桥 —— 第三处(比如在
    // onPointerMove 里直接调)就绕过了节流与末发。
    const pvCalls = ceSrc.split("bridge.previewPanCurve(").length - 1;
    eq(
        pvCalls,
        2,
        "curve-editor.js 只有两处 previewPanCurve 调用点(sendPreview / sendPreviewClear)",
    );
    check(
        /function sendPreview\(\)[\s\S]*?bridge\.previewPanCurve\(p\.srcVersion, p\.next\)/.test(
            ceSrc,
        ),
        "sendPreview 发的是「点表 + 捕获时的版本号」",
    );
    check(
        /function sendPreviewClear\([\s\S]*?bridge\.previewPanCurve\([^;]*?,\s*null\s*\)/.test(
            ceSrc,
        ),
        "sendPreviewClear 发的是 null(撤回)",
    );
    check(
        !/bridge.setParam|bridge.beginParamGesture|bridge.endParamGesture/.test(
            ceSrc,
        ),
        "curve-editor.js 不经参数通道写任何参数",
    );
}

// =============================================================================
console.log(
    "=== ⑧ 源码级不变式:Q 拖动单绘制源(无回跳)+ qRead 即时 + LUT 缓存 ===",
);
{
    const ceSrc = readFileSync(
        join(ROOT, "web/output/canvas/curve-editor.js"),
        "utf8",
    );
    // draw()/syncToolbar() 以 local.dragPoints 为优先绘制源(本地拖动态为准,单绘制源)
    const srcCount = ceSrc.split("local.dragPoints || points()").length - 1;
    check(
        srcCount >= 2,
        "draw()/syncToolbar() 读 local.dragPoints || points()(单绘制源)",
    );
    // render() 不得无条件清 local.dragPoints(否则 store 回显与本地态打架 → 曲线「一跳一跳」)
    check(
        !/if \(!local\.dragging\) local\.dragPoints = null/.test(ceSrc),
        "render() 不无条件清 local.dragPoints",
    );
    // 受理之后也不清:回执先到、状态后到,在回执处清就会先跳回旧曲线(行为面在 ⑬)。
    {
        const body = ceSrc.slice(
            ceSrc.indexOf("async function commit("),
            ceSrc.indexOf("function hold("),
        );
        const fin = body.slice(body.indexOf("} finally {"));
        check(
            body.length > 100 &&
                fin.length > 50 &&
                !/dragPoints\s*=\s*null/.test(fin),
            "commit() 拿到回执时不清 dragPoints(等状态回来再清)",
        );
    }
    // draw() 有 LUT 缓存(不逐事件重建)
    check(/lutCache/.test(ceSrc), "draw() 有 LUT 缓存(lutCache)");
    // Q input 处理器立即写 qRead(不等 store 回显)
    check(
        /_toolbar\.qRead\.textContent = qLabel\(v\)/.test(ceSrc),
        "Q input 处理器立即写 qRead",
    );
    // onPointerUp 在 commit 前设 local.dragPoints = next(放掉本地点表靠引用认「交上去的就是
    // 眼前这份」;next 是 .slice() 出的新数组,不重指则永远认不出来 → 拖后一直读旧数组)
    // [SL-450] 原本钉的是 `local.dragPoints = next;\s*commit(next)` 这个**字面相邻**形态。
    // 当时给 commit 加了第二个实参(srcVersion),并在两句之间插了注释 => 该模式当场失配,
    // 而它要守的东西(赋值排在提交**之前**)一点没变。改成在 onPointerUp 函数体内按
    // **下标比顺序**:中间再插什么都不误伤,顺序反了照样红。
    {
        const up = ceSrc.slice(
            ceSrc.indexOf("function onPointerUp()"),
            ceSrc.indexOf("function onWheel("),
        );
        const iAssign = up.indexOf("local.dragPoints = next;");
        const iCommit = up.indexOf("commitIfChanged(next,");
        check(
            up.length > 100 &&
                iAssign >= 0 &&
                iCommit >= 0 &&
                iAssign < iCommit,
            "onPointerUp 在 commit 前设 local.dragPoints = next" +
                `(assign@${iAssign} / commit@${iCommit})`,
        );
    }
}

// =============================================================================
console.log("=== ⑨ Q 逐事件递增的纯函数面(曲线连续:改 q 不动其余字段) ===");
{
    let cur = [{ angle: 0, gain_db: 0, shape: "bell", q: 1, side: "out" }];
    for (const q of [1.5, 2.0, 2.5, 3.0, 3.5]) {
        const next = CE.updatePoint(cur, 0, { q });
        eq(next[0].q, q, "updatePoint 逐事件 q 单调递增:" + q);
        eq(
            [next[0].angle, next[0].gain_db, next[0].shape, next[0].side],
            [0, 0, "bell", "out"],
            "改 q 不动 angle/gain/shape/side",
        );
        cur = next;
    }
    // qLabel 数值单调(驱动 qRead 文本单调)
    let prev = -Infinity;
    for (let q = 0.5; q <= 10; q += 0.1) {
        const v = parseFloat(CE.qLabel(q));
        check(v >= prev, "qLabel 单调非降 @q=" + q.toFixed(1));
        prev = v;
    }
}

// =============================================================================
console.log(
    "=== ⑩ cut slope 分段钮 / cut 无 Q 滑杆 / bell 有 Q(源码级不变式) ===",
);
{
    const ceSrc = readFileSync(
        join(ROOT, "web/output/canvas/curve-editor.js"),
        "utf8",
    );
    check(
        /data-curve-slope/.test(ceSrc) &&
            /SLOPES/.test(ceSrc) &&
            /setSlope/.test(ceSrc),
        "cut → 斜率分段钮(data-curve-slope + SLOPES + setSlope)",
    );
    check(
        /tb\.qWrap\.hidden = isCut/.test(ceSrc),
        "cut 选中时 Q 滑杆隐藏(qWrap.hidden = isCut)",
    );
    check(
        /tb\.slopeGroup\.hidden = !isCut/.test(ceSrc),
        "bell/shelf 选中时斜率组隐藏(slopeGroup.hidden = !isCut)",
    );
    check(
        /curve-toolbar__q/.test(ceSrc) && /qSlider/.test(ceSrc),
        "bell/shelf 仍有 Q 滑杆(qWrap/qSlider 保留)",
    );
    check(
        /curve\.sideTooltip/.test(ceSrc),
        "side 选择器带 tooltip(curve.sideTooltip)",
    );
}

// =============================================================================
console.log("=== ⑪ 工具条溢出防线(紧凑标签 + title/aria 全称 + 摆放) ===");
{
    const ceSrc = readFileSync(
        join(ROOT, "web/output/canvas/curve-editor.js"),
        "utf8",
    );
    const cssSrc = readFileSync(join(ROOT, "web/output/index.html"), "utf8");
    // slope 按钮用纯数字紧凑标签(避免 "6 dB/oct" 长文本把工具条撑出窗格)
    check(
        /b\.textContent = String\(s\)/.test(ceSrc),
        "slope 按钮紧凑纯数字标签(textContent = String(s))",
    );
    // 全称 "N dB/oct" 保留在 title(hover 提示);读屏名另加组名,三语逐个核在 ⑭
    check(/b\.title = full/.test(ceSrc), "slope 按钮 title 带全称 dB/oct");
    // 单行浮条:宽度取内容宽,靠右时不会被挤成两行遮住画布;只有比卡片还宽才折行(#457)
    const tbBlock = /\.curve-toolbar\s*\{([^}]*)\}/.exec(cssSrc)?.[1] || "";
    check(
        /[^-]width:\s*max-content;/.test(tbBlock) &&
            tbBlock.includes(
                `max-width: calc(100% - ${2 * CE.TOOLBAR_EDGE}px);`,
            ),
        "工具条宽度 = 内容宽,上限 = 卡片宽减去两边的 TOOLBAR_EDGE",
    );

    // 摆放(纯函数;真页面里的矩形在 smoke-pancurve-live-page ⑦⑧)。
    // 尺寸取真页面量到的:卡片宽 485,绘图区上缘 26、高 86(法语)/ 101(中文),工具条高 38。
    const place = (angle, gain_db, barW, plotH = 86, barH = 38) =>
        CE.toolbarPlace(
            { angle, gain_db },
            { cardW: 485, plotTop: 26, plotH, barW, barH },
        );
    for (const barW of [217, 338, 424, 465]) {
        for (let angle = -100; angle <= 100; angle += 5) {
            const { left } = place(angle, 0, barW);
            check(
                left >= CE.TOOLBAR_EDGE && left + barW <= 485 - CE.TOOLBAR_EDGE,
                `工具条宽 ${barW}、点在 ${angle}°:左右都在卡片里(left ${left})`,
            );
        }
    }
    eq(place(0, 0, 217).left, (180 / 660) * 485, "放得下时跟着点走,不贴边");
    eq(place(95, 0, 500).left, 10, "比卡片还宽 ⇒ 贴左边,不会是负的");
    for (const plotH of [86, 101]) {
        for (let db = -12; db <= 12; db += 0.5) {
            const p = place(60, db, 338, plotH);
            const y = 26 + (CE.dbToY(db) / CE.PLOT_H) * plotH;
            check(
                Math.abs(y - p.top - 19) > 19 + 8,
                `绘图区高 ${plotH}、${db} dB:点离工具条至少 8 px(y ${y},top ${p.top})`,
            );
            check(
                p.top >= CE.TOOLBAR_TOP && p.top + 38 <= 26 + plotH,
                `绘图区高 ${plotH}、${db} dB:上下都不出绘图区`,
            );
        }
        eq(
            [place(60, 0, 338, plotH).atBottom, place(60, -12, 338).atBottom],
            [false, false],
            "点不高 ⇒ 工具条照旧靠上",
        );
        eq(place(60, 6, 338, plotH).atBottom, true, "点在高处 ⇒ 让到底边");
    }
}

// =============================================================================
console.log(
    "=== ⑫ [J157] OutputEditor.cpp 接线(源码级:该文件链不进任何 C++ 测试目标) ===",
);
{
    // 为什么在这里用源码形态钉:OutputEditor.cpp 依赖真 WebView2,全仓没有测试目标编译它
    // (见 BridgeArgs.h 头注);解析判据本身已抽到 BridgeArgs.h 由 test_bridge_args.cpp 实跑,
    // 这里只钉「handler 真的在用它」与两处**顺序 / 落点**。先剥掉 `//` 注释再匹配 ——
    // 注释里提到某个符号不等于代码里调用了它。
    const edSrc = readFileSync(
        join(ROOT, "src/output/OutputEditor.cpp"),
        "utf8",
    );
    const bodyOf = (sig) => {
        const i = edSrc.indexOf(sig);
        if (i < 0) return "";
        const j = edSrc.indexOf("\n}\n", i);
        return edSrc
            .slice(i, j < 0 ? undefined : j)
            .split("\n")
            .map((l) => l.replace(/\/\/.*$/, ""))
            .join("\n");
    };
    const setBody = bodyOf("void OutputEditor::handleSetPanCurve(");
    const pvBody = bodyOf("void OutputEditor::handlePreviewPanCurve(");
    const dtorBody = bodyOf("OutputEditor::~OutputEditor()");
    check(
        setBody.includes("parseSetPanCurveArgs(a)"),
        "handleSetPanCurve 走 parseSetPanCurveArgs(点表与 previewPanCurve 同一份坏点守卫)",
    );
    check(
        /if \(!processor_\.setPanCurve\(version, args\.points\)\)\s*\{\s*c\(staleVersionResp\(\)\);\s*return;/.test(
            setBody,
        ),
        "handleSetPanCurve:processor 拒掉旧版本号 ⇒ 回 staleVersion(§1.17 / §5.6)",
    );
    check(
        setBody.includes("std::nullopt") && !setBody.includes("versionActive("),
        "handleSetPanCurve:没传 v 时不在锁外读激活版本(交给 processor 在锁内取)",
    );
    check(
        pvBody.includes("parsePanCurvePreviewArgs(a)"),
        "handlePreviewPanCurve 走 parsePanCurvePreviewArgs",
    );
    const iClear = pvBody.indexOf("PanCurvePreviewArgKind::clear");
    const iRo = pvBody.indexOf("isReadOnly()");
    check(
        iClear > 0 && iRo > 0 && iClear < iRo,
        "handlePreviewPanCurve:null 撤回排在只读闸**之前**(只读观察态下也能撤回预览)",
    );
    check(
        pvBody.includes("staleVersionResp()") &&
            bodyOf("juce::var staleVersionResp()").includes('"staleVersion"'),
        "handlePreviewPanCurve:旧版本号回 staleVersion(§1.37 / §5.6)",
    );
    check(
        dtorBody.includes("processor_.cancelPanCurvePreview()"),
        "OutputEditor 析构撤掉拖动预览(拖到一半关窗就不会再有松手)",
    );
    check(
        /add\(Fn::PreviewPanCurve, &OutputEditor::handlePreviewPanCurve\)/.test(
            edSrc,
        ),
        "previewPanCurve 已注册到桥面",
    );
}

// =============================================================================
// ⑬⑭ 共用:一层很薄的 DOM 桩,只实现 curve-editor.js 真正用到的那几个方法。
// =============================================================================
class StubEl {
    constructor(tag) {
        this.tagName = String(tag).toUpperCase();
        this.attrs = new Map();
        this.children = [];
        this.handlers = new Map();
        this.style = {};
        this.className = "";
        this.textContent = "";
        this.title = "";
        this.value = "";
        this.hidden = false;
    }
    setAttribute(k, v) {
        this.attrs.set(k, String(v));
    }
    getAttribute(k) {
        return this.attrs.has(k) ? this.attrs.get(k) : null;
    }
    removeAttribute(k) {
        this.attrs.delete(k);
    }
    appendChild(c) {
        this.children.push(c);
        return c;
    }
    append(...cs) {
        this.children.push(...cs);
    }
    addEventListener(type, fn) {
        if (!this.handlers.has(type)) this.handlers.set(type, []);
        this.handlers.get(type).push(fn);
    }
    fire(type, ev = {}) {
        const e = { preventDefault() {}, ...ev };
        for (const fn of this.handlers.get(type) || []) fn(e);
    }
    // 只认 `.类名`、`[属性]`、`[属性="值"]` 三种写法。
    matches(sel) {
        if (sel.startsWith("."))
            return this.className.split(/\s+/).includes(sel.slice(1));
        const m = /^\[([\w-]+)(?:="([^"]*)")?\]$/.exec(sel);
        if (!m) return false;
        const v = this.getAttribute(m[1]);
        return v !== null && (m[2] === undefined || v === m[2]);
    }
    querySelectorAll(sel) {
        const out = [];
        for (const c of this.children) {
            if (c.matches(sel)) out.push(c);
            out.push(...c.querySelectorAll(sel));
        }
        return out;
    }
    querySelector(sel) {
        return this.querySelectorAll(sel)[0] || null;
    }
    getBoundingClientRect() {
        return { left: 0, top: 0, width: CE.PLOT_W, height: CE.PLOT_H };
    }
    setPointerCapture() {}
}

/**
 * 装一个真的曲线编辑器。`bridge` 是要接的桥,`store` 是它读的事件仓。
 * 返回的 `drawn()` 是**最后一次重画**里各种手柄的个数(圆 = bell、方 = shelf):
 * 只看工具条的话,「工具条对了、曲线还是旧的」就漏掉了。
 */
function mountEditor(bridge, store) {
    const root = new StubEl("root");
    const card = new StubEl("div");
    card.setAttribute("data-gb", "master-pancurve");
    root.appendChild(card);
    const canvas = new StubEl("canvas");
    let hand = { bell: 0, shelf: 0 };
    const ctx = new Proxy(
        {
            clearRect: () => (hand = { bell: 0, shelf: 0 }),
            arc: () => hand.bell++,
            rect: () => hand.shelf++,
        },
        {
            get: (t, k) => (k in t ? t[k] : () => {}),
            set: () => true,
        },
    );
    canvas.getContext = () => ctx;
    const dict = { now: T.zh };
    const ed = CE.createCurveEditor({
        canvas,
        root,
        bridge,
        getStore: () => store,
        getT: () => dict.now,
    });
    ed.mount();
    const pressed = (attr) => {
        const b = card
            .querySelectorAll("[" + attr + "]")
            .find((x) => x.getAttribute("aria-pressed") === "true");
        return b ? b.getAttribute(attr) : null;
    };
    const at = (angle, db) => ({
        clientX: CE.angleToX(angle),
        clientY: CE.dbToY(db),
        pointerId: 1,
    });
    return {
        ed,
        card,
        canvas,
        dict,
        drawn: () => ({ ...hand }),
        /** 工具条此刻显示的:形状 / 方向 / 斜率 / Q 读数(不可见的组记 null)。 */
        shown() {
            const bar = card.querySelector(".curve-toolbar");
            if (!bar || bar.hidden) return null;
            const slopeG = card.querySelector("[data-curve-slope-group]");
            const sideG = card.querySelector("[data-curve-side-group]");
            return {
                shape: pressed("data-curve-shape"),
                side: sideG.hidden ? null : pressed("data-curve-side"),
                slope: slopeG.hidden ? null : pressed("data-curve-slope"),
                q: slopeG.hidden
                    ? card.querySelector("[data-curve-q-read]").textContent
                    : null,
            };
        },
        click: (attr, v) =>
            card.querySelector(`[${attr}="${v}"]`).fire("click"),
        /** 在 (angle, db) 处按下、松开,不移动。 */
        tap(angle, db) {
            canvas.fire("pointerdown", at(angle, db));
            canvas.fire("pointerup", at(angle, db));
        },
        down: (angle, db) => canvas.fire("pointerdown", at(angle, db)),
        move: (angle, db) => canvas.fire("pointermove", at(angle, db)),
        up: () => canvas.fire("pointerup"),
        wheel: (dy) => canvas.fire("wheel", { deltaY: dy }),
        key: (key) => canvas.fire("keydown", { key }),
        dbl: (angle, db) => canvas.fire("dblclick", at(angle, db)),
        slideQ(v) {
            const el = card.querySelector("[data-curve-q]");
            el.value = String(v);
            el.fire("input");
        },
    };
}

globalThis.document = { createElement: (tag) => new StubEl(tag) };

// =============================================================================
console.log(
    "=== ⑬ 点一下就显示、一直显示到状态回来(mock 桥,回执先到、状态晚一拍) ===",
);
{
    const { deepMerge } = await import(u("web/output/tab-master.js"));
    const s = driver.createPreviewSession({
        role: "output",
        params: new URLSearchParams("fixture=fifteen-tracks"),
    });
    const real = createBridge({ role: "output", mockBackend: s.mock });
    const sent = []; // 交到桥上的点表,按序
    let receipts = 0;
    const bridge = {
        previewPanCurve: (...a) => real.previewPanCurve(...a),
        async setPanCurve(points, v) {
            sent.push(points);
            const res = await real.setPanCurve(points, v);
            receipts++;
            return res;
        },
    };
    const store = { state: {}, params: { values: {} } };
    const E = mountEditor(bridge, store);
    // 与 app.js 同形:状态到了先换 store,晚一拍才 render()。
    real.on("scvb.state", (p) => {
        const { full, ...rest } = p;
        store.state = full ? rest : deepMerge(store.state, rest);
        setTimeout(() => E.ed.render(), 0);
    });
    s.start();
    {
        const { full: _full, ...rest } = await real.requestInitialState();
        store.state = deepMerge(store.state, rest);
    }
    E.ed.render();

    const stored = (angle) =>
        store.state.versions[0].pan_curve.points.find(
            (p) => Math.abs(p.angle - angle) < 0.01,
        );
    const settled = () =>
        awaitState(
            () => E.ed.diag().hasPreview,
            (v) => v === false,
            "本地点表已放掉",
        );

    // ---- 只点一下点,不移动 ----
    E.tap(0, 0);
    eq(sent.length, 0, "点一下选中一个点,没拖动 ⇒ 什么都不提交");
    eq(
        E.shown(),
        { shape: "bell", side: null, slope: null, q: "1.0" },
        "点一下之后工具条显示这个点",
    );
    E.down(0, 0);
    E.move(0, 0);
    E.up();
    eq(sent.length, 0, "按下后补来一记位置没变的 pointermove ⇒ 仍不算拖动");

    // ---- 单击一次按钮 ----
    // 从点下去到状态回来,每 5 ms 看一眼工具条:一次都不许退回旧值。
    const clickAndWatch = async (label, attr, v, key, field, stateValue) => {
        await settled();
        const before = E.shown();
        check(before[key] !== v, `${label}:前提 —— 点之前不是 ${v}`);
        const n = sent.length;
        const r = receipts;
        E.click(attr, v);
        eq(E.shown()[key], v, `${label}:**点一下当场就显示 ${v}**`);
        const seen = new Set();
        let waiting = 0; // 「回执已到、状态未到」这一窗里看了几眼
        await awaitState(
            () => {
                E.ed.render(); // 别的事件也会触发 render(),这一窗里天天有
                seen.add(E.shown()[key]);
                const arrived = stored(0)[field] === stateValue;
                if (!arrived && receipts > r) waiting++;
                return arrived;
            },
            (ok) => ok,
            `${label} 的状态`,
            3000,
            5,
        );
        await settled();
        seen.add(E.shown()[key]);
        check(waiting > 0, `${label}:前提 —— 回执先到、状态后到的那一窗存在`);
        eq([...seen], [v], `${label}:**一直显示 ${v},中途没有跳回旧值**`);
        eq(sent.length - n, 1, `${label}:恰好提交一次`);
    };
    const SHAPE = "data-curve-shape";
    const SIDE = "data-curve-side";
    const SLOPE = "data-curve-slope";
    await clickAndWatch("形状", SHAPE, "shelf", "shape", "shape", "shelf");
    eq(E.shown().side, "right", "中心点改成搁架 ⇒ 方向自动选好并显示");
    await clickAndWatch("方向", SIDE, "left", "side", "side", "left");
    await clickAndWatch("形状(切除)", SHAPE, "cut", "shape", "shape", "cut");
    await clickAndWatch("斜率", SLOPE, "24", "slope", "q", 24);

    // ---- 选已经选着的值 ----
    {
        const n = sent.length;
        E.click(SHAPE, "cut");
        E.click(SIDE, "left");
        E.click(SLOPE, "24");
        E.wheel(-100); // 斜率已在最大档
        eq(sent.length - n, 0, "点已经选着的形状 / 方向 / 斜率 ⇒ 不提交");
        eq(E.ed.diag().hasPreview, false, "斜率到头后再滚 ⇒ 什么都没挂上");
    }

    // ---- 状态没回来就接着点 ----
    {
        E.click(SHAPE, "bell");
        await settled();
        const n = sent.length;
        E.click(SHAPE, "cut");
        E.click(SIDE, "right");
        eq(sent.length - n, 2, "连点两下 ⇒ 交了两次");
        const last = sent[sent.length - 1].find((p) => p.angle === 0);
        eq(
            [last.shape, last.side],
            ["cut", "right"],
            "**第二次提交的整表里两下都在**",
        );
        const seen = new Set();
        await awaitState(
            () => {
                E.ed.render();
                seen.add(JSON.stringify(E.shown()));
                return E.ed.diag().hasPreview;
            },
            (v) => v === false,
            "两下的状态都回来",
            3000,
            5,
        );
        eq(
            [stored(0).shape, stored(0).side],
            ["cut", "right"],
            "引擎里两下都在",
        );
        eq(
            seen.size,
            1,
            "前一下的状态先回来时,工具条不跳(实得 " +
                [...seen].join(" / ") +
                ")",
        );
    }

    // ---- 快速滚轮 ----
    {
        E.click(SHAPE, "bell");
        await settled();
        E.canvas.fire("keydown", { key: "Escape" });
        E.tap(28, 1.8); // demo 第 5 点:bell,Q 1.1
        const q0 = stored(28).q;
        const c0 = E.ed.diag().commits;
        for (let i = 0; i < 10; i++) E.wheel(-100);
        await awaitState(
            () => E.ed.diag().commits - c0,
            (v) => v === 1,
            "滚轮停手后的那一次提交",
        );
        // 已经交了、状态还没回来时接着滚:要接在新 Q 上。
        check(Math.abs(stored(28).q - q0) < 1e-9, "前提:第一批的状态还没回来");
        E.wheel(-100);
        E.wheel(-100);
        await awaitState(
            () => E.ed.diag().commits - c0,
            (v) => v === 2,
            "第二批的提交",
        );
        await settled();
        const want = q0 * Math.pow(1.12, 12);
        check(
            Math.abs(stored(28).q - want) < 1e-6,
            `**快速滚 12 格,每格都算**(Q 实得 ${stored(28).q},应为 ${want})`,
        );
        // 触控板:一次滑动是几十记小位移,攒够才算一格(30 记 × 5 px = 150 px)。
        const q1 = stored(28).q;
        for (let i = 0; i < 30; i++) E.wheel(5);
        await awaitState(
            () => E.ed.diag().commits - c0,
            (v) => v === 3,
            "触控板那一批的提交",
        );
        await settled();
        const steps = Math.log(q1 / stored(28).q) / Math.log(1.12);
        check(
            steps > 1.5 && steps < 7.5,
            `触控板的小位移攒着算,不是每记一格(30 记实得 ${steps.toFixed(2)} 格)`,
        );
        E.wheel(0);
        eq(E.ed.diag().hasPreview, false, "横向滚动(纵向位移 0)⇒ Q 不动");
        // Mac 上普通鼠标慢慢拨:一格只有约 4 px。这里的间隔就是被测的输入,不是在等状态。
        const q2 = stored(28).q;
        for (let i = 0; i < 6; i++) {
            await new Promise((r) => setTimeout(r, 90));
            E.wheel(-4.000244);
        }
        await awaitState(
            () => stored(28).q / q2,
            (v) => Math.abs(v - Math.pow(1.12, 6)) < 1e-4,
            "Mac 鼠标慢拨 6 格,每格都算",
        );
        await settled();
        // 手指在触控板上挪得很慢:两记也隔得开,但每记只有 1–3 px,不能当成鼠标的一格。
        for (let i = 0; i < 6; i++) {
            await new Promise((r) => setTimeout(r, 60));
            E.wheel(-2);
        }
        eq(
            E.ed.diag().hasPreview,
            false,
            "触控板慢挪 6 记 × 2 px ⇒ 还不到一格",
        );
        E.wheel(12); // 换方向,上面攒的清零

        // ---- 改了又改回去 ⇒ 不提交(引擎每受理一次就记一步撤销)----
        const p0 = stored(28);
        const n0 = sent.length;
        E.down(28, p0.gain_db);
        E.move(28, p0.gain_db + 3);
        check(E.ed.diag().hasPreview, "前提:拖动已经开始");
        E.move(28, p0.gain_db);
        E.up();
        eq(sent.length, n0, "拖出去又拖回原处再松手 ⇒ 不提交");
        eq(E.ed.diag().hasPreview, false, "本地点表也放掉了");
        E.wheel(-100);
        E.wheel(100);
        await settled();
        eq(sent.length, n0, "滚轮滚上去又滚回来 ⇒ 不提交");
        E.wheel(-100);
        E.wheel(100);
        await E.ed.flushPending();
        eq(sent.length, n0, "防抖没到点就按撤销 ⇒ 也不先交一份空的");
    }

    // ---- 加在最右边的点,状态没回来时不许丢选中 ----
    {
        E.dbl(95, 6);
        E.ed.render(); // 回执会触发一次 render(),此刻 store 里还没有这个点
        eq(
            E.shown() && E.shown().shape,
            "bell",
            "新加的点一直选着(工具条在),不因 store 还是旧的而掉选中",
        );
        await settled();
        eq(store.state.versions[0].pan_curve.points.length, 7, "加点已落地");
    }
    s.stop();
}

// =============================================================================
console.log(
    "=== ⑭ 状态与回执的各种先后(手动推进的桥):没受理 / 撤销 / 载入工程 / 换版本 ===",
);
{
    const PT = (over) => ({
        angle: 0,
        gain_db: 6,
        shape: "bell",
        q: 1,
        side: "out",
        ...over,
    });
    // 引擎里是 float32:状态带回来的 Q 1.1 是 1.10000002…,认自己的提交不能要求逐位相等。
    const f32 = (pts) =>
        pts.map((p) => ({
            ...p,
            angle: Math.fround(p.angle),
            gain_db: Math.fround(p.gain_db),
            q: Math.fround(p.q),
        }));
    const realSetTimeout = globalThis.setTimeout;
    const realClearTimeout = globalThis.clearTimeout;

    /** 每一步(回执到 / 状态到 / 定时器到点)都由用例自己推,不等墙钟。 */
    function open(points) {
        const timers = new Map();
        let tid = 0;
        globalThis.setTimeout = (fn) => {
            timers.set(++tid, fn);
            return tid;
        };
        globalThis.clearTimeout = (id) => timers.delete(id);
        const calls = []; // { points, v, reply }
        const clears = { n: 0 };
        const store = { params: { values: {} } };
        const put = (pts, version = 1, other = []) => {
            const vs = [{ pan_curve: { points: f32(pts) } }];
            vs[1] = { pan_curve: { points: f32(other) } };
            store.state = { global: { version_active: version }, versions: vs };
        };
        put(points);
        const E = mountEditor(
            {
                setPanCurve: (pts, v) =>
                    new Promise((ok, no) =>
                        calls.push({ points: pts, v, reply: ok, crash: no }),
                    ),
                previewPanCurve: (v, pts) => {
                    if (pts === null) clears.n++;
                    return Promise.resolve({ ok: true });
                },
            },
            store,
        );
        E.ed.render();
        return {
            ...E,
            calls,
            clears,
            timers,
            put,
            /** 状态到了,并跑完那一帧 render()。 */
            push(...a) {
                put(...a);
                E.ed.render();
            },
            async reply(i, res) {
                calls[i].reply(res);
                for (let k = 0; k < 5; k++) await null;
            },
            async crash(i) {
                calls[i].crash(new Error("桥断了"));
                for (let k = 0; k < 5; k++) await null;
            },
            runTimers() {
                const fns = [...timers.values()];
                timers.clear();
                for (const fn of fns) fn();
            },
        };
    }
    const OK = { ok: true };
    const SHAPE = "data-curve-shape";
    const SIDE = "data-curve-side";

    // ---- 没受理 ----
    const warn = console.warn;
    for (const [label, res] of [
        ["staleVersion", { ok: false, reason: "staleVersion" }],
        ["observer", { observer: true }],
        ["桥抛错", null],
    ]) {
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        eq(
            [H.shown().shape, H.drawn()],
            ["shelf", { bell: 0, shelf: 1 }],
            `没受理(${label}):点下去当场是 shelf(工具条与曲线)`,
        );
        if (res) await H.reply(0, res);
        else {
            console.warn = () => {}; // 这一格就是要桥抛错,产品会记一条 warn
            await H.crash(0);
            console.warn = warn;
        }
        eq(
            [H.shown().shape, H.drawn(), H.ed.diag().hasPreview],
            ["bell", { bell: 1, shelf: 0 }, false],
            `没受理(${label}):**工具条与曲线都退回真实状态**`,
        );
    }
    {
        // 第一次受理了、状态还没回来,第二次没受理 ⇒ 退到第一次那份,不是更早的旧值。
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "cut");
        H.click(SIDE, "left");
        await H.reply(0, OK);
        await H.reply(1, { ok: false, reason: "staleVersion" });
        eq(
            [H.shown().shape, H.shown().side],
            ["cut", "right"],
            "第二次没受理 ⇒ 退到已受理的第一次",
        );
        H.push(H.calls[0].points);
        eq(H.ed.diag().hasPreview, false, "第一次的状态回来 ⇒ 本地点表放掉");
    }
    {
        // 加点没受理:新点没了,原来的下标指向别的点 ⇒ 取消选中。
        const H = open([PT({ angle: 60 })]);
        H.dbl(-60, 3);
        check(H.shown() !== null, "前提:加点后新点选中");
        await H.reply(0, { observer: true });
        eq(H.shown(), null, "加点没受理 ⇒ 取消选中,不会误改到旁边的点");
    }

    // ---- 回执之前到的无关状态 ----
    {
        // 状态总是整份推:播放、采集都会带着旧曲线推一帧。回执到之前来的这种帧不算数。
        const H = open([PT({ q: 1.1 })]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        H.push([PT({ q: 1.1 })]);
        H.put([PT({ q: 1.1 })]); // 又来一帧,还没轮到 render()
        await H.reply(0, OK);
        H.ed.render();
        eq(H.shown().shape, "shelf", "回执之前到的旧状态不会让它跳回去");
        H.push(H.calls[0].points);
        eq(
            [H.shown().shape, H.ed.diag().hasPreview],
            ["shelf", false],
            "带着这次改动的状态到了 ⇒ 放掉本地点表,显示不变",
        );
    }

    // ---- 撤销 / 重做 ----
    {
        const H = open([PT()]);
        H.tap(0, 6);
        H.push([PT({ shape: "cut", q: 18, side: "left" })]);
        eq(
            H.shown(),
            { shape: "cut", side: "left", slope: "18", q: null },
            "状态从外面变(撤销 / 重做)⇒ 工具条跟着变",
        );
    }
    {
        // 刚交完就撤销:引擎把两件事合成一帧推回来,内容正好是旧曲线。
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        await H.reply(0, OK);
        H.ed.flushPending();
        H.push([PT()]);
        eq(
            [H.shown().shape, H.ed.diag().hasPreview],
            ["bell", false],
            "交完马上撤销 ⇒ 显示撤销后的曲线,不留着刚才那份",
        );
    }
    {
        // 连做两下再撤销一下:引擎回到第一下的样子,那不是「更早一次的回声」。
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "cut");
        H.click(SIDE, "left");
        await H.reply(0, OK);
        await H.reply(1, OK);
        const first = H.calls[0].points;
        H.ed.flushPending();
        H.push(first);
        eq(
            [H.shown().side, H.ed.diag().hasPreview],
            ["right", false],
            "连做两下再撤销一下 ⇒ 显示第一下的结果",
        );
    }

    // ---- 载入工程 / 别处改了曲线 ----
    const OTHER = [PT({ angle: 0, gain_db: 6, q: 5 }), PT({ angle: 50 })];
    for (const rendered of [true, false]) {
        const how = rendered ? "已重画" : "还没轮到重画";
        const H = open([PT({ q: 1.1 })]);
        H.tap(0, 6);
        H.wheel(-100);
        check(H.timers.size > 0, "前提:滚轮的提交在防抖里等着");
        if (rendered) H.push(OTHER);
        else H.put(OTHER);
        H.runTimers();
        H.ed.render();
        eq(
            [H.calls.length, H.shown().q, H.ed.diag().hasPreview],
            [0, "5.0", false],
            `滚轮还没提交,曲线被别处换掉(${how})⇒ **不提交,画面是新曲线**`,
        );
        eq(H.clears.n, 1, `同上(${how})⇒ 音频里的预览也撤回`);
    }
    for (const rendered of [true, false]) {
        const how = rendered ? "已重画" : "还没轮到重画";
        const H = open([PT({ q: 1.1 })]);
        H.down(0, 6);
        H.move(10, 3);
        if (rendered) H.push(OTHER);
        else H.put(OTHER);
        H.move(12, 2);
        H.up();
        H.ed.render();
        eq(
            [H.calls.length, H.drawn(), H.ed.diag().dragging],
            [0, { bell: 2, shelf: 0 }, false],
            `拖到一半,曲线被别处换掉(${how})⇒ **松手不提交,画面是新曲线**`,
        );
    }
    {
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        await H.reply(0, OK);
        H.push(OTHER);
        eq(
            [H.shown().shape, H.shown().q, H.ed.diag().hasPreview],
            ["bell", "5.0", false],
            "等状态时载入了别的工程 ⇒ 显示新工程的曲线",
        );
    }
    {
        // 反面:自己前一次提交的状态回来(float32 末位有差),不许当成「别处改了」。
        const H = open([PT({ q: 1.1 })]);
        H.tap(0, 6);
        H.wheel(-100);
        H.runTimers();
        await H.reply(0, OK);
        H.wheel(-100);
        H.push(H.calls[0].points);
        eq(H.ed.diag().aborts, 0, "自己前一次的状态回来 ⇒ 正在做的不中止");
        H.runTimers();
        eq(H.calls.length, 2, "接着滚的那一格照常提交");
        const q = H.calls[1].points[0].q;
        check(Math.abs(q - 1.1 * 1.12 * 1.12) < 1e-5, `两格都在(Q 实得 ${q})`);
    }

    // ---- 换版本 ----
    for (const [label, start] of [
        [
            "交了、状态没回来",
            async (H) => {
                H.click(SHAPE, "shelf");
                await H.reply(0, OK);
            },
        ],
        ["还没拿到回执", async (H) => H.click(SHAPE, "shelf")],
        ["防抖没到点", async (H) => H.wheel(-100)],
    ]) {
        const H = open([PT()]);
        H.tap(0, 6);
        await start(H);
        const n = H.calls.length;
        const V2 = [PT({ shape: "cut", q: 18, side: "left" })];
        H.push([PT()], 2, V2);
        eq(
            [H.shown().shape, H.drawn(), H.ed.diag().hasPreview],
            ["cut", { bell: 0, shelf: 0 }, false],
            `换版本(${label})⇒ 画面是新版本的曲线,本地点表已丢`,
        );
        H.runTimers();
        if (n) await H.reply(0, OK);
        H.ed.render();
        eq(H.calls.length, n, `换版本(${label})⇒ 之后也没有再提交`);
        eq(H.shown().shape, "cut", `换版本(${label})⇒ 晚到的回执不影响`);
    }

    {
        // 旧版本那次还没拿到回执,就换了版本、又在新版本上改:没受理时要退到新版本的曲线。
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        H.push([PT()], 2, [PT({ q: 5 })]);
        H.click(SHAPE, "cut");
        await H.reply(1, { ok: false, reason: "staleVersion" });
        eq(
            [H.shown().shape, H.shown().q],
            ["bell", "5.0"],
            "新版本上没受理 ⇒ 退到新版本的曲线,不会露出旧版本那份",
        );
    }

    // ---- 每一种编辑都接在眼前这份上(状态还没回来)----
    for (const [label, doIt, look, want] of [
        [
            "斜率",
            (H) => H.click("data-curve-slope", "24"),
            (pts) => [pts[0].shape, pts[0].q],
            ["cut", 24],
        ],
        [
            "双击加点",
            (H) => H.dbl(60, 3),
            (pts) => pts.map((p) => p.shape),
            ["bell", "cut", "bell"],
        ],
        [
            "删掉另一个点",
            (H) => {
                H.tap(-60, 3);
                H.key("Delete");
            },
            (pts) => pts.map((p) => p.shape),
            ["cut"],
        ],
        [
            "按住刚挪过的点再拖",
            (H) => {
                H.down(0, 6);
                H.move(30, 0);
                H.up();
                H.down(30, 0); // 只有新位置才点得中
                H.move(40, -3);
                H.up();
            },
            (pts) => [Math.round(pts[1].angle), pts[1].shape],
            [40, "cut"],
        ],
    ]) {
        const H = open([PT({ angle: -60, gain_db: 3 }), PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "cut");
        doIt(H);
        const last = H.calls[H.calls.length - 1].points;
        // 选中的点在「斜率」那一格里排第二:只看被改的那个点。
        eq(
            look(label === "斜率" ? last.slice(1) : last),
            want,
            `状态没回来时接着改(${label})⇒ 前一次的改动还在`,
        );
    }
    {
        const H = open([PT()]);
        H.tap(0, 6);
        H.key("ArrowDown");
        H.slideQ(3);
        H.runTimers();
        const p = H.calls[H.calls.length - 1].points[0];
        check(
            p.q === 3 && Math.abs(p.gain_db - 5.9) < 1e-6,
            `状态没回来时拨 Q 滑杆 ⇒ 前一次的改动还在(实得 ${JSON.stringify(p)})`,
        );
        const n = H.calls.length;
        H.slideQ(3);
        eq(H.timers.size, 0, "Q 滑杆停在已有的值上 ⇒ 不挂提交");
        eq(H.calls.length, n, "同上 ⇒ 不提交");
    }
    // cut 的 q 是斜率:换回 bell / shelf 时四档都回到默认 Q。6 也在 Q 的值域里,以前会留成 Q 6。
    for (const slope of CE.SLOPES) {
        for (const shape of ["bell", "shelf"]) {
            const H = open([PT({ shape: "cut", q: slope, side: "right" })]);
            H.tap(0, 6);
            H.click(SHAPE, shape);
            eq(
                H.shown().q,
                "1.0",
                `斜率 ${slope} 的 cut 改成 ${shape} ⇒ Q 回到 1`,
            );
        }
    }
    {
        const H = open([PT({ q: 6 })]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        eq(H.shown().q, "6.0", "bell 改成 shelf ⇒ Q 照旧保留");
    }
    // 反过来:Q 正好在某一档斜率附近的点改成 cut,斜率也是默认的 12,不拿 Q 当斜率。
    for (const q of [1, 6, 6.2]) {
        const H = open([PT({ q })]);
        H.tap(0, 6);
        H.click(SHAPE, "cut");
        eq(H.shown().slope, "12", `Q ${q} 的 bell 改成 cut ⇒ 斜率 12`);
    }
    {
        // 中心点的方向是用户自己选的「向外」:再点一次当前形状,不许顺手把方向改掉。
        const H = open([PT({ shape: "shelf", side: "out" })]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        eq(
            [H.calls.length, H.shown().side],
            [0, "out"],
            "点已经选着的形状 ⇒ 不提交,方向也不动",
        );
    }

    // ---- 拖到一半来了内容没变的状态:照常拖 ----
    {
        const H = open([PT()]);
        H.down(0, 6);
        H.move(10, 3);
        H.push([PT()]);
        H.move(20, 3);
        H.up();
        eq(
            [H.calls.length, H.ed.diag().aborts],
            [1, 0],
            "拖动中来了一帧曲线没变的状态 ⇒ 不中止,松手照常提交一次",
        );
        eq(Math.round(H.calls[0].points[0].angle), 20, "提交的是最后的位置");
    }
    {
        // 上一次拖动没等到松手(捕获丢了),又按下:上次那份丢掉,不留在画面上。
        const H = open([PT(), PT({ angle: 60 })]);
        H.down(0, 6);
        H.move(10, -6);
        H.tap(60, 6);
        eq(
            [H.calls.length, H.ed.diag().hasPreview],
            [0, false],
            "上次拖动没等到松手又按下 ⇒ 上次的不提交、也不留在画面上",
        );
    }
    {
        // 按 Ctrl+Z 前 app.js 会先冲刷防抖。曲线刚被别处换掉时不许把旧底子冲出去。
        const H = open([PT()]);
        H.tap(0, 6);
        H.wheel(-100);
        H.put(OTHER);
        H.ed.flushPending();
        eq(H.calls.length, 0, "曲线已被别处换掉 ⇒ 冲刷时也不提交");
    }

    // ---- 防抖没到点时接着做别的 ----
    {
        const H = open([PT()]);
        H.tap(0, 6);
        H.wheel(-100);
        H.click(SHAPE, "shelf");
        H.runTimers();
        eq(H.calls.length, 1, "滚完马上点形状 ⇒ 只交一次,旧的那发不再补");
        eq(
            [H.calls[0].points[0].shape, H.calls[0].points[0].q],
            ["shelf", 1.12],
            "滚的那一格和形状都在这一次里",
        );
    }
    {
        // 状态没回来时点一下点:不能把画面退回旧曲线。
        const H = open([PT()]);
        H.tap(0, 6);
        H.click(SHAPE, "shelf");
        H.tap(0, 6);
        eq(
            [H.calls.length, H.drawn()],
            [1, { bell: 0, shelf: 1 }],
            "状态没回来时原地点一下 ⇒ 不提交,也不退回旧曲线",
        );
        // 接着拖:底子是眼前这份,不是旧的。
        H.down(0, 6);
        H.move(10, 3);
        H.up();
        eq(H.calls[1].points[0].shape, "shelf", "状态没回来时拖动 ⇒ 形状还在");
    }
    {
        const H = open([PT({ angle: 100, gain_db: 12 })]);
        H.tap(100, 12);
        H.key("ArrowRight");
        H.key("ArrowUp");
        eq(H.calls.length, 0, "方向键已到边界 ⇒ 不提交");
        H.key("ArrowDown");
        H.key("ArrowDown");
        check(
            Math.abs(H.calls[1].points[0].gain_db - 11.8) < 1e-6,
            `方向键连按两下,两步都算(实得 ${H.calls[1].points[0].gain_db})`,
        );
    }

    // ---- 读屏名带组名(三语)----
    {
        const H = open([PT()]);
        const names = (attr) =>
            H.card
                .querySelectorAll(`[${attr}]`)
                .map((b) => b.getAttribute("aria-label"));
        for (const [lang, slope, shape, side] of [
            ["zh", "斜率", "形状 钟形", "方向 向外"],
            ["en", "Slope", "Shape Bell", "Direction Out"],
            ["fr", "Pente", "Forme Cloche", "Direction Extérieur"],
        ]) {
            H.dict.now = T[lang];
            H.ed.render();
            eq(
                names("data-curve-slope"),
                [6, 12, 18, 24].map((n) => `${slope} ${n} dB/oct`),
                `斜率按钮的读屏名带组名(${lang})`,
            );
            eq(
                [names(SHAPE)[0], names(SIDE)[0]],
                [shape, side],
                `形状 / 方向按钮的读屏名带组名(${lang})`,
            );
            eq(
                H.card.querySelector('[data-curve-slope="12"]').title,
                "12 dB/oct",
                `斜率按钮的 title 不变(${lang})`,
            );
        }
        eq(
            H.card
                .querySelector("[data-curve-slope-group]")
                .getAttribute("data-t-aria"),
            "curve.slopeLabel",
            "斜率组自己的读屏名保留",
        );
    }
    globalThis.setTimeout = realSetTimeout;
    globalThis.clearTimeout = realClearTimeout;
}
delete globalThis.document;

// =============================================================================
if (fail > 0) {
    console.error("smoke-curve-editor 失败(" + fail + " 项)");
    process.exit(1);
}
console.log("smoke-curve-editor 通过");
process.exit(0);
