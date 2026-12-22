// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB web-preview —— Header 常驻「撤销 / 重做」冒烟(node,无 DOM;小卡 D1)
// =============================================================================
// 与既有冒烟同款口径:仓内零 node_modules,断言面 = **纯 reducer + mock 端到端 +
// 源码不变式 + 词条**;像素与指针手势归浏览器手测(screenshots-d1/)。
//
// 跑什么:
//   ① 可用性 reducer(web/output/tab-master.js 的 historyAfterCall /
//      historyAfterSegments):契约 §1.25/§1.26 只给 `{ok:bool}`、没有 canUndo/canRedo,
//      故置灰判据全在这两个纯函数里 —— 它们是本卡唯一的「禁用态逻辑」真身;
//   ② mock 端到端:桥上确实挂得到 §1.25/§1.26 两个名字,回执形制 = `{ok:boolean}`,
//      喂回 reducer 后当场置灰(preview 里点一下就是这条路径);
//   ③ 源码不变式:两钮在 header 内、落在 spacer 之前(不挤 Version 区)、点击接线
//      走同一个 runHistory()、键盘钩子仍在且仍 preventDefault、置灰 data-disabled +
//      aria-disabled 双写并叠只读观察态、Input 页零改动;
//      **[SL-450] 追加**:Ctrl+Z 闸不再是 `tagName === "INPUT"` 那份、改走
//      `isEditableTextTarget`;文本族白名单由 `EDITABLE_TEXT_SELECTOR` 单一真源派生
//      且三条回归项(text/number/缺省无 type)还在、收回的两类没悄悄回来;
//      `runHistory` 在写调用之前收掉在飞的本地编辑(**[SL-460]** 起走
//      `settlePendingEdits()`:防抖冲刷、拖动中止),`abortEdit()` 的四件事与
//      `render()` 的版本闸都在。**行为面不在本套** —— 豁免矩阵与「松手不再提交
//      陈旧抄本」要真 DOM / 真焦点 / 真 pointer capture,归
//      `smoke-undo-scope-page.mjs`(页面级)。本段的删除式(注入未提交,实跑过):
//      把 `isEditableTextTarget(a)` 换回 `a.tagName === "INPUT"` ⇒ 前两格转红;
//      把 `EDITABLE_SELECTOR` 改成不由 `EDITABLE_TEXT_SELECTOR` 派生 ⇒ 单一真源那格转红;
//   ④ 词条:`header.*` 五条三语齐备、非空、05 §5 禁词零命中。
//
// 用法:node web-preview/tests/smoke-undo-redo.mjs [仓库根绝对路径]
// 退出码:0 = 全绿;1 = 有断言失败(逐条打印 [FAIL])。
// =============================================================================

import { pathToFileURL, fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import { readFileSync } from "node:fs";

const ROOT =
    process.argv[2] ||
    resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");
const u = (p) => pathToFileURL(join(ROOT, p)).href;
const src = (p) => readFileSync(join(ROOT, p), "utf8");

const TM = await import(u("web/output/tab-master.js"));
const { T } = await import(u("web/shared/i18n.js"));
const driver = await import(u("web-preview/mock/state-driver.js"));

let fail = 0;
const log = (...a) => console.log(...a);
function check(cond, msg) {
    if (!cond) {
        fail++;
        console.error("  [FAIL]", msg);
    }
    return cond;
}
const eq = (a, b, msg) =>
    check(
        JSON.stringify(a) === JSON.stringify(b),
        `${msg}: 实得 ${JSON.stringify(a)},期望 ${JSON.stringify(b)}`,
    );

// =============================================================================
log("=== ① 可用性 reducer(契约 §1.25/§1.26 回执驱动)===");

{
    const {
        HISTORY_AVAIL_INIT: INIT,
        historyAfterCall,
        historyAfterSegments,
    } = TM;

    // 起手两向常亮:UndoManager 挂在处理器上(03 §5.3),重开编辑器时栈可能非空,
    // 首帧没有任何证据说它空 —— 置灰会挡住真实可用的动作。
    eq({ ...INIT }, { undo: true, redo: true }, "起手值 = 两向常亮");
    check(Object.isFrozen(INIT), "起手值冻结(共享常量不得被就地改写)");

    // ---- 回执:{ok:false} = 该向栈空 ⇒ 只灰该向 ----
    eq(
        historyAfterCall(INIT, "undo", false),
        { undo: false, redo: true },
        "undo 回 ok:false ⇒ 灰 undo,redo 不动",
    );
    eq(
        historyAfterCall(INIT, "redo", false),
        { undo: true, redo: false },
        "redo 回 ok:false ⇒ 灰 redo,undo 不动",
    );

    // ---- 回执:{ok:true} = 一条事务挪到反向栈 ⇒ 反向必有货 ----
    eq(
        historyAfterCall({ undo: true, redo: false }, "undo", true),
        { undo: true, redo: true },
        "undo 成功 ⇒ redo 置亮",
    );
    eq(
        historyAfterCall({ undo: false, redo: true }, "redo", true),
        { undo: true, redo: true },
        "redo 成功 ⇒ undo 置亮",
    );

    // 灰掉之后还能自愈:栈空 → 反向 redo 成功 → undo 回亮(不会永久灰死)
    const afterEmpty = historyAfterCall(INIT, "undo", false);
    eq(
        historyAfterCall(afterEmpty, "redo", true),
        { undo: true, redo: true },
        "灰掉的 undo 由一次成功的 redo 回亮(禁用态可自愈)",
    );

    // ---- 入参守卫 ----
    eq(
        historyAfterCall(null, "undo", false),
        { undo: false, redo: true },
        "prev 为空时回落起手值再算",
    );
    eq(
        { ...historyAfterCall(INIT, "analyze", false) },
        { undo: true, redo: true },
        "非 undo/redo 的调用名原样返回(不误伤)",
    );

    // ---- 段表事件:新事务入栈 ⇒ undo 亮、redo 灭(juce::UndoManager 语义)----
    for (const reason of ["edit", "trackManual", "copyVersion"]) {
        eq(
            historyAfterSegments({ undo: false, redo: true }, { reason }),
            { undo: true, redo: false },
            `§0.9 左列 reason:"${reason}" ⇒ undo 置亮、redo 清空`,
        );
    }
    // `analyze` 自 [J89](2026-08-28 批准)、`vad`/`segmentation` 自 [J95③a](2026-08-31 批准,
    // **仅其松手档触发的那一次重分段**)起进 §0.9 左列 —— 这三条是红旗的反向验证着力点:
    // 若 tab-master.js 的 UNDOABLE_REASONS 没同步加,reducer 会 return cur
    // 原样返回 {undo:false,...},这里立刻红。
    for (const reason of ["analyze", "vad", "segmentation"]) {
        eq(
            historyAfterSegments({ undo: false, redo: true }, { reason }),
            { undo: true, redo: true },
            `§0.9 左列 reason:"${reason}"([J89]/[J95③a]) ⇒ undo 置亮`,
        );
    }
    // ★ 但这三个都**不清 redo**:C++ 侧 `finishAnalysis` 对**段表没变**的那一轮有守卫
    //   (零产出,或松手补发重排跑出逐字节相同的结果)—— 不压事务、redo 栈还在,
    //   而段表事件里没有「压没压步」的证据。清了就是把一个**真实可用**的重做钮灰掉,
    //   且灰钮点不动、拿不到会救回它的 ok:true 回执 —— 不可自愈(本文件头注判定的「真错」)。
    //   反向验证:把 historyAfterSegments 里 ANALYSIS_REASONS 那一支删掉(落回
    //   {undo:true,redo:false})→ 这三条立刻红。
    for (const reason of ["analyze", "vad", "segmentation"]) {
        eq(
            historyAfterSegments({ undo: true, redo: true }, { reason }),
            { undo: true, redo: true },
            `reason:"${reason}" 不得清空 redo —— 恒等的那一轮不压步,证据不足时宁可留亮(可自愈)`,
        );
    }
    // undo/redo 自己的回推必须排除:否则一次 undo 会把刚长出来的 redo 当场灭掉
    for (const reason of ["undo", "redo"]) {
        eq(
            historyAfterSegments({ undo: true, redo: true }, { reason }),
            { undo: true, redo: true },
            `reason:"${reason}"(本操作自己的回推)不动两向`,
        );
    }
    // §0.9 右列 + 首帧:不入栈,不动
    // (`analyze` 已随 [J89]、`vad`/`segmentation` 已随 [J95③a] 改判上移到左列组)
    for (const reason of ["versionActive", "snapshot"]) {
        eq(
            historyAfterSegments({ undo: false, redo: false }, { reason }),
            { undo: false, redo: false },
            `§0.9 右列 reason:"${reason}" 不入栈 ⇒ 两向不动`,
        );
    }
    eq(
        historyAfterSegments({ undo: false, redo: false }, null),
        { undo: false, redo: false },
        "空载荷不动两向",
    );

    // §2.8 reason 十值全覆盖:每个 reason 都得被上面两支之一分类掉(枚举闭合,
    // 契约 §2.8 明令新增函数须同批扩枚举 —— 漏一个这里就红)。
    const TEN = [
        "analyze",
        "vad",
        "segmentation",
        "edit",
        "trackManual",
        "undo",
        "redo",
        "versionActive",
        "copyVersion",
        "snapshot",
    ];
    // 判据用「undo 有没有被置亮」——`analyze` 有意不清 redo(见上),用 redo 分类会漏掉它。
    const pushes = TEN.filter((reason) => {
        const next = historyAfterSegments(
            { undo: false, redo: true },
            {
                reason,
            },
        );
        return next.undo === true;
    });
    eq(
        pushes,
        [
            "analyze",
            "vad",
            "segmentation",
            "edit",
            "trackManual",
            "copyVersion",
        ],
        "十值里判为「新事务入栈」的恰是 §0.9 左列在段表面的那六个([J89] 含 analyze,[J95③a] 含 vad/segmentation)",
    );
    // 这六个里**分析那一族(analyze/vad/segmentation)不清 redo**:另外三类必然压一条事务,
    // 清 redo 是有证据的。
    const clearsRedo = pushes.filter(
        (reason) =>
            historyAfterSegments({ undo: true, redo: true }, { reason })
                .redo === false,
    );
    eq(
        clearsRedo,
        ["edit", "trackManual", "copyVersion"],
        "六个入栈 reason 里恰有三个清空 redo —— 分析那一族例外(恒等的那一轮可能根本没压步)",
    );
}

// =============================================================================
log("=== ①b [SL-536 / J140] 证据③:配置 / 参数 gesture 的回执置亮 undo ===");
{
    const { historyAfterUndoableWrite, withUndoEvidence, UNDOABLE_CALLS } = TM;
    // reducer:只置亮 undo、不碰 redo(回执里没有「压没压步」的证据,见其头注)。
    eq(
        historyAfterUndoableWrite({ undo: false, redo: true }),
        { undo: true, redo: true },
        "(u1)栈空后改一次配置 ⇒ undo 置亮、redo 原样",
    );
    eq(
        historyAfterUndoableWrite({ undo: false, redo: false }),
        { undo: true, redo: false },
        "(u2)redo 灰着的保持灰(不凭空点亮)",
    );
    eq(
        historyAfterUndoableWrite(null),
        { ...TM.HISTORY_AVAIL_INIT },
        "(u3)null ⇒ 起手值",
    );
    eq(
        [...UNDOABLE_CALLS].sort(),
        ["endParamGesture", "setChannelConfig"],
        "(u4)白名单 = 契约 §0.9 左列里不走段表事件的两类收尾名",
    );

    // 包装**真执行**:假桥记录调用,按名字给不同回执。
    const calls = [];
    const fake = {
        on() {
            return "on-ok";
        },
        async setChannelConfig(...a) {
            calls.push(["setChannelConfig", a]);
            return { ok: true };
        },
        async endParamGesture(id) {
            calls.push(["endParamGesture", [id]]);
            return id === "bad"
                ? { ok: false, reason: "badArg" }
                : { ok: true };
        },
        async setParam(...a) {
            calls.push(["setParam", a]);
            return { ok: true };
        },
        async beginParamGesture(id) {
            calls.push(["beginParamGesture", [id]]);
            return { ok: true };
        },
    };
    let evidence = 0;
    const w = withUndoEvidence(fake, () => {
        evidence++;
    });
    check(w.on() === "on-ok", "(u5)未包的成员经原型链原样可用(on)");
    const r1 = await w.setChannelConfig(3, { enabled: false });
    eq(r1, { ok: true }, "(u6)回执原样返回");
    eq(evidence, 1, "(u7)setChannelConfig ok ⇒ 喂一次证据");
    await w.beginParamGesture("width");
    await w.setParam("width", 90);
    eq(evidence, 1, "(u8)begin / setParam 不喂(一次 gesture 到 end 才压步)");
    await w.endParamGesture("width");
    eq(evidence, 2, "(u9)endParamGesture ok ⇒ 喂一次");
    await w.endParamGesture("bad");
    eq(evidence, 2, "(u10)回执不是 ok:true ⇒ 不喂");
    eq(
        calls.map((c) => c[0]),
        [
            "setChannelConfig",
            "beginParamGesture",
            "setParam",
            "endParamGesture",
            "endParamGesture",
        ],
        "(u11)每一发都真的落到了底层桥(包装不吞调用)",
    );
    check(withUndoEvidence(null, () => {}) === null, "(u12)桥缺席 ⇒ 原样返回");

    // 接线:两个 tab 拿到的是包过的桥(app.js 源码不变式;行为面在 smoke-undo-scope-page ⑨)。
    const appSrc = src("web/output/app.js");
    check(
        /const tabBridge = withUndoEvidence\(bridge,/.test(appSrc),
        "(u13)app.js 用 withUndoEvidence 包出 tabBridge",
    );
    check(
        (appSrc.match(/bridge: tabBridge,/g) || []).length === 2,
        "(u14)Tab1 与 Tab2 两处装配都传 tabBridge",
    );
}

// =============================================================================
log("=== ② mock 端到端:桥回执 → 置灰 ===");

{
    const s = driver.createPreviewSession({
        role: "output",
        params: "?fixture=fifteen-tracks",
    });
    const { createBridge, BRIDGE_FUNCTIONS } = await import(
        u("web/shared/bridge.js")
    );
    check(
        BRIDGE_FUNCTIONS.output.includes("undo") &&
            BRIDGE_FUNCTIONS.output.includes("redo"),
        "§1.25/§1.26 是**已冻结**的桥名(本卡零契约变更、零新增桥面)",
    );

    const bridge = createBridge({ role: "output", mockBackend: s.mock });
    await bridge.requestInitialState();

    for (const kind of ["undo", "redo"]) {
        const res = await bridge[kind]();
        check(
            res && typeof res.ok === "boolean",
            `${kind}() 回执形制 = {ok:bool}(契约 §1.25/§1.26 返回行)`,
        );
        // mock 的撤销栈恒空(juce-bridge-mock.js「brief:栈空即可」)⇒ 预览页点一下
        // 就该看见该向灰掉 —— 截图里的禁用态正是这条路径。
        eq(res, { ok: false }, `mock ${kind}() = {ok:false}(栈空)`);
        const next = TM.historyAfterCall(TM.HISTORY_AVAIL_INIT, kind, res.ok);
        check(next[kind] === false, `${kind} 拿到 ok:false 后当场置灰`);
    }
}

// =============================================================================
log("=== ②b [rc-misc g] setPanCurve / setVersionName 的回执点亮撤销钮 ===");

{
    const { historyAfterPanCurve, historyAfterRename } = TM;
    const grey = { undo: false, redo: true }; // 刚把撤销栈撤空的那一态

    // setPanCurve:C++ 每次受理都压一条事务 ⇒ ok:true 即入栈(undo 亮、redo 被清)。
    eq(
        historyAfterPanCurve(grey, { ok: true }),
        { undo: true, redo: false },
        "setPanCurve 回执 ok:true ⇒ undo 亮、redo 灰",
    );
    eq(
        historyAfterPanCurve(grey, { ok: false, reason: "badArg" }),
        grey,
        "setPanCurve 被拒(badArg)⇒ 两向不动",
    );
    eq(historyAfterPanCurve(grey, { observer: true }), grey, "observer ⇒ 不动");
    eq(historyAfterPanCurve(grey, null), grey, "桥没接上(null)⇒ 不动");

    // setVersionName:C++ 名字没变不压事务,但它比的是自己的权威名,web 的旧名会晚一拍
    // (#315 第 1 轮【重要】1)⇒ web 判断不了压没压步:只置亮 undo、**不碰 redo**。
    eq(
        historyAfterRename(grey, { ok: true, name: "Lead" }),
        { undo: true, redo: true },
        "改名被受理 ⇒ undo 亮,redo 原样(不做不可自愈的置灰)",
    );
    eq(
        historyAfterRename(
            { undo: false, redo: false },
            { ok: true, name: "V1" },
        ),
        { undo: true, redo: false },
        "redo 本来就灰的也不会被点亮(只动 undo 这一向)",
    );
    eq(historyAfterRename(grey, null), grey, "桥没接上 ⇒ 不动");
    eq(historyAfterRename(grey, { ok: false }), grey, "回执不带落盘名 ⇒ 不动");

    // mock 端到端:两个桥函数的回执真长这样(回执形状改了,上面的判据就接不上)。
    const s = driver.createPreviewSession({
        role: "output",
        params: "?fixture=fifteen-tracks",
    });
    const { createBridge } = await import(u("web/shared/bridge.js"));
    const bridge = createBridge({ role: "output", mockBackend: s.mock });
    await bridge.requestInitialState();
    const pc = await bridge.setPanCurve([]);
    eq(
        historyAfterPanCurve(grey, pc),
        { undo: true, redo: false },
        `mock setPanCurve 回执 ${JSON.stringify(pc)} 能点亮`,
    );
    const rn = await bridge.setVersionName(1, "Lead");
    eq(
        historyAfterRename(grey, rn),
        { undo: true, redo: true },
        `mock setVersionName 回执 ${JSON.stringify(rn)} 能点亮 undo`,
    );

    // 接线:两个调用点真的把回执喂给了判据(纯函数对、没人调也白搭)。
    const appJs = src("web/output/app.js");
    const ce = src("web/output/canvas/curve-editor.js");
    check(
        /onPanCurveCommitted: \(res\) => \{\s*store\.session\.history = historyAfterPanCurve\(\s*store\.session\.history,\s*res,\s*\);/.test(
            appJs,
        ),
        "app.js:曲线编辑器的 onPanCurveCommitted 走 historyAfterPanCurve",
    );
    check(
        /const res = await bridge\.setPanCurve\(next, srcVersion\);\s*(?:\/\/[^\n]*\n\s*)*onPanCurveCommitted\(res\);/.test(
            ce,
        ),
        "curve-editor.js:setPanCurve 回执交给 onPanCurveCommitted",
    );
    check(
        /call\("setVersionName", v, raw\)\.then\(\(res\) => \{\s*(?:\/\/[^\n]*\n\s*)*store\.session\.history = historyAfterRename\(\s*store\.session\.history,\s*res,?\s*\);/.test(
            appJs,
        ),
        "app.js:改名回执走 historyAfterRename",
    );
}

// =============================================================================
log("=== ③ 源码不变式(DOM 侧退化都是一行改动,用文本不变式钉住)===");

{
    const html = src("web/output/index.html");
    const appJs = src("web/output/app.js");
    const inputHtml = src("web/input/index.html");

    // ---- 两钮存在 ----
    check(
        /data-gb="header-undo"/.test(html) &&
            /data-gb="header-redo"/.test(html),
        "index.html 有 header-undo / header-redo 两钮",
    );
    check(
        /data-gb="header-undo"[\s\S]{0,200}data-t="header\.undo"/.test(html),
        "撤销钮走词条 header.undo(不硬写自由文案)",
    );
    check(
        /data-gb="header-redo"[\s\S]{0,200}data-t="header\.redo"/.test(html),
        "重做钮走词条 header.redo",
    );
    check(
        /class="sc-btn hdr-history__btn"/.test(html),
        "样式走既有 sc-btn 族(不另造按钮外观)",
    );

    // ---- 落位:header 内,且在 spacer 之前(不挤右簇的 Version 区)----
    const headOpen = html.indexOf('<header id="header"');
    const headClose = html.indexOf("</header>");
    const undoAt = html.indexOf('data-gb="header-undo"');
    const spacerAt = html.indexOf('class="header__spacer"');
    const versionAt = html.indexOf('class="header__version"');
    check(
        headOpen > 0 && undoAt > headOpen && undoAt < headClose,
        "两钮在 <header> 之内(常驻,不随 tab 走)",
    );
    check(
        undoAt < spacerAt && spacerAt < versionAt,
        "两钮排在 header__spacer 之前 ⇒ 归左簇,不与 Version/复制/连接 pill/语言胶囊抢右簇宽度",
    );

    // ---- 禁用态:data-disabled + aria-disabled 双写 ----
    check(
        /data-gb="header-undo"[\s\S]{0,300}data-disabled="0"[\s\S]{0,80}aria-disabled="false"/.test(
            html,
        ),
        "两钮初始 data-disabled/aria-disabled 双写(渲染前的静态默认)",
    );
    check(
        /btn\.setAttribute\("data-disabled"[\s\S]{0,160}btn\.setAttribute\("aria-disabled"/.test(
            appJs,
        ),
        "renderHeader 逐帧双写 data-disabled + aria-disabled",
    );
    check(
        /const on = hist\[kind\] && !roNow;/.test(appJs),
        "可用 = 回执驱动的本地位 ∧ 非只读观察态(只读态全 UI 写控件 disabled)",
    );
    check(
        /getAttribute\("data-disabled"\) === "1"\) return;/.test(appJs),
        "置灰期的点击在 JS 侧拦截(sc-btn 的置灰只有 opacity/cursor,不吃事件)",
    );

    // ---- 接线:两条入口打同一个 runHistory,且它调的就是桥上那两个名字 ----
    check(
        /async function runHistory\(kind\) \{[\s\S]{0,600}await call\(kind\)/.test(
            appJs,
        ),
        "runHistory(kind) 直调桥函数 call(kind)(kind ∈ undo/redo)",
    );
    // 只读观察态:点击那条已被 data-disabled 拦住,键盘那条根本不看按钮属性 ——
    // 判据必须落在两个入口共用的 runHistory 里,否则 Ctrl+Z 能干成鼠标干不成的写操作。
    check(
        // [SL-450] 这里原先是 `…return;[\s\S]{0,40}?const res = await call(…)`。
        // 那个 40 字符的窗口只是「紧挨着」的近似写法,而本条要钉的其实是**顺序**
        // (只读闸排在写调用之前)。SL-450 在两者之间插了 abortEdit() 与它的注释,
        // 窗口当场撑爆、一条与本卡无关的判据变红。改成按下标比顺序 —— 与本文件
        // 下面 `historyAfterSegments` vs `segmentsEventApplies` 那格同一口径,
        // 中间再插什么都不会误伤,而顺序反了照样红。
        (() => {
            const h = appJs.slice(appJs.indexOf("async function runHistory("));
            const iRo = h.indexOf("if (isReadOnly(store)) return;");
            const iCall = h.indexOf("const res = await call(kind);");
            return iRo >= 0 && iCall >= 0 && iRo < iCall;
        })(),
        "只读观察态在 runHistory 开头直接返回 —— 键盘路径(Ctrl+Z)同样不发写调用",
    );
    check(
        /addEventListener\("click", \(\) => \{[\s\S]{0,300}runHistory\(kind\)/.test(
            appJs,
        ),
        "两钮 click → runHistory(显式入口接线)",
    );
    check(
        /historyAfterCall\(\s*store\.session\.history,\s*kind,\s*res\.ok,?\s*\)/.test(
            appJs,
        ),
        "回执喂进 reducer(禁用态的唯一数据源)",
    );
    check(
        /historyAfterSegments\(\s*store\.session\.history,\s*seg,?\s*\)/.test(
            appJs,
        ),
        "scvb.segments 喂进 reducer(新事务入栈的第二手证据)",
    );
    // ---- 顺序:入栈证据必须排在版本闸**之前** ----
    // 撤销栈挂在处理器上、整个工程一条(03 §5.3),不分版本;而 copyVersion 的段表
    // 事件带的是**目标**版本号,与 version_active 必然不等 —— 证据若排在闸后,
    // 「复制到非激活版本」这类真实可撤销的操作就永远看不见,undo 钮误灰。
    {
        const h = appJs.slice(appJs.indexOf('bridge.on("scvb.segments"'));
        const iHist = h.indexOf("historyAfterSegments(");
        const iGate = h.indexOf("segmentsEventApplies(");
        check(
            iHist >= 0 && iGate >= 0 && iHist < iGate,
            "scvb.segments:入栈证据(historyAfterSegments)排在版本闸(segmentsEventApplies)之前" +
                `,实得 hist@${iHist} / gate@${iGate}`,
        );
    }

    // ---- 键盘行为不动(本卡只加显式入口)----
    check(
        /e\.preventDefault\(\); \/\/ 防止冒泡到宿主撤销栈/.test(appJs),
        "Ctrl+Z 仍 preventDefault(契约 §1.25 语义行:不触碰宿主撤销栈)",
    );
    check(
        /runHistory\(e\.shiftKey \? "redo" : "undo"\)/.test(appJs),
        "Ctrl+Z / Ctrl+Shift+Z 仍映射 undo/redo,只是改走同一个 runHistory",
    );
    check(
        !/call\("undo"\)|call\("redo"\)/.test(appJs),
        "撤销/重做只剩 runHistory 一个出口(不留第二条不更新按钮态的旁路)",
    );

    // ---- Input 页不加 ----
    check(
        !/header-undo|header-redo/.test(inputHtml),
        "Input 页零改动(撤销栈是 Output 侧的,§1.25/§1.26 只在 Output 桥面)",
    );

    // ---- [SL-450] 撤销的**作用面**:豁免收窄 + 中止在飞编辑 ------------------
    // 行为面归 smoke-undo-scope-page.mjs(要真 DOM / 真焦点 / 真 pointer capture);
    // 这里只钉「接线还在、旧形态没回来」这两件文本上看得出来的事。
    // ⚠ **先剥注释再查**:下面几条查的是「旧判据 / 被收回的选择器的**字面形态**还在
    // 不在」,而注释里往往正**逐字引用**它们来解释为什么换掉 —— 不剥注释的话,判据会被
    // 自己要治的那句说明文字点亮,永远红,于是它唯一的下场是被删掉。
    // [SL-450 复审轮 3] 原先只对 `appJs` 剥了,**context-menu.js 这一侧没跟进** ——
    // 同一个概念落在两处、只改了一处(本卡今天第三次撞这个形状)。两侧现已同口径。
    const stripComments = (s) =>
        s.replace(/\/\*[\s\S]*?\*\//g, "").replace(/(^|[^:])\/\/.*$/gm, "$1");
    const cmJs = stripComments(src("web/shared/context-menu.js"));
    const appCode = stripComments(appJs);
    // 再压平空白:prettier 按行宽决定哪一句断行,把换行写进模式 = 把判据钉在**排版**上
    // (行宽一变就红,而代码一个字都没改 —— 本卡里 render() 那道版本闸就这么红过一次)。
    // 下面凡是跨行的形态一律查这一份。
    const appFlat = appCode.replace(/\s+/g, " ");

    // 第一条模式故意是**旧判据本身的字面形态** —— 它可能被别处逐字抄过去。
    check(
        !/a\.tagName === "INPUT"/.test(appCode),
        'Ctrl+Z 闸不再用 `a.tagName === "INPUT"`(那把 range/checkbox 一起豁免了)',
    );
    check(
        /const a = document\.activeElement; if \(isEditableTextTarget\(a\)\) return;/.test(
            appFlat,
        ),
        "Ctrl+Z 闸改走 isEditableTextTarget(document.activeElement)",
    );
    check(
        /isEditableTextTarget,? \} from "\.\.\/shared\/context-menu\.js";/.test(
            appFlat,
        ),
        "isEditableTextTarget 从 shared/context-menu.js 引(不另造第二份判定)",
    );
    // 文本族必须只有一个真源:右键那份由它**派生**,不是各写一遍。
    check(
        /export const EDITABLE_SELECTOR = EDITABLE_TEXT_SELECTOR \+ ", select";/.test(
            cmJs,
        ),
        "EDITABLE_SELECTOR 由 EDITABLE_TEXT_SELECTOR 派生(文本族单一真源)",
    );
    for (const t of ['input\\[type="range"\\]', 'input\\[type="checkbox"\\]']) {
        check(
            !new RegExp(t).test(cmJs),
            `白名单里没有 ${t.replace(/\\/g, "")}(收回的那两类不许悄悄回来)`,
        );
    }
    // 三条回归格:收窄很容易把豁免的**立意**一起收掉。
    for (const t of [
        'input\\[type="text"\\]',
        'input\\[type="number"\\]',
        '"input:not\\(\\[type\\]\\)"',
    ]) {
        check(
            new RegExp(t).test(cmJs),
            `文本族仍含 ${t.replace(/\\/g, "")}(豁免的立意本身,别连它一起收掉)`,
        );
    }
    // 泳道收焦点那个消费点仍用**含 select** 的那一份 —— 拆分不许顺手改到它。
    check(
        /import \{ isEditableTarget \} from "\.\.\/shared\/context-menu\.js";/.test(
            src("web/output/tab-wave.js"),
        ),
        "tab-wave 仍引 isEditableTarget(含 select 的那一份;两处用途正当不同)",
    );

    // 收掉在飞编辑:接线 + 四件事都在。
    // 「之前」按**下标**比,不按「紧挨着」比:中间将来再插什么都不会误伤,顺序反了照样红
    // (与上面只读闸那一格同一口径 —— 那一格正是被本卡插进去的一行撑爆过)。
    // [SL-460] 接线点从 `curveEditor.abortEdit();` 换成 `await settlePendingEdits();`
    // (防抖在飞 = 冲刷、拖动中 = 中止;行为面在 smoke-web-sync-page.mjs)。
    check(
        (() => {
            const h = appJs.slice(appJs.indexOf("async function runHistory("));
            const iAbort = h.indexOf("await settlePendingEdits();");
            const iCall = h.indexOf("const res = await call(kind);");
            return iAbort >= 0 && iCall >= 0 && iAbort < iCall;
        })(),
        "runHistory 在 await call(kind) **之前**收掉在飞的本地编辑(settlePendingEdits)",
    );
    // settlePendingEdits 三个模块都接上了(少一个,那一页的防抖 / 拖动就漏在撤销与切版本之外)。
    {
        const i0 = appJs.indexOf("function settlePendingEdits()");
        const body = appJs.slice(i0, appJs.indexOf("\n}", i0));
        for (const m of ["curveEditor", "tabTracks", "tabWave"]) {
            check(
                i0 >= 0 && body.includes(m + ".flushPending()"),
                `settlePendingEdits 接上了 ${m}.flushPending()`,
            );
        }
    }
    {
        // ⚠ [复审轮 4] `ce` 一律**先剥注释**:`curve-editor.js` 的注释里正逐字写着
        // `local.pendingVersion = 0`(轮 3 那段解释「为什么不能在 onPointerUp 清」),
        // 不剥的话下面那条写者计数会被**它要检查的东西的说明文字**凑数。
        // 同一形态本卡已撞过两次(app.js 的旧 tagName 形态、context-menu.js 的选择器字面量)。
        const ce = stripComments(src("web/output/canvas/curve-editor.js"));
        const body = ce.slice(
            ce.indexOf("function abortEdit()"),
            ce.indexOf("function onPointerDown("),
        );
        check(body.length > 100, "定位到 abortEdit() 函数体");
        for (const [re, why] of [
            [
                /clearTimeout\(local\.commitTimer\)/,
                // [复审轮 5 订正] 此前写作「Q 滑杆/**键盘微调**」——错的:键盘微调走
                // 同步路径,不写 dragPoints、不挂防抖。挂防抖的两处是 Q 滑杆与**滚轮**。
                "掐掉 Q 滑杆 / **滚轮** 的 140ms 防抖提交(定时器拿的是闭包里的 next,不读 dragPoints)",
            ],
            [/releasePointerCapture\(/, "放掉指针捕获"],
            [
                /local\.dragging = false;/,
                "落 dragging=false(松手那条早退就靠它)",
            ],
            [/local\.dragPoints = null;/, "丢弃本地预览抄本"],
        ]) {
            check(re.test(body), `abortEdit() 里仍有:${why}`);
        }
        // ⚠ 先把空白压平再查:prettier 会按行宽决定这一句断不断行(它当前就断在
        // `activeVersion())` 之后),把换行写进模式等于把判据钉在**排版**上 ——
        // 下一次行宽一变它就红,而代码一个字都没改。
        const ceFlat = ce.replace(/\s+/g, " ");
        check(
            /if \(hasPendingEdit\(\) && local\.pendingVersion !== activeVersion\(\)\) abortEdit\(\);/.test(
                ceFlat,
            ),
            "render() 有版本闸,且条件是 hasPendingEdit()(不是只看 dragging —— 那漏掉两条防抖路径)",
        );
        // [SL-450 复审轮 1] 本地那一路在**源头**关死:switchVersion 发出切换**之前**中止。
        // 按下标比顺序,不比「紧挨着」——中间将来插注释/日志都不该误伤。
        {
            const app = appJs.slice(
                appJs.indexOf("async function switchVersion("),
            );
            const iAbort = app.indexOf("await settlePendingEdits();");
            const iCall = app.indexOf('await call("setVersionActive", v)');
            check(
                iAbort >= 0 && iCall >= 0 && iAbort < iCall,
                'switchVersion 在 call("setVersionActive") **之前**收掉在飞编辑(本地那一路关在源头;[SL-460] 防抖冲刷到旧版本)',
            );
        }
        // 三类写者都要在推出抄本那一刻记 pendingVersion —— 少一处,render 的闸就认不出它。
        //
        // ⚠ [复审轮 4【重要】] 这里原先数的是**所有** `local.pendingVersion = ` 赋值、判
        // `>= 3` —— 那是**恒真的死判据**:轮 3 把清零从 1 处扩到 5 处之后,文件里共 8 处
        // 赋值(3 写者 + 5 清零),**把三个写者全删光仍剩 5 处 ≥ 3**。标签写着「三类写者
        // 都写了」,判定面却是「赋值总数」—— 标签与判据脱钩,而它永远红不了。
        // 这一格是轮 3 那个修法(清零挪到五处)的副作用:分母被撑爆了。
        //
        // 改成**只数写入、不数清零**,并用 `=== 3` 而不是 `>= 3`:多出第四个写者同样该有
        // 人问一句「它记 pendingVersion 了吗、谁钉着它」——否则它会像轮 2 那条滚轮死行一样
        // 从落地起没人看管。
        //
        // ⚠ 今天没有因此假绿:那三条写者各自被**行为面**钉着 ——
        // 拖动 `(e2)`、滚轮对照臂 `(g6c)`、Q 滑杆对照臂 `(f1)`;本格是文本侧的第二道。
        {
            const writers = (
                ceFlat.match(
                    /local\.pendingVersion = (?:activeVersion\(\)|srcVersion)/g,
                ) || []
            ).length;
            // [SL-460] 滚轮 / Q 滑杆两处合进 `armCommit()` ⇒ 写入点 = 拖动 1 + armCommit 1,
            // 两类防抖写者改由「`armCommit(` 调用点恰 2 处」钉住(少一处 = 那一类没记版本)。
            check(
                writers === 2,
                `拖动 + armCommit 两个写入点都写了 pendingVersion(只数写入、不数清零;实得 ${writers} 处)`,
            );
            const arms = (
                ceFlat.match(/armCommit\(next, activeVersion\(\)\)/g) || []
            ).length;
            check(
                arms === 2,
                `滚轮 / Q 滑杆两类防抖写者都经 armCommit 挂提交(实得 ${arms} 处)`,
            );
        }
    }
}

// =============================================================================
log("=== ④ 词条(header.* 五条 × 三语)===");

{
    const KEYS = [
        "header.history",
        "header.undo",
        "header.redo",
        "header.undoEmpty",
        "header.redoEmpty",
    ];
    for (const k of KEYS) {
        for (const lang of ["zh", "en", "fr"]) {
            const v = T[lang][k];
            check(
                typeof v === "string" && v.trim().length > 0,
                `词条 ${lang}.${k} 存在且非空`,
            );
        }
        check(
            T.zh[k] !== T.en[k] || T.zh[k] !== T.fr[k],
            `词条 ${k} 三语不是同一串(说明确实译过)`,
        );
        check(!/\{/.test(String(T.zh[k])), `词条 ${k} 无占位符(纯静态标签)`);
    }
    const BANNED = ["写入完成", "推子后", "post-fader", "六条"];
    for (const k of KEYS) {
        for (const lang of ["zh", "en", "fr"]) {
            for (const banned of BANNED) {
                check(
                    !String(T[lang][k]).includes(banned),
                    `词条 ${lang}.${k} 命中 05 §5 禁词「${banned}」`,
                );
            }
        }
    }
}

// =============================================================================
log(fail === 0 ? "\n=== 结果:全部通过 ===" : `\n=== 结果:${fail} 项失败 ===`);
process.exit(fail === 0 ? 0 : 1);
