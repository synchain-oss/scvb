// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB web-preview —— Tab1 交互接线冒烟(node,无 DOM;T31 Wave 2)
// =============================================================================
// 为什么是「纯逻辑断言」而不是驱动真 DOM:仓内无 jsdom/linkedom 依赖(零 node_modules),
// 而 T31 Wave 2 的可回归面恰好都能提成纯函数 —— web/output/tab-master.js 顶部那一段
// (§一「纯函数」)就是为此切出来的:模块顶层零 document 触碰,node 可直接 import。
// DOM 侧(属性写入、指针拖动、确认条展开)归浏览器手测,由统筹在 8823 端口逐屏走。
//
// 跑什么:
//   ① 契约映射的纯函数:§2.1 深合并、§1.2/§2.6 采集四态、03 §2.2 输出三态(含 §1.34 守卫)、
//      §1.8 三档与 manual 校验、§1.12-§1.14 参数域、§1.20 斜坡、§2.3 N/15、§2.4 位图、
//      §2.1 pan_curve 折线、§1.5/§1.6 scope 形状;
//   ② **Wave 1 静态填数已被事件驱动取代且数字不变**:同一份 FIFTEEN_TRACKS 下,
//      新的 segmentTotals/coveragePercent/analyzedRegions 与 Wave 1 的 WAVE1_NUMBERS 口径同值;
//   ③ mock 端到端:requestInitialState → 深合并 store → 三件套/组/版本/Range 的上行调用
//      与拒绝态(observer / noLoop / printing / badArg)按契约返回;
//   ④ 词条:T31 Wave 2 新增 key 三语齐、占位符三语一致、05 §5 禁词零命中、
//      guide.rule1..9 缺失判定(引导页占位注记的触发条件)。
//
// 用法:node web-preview/tests/smoke-tab1-interactions.mjs [仓库根绝对路径]
// 退出码:0 = 全绿;1 = 有断言失败(逐条打印 [FAIL])。
// =============================================================================

import { pathToFileURL, fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import { readFileSync } from "node:fs";
// [SL-381] 写完等那一帧 —— mock 的状态回声默认异步(CLAUDE.md §10),不写死 sleep。
import { awaitState } from "./lib/await-state.mjs";

const ROOT =
    process.argv[2] ||
    resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");
const u = (p) => pathToFileURL(join(ROOT, p)).href;

const TM = await import(u("web/output/tab-master.js"));
const { createBridge } = await import(u("web/shared/bridge.js"));
const { T } = await import(u("web/shared/i18n.js"));
const { FIFTEEN_TRACKS } = await import(u("web/shared/mock-data.js"));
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
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
// [SL-357] 状态回声默认异步(与真桥同形:写回执先到、`scvb.state` 后到一拍)。
// 本文件原有 8 处 `await sleep(60)` 是**写死的等待**,新延迟(250ms)下一律不够。
// 不把 60 改成 300 —— 那只是把判据钉在 mock 当前的常数上,常数一改或机器一慢就偶发红。
// 改成**轮询到条件成立**,并给明确上界;超时的报错里带最后读到的值,便于定位。
const until = async (ok, label, timeoutMs = 3000) => {
    const t0 = Date.now();
    for (;;) {
        if (ok()) return;
        if (Date.now() - t0 > timeoutMs)
            throw new Error(`[until] 等 ${label} 超时(${timeoutMs}ms)`);
        await sleep(25);
    }
};

// =============================================================================
log("=== ① 契约映射的纯函数 ===");

// §2.1 字段纪律:full:false = 增量,只含变化子树,UI 做深合并;数组是叶子(整体替换)
{
    const base = {
        group_id: 1,
        global: {
            capture_enabled: false,
            range: { mode: "follow", start_s: 0 },
        },
        channels: [{ enabled: true }, { enabled: true }],
    };
    const merged = TM.deepMerge(base, {
        global: { capture_enabled: true },
        channels: [{ enabled: false }],
    });
    check(merged.group_id === 1, "深合并:未提及的顶层字段保留");
    check(merged.global.capture_enabled === true, "深合并:子树字段被覆盖");
    eq(
        merged.global.range,
        { mode: "follow", start_s: 0 },
        "深合并:同级兄弟保留",
    );
    check(merged.channels.length === 1, "深合并:数组整体替换(不逐元素合并)");
    check(base.global.capture_enabled === false, "深合并:不改写入参");
}

// §1.2 语义行 + §2.6:采集四态
{
    const on = { global: { capture_enabled: true } };
    const off = { global: { capture_enabled: false } };
    eq(TM.captureVisual(off, null), "off", "采集四态 OFF");
    eq(
        TM.captureVisual(on, null),
        "armed",
        "采集四态 已布防·等待播放(无 playhead)",
    );
    eq(
        TM.captureVisual(on, { isPlaying: false, inRange: true }),
        "armed",
        "采集四态 已布防(停止)",
    );
    eq(
        TM.captureVisual(on, { isPlaying: true, inRange: true }),
        "capturing",
        "采集四态 采集中",
    );
    eq(
        TM.captureVisual(on, { isPlaying: true, inRange: false }),
        "outside",
        "采集四态 已离开采集范围",
    );
}

// 03 §2.2 三态 + §1.3/§1.34:守卫未确认时行为止于 ARMED
{
    const playing = { isPlaying: true, inRange: true };
    eq(
        TM.outputPhase({ global: { output_enabled: false } }, playing),
        "follow",
        "输出三态 FOLLOW",
    );
    eq(
        TM.outputPhase(
            { global: { output_enabled: true } },
            { isPlaying: false },
        ),
        "armed",
        "输出三态 ARMED(停止)",
    );
    eq(
        TM.outputPhase({ global: { output_enabled: true } }, playing),
        "print",
        "输出三态 PRINT",
    );
    eq(
        TM.outputPhase(
            {
                global: { output_enabled: true },
                print_guard: { pending: true },
            },
            playing,
        ),
        "armed",
        "加载守卫未确认 ⇒ 止于 ARMED(契约 §1.3/§1.34)",
    );
    // [J166] 首次开输出的守卫走同一条判据:页脚「写入自动化 V1 · …」(footerPrintKey 看 phase)
    // 在点「知道了,开始」之前不出现。
    eq(
        TM.outputPhase(
            {
                global: { output_enabled: true },
                print_guard: { pending: true, reason: "firstEnable" },
            },
            playing,
        ),
        "armed",
        "[J166] 首次开输出守卫未确认 ⇒ 同样止于 ARMED(页脚不显示在写)",
    );
}

// [J166] 守卫两种来由各归哪个界面(契约 §2.1 print_guard.reason):firstEnable → write 确认条,
// 其余(restore / 缺席 / 不认识的值)→ 横幅⑦。两个谓词互斥,且 pending=false 时都不成立 ——
// mock 增量帧的深合并会留着上一次的 reason,不能只看 reason。
{
    const st = (pg) => ({ global: { output_enabled: true }, print_guard: pg });
    const both = (pg) => [
        TM.firstEnableGuardPending(st(pg)),
        TM.restoreGuardPending(st(pg)),
    ];
    eq(
        both({ pending: true, reason: "firstEnable" }),
        [true, false],
        "[J166] firstEnable ⇒ 确认条,不亮横幅⑦",
    );
    eq(
        both({ pending: true, reason: "restore" }),
        [false, true],
        "[J166] restore ⇒ 横幅⑦",
    );
    eq(
        both({ pending: true }),
        [false, true],
        "[J166] 缺 reason(老快照)⇒ 按加载守卫处理",
    );
    eq(
        both({ pending: true, reason: "somethingNew" }),
        [false, true],
        "[J166] 不认识的 reason ⇒ 按加载守卫处理(§0.1 容忍纪律)",
    );
    // 两个谓词各自的 pending 前提各由一格钉住:删掉 firstEnable 那边的 `g.pending` ⇒ 第一格红;
    // 删掉 restore 那边的 ⇒ 后两格红(残值是 restore 或缺席时横幅⑦会在守卫已解除后照亮)。
    eq(
        both({ pending: false, reason: "firstEnable" }),
        [false, false],
        "[J166] 不待确认时 reason 是残值,两者都不成立",
    );
    eq(
        both({ pending: false, reason: "restore" }),
        [false, false],
        "[J166] 不待确认、残值 restore ⇒ 横幅⑦不亮",
    );
    eq(
        both({ pending: false }),
        [false, false],
        "[J166] 不待确认、无 reason ⇒ 横幅⑦不亮",
    );
    eq(
        [TM.firstEnableGuardPending({}), TM.restoreGuardPending({})],
        [false, false],
        "[J166] 无 print_guard ⇒ 两者都不成立",
    );
}

// §1.12-§1.14 参数域 + 设计稿读数
{
    eq(TM.widthAngleDeg(100), 60, "Width 默认 100% ⇒ ±60°(设计稿静态值)");
    eq(
        TM.widthAngleDeg(150),
        90,
        "Width 满档 150% ⇒ ±90°(与 widthAngleHint 自洽)",
    );
    eq(TM.widthAngleDeg(0), 0, "Width 0% ⇒ ±0°");
    check(
        Math.abs(TM.sliderPct(100, 0, 150) - 66.666) < 0.01,
        "Width 100 的 --v ≈ 66.7%(Wave 1 静态行内值)",
    );
    eq(TM.msFill(0), { left: 50, width: 0, knob: 50 }, "MS 0 ⇒ 中点零宽填充");
    eq(TM.msFill(100), { left: 50, width: 50, knob: 100 }, "MS +100 ⇒ 右满");
    eq(TM.msFill(-100), { left: 0, width: 50, knob: 0 }, "MS −100 ⇒ 左满");
    eq(TM.msReading(0), "0", "MS 读数 0 不带号");
    eq(TM.msReading(-35), "−35", "MS 读数负值带 U+2212");
    eq(TM.PARAM_DEFAULTS.width, 100, "双击回默认:width=100(契约 §1.12 全集行)");
    eq(TM.PARAM_DEFAULTS.ms_balance, 0, "双击回默认:ms_balance=0");
    eq(TM.PARAM_DEFAULTS.lead_select, 0, "双击回默认:lead_select=0");
    eq(TM.PARAM_RANGES.lead_select.max, 15, "lead_select 上限 = 15(契约 §0.2)");
}

// §1.20 斜坡:ms=80 必须复现设计稿的静态几何(112 / 146)
{
    const g80 = TM.rampGeometry(80);
    eq([g80.x0, g80.x1], [112, 146], "斜坡 ms=80 复现设计稿静态拐点");
    eq(g80.d, "M0 16 L112 16 L146 5 L300 5", "斜坡 ms=80 复现设计稿 path");
    const g20 = TM.rampGeometry(20);
    const g300 = TM.rampGeometry(300);
    check(g20.x1 - g20.x0 < g80.x1 - g80.x0, "斜坡:20ms 比 80ms 更陡");
    check(g300.x1 - g300.x0 > g80.x1 - g80.x0, "斜坡:300ms 比 80ms 更缓");
    check(g300.x0 >= 0 && g300.x1 <= 300, "斜坡:上限档仍在 viewBox 内");
    eq(TM.rampGeometry(1e9).x1, g300.x1, "斜坡:越界夹取到 300ms(契约 §1.20)");
}

// §2.3 / §2.4:N/15 与组位图
{
    const conn = {
        channels: [
            { slotState: 2, heartbeatFresh: true },
            { slotState: 2, heartbeatFresh: false }, // 心跳陈旧不计
            { slotState: 1, heartbeatFresh: true }, // 仅「已声明」不计
            { slotState: 0, heartbeatFresh: false },
        ],
    };
    eq(
        TM.connectedCount(conn),
        1,
        "N/15 只数 slotState=2 ∧ heartbeatFresh(J01)",
    );
    eq(TM.connectedCount(null), 0, "conn 缺失 ⇒ 0/15,零报错");
    eq(
        TM.misalignedTracks({ channels: [{ misalignCount: 3 }, {}] }),
        1,
        "失准轨计数",
    );
    eq(TM.groupOnline(0b00010011, 1), 1, "groups 位图 bit0 = 组 A");
    eq(TM.groupOnline(0b00010011, 2), 1, "groups 位图 bit1 = 组 B");
    eq(TM.groupOnline(0b00010011, 3), 0, "groups 位图 bit2 = 组 C(灭)");
    eq(TM.groupOnline(0b00010011, 5), 1, "groups 位图 bit4 = 组 E");
    eq(TM.groupOnline(0, 1), 0, "事件缺失(位图 0)⇒ 绿点全灭,零报错");
}

// §1.5/§1.6:scope 形状 + §0.2 tracksMask
{
    const channels = [
        { enabled: true },
        { enabled: false },
        { enabled: true },
    ].concat(Array.from({ length: 12 }, () => ({ enabled: false })));
    eq(TM.tracksMaskOf(channels), 0b101, "tracksMask bit0=ch1 … bit14=ch15");
    check(
        (TM.tracksMaskOf(
            Array.from({ length: 15 }, () => ({ enabled: true })),
        ) &
            0x8000) ===
            0,
        "tracksMask bit15 保留为 0",
    );
    eq(
        TM.analyzeScope({ global: { range: { mode: "follow" } }, channels }),
        "all",
        'follow 档无界 ⇒ scope = "all"(§5.3 无哨兵约定)',
    );
    eq(
        TM.analyzeScope({
            global: { range: { mode: "manual", start_s: 12, end_s: 96 } },
            channels,
        }),
        { tracksMask: 0b101, startS: 12, endS: 96 },
        "manual 档 ⇒ scope 对象带起止",
    );
}

// §1.8 manual 起止校验(mm:ss.mmm ↔ 秒;桥面单位只有秒)
{
    eq(TM.secondsToTimecode(72.4), "01:12.400", "秒 → mm:ss.mmm");
    eq(
        TM.secondsToTimecode(72.9996),
        "01:13.000",
        "毫秒四舍五入进位不产生四位 ms(踩坑口径锁死)",
    );
    eq(TM.secondsToTimecode(59.9996), "01:00.000", "毫秒进位链到分钟");
    eq(TM.timecodeToSeconds("01:12.400"), 72.4, "mm:ss.mmm → 秒");
    eq(TM.timecodeToSeconds("42"), 42, "裸秒数也收");
    eq(TM.timecodeToSeconds(""), null, "空串非法");
    eq(TM.timecodeToSeconds("abc"), null, "乱码非法");
    eq(TM.timecodeToSeconds("01:99.000"), null, "秒位 >59 非法");
    eq(
        TM.RANGE_UI_TO_MODE.loop,
        "daw_loop",
        "档位短名 ↔ 契约枚举:loop → daw_loop",
    );
    eq(
        TM.RANGE_MODE_TO_UI.daw_loop,
        "loop",
        "档位短名 ↔ 契约枚举:daw_loop → loop",
    );
}

// write 确认条 / footer:follow 档必须走 .follow 变体(否则出现 {x}–{y} 空洞)
{
    eq(
        TM.writeConfirmKey("follow"),
        "out.master.writeConfirm.follow",
        "follow 档 write 确认条走 .follow 变体",
    );
    eq(
        TM.writeConfirmKey("manual"),
        "out.master.writeConfirm",
        "manual 档走主条",
    );
    eq(
        TM.footerPrintKey("follow", false),
        "footer.printing.follow",
        "footer 打印中(follow)",
    );
    eq(
        TM.footerPrintKey("daw_loop", true),
        "footer.printDone",
        "footer 打印结束(loop)",
    );
    for (const key of [
        TM.writeConfirmKey("follow"),
        TM.footerPrintKey("follow", false),
        TM.footerPrintKey("follow", true),
    ]) {
        // 先断言键在三语字典里存在且非空 —— 否则 String(undefined) 里没有
        // {x}/{y},下面的空洞断言会对缺失键静默放行(PR #52 bot 加固建议)。
        for (const lang of ["zh", "en", "fr"]) {
            check(
                typeof T[lang][key] === "string" && T[lang][key].trim() !== "",
                `follow 变体 ${key} 在 ${lang} 字典缺失或为空`,
            );
        }
        check(
            !/\{x\}|\{y\}/.test(T.zh[key] || ""),
            `follow 变体 ${key} 不得含 {x}/{y} 空洞`,
        );
    }
    // [SL-572] 确认条正文开头引的是**确认条上那枚钮的真名**(`master.writeConfirm.ok`),
    // 且句子按 J127 式三语交叉核对改过:en 旧句「Write automation {v} starts…」读成祈使句,
    // 改成动名词主语;fr 旧句「qu'après « Compris, démarrer »」缺了「点」这个动作,补上
    // 「un clic sur」。两条 key × en/fr 各一格,钮名取自字典(钮改名这里跟着红,不各说各的)。
    for (const key of [
        TM.writeConfirmKey("manual"),
        TM.writeConfirmKey("follow"),
    ]) {
        const okEn = T.en["master.writeConfirm.ok"];
        const okFr = T.fr["master.writeConfirm.ok"];
        check(
            String(T.en[key]).startsWith(
                `Writing automation {v} starts only when you press “${okEn}”`,
            ),
            `en ${key} 以动名词主语开头并引真钮名「${okEn}」(SL-572)`,
        );
        check(
            String(T.fr[key]).startsWith(
                `L'écriture d'automation {v} ne démarre qu'après un clic sur « ${okFr} »`,
            ),
            `fr ${key} 写明「点」这个动作并引真钮名「${okFr}」(SL-572)`,
        );
    }
}

// §2.1:pan_curve 折线(统筹增补③:有点集就画线,不再停在空态)
{
    eq(TM.panCurvePath([]), "M0 109 L660 109", "空点集 ⇒ 0 dB 退化直线");
    const path = TM.panCurvePath([
        { angle: 0, gain_db: 0 },
        { angle: -100, gain_db: 12 },
        { angle: 100, gain_db: -12 },
    ]);
    check(path.startsWith("M0 35"), "折线:按 angle 升序,最左点为 −100/+12dB");
    check(path.endsWith("L660 183"), "折线:右端延到画布边缘并保持末点值");
    check(path.includes("L330 109"), "折线:angle=0 / 0 dB 落在中线交点");
}

// §2.2 + §0.5:本地乐观值(paramEcho)必须逐帧让位 —— 评审 P1 的回归面。
// 缺了这条,任一次本地拖动都会把该 ParamID 的显示永久遮蔽:宿主自动化回吐(hostEcho)
// 与切版本的 full:true 全量重发都再进不了 UI。
{
    const echo = { width: 130, ms_balance: -20 };
    eq(
        TM.nextParamEcho(echo, { values: { width: 100 }, full: true }, null),
        {},
        "full:true(切版本全量重发)⇒ 乐观值整表作废",
    );
    eq(
        TM.nextParamEcho(
            echo,
            { values: { width: 100 }, hostEcho: true },
            null,
        ),
        { ms_balance: -20 },
        "hostEcho 增量批次:本帧提到的 id 让位,其余保留",
    );
    eq(
        TM.nextParamEcho(echo, { values: { width: 100 } }, "width"),
        { width: 130, ms_balance: -20 },
        "拖动中的 id 不让位(松手前让位会与自己的回声打架)",
    );
    eq(TM.nextParamEcho(echo, null, null), {}, "空载荷不抛错(按整表作废处理)");
    eq(echo, { width: 130, ms_balance: -20 }, "nextParamEcho 不改入参");

    // T33:full 分支与 Tab2 dropParamEcho 口径对齐(t32/deviations §O 登记项)——
    // 整表作废,**唯拖动中的 id 保留到松手**;指针还按在把手上时不许被全量广播抢跳。
    eq(
        TM.nextParamEcho(echo, { values: { width: 100 }, full: true }, "width"),
        { width: 130 },
        "full:true 拖动中的 id 保留(与 Tab2 dropParamEcho 同口径)",
    );
    eq(
        TM.nextParamEcho(
            echo,
            { values: { width: 100 }, full: true },
            "lead_select",
        ),
        {},
        "full:true 时拖动中的 id 不在表里 ⇒ 仍是空表(不凭空造 undefined 项)",
    );
    eq(echo, { width: 130, ms_balance: -20 }, "full 分支同样不改入参");
    // 两 tab 的 full 分支必须都留 gesture:Tab2 侧是源码级不变式(它没有纯函数出口)
    check(
        /if \(!payload \|\| payload\.full\) \{[\s\S]{0,600}?id !== local\.gesture/.test(
            readFileSync(join(ROOT, "web/output/tab-tracks.js"), "utf8"),
        ),
        "Tab2 dropParamEcho 的 full 分支仍保留拖动中的 id(两 tab 口径一致)",
    );
}

// §1.6:分析按钮「无数据」= 覆盖 ∪ 段表并集判空 —— 此口径两度踩坑
// (PR #52 首审【重要】鸡生蛋 + pr-agent 补丁的覆盖帧未到回归面),三形态锁死。
{
    check(
        !TM.analyzeNoData(84, 0),
        "首采未析(覆盖>0,段表空)⇒ 可分析(鸡生蛋回归面)",
    );
    check(
        !TM.analyzeNoData(null, 327),
        "覆盖帧还没到(null)、段表有货 ⇒ 可分析",
    );
    check(TM.analyzeNoData(null, 0), "双空 ⇒ 禁用(真无数据)");
    // [SL-535] 第三参 = dry-run 轨数(只数已连接的轨)。删掉 analyzeNoData 里那一行,第一格红。
    check(
        TM.analyzeNoData(84, 327, 0),
        "SL-535 覆盖与段表都有、dry-run 0 轨(有数据的轨都没连上)⇒ 出原因句",
    );
    check(
        !TM.analyzeNoData(84, 0, 2),
        "SL-535 dry-run 有轨 ⇒ 可分析(第三参不把首采未析判成无数据)",
    );
    check(
        !TM.analyzeNoData(84, 0, null) && !TM.analyzeNoData(84, 0),
        "SL-535 dry-run 回包未到(null / 缺省)⇒ 维持原判据",
    );

    // [SL-535 #292 复审②] dry-run 的 tracks 进了判据,重取指纹就得盖住它依赖的两样:
    // 连接集合与「有覆盖的轨号」。删掉指纹里任一样,对应那一格红。
    const st0 = { global: { range: { mode: "follow" } }, channels: [] };
    const connOf = (chs) => ({
        channels: Array.from({ length: 15 }, (_, i) =>
            chs.includes(i + 1)
                ? { slotState: 2, heartbeatFresh: true }
                : { slotState: 0, heartbeatFresh: false },
        ),
    });
    const fpBase = TM.previewFingerprint(st0, connOf([1, 2]), {});
    check(
        TM.previewFingerprint(st0, connOf([1, 2]), { 1: 84 }) !== fpBase,
        "SL-535 首次采集(覆盖从无到有)⇒ 指纹变,重取 dry-run",
    );
    check(
        TM.previewFingerprint(st0, connOf([1, 2]), { 1: 84 }) ===
            TM.previewFingerprint(st0, connOf([1, 2]), { 1: 90 }),
        "SL-535 覆盖百分比涨但轨号集合不变 ⇒ 指纹不变(不每帧问)",
    );
    check(
        TM.previewFingerprint(st0, connOf([1]), {}) !== fpBase,
        "SL-535 连接集合变 ⇒ 指纹变,重取 dry-run",
    );
    check(
        TM.previewFingerprint(
            {
                global: { range: { mode: "follow" } },
                channels: [{ enabled: true }, { enabled: false }],
            },
            connOf([1, 2]),
            {},
        ) !==
            TM.previewFingerprint(
                {
                    global: { range: { mode: "follow" } },
                    channels: [{ enabled: true }, { enabled: true }],
                },
                connOf([1, 2]),
                {},
            ),
        "SL-535 follow 档拨「参与」开关 ⇒ 指纹变(scope 是字面 all,掩码只在指纹里)",
    );
    // 接线:两条订阅都要调 refreshPreview(纯函数对了、没人调也等于没修)。
    {
        const app = readFileSync(join(ROOT, "web/output/app.js"), "utf8");
        const handler = (ev) => {
            const at = app.indexOf(`bridge.on("${ev}"`);
            const next = app.indexOf("bridge.on(", at + 1);
            return at < 0 ? "" : app.slice(at, next < 0 ? undefined : next);
        };
        check(
            handler("scvb.captureProgress").includes(
                "tabMaster.refreshPreview();",
            ),
            "SL-535 scvb.captureProgress 订阅调 tabMaster.refreshPreview",
        );
        check(
            handler("scvb.conn").includes("tabMaster.refreshPreview();") &&
                handler("scvb.conn").includes("tabWave.onConn(c);"),
            "SL-535 scvb.conn 订阅调两页的预览重取",
        );
    }
    check(
        TM.analyzeNoData(0, 0),
        "覆盖 0%(range ∩ coverage = ∅)且段表空 ⇒ 禁用",
    );
}

// 分布图几何(设计稿 L2037-2056)
{
    const g = TM.distGeometry(0, -6, 100);
    eq(g.x, 50, "分布图:pan=0 ⇒ 横位 50%");
    check(g.h > 8 && g.h < 88, "分布图:柱高在夹取区间内");
    eq(
        TM.distGeometry(-100, 0, 100).half,
        0,
        "分布图:贴左边框时张开半宽被夹到 0",
    );
}

// =============================================================================
log("=== ② Wave 1 静态填数 → 事件驱动,同一 fixture 下数字不变 ===");
{
    // Wave 1 的 WAVE1_NUMBERS 口径(app.js 旧实现,已删除)在此原样复算一次作对照。
    const chans = FIFTEEN_TRACKS.segments.channels;
    const cov = FIFTEEN_TRACKS.captureProgress.channels;
    const wave1 = {
        n: chans.reduce((s, c) => s + c.segments.length, 0),
        m: chans.filter((c) => c.segments.length > 0).length,
        k: FIFTEEN_TRACKS.segments.diff.kept,
        p: Math.round(cov.reduce((s, c) => s + c.coveragePct, 0) / cov.length),
    };
    const totals = TM.segmentTotals(FIFTEEN_TRACKS.segments);
    const coverage = {};
    for (const c of cov) coverage[c.ch] = c.coveragePct;

    eq(
        { n: totals.n, m: totals.m, k: totals.k },
        { n: wave1.n, m: wave1.m, k: wave1.k },
        "事件驱动的 {n}/{m}/{k} 与 Wave 1 静态值同值",
    );
    eq(
        TM.coveragePercent(coverage),
        wave1.p,
        "事件驱动的 {p}% 与 Wave 1 静态值同值",
    );
    eq(
        TM.coveragePercent({}),
        null,
        "一轨都没报到 ⇒ null(调用方隐掉整行,不显示假 0%)",
    );
    eq(TM.coveragePercent({ 3: 80, 7: 90 }), 85, "分母取已报到轨数,首帧即稳定");
    // [J152] 就绪首帧 / 清除之后是 15 轨全量帧,没采过的轨报 0。只用 4 轨、4 轨采满的工程:
    // 分母若取「已报到的轨」(15)就成了 27% —— 没采过的轨不许稀释这个数。
    // ← 把 coveragePercent 改回「已报到轨的均值」即红。
    {
        const full = {};
        for (let ch = 1; ch <= 15; ch++) full[ch] = ch <= 4 ? 100 : 0;
        eq(
            TM.coveragePercent(full),
            100,
            "[J152] 全量帧里没采过的轨(0%)不进分母:4 轨采满 ⇒ 100%,不是 27%",
        );
        full[2] = 50;
        eq(
            TM.coveragePercent(full),
            88,
            "[J152] 有覆盖的轨照常平均:(100+50+100+100)/4 = 87.5 ⇒ 88",
        );
        // 停着把第 4 轨整轨清光:例外帧里它报 0。它**采过**(seen 记着),必须留在分母里 ——
        // (100+50+100+0)/4 = 62.5 ⇒ 63。← 分母改回只看「此刻 > 0」即红(会显示 83)。
        full[4] = 0;
        const seen = { 1: true, 2: true, 3: true, 4: true };
        eq(
            TM.coveragePercent(full, seen),
            63,
            "[J152] 采过、后来被整轨清光的轨仍在分母里:清光 1 轨数字要降(63,不是 83)",
        );
        // 没采过的轨即使在 seen 之外报 0 也不进分母(seen 只收报过 > 0 的轨)。
        eq(
            TM.coveragePercent({ 1: 100, 2: 0 }, { 1: true }),
            100,
            "[J152] seen 之外的 0% 轨不进分母",
        );
    }
    // 已报到的轨全是 0:范围里确实一格覆盖都没有 ⇒ 0(不是 null —— 那是「一轨都没报到」)。
    // ← 改成「全 0 也回 null」即红(整行被隐掉,少了一句真话)。
    eq(
        TM.coveragePercent({ 1: 0, 2: 0, 3: 0 }),
        0,
        "[J152] 已报到的轨全是 0 ⇒ 0(不是 null)",
    );
    check(
        totals.n > 0 && totals.m > 0,
        "fifteen-tracks 下影响面非空(否则分析按钮会误判 disabled)",
    );

    // 「已分析区域共 {n} 段 · 合计 {t}」取 scvb.segments 的段表(§2.8),不是采集增量
    const regions = TM.analyzedRegions(FIFTEEN_TRACKS.segments);
    check(regions.n > 0, "follow 档提示行 {n} 段 > 0");
    check(/^\d+:\d{2}$/.test(regions.t), "follow 档提示行 {t} 是 m:ss");
    check(
        regions.n <= totals.n,
        "已分析区域段数 ≤ 区段总数(15 轨的段在时间轴上有重叠,合并后只会更少)",
    );
    eq(
        TM.analyzedRegions(null),
        { n: 0, t: "0:00" },
        "无段表 ⇒ 0 段 / 0:00,零报错",
    );
}

// =============================================================================
log("=== ③ mock 端到端:首帧 → 深合并 store → 上行调用与拒绝态 ===");

/** 把 app.js 的 store 合并规则原样复用一遍(事件 → 单向渲染源)。 */
function makeStore() {
    return {
        state: {},
        params: { values: {} },
        conn: null,
        groups: 0,
        segments: null,
        errors: new Map(),
    };
}
function stripFull(s) {
    const out = { ...(s || {}) };
    delete out.full;
    return out;
}

async function openSession(params) {
    const s = driver.createPreviewSession({ role: "output", params });
    const bridge = createBridge({ role: "output", mockBackend: s.mock });
    const store = makeStore();
    bridge.on("scvb.state", (p) => {
        store.state =
            p && p.full
                ? stripFull(p)
                : TM.deepMerge(store.state, stripFull(p));
    });
    bridge.on("scvb.params", (p) => {
        store.params = {
            values: p.full
                ? { ...p.values }
                : { ...store.params.values, ...p.values },
            hostEcho: !!p.hostEcho,
        };
    });
    bridge.on("scvb.conn", (c) => (store.conn = c));
    bridge.on("scvb.groups", (g) => (store.groups = g.groups_online));
    bridge.on("scvb.segments", (seg) => (store.segments = seg));
    bridge.on("scvb.error", (e) => {
        if (e.active === false) store.errors.delete(e.code);
        else store.errors.set(e.code, e);
    });
    s.start();
    const snap = await bridge.requestInitialState();
    store.state = TM.deepMerge(store.state, stripFull(snap));
    store.conn = snap.conn || store.conn;
    await sleep(320); // 等一拍 conn(~4Hz)/ groups(1Hz)首帧
    return { session: s, bridge, store, snap };
}

{
    const { session, bridge, store, snap } = await openSession(
        "fixture=fifteen-tracks",
    );
    eq(TM.connectedCount(store.conn), 15, "fifteen-tracks:pill 显示 15/15");
    check(
        typeof snap.guide_seen_global === "boolean",
        "快照带 guide_seen_global(J50a 全局默认判定位)",
    );
    check(
        typeof store.state.ui.guide_seen === "boolean",
        "快照带 ui.guide_seen(持久化字段)",
    );
    check(
        store.state.print_guard.pending === false,
        "快照带运行时态 print_guard",
    );

    // 引导页首启判定(契约 §1.32 语义行):四种组合逐条走一遍
    eq(
        TM.shouldShowGuide(
            { ui: { guide_seen: false } },
            { guide_seen_global: false },
            false,
        ),
        true,
        "引导页:工程未看过 ∧ 全局未看过 ⇒ 弹",
    );
    eq(
        TM.shouldShowGuide(
            { ui: { guide_seen: false } },
            { guide_seen_global: true },
            false,
        ),
        false,
        "引导页:全局「不再显示」已置位 ⇒ 新工程也不弹(跨工程承诺)",
    );
    eq(
        TM.shouldShowGuide(
            { ui: { guide_seen: true } },
            { guide_seen_global: false },
            false,
        ),
        false,
        "引导页:本工程已看过 ⇒ 不弹",
    );
    eq(
        TM.shouldShowGuide(
            { ui: { guide_seen: false } },
            { guide_seen_global: false },
            true,
        ),
        false,
        "引导页:本会话已关过 ⇒ 不再弹",
    );
    eq(
        TM.shouldShowGuide({ ui: { guide_seen: false } }, null, false),
        false,
        "引导页:首帧未到(§0.6 门控)⇒ 不渲染真实数据态",
    );
    eq(
        TM.shouldShowGuide(store.state, snap, false),
        false,
        "fifteen-tracks 是「已看过」的世界 ⇒ 不弹",
    );

    // 三件套上行:setCaptureEnabled → scvb.state 回推 → 四态判定翻到 armed
    await bridge.setCaptureEnabled(true);
    await until(
        () => store.state.global.capture_enabled === true,
        "capture_enabled 回推为 true",
    );
    eq(
        store.state.global.capture_enabled,
        true,
        "setCaptureEnabled(true) 经 state 回推",
    );
    eq(
        TM.captureVisual(store.state, { isPlaying: false }),
        "armed",
        "回推后 data-cap 应为 armed",
    );

    // [SL-247 / J92a] 互斥双向,且 **mock 桥必须与真桥同契约**(CLAUDE.md §10)。
    // #162 复审【重要】① 揪出过一次:真桥加了互斥、mock 两个 setter 没跟上,
    // 于是预览世界里存在「采集 ON ∧ 输出 ON」这个真机上不可能的组合,而靠预览截图
    // 核对两页一致性的人会被它骗过去。这里把两个方向都钉住。
    await bridge.setOutputEnabled(true);
    await until(
        () =>
            store.state.global.output_enabled === true &&
            store.state.global.capture_enabled === false,
        "output 开 ⇒ capture 被关(两个方向都到位)",
    );
    eq(
        [store.state.global.output_enabled, store.state.global.capture_enabled],
        [true, false],
        "J92a:手动开跟随引擎 ⇒ 采集被关(上一步刚把采集开着,故这一条不是空转)",
    );
    await bridge.setCaptureEnabled(true);
    await until(
        () =>
            store.state.global.capture_enabled === true &&
            store.state.global.output_enabled === false,
        "capture 开 ⇒ output 被关(两个方向都到位)",
    );
    eq(
        [store.state.global.capture_enabled, store.state.global.output_enabled],
        [true, false],
        "J92a 反方向:手动开采集 ⇒ 跟随引擎被关",
    );

    // 影响预览:UI 用的 scope 形状必须被 mock 认下来(§1.5)
    const preview = await bridge.previewAnalyze(TM.analyzeScope(store.state));
    check(
        Number.isFinite(preview.intervals) && preview.intervals > 0,
        "previewAnalyze(UI scope) 回 {intervals,tracks,manualKept}",
    );

    // gesture 三段式:三个 ParamID 都在可驱动全集内(§1.12-§1.14)
    for (const id of ["width", "ms_balance", "lead_select"]) {
        const b = await bridge.beginParamGesture(id);
        const st = await bridge.setParam(id, TM.PARAM_DEFAULTS[id]);
        const e = await bridge.endParamGesture(id);
        check(b.ok && st.ok && e.ok, `gesture 三段式接受 ${id}`);
    }
    const bad = await bridge.setParam("not_a_param", 1);
    eq(
        bad,
        { ok: false, reason: "badArg" },
        "表外 ParamID 不得静默忽略(§1.12 返回行)",
    );

    // Range 三档 + manual 校验
    eq(
        (await bridge.setRange("follow", 0, 0)).ok,
        true,
        "setRange(follow) 成立",
    );
    eq(
        (await bridge.setRange("daw_loop", 0, 0)).ok,
        true,
        "setRange(daw_loop) 成立(宿主有 loop)",
    );
    eq(
        await bridge.setRange("manual", 96, 12),
        { ok: false, reason: "badArg" },
        "manual 且 start ≥ end ⇒ badArg(UI 侧同条件不发调用)",
    );
    await bridge.setRange("manual", 12, 96);
    await until(
        () => store.state.global.range.mode === "manual",
        "range.mode 回推为 manual",
    );
    eq(store.state.global.range.mode, "manual", "manual 档回推");
    eq(
        TM.analyzeScope(store.state),
        {
            tracksMask: TM.tracksMaskOf(store.state.channels),
            startS: 12,
            endS: 96,
        },
        "manual 档下 scope 用 state 的起止",
    );

    // 版本:setVersionActive / setVersionName(≤16、空值回落)
    eq((await bridge.setVersionActive(2)).ok, true, "setVersionActive(2)");
    await until(
        () => store.state.global.version_active === 2,
        "version_active 回推为 2",
    );
    eq(store.state.global.version_active, 2, "version_active 回推");
    const named = await bridge.setVersionName(2, "  ");
    eq(named, { ok: true, name: "V2" }, "空白名回落默认 V{v}(§1.10)");
    const long = await bridge.setVersionName(2, "0123456789abcdefGHIJ");
    check(long.ok && long.name.length === 16, "超长名由 C++ 截断到 16 并回显");

    // 组:setGroupId 成功后 group_id 回推
    eq((await bridge.setGroupId(3)).ok, true, "setGroupId(3)");
    await until(() => store.state.group_id === 3, "group_id 回推为 3");
    eq(store.state.group_id, 3, "group_id 回推");
    eq(TM.GROUP_IDS[store.state.group_id - 1], "C", "组号 3 ⇒ 显示 C");

    // 过渡:越界夹取回推(§1.20)
    await bridge.setTransitionRamp(9999);
    await until(
        () => store.state.analysis.transition_ramp_ms === 300,
        "transition_ramp_ms 夹取回推为 300",
    );
    eq(
        store.state.analysis.transition_ramp_ms,
        300,
        "setTransitionRamp 越界夹取到 300",
    );

    // 加载守卫:confirmPrintGuard 幂等(§1.34)
    eq(
        (await bridge.confirmPrintGuard()).ok,
        true,
        "confirmPrintGuard() 幂等回 ok",
    );

    // 引导页:setGuideSeen(true, alsoGlobal=true) 是唯一写入口(§1.32)
    eq(
        (await bridge.setGuideSeen(true, true)).ok,
        true,
        "setGuideSeen(true, true)",
    );
    await until(
        () => store.state.ui.guide_seen === true,
        "guide_seen 回推为 true",
    );
    eq(
        store.state.ui.guide_seen,
        true,
        "guide_seen 回推 ⇒ 新工程不再弹(勾选→不再显示)",
    );

    // tab:setActiveTab 写 ui.active_tab(§1.31)
    eq((await bridge.setActiveTab("wave")).ok, true, "setActiveTab(wave)");
    eq(
        await bridge.setActiveTab("nope"),
        { ok: false, reason: "badArg" },
        "未知 tab ⇒ badArg",
    );
    // [J148] native 侧 §1.31 的两跳**接线钉子**。为什么落在 web 冒烟里:`OutputEditor.cpp`
    // 编不进任何 C++ 测试目标(要真 WebView2;host 套件给 createEditor 一个空实现),理由与
    // smoke-tab2-interactions 的 [SL-199] 那组相同。落盘 / 载入那一半在 scvb_host_tests 的
    // 「HOST J148」里真跑,这里只守它够不着的两跳:
    //   ① setActiveTab 把解析出的 tab **写进** runtime().activeTab —— 退化形态是只校验不写,
    //      回执照样 {ok:true},而工程里永远存 master;
    //   ② §2.1 快照的 ui.active_tab **读的是同一个** atomic —— 退化形态是写死一个字面量,
    //      重开工程时 C++ 恢复了 tab、页面却收到 master。
    // ⚠ 文本级:守的是「这几行还在、还连着那个字段」,不守语义。正则带 `^\s+…$`(m 标志)的
    // 行形态,注释行(以 `//` 起头)匹配不上 —— 注释里写着这几行的样子也顶替不了真代码。
    {
        const oe = readFileSync(
            join(ROOT, "src/output/OutputEditor.cpp"),
            "utf8",
        );
        // 取**这一个函数自己的**体:从定义处到第一个行首的 `}`(本文件函数体一律在第 0 列收尾)。
        const fnBody = (sig) => {
            const start = oe.indexOf(sig);
            if (start < 0) return "";
            const end = oe.indexOf("\n}\n", start);
            return end < 0 ? "" : oe.slice(start, end);
        };
        const setTab = fnBody("void OutputEditor::handleSetActiveTab(");
        const snap = fnBody("juce::var OutputEditor::buildStateSubtree(");
        check(
            setTab.length > 0 && snap.length > 0,
            "[J148] 找到 handleSetActiveTab 与 buildStateSubtree 两个函数体(锚点变了就回来同步)",
        );
        check(
            /^\s+if \(a\.size\(\) < 1 \|\| !scvb::output::parseActiveTab\(a\[0\]\.toString\(\), tab\)\)$/m.test(
                setTab,
            ),
            "[J148] ① setActiveTab 用 parseActiveTab 判四值(与加载侧同一张表)",
        );
        check(
            /^\s+processor_\.runtime\(\)\.activeTab\.store\(tab, std::memory_order_relaxed\);$/m.test(
                setTab,
            ),
            "[J148] ① setActiveTab 把 tab 写进 runtime().activeTab(不写 ⇒ 工程里永远存 master)",
        );
        check(
            /^\s+put\(ui, "active_tab",\s*juce::String\(scvb::output::activeTabName\(rt\.activeTab\.load\(std::memory_order_relaxed\)\)\)\);$/m.test(
                snap,
            ),
            "[J148] ② 快照的 ui.active_tab 读 runtime().activeTab(写死字面量 ⇒ 重开工程页面收不到恢复值)",
        );
    }

    // 缩放:档位表外 ⇒ badArg(§1.28)
    eq((await bridge.setUiScale(1.25)).ok, true, "setUiScale(1.25) 在档位表内");
    eq(
        await bridge.setUiScale(1.11),
        { ok: false, reason: "badArg" },
        "setUiScale 档位表外 ⇒ badArg",
    );
    eq((await bridge.commitUiScale()).ok, true, "commitUiScale() 落盘全局默认");

    session.stop();
}

// 无宿主循环区:档位 disabled 但绝不隐藏(§1.8 noLoop)
{
    const { session, bridge } = await openSession(
        "fixture=stereo-mixed&loop=none",
    );
    eq(
        await bridge.setRange("daw_loop", 0, 0),
        { ok: false, reason: "noLoop" },
        "宿主不提供 loop ⇒ noLoop(UI 置 data-loop-missing=1)",
    );
    session.stop();
}

// 只读观察态:写控件全 disabled,C++ 侧回 {observer:true} 且不改 state(§5.1 secondOutput)
//
// [SL-381] 这一格连着改了两件事,别把它读成「放宽了只读观察」:
//   ① `setGroupId` **不属于**「只读观察态下的一切写函数」那一档(§5.6 把两种 observer
//      出处并列写),它的 observer 判据在**目标组**(§1.4 返回行:「新组 OutputSlot
//      已被占」)。原先这一格断的是「只读观察态 setGroupId ⇒ {observer:true}」,那是
//      把「本实例当下是不是观察者」当成了判据 —— 按那个读法,进了只读观察就再也改不了组,
//      正是用户 v5.6.11 实测 B22 报的「界面全锁死、无法切换成别的组」。
//   ② 其余写函数(setChannelConfig / setTrackManual / editSegment / clearCoverage)
//      照旧回 `{observer:true}` 且不改 state —— 下面第三段反向钉住,免得这一刀把
//      整个只读观察面一起放开。
{
    const { session, bridge, store } = await openSession(
        "fixture=second-output",
    );
    check(
        store.errors.has("secondOutput"),
        "second-output fixture 发 secondOutput 错误码",
    );

    // ---- 改到**空组**(组 5)⇒ 接管为主实例:{ok:true} + 只读解除 + 横幅② 撤下 ----
    eq(
        await bridge.setGroupId(5),
        { ok: true },
        "只读观察态改到空组 ⇒ {ok:true}(§1.4:observer 判据在目标组)",
    );
    await awaitState(
        () => store.state.group_id,
        (g) => g === 5,
        "setGroupId(5) 的 group_id 回声",
    );
    check(
        store.conn.outputReadOnly === false,
        "改到空组后 scvb.conn.outputReadOnly 翻 false(§1.4 语义行:conn 一并刷新)",
    );
    check(
        !store.errors.has("secondOutput"),
        "改到空组后 secondOutput 经 active:false 撤下(§2.9)⇒ 横幅② 不再显示",
    );

    // ---- 反向:改回**已被占的那一组**(组 1)⇒ 重新进只读观察 ----
    // 少了这一格,「改组后恒 {ok:true} 且恒清只读」这种错实现也能让上面全绿。
    eq(
        await bridge.setGroupId(1),
        { observer: true },
        "改回已有主 Output 的组 ⇒ {observer:true}(§1.4 返回行)",
    );
    await awaitState(
        () => store.state.group_id,
        (g) => g === 1,
        "setGroupId(1) 的 group_id 回声",
    );
    check(
        store.conn.outputReadOnly === true,
        "改回被占组后 outputReadOnly 翻回 true",
    );
    check(
        store.errors.has("secondOutput"),
        "改回被占组后 secondOutput 重新成立(横幅② 回来)",
    );

    // ---- 其余写函数仍被只读观察挡住(这一刀没有把整个只读面放开)----
    eq(
        await bridge.setChannelConfig(1, { label: "x" }),
        { observer: true },
        "只读观察态 setChannelConfig 仍 ⇒ {observer:true}",
    );
    eq(
        await bridge.setTrackManual(1, "pan", 0.2),
        { observer: true },
        "只读观察态 setTrackManual 仍 ⇒ {observer:true}",
    );
    session.stop();
}

// [SL-381] 组选择器的禁用判据:**只有 PRINT 态**(05 §2.1 ⓪ / 契约 §1.4 拒绝态行)。
//
// 这一格钉的是「哪几种态锁组卡」这张真值表本身。三行缺一都不行,删除式实跑过:
//   · 判据改成恒 `true` ⇒ FOLLOW / ARMED 两行红(只留 PRINT 行的话它能蒙混过去);
//   · 判据改成恒 `false` ⇒ PRINT 行红。
// 而「把 readOnly / noTimeline 并回判据」必须**改签名**,那时最后那行 `.length === 1` 红 ——
// 真值表管值、入参数管形,两者合起来才封得住,别只留其中一半。
{
    const playing = { isPlaying: true, inRange: true };
    const printState = { global: { output_enabled: true } };
    eq(
        TM.groupSelectorDisabled(TM.outputPhase(printState, playing)),
        true,
        "PRINT 态 ⇒ 组卡整组 disabled(唯一的锁面)",
    );
    eq(TM.groupSelectorDisabled("follow"), false, "FOLLOW 态 ⇒ 组卡可操作");
    eq(TM.groupSelectorDisabled("armed"), false, "ARMED 态 ⇒ 组卡可操作");
    // 判据的**入参只有 phase**:只读观察 / 无时间线两态根本进不来,所以「改组是那两态
    // 唯一的出口」这句话在类型上就成立,不靠调用点自觉。这一行断的就是这件事。
    eq(
        TM.groupSelectorDisabled.length,
        1,
        "groupSelectorDisabled 只吃 phase 一个入参(readOnly/noTimeline 进不来)",
    );
}

// 路由失准:横幅① 的 {m} 由 scvb.conn.misalignCount 数出来
{
    const { session, store } = await openSession("fixture=misaligned");
    check(
        TM.misalignedTracks(store.conn) > 0,
        "misaligned fixture 下失准轨数 > 0(横幅① 的 {m})",
    );
    session.stop();
}

// 空工程:A1 空态卡的两个条件(零连接 ∧ 无段表)同时成立
{
    const { session, store } = await openSession("fixture=empty");
    eq(TM.connectedCount(store.conn), 0, "empty fixture:0/15");
    eq(TM.segmentTotals(store.segments).n, 0, "empty fixture:段表为空");
    session.stop();
}

// =============================================================================
log("=== ④ 词条(T31 Wave 2 新增 + 05 §5 禁词)===");
{
    const NEW_KEYS = [
        "banner.misaligned",
        "banner.srMismatch",
        // [SL-395] sidecar 两条词条**保留**:读路径(打开别人发来的、带 sidecar 的老工程)
        // 仍会用 banner.sidecarMissing;toast.sidecarSwitched 在 v1 出厂态(自动切换关)不可达。
        "banner.sidecarMissing",
        "banner.noTimeline",
        "master.versionArmedConfirm",
        // 空态卡五步制(用户裁定 2026-08-18:原 prerequisite 红字并入步 2/3)
        "master.empty.step1",
        "master.empty.step2",
        "master.empty.step3",
        "master.empty.step4",
        "master.empty.step5",
        "common.continue",
        "master.msEyebrow",
        "master.leadEyebrow",
        "master.transitionEyebrow",
        // 评审修订(P2-4 / P2-6):toast② + 缩放确认框 + PRINT 态三处 tooltip
        "toast.sidecarSwitched",
        "scale.confirmBody",
        "scale.keep",
        "master.printLock.group",
        "master.printLock.version",
        "master.printLock.copy",
    ];
    for (const k of NEW_KEYS) {
        for (const lang of ["zh", "en", "fr"]) {
            check(
                typeof T[lang][k] === "string" && T[lang][k].trim() !== "",
                `新增词条 ${lang}.${k} 缺失或为空`,
            );
        }
        const ph = (s) =>
            [...new Set(s.match(/\{[A-Za-z_]\w*\}/g) || [])].sort().join(",");
        check(
            ph(T.zh[k]) === ph(T.en[k]) && ph(T.zh[k]) === ph(T.fr[k]),
            `新增词条 ${k} 三语占位符不一致`,
        );
    }
    eq(
        TM.format(T.zh["banner.srMismatch"], { n: 7 }),
        "轨 7 采样率不一致,已禁用",
        "banner③ 占位符 {n} 可填",
    );
    check(
        /\{m\}/.test(T.zh["banner.misaligned"]),
        "banner① 带 {m} 占位符(失准轨数)",
    );

    // eyebrow 照设计稿不译(统筹 Wave 2 增补①)。#454 起拉丁界面的小标不再全大写:en / fr
    // 写正常大小写(两者同值,与 msBalance / leadSelect 及导览标题一致),zh 保持大写原样
    // (中文界面小标不变)。原先这里断「三语同值」,现在逐语言钉死期望值 —— 任一语言
    // 改回全大写、被译掉或 en / fr 不再同值都会红。
    const EYEBROW_EXPECT = {
        "master.msEyebrow": {
            zh: "MS BALANCE",
            en: "MS Balance",
            fr: "MS Balance",
        },
        "master.leadEyebrow": {
            zh: "LEAD SELECT",
            en: "Lead Select",
            fr: "Lead Select",
        },
    };
    for (const [k, want] of Object.entries(EYEBROW_EXPECT)) {
        for (const lang of ["zh", "en", "fr"]) {
            eq(
                T[lang][k],
                want[lang],
                `eyebrow ${lang}.${k}(不译;en / fr 正常大小写,#454)`,
            );
        }
    }
    // #454:en / fr 界面的小标去掉了 CSS 大写,显示的就是词条原样,所以这些小标词条本身
    // 不得写成全大写词。缩写照原样,白名单只放这批词条里真出现的缩写(dB 本来就不是全大写)。
    const EYEBROW_KEYS = [
        "master.groupEyebrow",
        "master.widthEyebrow",
        "master.rangeEyebrow",
        "master.distEyebrow",
        "master.curveEyebrow",
        "master.msEyebrow",
        "master.leadEyebrow",
        "master.transitionEyebrow",
        "set.usage.eyebrow",
        "set.automationGuide.eyebrow",
        "set.loudnessMode.eyebrow",
        "set.centerSlot.eyebrow",
        "set.storage.eyebrow",
        "set.diag.eyebrow",
        "monitor.groupEyebrow",
        "monitor.trajEyebrow",
    ];
    const EYEBROW_ABBR = new Set(["MS"]);
    for (const k of EYEBROW_KEYS) {
        for (const lang of ["en", "fr"]) {
            const v = T[lang][k];
            const capsWords = String(v)
                .split(/[^\p{L}]+/u)
                .filter(
                    (w) =>
                        w.length >= 2 &&
                        w === w.toUpperCase() &&
                        w !== w.toLowerCase() &&
                        !EYEBROW_ABBR.has(w),
                );
            check(
                typeof v === "string" && capsWords.length === 0,
                `小标词条 ${lang}.${k} 不得写成全大写词(#454):${JSON.stringify(v)} 含 ${capsWords.join(" ")}`,
            );
        }
    }

    // 05 §5 禁词。判定面是**会被用户看到的字**:
    //   • 字典 = 三语的全部**值**(注释里为解释纪律而引用禁词本身不算命中 —— i18n.js 的
    //     tour.step4 措辞纪律注释就写着「不得出现『写入完成』类表述」,把它判红等于禁止写纪律);
    //   • 页面/脚本 = 全文(这三个文件的注释里本来就不该出现禁词)。
    const BANNED = ["写入完成", "推子后", "post-fader", "六条"];
    for (const lang of ["zh", "en", "fr"]) {
        for (const [k, v] of Object.entries(T[lang])) {
            for (const banned of BANNED) {
                check(
                    !String(v).includes(banned),
                    `词条 ${lang}.${k} 命中禁词「${banned}」`,
                );
            }
        }
    }
    for (const f of [
        "web/output/app.js",
        "web/output/tab-master.js",
        "web/output/index.html",
    ]) {
        const text = readFileSync(join(ROOT, f), "utf8");
        for (const banned of BANNED) {
            check(!text.includes(banned), `${f} 命中禁词「${banned}」`);
        }
    }

    // guide.rule1..9:字典没有 ⇒ 引导页必须走占位注记分支(T39b 生成器未落地)
    const ruleKeys = Array.from(
        { length: 9 },
        (_, i) => "guide.rule" + (i + 1),
    );
    const have = ruleKeys.filter((k) =>
        Object.prototype.hasOwnProperty.call(T.zh, k),
    );
    check(
        have.length === 0 || have.length === 9,
        "guide.rule1..9 只能「全有」或「全无」,不得半套",
    );
    if (have.length === 0) {
        log(
            "  (guide.rule1..9 未生成 ⇒ 引导页渲染占位注记,符合 T39b 未落地的现状)",
        );
    }
}

// =============================================================================
log("=== ⑤ 评审修订(对抗校验 findings)的源码级不变式 ===");
// 这一段断言的是「改回去就红」的几处**源码事实**:它们的运行期表现落在 DOM 上
// (CSS 命中、title 属性、事件订阅顺序),纯 node 侧无从驱动,但退化都是一行改动,
// 因此用最小的文本不变式钉住,免得后续波次无意中回退。
{
    const html = readFileSync(join(ROOT, "web/output/index.html"), "utf8");
    const appJs = readFileSync(join(ROOT, "web/output/app.js"), "utf8");
    const tabJs = readFileSync(join(ROOT, "web/output/tab-master.js"), "utf8");

    // P2-2:hostEcho 只灰显、不禁操作(契约 §1.12-§1.14 拒绝态「无」)
    const echoRule = /\[data-host-echo="1"\]\s*\{([^}]*)\}/.exec(html);
    check(!!echoRule, 'index.html 仍有 [data-host-echo="1"] 灰显规则');
    if (echoRule) {
        check(
            /opacity/.test(echoRule[1]),
            "hostEcho 规则保留 opacity 灰显(05 §2.1 ④「跟随」的视觉提示)",
        );
        check(
            !/pointer-events/.test(echoRule[1]),
            "hostEcho 规则不得含 pointer-events:none(会把四张参数卡永久锁死)",
        );
    }
    check(
        !/params\.hostEcho/.test(
            /function isParamBlocked\(\)\s*\{[^}]*\}/.exec(tabJs)?.[0] || "",
        ),
        "isParamBlocked() 不得再按 hostEcho 阻断 gesture",
    );

    // P1:scvb.params 订阅里必须让乐观值失效,且排在**请求重渲染**之前。
    // T33 起整页渲染走 rAF 合帧的 requestRender()(app.js「渲染」小节),
    // 排序不变式照旧 —— 尾包的 requestRender() 必须在两个 onParams 之后。
    const paramsSub = /bridge\.on\("scvb\.params"[\s\S]*?\n    \}\);/.exec(
        appJs,
    );
    check(!!paramsSub, "app.js 仍订阅 scvb.params");
    if (paramsSub) {
        const body = paramsSub[0];
        check(
            body.includes("tabMaster.onParams("),
            "scvb.params 订阅调用 tabMaster.onParams()(乐观值逐帧失效)",
        );
        // 末尾那一句请求重渲染的位置(取最后一次出现,hostEcho 的定时器兜底不算)
        const renderAt = body.lastIndexOf("requestRender()");
        check(
            renderAt > 0 && body.indexOf("tabMaster.onParams(") < renderAt,
            "onParams 必须排在请求重渲染之前(否则本帧仍读到已作废的乐观值)",
        );
        check(
            body.indexOf("tabTracks.onParams(") < renderAt,
            "Tab2 的 onParams 同款排在请求重渲染之前",
        );
    }

    // P2-3:footer 打印行填时间码而不是裸秒数(词条写「小节」,桥面无 tempo map,A26)
    check(
        !/fmtS\(/.test(appJs),
        "footer 打印行不再用裸秒数 fmtS()(会读成「12–96 小节」)",
    );
    check(
        /footerPrintKey\(range\.mode, false\)[\s\S]{0,120}secondsToTimecode\(range\.start_s\)/.test(
            appJs,
        ),
        "footer 打印行 {x}/{y} 填 secondsToTimecode(桥面单位,契约 §1.8)",
    );

    // P2-4:复制按钮 PRINT 态 disabled + tooltip,且 rejected 不静默
    check(
        /\.hdr-copy-btn\[data-disabled="1"\]/.test(html),
        "index.html 有「复制到…」按钮的 disabled 视觉(05 §2.1 ③)",
    );
    check(
        /copyBtn\.setAttribute\("data-disabled"/.test(appJs),
        "renderHeader 同步「复制到…」的 data-disabled",
    );
    check(
        /master\.printLock\.copy/.test(appJs) &&
            /master\.printLock\.version/.test(appJs) &&
            /master\.printLock\.group/.test(tabJs),
        "PRINT 态三处 tooltip 均已接词条(A22 兑现)",
    );
    check(
        /copyVersion[\s\S]{0,200}rejected === "printing"/.test(appJs),
        'copyVersion 的 {rejected:"printing"} 有渲染落点(§5.6 双保险)',
    );
    check(
        /rejectedPrintingUntil/.test(appJs),
        "rejected 记进 store 由 renderHeader 统一渲染(就地 setAttribute 会被下一拍抹掉)",
    );

    // P2-5:守卫确认与 write 确认条互斥(05 §2.0 横幅⑦)
    // [J166] 本窗口「确认过」(`session.writeConfirmSeen`)只在 §1.34 confirmPrintGuard **成功回执之后**置,
    // 全仓两处:横幅⑦的钮(app.js)与 Tab1 确认条「知道了,开始」(tab-master.js)。板子上屏时置(#337
    // 独立复核抓到的那一版)会让「没点开始就关再开」不带 requireConfirm、开了就写。行为由页面级
    // smoke-output-stale-page ⑥b 的 b2 / d / f / g 尾 / h 钉;这里钉两件页面级钉不全的:
    //   ① 置位点恰好两处(renderFlow、开关分支里没有第二个);② app.js 那处只认成功回执(null 不算 ——
    //      页面级 h 只覆盖 tab-master 那处)。先剥注释再匹配:两个文件的注释都在讲这个记号。
    {
        const { stripJsComments } = await import(
            u("scripts/lib/strip-comments.mjs")
        );
        const appCode = stripJsComments(appJs, "web/output/app.js");
        const tabCode = stripJsComments(tabJs, "web/output/tab-master.js");
        const sets = (code) =>
            (code.match(/writeConfirmSeen\s*=\s*true/g) || []).length;
        eq(
            [sets(appCode), sets(tabCode)],
            [1, 1],
            "[J166] 「确认过」的置位点恰好两处:app.js 横幅⑦一处、tab-master.js 确认条「开始」一处",
        );
        check(
            /await call\("confirmPrintGuard"\)[\s\S]{0,120}?if \(res && res\.ok !== false\)\s*store\.session\.writeConfirmSeen = true/.test(
                appCode,
            ),
            "[J166] 横幅⑦:confirmPrintGuard 成功回执之后才置 writeConfirmSeen(null / ok:false 不算确认)",
        );
        check(
            /call\("confirmPrintGuard"\)[\s\S]{0,200}?if \(res && res\.ok !== false\)\s*getStore\(\)\.session\.writeConfirmSeen = true/.test(
                tabCode,
            ),
            "[J166] 确认条「知道了,开始」:confirmPrintGuard 成功回执之后才置 writeConfirmSeen",
        );
    }

    // P2-6:本波接线的交互组件零硬编码中文
    // [SL-415] 用户 2026-09-14 裁定「sidecar 不上了」⇒ **toast② 收起**
    // (原判据只断「词条接线在」;口子改成「即便触发条件成立也不产生布局盒」)。
    //
    // ⚠ 本套**无 DOM**(文件头:仓内零 node_modules、无 jsdom),`getClientRects()` 在这
    // 根本不存在 —— **真实布局盒**那一格在页面级 `smoke-ui-layout-page.mjs` G 节:它把
    // `scvb.error{code:"sidecarSwitched"}` 真推进页面,再量 `toast-sidecarSwitched` 的
    // `getClientRects().length === 0`(与同页的横幅对照、toast 摘 hidden 对照一起断)。
    // 这里留的是**不随无头浏览器一起 SKIP** 的那一半(node 侧前提),三条缺一不可:
    //   ① 锚点与词条接线还在(**隐藏 ≠ 删除**:将来开关打开,把 `show()` 接回去即用);
    //   ② 模板里恒挂 `hidden`;
    //   ③ `app.js` 里那句 `show($("toast-sidecarSwitched"), …)` **已经不在了**。
    // ⚠ ③ **必须先剥注释再找**:本卡把原句逐字留在 app.js 那处注释里当记录,
    // 不剥的话这条负向判据会被自己写的注释喂饱(本仓栽过同款)。
    {
        const { stripJsComments: stripApp } = await import(
            u("scripts/lib/strip-comments.mjs")
        );
        const appCode = stripApp(appJs, "web/output/app.js");
        check(
            /data-gb="toast-sidecarSwitched"[\s\S]{0,400}data-t="toast\.sidecarSwitched"/.test(
                html,
            ),
            // [SL-395] v1 出厂态不可达(不开自动切换 ⇒ 不产生 sidecar);接线保留,开关打开即用。
            "toast② 走词条 toast.sidecarSwitched(锚点与词条都留着)",
        );
        const toastTag =
            /<div\b[^>]*data-gb="toast-sidecarSwitched"[^>]*>/.exec(html);
        check(
            !!toastTag && /(^|\s)hidden(\s|$)/.test(toastTag[0]),
            `toast② 模板里恒挂 hidden(实得 ${JSON.stringify(toastTag && toastTag[0])})—— ` +
                "页面级 G 节断的就是它零布局盒",
        );
        check(
            !/show\(\s*\$\("toast-sidecarSwitched"\)/.test(appCode),
            "★ toast② 的 show() 已摘掉:sidecarSwitched 到达也不再把它翻上来(SL-415;" +
                "接回那一行 ⇒ 页面级 G 节红)",
        );
        // [SL-94 / J133] toast② 文案:zh 逐字 = 契约 §5.1 `sidecarSwitched` 行的 toast② 引文
        // (从契约现读,不在这里抄第二份);三语都带「发给他人需重新采集」这层意思,
        // 且不再有内部排期词、不再指路设置页(v1 那一行已收起,SL-415)。
        const contractRow = readFileSync(
            join(ROOT, "docs/SCVB_CONTRACT.md"),
            "utf8",
        )
            .split("\n")
            .find((l) => l.startsWith("| `sidecarSwitched` |"));
        const quoted = contractRow && /toast②「([^」]+)」/.exec(contractRow);
        eq(
            T.zh["toast.sidecarSwitched"],
            quoted && quoted[1],
            "[J133] zh toast.sidecarSwitched = 契约 §5.1 逐字栏",
        );
        // prettier 会把长内联折行,HTML 渲染时空白折叠成一个空格 —— 比对前同样折叠。
        const inlineToast =
            /data-t="toast\.sidecarSwitched"\s*>([^<]*)<\/span/.exec(html);
        eq(
            inlineToast && inlineToast[1].replace(/\s+/g, " ").trim(),
            T.zh["toast.sidecarSwitched"],
            "[J133] index.html 内联 = zh 词条",
        );
        check(
            /capture again/.test(T.en["toast.sidecarSwitched"]) &&
                /refaire la capture/.test(T.fr["toast.sidecarSwitched"]),
            "[J133] en/fr 都带「发给他人需重新采集」",
        );
        for (const lang of ["zh", "en", "fr"])
            check(
                !/功能卡|设置页|future work|Settings|à venir|réglages/.test(
                    T[lang]["toast.sidecarSwitched"],
                ),
                `[J133] ${lang} toast.sidecarSwitched 无排期词、不指路设置页`,
            );
    }
    // 从 DOM 那一处起算(CSS 里也有 [data-gb="scale-confirm"] 选择器,不能作锚点)
    const scaleBlock =
        /<div class="sc-scrim" data-gb="scale-confirm"[\s\S]*?data-gb="scale-confirm-keep"[\s\S]{0,200}?<\/button>/.exec(
            html,
        );
    check(!!scaleBlock, "index.html 仍有缩放确认框");
    if (scaleBlock) {
        check(
            !/data-gb-todo/.test(scaleBlock[0]),
            "缩放确认框内零「词条待立」(正文/取消/保持三处均已立 key)",
        );
        check(
            /data-t="common\.cancel"/.test(scaleBlock[0]) &&
                /data-t="scale\.keep"/.test(scaleBlock[0]),
            "缩放确认框两钮走 common.cancel / scale.keep",
        );
    }
    check(
        /scale\.confirmBody/.test(appJs) &&
            /\{s\}/.test(T.zh["scale.confirmBody"]),
        "缩放确认正文由 scale.confirmBody 按 {s} 切三格填(applyI18n 会抹掉倒计时 span)",
    );

    // P3-8:嵌套预览沿用既有 scalePrev(回退到**进入预览前**的档位)
    check(
        /if \(!scaleTimer\) scalePrev = currentScale\(\);/.test(appJs),
        "倒计时进行中再次预览不得重新采样 scalePrev",
    );
}

// =============================================================================
log("=== ⑥ 分布图 rAF 补间(SL-203)===");

// 用户实测:Monitor 上了补间之后观感反超 Output。本卡把同一件(web/shared/dist-motion.js)
// 接到 Output 侧。补间器自身的行为断言已在 smoke-monitor ⑨ 节覆盖(同一件,不重复),
// 这里只守 Output 侧的**接线**与两条容易回头踩的纪律。
{
    const tm = readFileSync(join(ROOT, "web/output/tab-master.js"), "utf8");
    const html = readFileSync(join(ROOT, "web/output/index.html"), "utf8");

    check(
        /createDistMotion\(/.test(tm) &&
            /distMotion\.push\(rows, local\.chartHi\)/.test(tm),
        "renderDist 走补间器(不再每次重拼 innerHTML)",
    );
    check(!/distBarsHtml/.test(tm), "tab-master.js 里不再直接拼柱体");
    // 空闲零 rAF(05 §6.1):可见性两道闸必须与轨迹图**对称** —— 视图切到轨迹档、
    // 或 Tab1 不是当前页时不起 rAF。Output 的 scvb.params 仍以 25Hz 推着 render,
    // 少一道闸就是对着没人看的画面烧一条 60fps 循环。
    check(
        /currentChartMode\(\) === "distribution" && isPanelActive\(\)/.test(tm),
        "补间器的可见性闸 = 分布档 ∧ Tab1 在前台(与轨迹图对称)",
    );
    check(
        /getGlobalWidthPct:\s*\(\)\s*=>\s*readParam\("width"\)/.test(tm),
        "全局最大角度仍进几何(v5 P2-10:拧滑杆时分布图实时收拢/张开)",
    );

    // 几何**不许**进 CSS 过渡集 —— SL-192 在 Monitor 侧实测过:节点常驻之后
    // `transition: all` 会活过来,在补间下游再叠一层 ~300ms 低通,屏幕上的柱子追不上
    // 写入值(实测滞后 2.89 个百分点)。断言前先剥 CSS 注释:上面那段讲这个坑的
    // 注释里逐字写着 `transition: all`,不剥会把自己的注释当成回归。
    {
        // **先剥注释,再找规则体的 `}`**。反过来的话,注释里哪天出现一个 `}`
        // 就会把规则截断在半路,断言从此断在一段残缺文本上 —— 而它多半还是绿的。
        //
        // 另注:下面只断「过渡集里除了 opacity 没有别的」,**不**断「hover 淡出会动画」——
        // 高亮改的是 `data-hi`,那条路径走 rebuild()(整块 innerHTML 换新),新节点没有
        // 可过渡的旧计算值,这条 opacity 过渡其实一次都不会跑。断一个不成立的事实,
        // 等于把它写进合同。
        const stripped = html.replace(/\/\*[\s\S]*?\*\//g, "");
        const ruleOf = (sel) => {
            const i = stripped.indexOf(sel + " {");
            if (i < 0) return "";
            return stripped.slice(i, stripped.indexOf("}", i));
        };
        // 按括号深度拆逗号:深度 > 0 的逗号在函数记法内部(cubic-bezier / rgb / calc),
        // 不是过渡项之间的分隔符。
        const topLevelSplit = (s) => {
            const out = [];
            let depth = 0;
            let cur = "";
            for (const c of s) {
                if (c === "(") depth++;
                else if (c === ")") depth--;
                if (c === "," && depth === 0) {
                    out.push(cur);
                    cur = "";
                } else cur += c;
            }
            out.push(cur);
            return out;
        };
        for (const sel of [".dist-bar", ".dist-span"]) {
            const rule = ruleOf(sel);
            check(rule.length > 0, `找得到 ${sel} 的规则`);
            check(
                !/transition:\s*all/.test(rule),
                `${sel} 不用 transition: all(几何进过渡集会把 rAF 补间叠成 300ms 低通)`,
            );
            // 要断的性质是「过渡集里**只有** opacity」,所以用**白名单**(拆逗号,
            // 每段都必须是 opacity),不用黑名单 —— 黑名单永远漏一批:
            // translate / scale / rotate / padding 都不在里面,而且补不全。
            // 用 matchAll 收**每一条** transition 声明:后一条整体覆盖前一条,
            // 只看第一条的话 `transition: opacity .3s; transition: left .3s;` 会放行,
            // 而实际生效的正是 left。取到 `;` 为止,**不依赖尾分号** ——
            // 规则块最后一条声明省略分号是合法 CSS,依赖它会在合法写法上误红。
            // (`}` 是冗余兜底:`ruleOf` 已经切在 `}` 之前,这一路走不到它。)
            const decls = [...rule.matchAll(/transition:\s*([^;}]*)/g)].map(
                (m) => m[1].trim(),
            );
            // 拆的是**顶层**逗号:`cubic-bezier(0.2, 0.7, 0.2, 1)` 里的逗号不是分隔符。
            // 现在靠 `var(--ease)` 把它包着才没炸 —— 哪天有人把 `--ease` 内联成字面值
            // (tokens.css 里它就是这个 cubic-bezier),朴素的 `split(",")` 会切出四段、
            // 后三段过不了 opacity 判据 ⇒ **在合法 CSS 上误红**,失败文案还会打成
            // 「过渡集里有别的属性」。与刚修掉的「依赖尾分号」是同一类脆弱,换了个字符。
            const onlyOpacity = (d) =>
                topLevelSplit(d).every((s) => /^opacity\b/.test(s.trim()));
            check(
                decls.length > 0 && decls.every(onlyOpacity),
                `${sel} 的过渡集里只有 opacity、没有别的属性(实得 "${decls.join(" | ")}")`,
            );
        }
    }
}

// =============================================================================
log("=== ⑦ SL-241:复制版本切进去,分布图不许回落出厂默认 ===");
//
// 用户实测(Cubase 15 Pro,v5.6.2):复制版本后切到新版本,**声像显示全轨居中**,
// 一开始播放就正常。SL-211 把这一幕在 Tab2 修掉了(未冻结维度改读曲线段),
// SL-229 又给分布图补了**版本闸** —— 可病灶在**源**上:`copyVersion` 契约是
// 「零参数写入」(03 §5.3;生产路径由 `tests/host/test_host_harness.cpp` 的 `HOST SL-510` 钉),
// 引擎打印头又只驱动**当前激活版本**,于是刚复制出来还没播过的版本,那 63 个 id
// 装的就是出厂默认(pan 居中)。分布图一直只读参数面,所以它照旧全轨居中。
//
// 本组两层:(a) 读回链本身;(b) **mock/native 对拍** —— mock 原先每次切版本都现造
// 一帧带画像值的参数面,于是 preview 里这一幕根本重现不出来(mock 盖住真机的第五次)。
{
    const RB = await import(u("web/shared/readback.js"));

    // ---- (a) 读回链(纯函数;口径逐条即 J78「显示的是该维度的权威」)
    const segCh = {
        ch: 1,
        segments: [
            { t0S: 0, t1S: 10, pan: -70, volDb: -3, origin: "auto" },
            { t0S: 10, t1S: 20, pan: 40, volDb: 2, origin: "auto" },
        ],
    };
    const NONE = { pan: false, vol: false };
    const BOTH = { pan: true, vol: true };
    eq(
        RB.readbackSegsOf(segCh, BOTH, true, 0),
        { pan: null, vol: null, manual: null },
        "(a1) 冻结维度 ⇒ 回落参数面([J85])",
    );
    eq(
        RB.readbackSegsOf(segCh, NONE, true, 0).pan.pan,
        -70,
        "(a2) 未冻结 + 输出 ON + 播放头在曲线之前 ⇒ 首段(= 切进版本还没播放那一档)",
    );
    eq(
        RB.readbackSegsOf(segCh, NONE, true, 15).pan.pan,
        40,
        "(a3) 播放头落在第二段内 ⇒ 第二段",
    );
    eq(
        RB.readbackSegsOf(segCh, NONE, false, 15).pan,
        null,
        "(a4) 输出 OFF(跟随宿主)⇒ 回落参数面(SL-211 复审终轮③a 裁定)",
    );
    eq(
        RB.readbackSegsOf(null, NONE, true, 0),
        { pan: null, vol: null, manual: null },
        "(a5) 段表为空 ⇒ 参数面",
    );
    const manualSeg = {
        ch: 1,
        segments: [
            { t0S: 0, t1S: 999, pan: 12, volDb: 1, origin: "user_edited" },
        ],
    };
    eq(
        RB.readbackSegsOf(manualSeg, NONE, false, 500).pan?.pan,
        12,
        "(a6) 手动常值段优先于输出档(05 §2.2「读回值同样取自该段」)",
    );
    // 逐维分叉:只冻 pan 时 vol 仍读段(一次算两维不能把两维的位混掉)。
    eq(
        [
            RB.readbackSegsOf(segCh, { pan: true, vol: false }, true, 0).pan,
            RB.readbackSegsOf(segCh, { pan: true, vol: false }, true, 0).vol
                .volDb,
        ],
        [null, -3],
        "(a7) 只冻 pan ⇒ pan 走参数面、vol 仍走段",
    );
    // `manual` 回出的就是命中的手动常值段本身 —— Tab2 行上那枚标与这条链同判定。
    eq(
        RB.readbackSegsOf(manualSeg, NONE, true, 0).manual?.pan,
        12,
        "(a8) 命中手动常值段时 manual 回出该段(行上的标与读回链必然同判定)",
    );
    eq(
        RB.readbackSegsOf(segCh, NONE, true, 0).manual,
        null,
        "(a8) 纯 auto 段表 ⇒ manual 为 null",
    );
    // [J131] / SL-180:拖过音量卡箍的轨 = 多段 user_edited、每段带 `manualVol` 标记、pan 仍是曲线 ⇒
    // **逐维**判定:vol 读手动常值(不看输出档),pan 按播放头读曲线段(两维共用一个判定时 pan 会读成首段)。
    // [SL-548] / J162 起「哪一维是手动」看段上的显式标记(§2.8 `manualPan` / `manualVol`),不再按值推断。
    const volManual = {
        ch: 1,
        segments: [
            {
                t0S: 0,
                t1S: 10,
                pan: -70,
                volDb: -9,
                origin: "user_edited",
                manualVol: true,
            },
            {
                t0S: 10,
                t1S: 20,
                pan: 40,
                volDb: -9,
                origin: "user_edited",
                manualVol: true,
            },
        ],
    };
    eq(
        [
            RB.readbackSegsOf(volManual, NONE, true, 15).pan.pan,
            RB.readbackSegsOf(volManual, NONE, true, 15).vol.volDb,
        ],
        [40, -9],
        "(a9) vol 手动、pan 曲线 ⇒ pan 取播放头所在段(不是首段)",
    );
    eq(
        [
            RB.readbackSegsOf(volManual, NONE, false, 15).pan,
            RB.readbackSegsOf(volManual, NONE, false, 15).vol.volDb,
        ],
        [null, -9],
        "(a9) 输出 OFF:pan 回落参数面、vol 手动常值不看输出档",
    );
    check(
        RB.readbackSegsOf(volManual, NONE, true, 15).manual !== null,
        "(a9) 任一维手动 ⇒ 行上的「手动接管」标仍亮",
    );
    // [SL-548] (a10) **pan 各段全等 + 只接管了 vol** ⇒ pan **不**算手动。这是 #302「已知近似」那两格
    // 翻过来的样子(变更文档 `20260928-sl548-manual-dim-marker.md`):按值推断时 pan 也命中,输出 OFF
    // 时 pan 读回停在段值;现在判据只看标记,pan 回落参数面(跟宿主)。
    // native 同款格:`tests/core/test_viz_plane.cpp`「DistReadback:[SL-548] …」用例 (a)。
    const panFlat = {
        ch: 1,
        segments: [
            {
                t0S: 0,
                t1S: 10,
                pan: 0,
                volDb: -9,
                origin: "user_edited",
                manualPan: false,
                manualVol: true,
            },
            {
                t0S: 10,
                t1S: 20,
                pan: 0,
                volDb: -9,
                origin: "user_edited",
                manualPan: false,
                manualVol: true,
            },
        ],
    };
    eq(
        RB.manualDimOf(panFlat, "pan"),
        null,
        "(a10) pan 各段全等但只带 vol 标记 ⇒ pan 不算手动常值(按值推断时这里命中)",
    );
    eq(
        RB.readbackSegsOf(panFlat, NONE, false, 15).pan,
        null,
        "(a10) 输出 OFF ⇒ pan 回落参数面(按值推断时停在段值)",
    );
    check(
        RB.readbackSegsOf(panFlat, NONE, false, 15).vol === panFlat.segments[0],
        "(a10) vol 那一维仍是手动常值(不看输出档)",
    );
    // (a11) 空表上的接管 = 单段、只带被拖那一维的标记:另一维是默认值,不算手动。
    const emptyTakeover = {
        ch: 1,
        segments: [
            {
                t0S: 0,
                t1S: 999,
                pan: 0,
                volDb: -9,
                origin: "user_edited",
                manualPan: false,
                manualVol: true,
            },
        ],
    };
    eq(
        [
            RB.manualDimOf(emptyTakeover, "pan"),
            RB.manualDimOf(emptyTakeover, "vol") === emptyTakeover.segments[0],
        ],
        [null, true],
        "(a11) 单段只带 vol 标记 ⇒ 只有 vol 算手动(兼容判据不越权)",
    );
    // (a12) 判据只看标记、不比值;任一段缺标记 ⇒ 不算。
    const valsDiffer = {
        ch: 1,
        segments: [
            { ...volManual.segments[0] },
            { ...volManual.segments[1], volDb: -3 },
        ],
    };
    check(
        RB.manualDimOf(valsDiffer, "vol") === valsDiffer.segments[0],
        "(a12) 每段都带 vol 标记 ⇒ vol 算手动,哪怕各段值不等(判据里没有值比较)",
    );
    const oneUnmarked = {
        ch: 1,
        segments: [
            { ...volManual.segments[0] },
            { ...volManual.segments[1], manualVol: false, locked: true },
        ],
    };
    eq(
        RB.manualDimOf(oneUnmarked, "vol"),
        null,
        "(a12) 任一段缺 vol 标记(被 set_values 过 / 新分析段混入)⇒ vol 不算手动",
    );
    // (a13) 旧工程兼容:整表一个标记都没有。单段 user_edited ⇒ 两维都算((a6)(a8) 的 manualSeg
    // 就是这个形状);多段 user_edited、值全等但无标记 ⇒ 都不算(兼容判据只认单段)。
    eq(
        [
            RB.manualDimOf(manualSeg, "pan") === manualSeg.segments[0],
            RB.manualDimOf(manualSeg, "vol") === manualSeg.segments[0],
        ],
        [true, true],
        "(a13) 旧工程:单段 user_edited、无标记 ⇒ 两维都算手动",
    );
    const legacyMulti = {
        ch: 1,
        segments: [
            { t0S: 0, t1S: 10, pan: 0, volDb: -9, origin: "user_edited" },
            { t0S: 10, t1S: 20, pan: 0, volDb: -9, origin: "user_edited" },
        ],
    };
    eq(
        RB.manualConstantOf(legacyMulti),
        null,
        "(a13) 多段 user_edited、值全等、无标记 ⇒ 不算手动(兼容判据只认单段)",
    );

    // ---- (b) mock/native 对拍:复制版本 → 切过去,参数面必须是**出厂默认**
    const sl241 = await openSession("fixture=fifteen-tracks");
    const panId = (v, ch) => `v${v}_t${String(ch).padStart(2, "0")}_pan`;
    const heads = [1, 2, 3];

    // 前置:V1 的参数面本来是有画像值的(否则下面那条「V2 全 0」空绿)。
    const v1Pans = heads.map((ch) => sl241.store.params.values[panId(1, ch)]);
    check(
        v1Pans.some((x) => Number.isFinite(x) && x !== 0),
        `前置:V1 参数面有非默认 pan(实得 ${JSON.stringify(v1Pans)})`,
    );

    await sl241.bridge.copyVersion(1, 2);
    await sl241.bridge.setVersionActive(2);
    await sleep(120);

    const v2Pans = heads.map((ch) => sl241.store.params.values[panId(2, ch)]);
    check(
        v2Pans.every((x) => x === 0),
        `(b1) 切到刚复制出来的 V2:参数面是出厂默认 pan=0(实得 ${JSON.stringify(v2Pans)})` +
            " —— 契约「copyVersion 零参数写入」+「打印头只驱动激活版」的直接后果;" +
            "mock 原先现造一帧画像值,这一条即红",
    );

    // 而**段表**带着复制过来的真曲线 —— 这就是分布图该读的那一份。
    // 与 (b3) 同理:对**所有**轨取 some(),不押宝 ch1 —— 段值是按 version 播种的伪随机,
    // 单看一轨恰好取整到 0 就误红。
    const segChans = (sl241.store.segments || {}).channels || [];
    check(
        segChans.length > 0 &&
            segChans.some(
                (c) =>
                    c &&
                    (c.segments || []).some(
                        (sg) => Number.isFinite(sg.pan) && sg.pan !== 0,
                    ),
            ),
        // 措辞留意:这里钉的是「V2 段表存在且带非零 pan」,**不是**「copyVersion 深拷了
        // src 的曲线」—— mock 的 copyVersion 走 regenerateSegments 现生成 dst 那一版的
        // 种子曲线,与契约 §1.11 的深拷贝并不一致(基线如此,非本卡引入)。本卡只需要
        // 「段表里有真值可读」这一条(#159 复审【建议】4)。
        "(b2) 切版本同拍到达的段表里有 V2 的曲线(非零 pan)—— 读回真源就在手边",
    );

    // 用读回链把两者串起来:输出 ON 时,分布图该显示的是**段**的 pan,不是参数面的 0。
    // 对**所有**已连接轨取,不押宝某一轨:段值是按 version 播种的伪随机,
    // 单看 ch1 的首段恰好取整到 0 就会误红(#159 复审【建议】5)。
    const shownPans = segChans.map((c) => {
        const seg = RB.readbackSegsOf(c, NONE, /*outputOn=*/ true, 0).pan;
        return seg ? seg.pan : null;
    });
    check(
        shownPans.length > 0 &&
            shownPans.some((p) => Number.isFinite(p) && p !== 0),
        `(b3) 读回链在「刚切进 V2、还没播放」这一刻给出曲线值而非居中(实得 ${JSON.stringify(shownPans.slice(0, 5))}…)`,
    );

    // 切回 V1:它自己那一份参数面必须原样还在(按版本存,不是每次现造)。
    await sl241.bridge.setVersionActive(1);
    await sleep(120);
    eq(
        heads.map((ch) => sl241.store.params.values[panId(1, ch)]),
        v1Pans,
        "(b4) 切回 V1:参数面还是 V1 自己那一份(按版本存的往返)",
    );

    // (b5) 全局三件**不跟版本走**(#159 复审【重要】1):native 侧 width / ms_balance /
    // lead_select 没有 v{n}_ 前缀、版本无关,打印头也不碰。整帧按版本存会造出
    // 「V1 拧到 130 → 切 V2 打回 100 → 切回 V1 又变 130」这种真机没有的往返。
    await sl241.bridge.beginParamGesture("width");
    await sl241.bridge.setParam("width", 130);
    await sl241.bridge.endParamGesture("width");
    await sleep(120);
    eq(
        sl241.store.params.values.width,
        130,
        "(b5) 前置:V1 上全局 width 拧到 130",
    );
    await sl241.bridge.setVersionActive(2);
    await sleep(120);
    eq(
        sl241.store.params.values.width,
        130,
        "(b5) 切到 V2:全局 width 不跟版本走(打回 100 即红)",
    );
    await sl241.bridge.setVersionActive(1);
    await sleep(120);
    eq(
        sl241.store.params.values.width,
        130,
        "(b5) 切回 V1:全局 width 仍是 130",
    );
    sl241.session.stop();
}

// =============================================================================
log("=== ⑧ SL-251/J93:hostEcho 闪烁(灭侧迟滞)+ 图表卡摘出 + 参数卡改徽标 ===");
//
// 用户实测(v5.6.3):播放时整体调整页很多设置变暗、包括下面的图表,然后开始闪烁。
// 定谳:压暗判据原先是 `hostEcho && (now - hostEchoAt < 600)`。第一项是**最近一帧的
// 原始布尔**,被每一帧 scvb.params 覆写 —— 一帧 false 就瞬间打掉,零缓冲;而帧本身
// **当时**是「值变了才发」([SL-251] 当时的口径;[SL-400] 起「回声位翻转」也发帧,见
// `src/output/BridgeArgs.h::planParamsFrame`),于是「宿主还在写、我们的值恰好平着」时
// 也会误熄。页面级探针实测四张卡各 1.3 次/秒翻转。J93 三裁:①灭侧加迟滞 ②图表卡摘出
// ③三张参数卡改徽标。
{
    const HE = await import(u("web/shared/host-echo.js"));

    // ---- (a) 闩锁纯函数:亮立刻、熄延迟,且**不看** hostEcho 那一位
    const T0 = 1_000_000;
    eq(HE.hostEchoOn({}, T0), false, "(a1) 从未收到 true 帧 ⇒ 不亮");
    eq(HE.hostEchoOn({ hostEchoAt: 0 }, T0), false, "(a2) at=0 当作从未收到");
    eq(
        HE.hostEchoOn({ hostEchoAt: T0 }, T0),
        true,
        "(a3) 刚收到 true 帧 ⇒ 立刻亮(信息不迟到)",
    );
    eq(
        HE.hostEchoOn(
            { hostEchoAt: T0 },
            T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS - 1,
        ),
        true,
        "(a4) 释放窗口内 ⇒ 保持亮",
    );
    eq(
        HE.hostEchoOn({ hostEchoAt: T0 }, T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS),
        false,
        "(a5) 越过释放窗口 ⇒ 熄(一次性,不抖)",
    );
    // ★ 本卡的核心:**一帧 false 不许打断**。这一条正是闪烁的机理,也是唯一能把
    // 「快通道」钉死在纯函数层的断言 —— hostEcho:false 根本不进判据。
    eq(
        HE.hostEchoOn({ hostEcho: false, hostEchoAt: T0 }, T0 + 100),
        true,
        "(a6) ★ 中间来一帧 hostEcho:false ⇒ **仍然亮**(退回旧判据即红)",
    );
    check(
        HE.HOST_ECHO_RELEASE_STOPPED_MS > HE.HOST_ECHO_FRESH_MS,
        `(a7) 释放窗口必须比新鲜度窗口宽(实得 ${HE.HOST_ECHO_RELEASE_STOPPED_MS} vs ${HE.HOST_ECHO_FRESH_MS})`,
    );

    // ---- (a8..a14) [SL-270] 释放窗口按**走带态**分两档
    //
    // 用户实测(v5.6.5):① 停走后徽标还挂着近两秒;② 快速起停会让徽标在**播放中途**
    // 消失。SL-270 当时判 ② 是 ① 的另一面(按停那一刻闩锁还剩一大截,立刻重按播放,
    // 这一截残余在新的一段播放里走完),修法是停走用短窗口、播放中用长窗口。
    // ⚠ [SL-356] 事后实测:① 修掉了,② **没有**(v5.6.7 用户原话见下面 (a15..a20) 那组)。
    //   所以本组守的是「两档确实分开」这件事本身,别再把它读成「② 已经被本组钉住了」。
    //
    // 本组同时是**删除式判据**。哪条拦哪种退化,逐种写清(原先只写了「(a10)(a11) 必有
    // 一条红」,而那只对其中一种退化成立):
    //   • 退回**停走档**单窗口(忽略第三个实参 ⇒ 恒 900):(a10) 红;
    //   • 退回**任何比停走档宽**的单窗口(播放档 2500、或 SL-251 的历史值 2000):
    //     (a12) 红 —— 停走时越过 900 却还亮着;(a10)(a11) 在 2000 这一档下都是绿的;
    //   • 退化成「播放中永不熄」:(a11) 红。
    // ⚠ [SL-394] (a8)(a9)(a10)(a11) 这四条钉的是**播放档窗口**,而那一档已整条删除。
    // 用户 v5.6.12 回验 B29:自动化一整句基本平直时徽标中途不显示 —— 根因不是窗口不够宽,
    // 是「窗口」这条思路的前提被 native 否掉了(`emitParams` 值没变就不发帧,窗口取多宽
    // 都会到期)。所以判据换成**播放期闩锁**,下面按新口径重写这四条。
    // **没有删断言**:每一条都有等价或更强的新形态,一一对位见各条的编号后缀。
    eq(
        [HE.hostEchoReleaseMs(false), HE.hostEchoReleaseMs(true)],
        [HE.HOST_ECHO_RELEASE_STOPPED_MS, HE.HOST_ECHO_RELEASE_STOPPED_MS],
        "(a8/a9) ★ 释放窗口只剩**一档**:`wide` 已是有意的恒等,两档制不得复活",
    );
    check(
        HE.HOST_ECHO_RELEASE_PLAYING_MS === undefined,
        "(a9b) ★ 播放档常量必须**不存在** —— 留一个没人读的窗口常量就是 SL-357 `slowStateEcho` 那种死开关",
    );
    // (a10) 的新形态:播放中越过停走档仍亮,但**理由换了** —— 靠闩锁,不靠更宽的窗口。
    // 时间取 `T0 + 停走档 × 10`(9 秒):旧的播放档 2500 也早就到期了,所以这一条现在
    // 同时钉住「不是偷偷换了个更大的窗口」。
    eq(
        HE.hostEchoVisible(
            {
                params: { hostEchoAt: T0 },
                playhead: { isPlaying: true },
                playingAt: T0,
                playbackStartedAt: T0 - 1,
            },
            T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 10,
        ),
        true,
        "(a10) ★ 播放中 + 本次播放里写过 ⇒ 越过停走档 10 倍仍亮(靠闩锁,不靠宽窗口)",
    );
    // (a11) 的新形态:闩锁**不是**「播放中永不亮」的免死金牌 —— 本次播放**没**写过就不亮。
    // 旧 (a11) 断的是「播放中越过 2500 才熄」,那条随窗口一起没了;
    // 它防的退化(「播放中永不熄」)由这一条接住:同样在播放中,只把写入时刻挪到本次播放**之前**。
    eq(
        HE.hostEchoVisible(
            {
                params: { hostEchoAt: T0 },
                playhead: { isPlaying: true },
                playingAt: T0 + 5000,
                playbackStartedAt: T0 + 5000, // 本次播放晚于那次写
            },
            T0 + 5000 + HE.HOST_ECHO_RELEASE_STOPPED_MS,
        ),
        false,
        "(a11) ★ 播放中但**本次播放没写过** ⇒ 越过停走档即熄(闩锁不是「播放中永不熄」)",
    );
    // 「取窄档就立刻按窄档结算」:同一个 `at`、同一个 `now`,只因取了窄档就该熄 ——
    // 一个窗口打天下的实现在这里必然给 true。
    // ⚠ [SL-356] 上一版这条写的是「② 的直接还原……残余不带进下一段播放」,**言过其实**:
    //   它只断 `hostEchoOn` 拿到窄档之后怎么算,断不到「什么时候才该拿窄档」,而 ② 的
    //   真因恰恰在后者(走带态零迟滞)。② 的用户可见结果归 (a18) / ⑪(a)。
    eq(
        HE.hostEchoOn(
            { hostEchoAt: T0 },
            T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS + 1,
            false,
        ),
        false,
        "(a12) ★ 取到窄档就按窄档结算(越过 900ms 即熄)—— 一个窗口打天下的实现在这里给 true",
    );
    // [PR 178 复审【建议】3] 「不在播放」与「还不知道走带态」**不是同一件事**,不许压成
    // 同一个 false:`store.playhead` 的初值是 null,直接取 isPlaying 会让走带态未知时的
    // 窗口从 SL-251 的 2000ms 收窄到 900ms,而 SL-251 修的抖恰恰靠「窗口比宿主两次写之间
    // 的间隔宽」压住 —— 收窄就可能把它原样放回来,且回来的形态与 SL-251 逐字相同。
    // ★ 删除式:把函数退回 `!!(store && store.playhead && store.playhead.isPlaying)`,
    //   后两项变 false,(a13) 当场红。
    eq(
        [
            HE.hostEchoUseWideWindow({ playhead: { isPlaying: true } }),
            HE.hostEchoUseWideWindow({ playhead: { isPlaying: false } }),
            HE.hostEchoUseWideWindow({ playhead: null }),
            HE.hostEchoUseWideWindow(null),
            // [PR 178 复审第四轮] `playhead` 在场却没有 `isPlaying` —— 契约面不可达
            // (native 两侧与 mock 都无条件写该字段),但它是「未知」不是「停走」,
            // 判据必须与头注那句「未知 ⇒ 宽档」逐字相符。
            // ★ 删除式:退回 `!!ph.isPlaying`,这一项变 false,本条当场红。
            HE.hostEchoUseWideWindow({ playhead: {} }),
        ],
        [true, false, true, true, true],
        // [SL-356] 第二项(明确停走 ⇒ 窄档)在这里之所以仍是 false:store 里没有
        // `playingAt`,语义 = 本会话从未观测到「非停走」的一帧 = 一直停着,窄档正是
        // 对的那一档。「明确停走 + 刚停不到去抖窗」那一格另有 (a17) 钉着。
        "(a13) ★ 走带态**未知**并进宽档(playhead 缺席/为空/无 isPlaying ⇒ true);明确停走(且已停满会话)才走窄档",
    );
    // (a13) 的用户可见后果:走带态还没到过页面时,徽标不会在 900ms 就熄。
    // [SL-394] 这一档此前靠「未知取宽档(2500ms)」实现,宽档删掉之后由
    // `hostEchoVisible` 里那条显式的 ⓪ 分支接住 —— 少了它,未知态会**静默**退到 900ms,
    // 正是 PR 178【建议】3 提防的那一幕。★ 删除式:删掉 ⓪ 分支,本条当场红。
    eq(
        HE.hostEchoVisible(
            { params: { hostEchoAt: T0 } }, // 一帧 playhead 都还没到
            T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 10,
        ),
        true,
        "(a14) ★ 首帧 playhead 之前:越过停走档 10 倍仍亮(未知不当停走处理)",
    );
    // (a14) 的反面:从未收到过宿主写 ⇒ 无论走带态如何都不亮。
    // 少了这一条,「⓪ 分支恒 true」这种退化会让徽标在**任何**未知态下常亮。
    eq(
        HE.hostEchoVisible({ params: { hostEchoAt: 0 } }, T0),
        false,
        "(a14b) ★ 从未观测到宿主写 ⇒ 不亮(⓪ 分支不得恒真)",
    );
    // (a14c) [SL-394 复审⑤] ⓪ 的「未知」必须与 `hostEchoUseWideWindow` **同一条判据**:
    // `playhead` **在场却没有 `isPlaying`** 也算未知(契约面不可达,但头注是这么写的,
    // 代码要与它逐字相符)。上一版 ⓪ 只判 `!store.playhead`,比头注窄一格 —— 这一档会
    // 静默落到 900ms 窗口。★ 删除式:把 `transportUnknown` 退回 `!ph`,本格当场红。
    eq(
        [
            HE.transportUnknown({}),
            HE.transportUnknown({ playhead: null }),
            HE.transportUnknown({ playhead: {} }),
            HE.transportUnknown({ playhead: { isPlaying: false } }),
            HE.transportUnknown({ playhead: { isPlaying: true } }),
        ],
        [true, true, true, false, false],
        "(a14c) ★ transportUnknown:缺席 / null / 无 isPlaying ⇒ 未知;有布尔 isPlaying ⇒ 已知",
    );
    eq(
        HE.hostEchoVisible(
            { params: { hostEchoAt: T0 }, playhead: {} },
            T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 10,
        ),
        true,
        "(a14d) ★ playhead 在场但无 isPlaying(未知)⇒ 越过停走档 10 倍仍亮",
    );

    // ---- (a21..a25) [SL-394] 播放期闩锁:B29 的新口径 -------------------------
    //
    // 用户 v5.6.12 回验 B29 原话:整体调整页卡头的宿主自动化小图标**有时不显示** ——
    // 自动化长时间基本无变化(比如一整句)时,靠回声驱动的保持期一过就熄灭。
    // 用户裁定(2026-09-10):「改成跟变暗那里一样的思路,播放就出现」。
    //
    // ⚠ 本组与 (a15..a20) 的分工:那一组守「走带态去抖」(SL-356),本组守「播放期闩锁」
    // (SL-394)。两者都能让徽标在播放中不灭,但**治的是不同的路**:去抖治「一帧假的
    // isPlaying:false」,闩锁治「宿主一整句不写」。删除式各删各的,互不顶替 —— 这一点
    // 下面 (a25) 专门钉住。
    {
        const play = (startedAt, atMs, playingAt) => ({
            params: { hostEchoAt: atMs },
            playhead: { isPlaying: true },
            playingAt,
            playbackStartedAt: startedAt,
        });
        // (a21) 核心:播放中 + 本次播放里写过一次 ⇒ **5 秒平直不灭**(卡面点名的那一格)。
        // 5000ms 远超停走档 900,也超过被删掉的播放档 2500 —— 任何窗口制实现都会在此熄灭。
        const flat = [];
        for (let t = 0; t <= 5000; t += 250) {
            flat.push(HE.hostEchoVisible(play(T0, T0 + 10, T0 + t), T0 + t));
        }
        check(
            flat.every(Boolean),
            `(a21) ★ 播放中 + 一次写 ⇒ 5s 平直全程不灭(实得 ${flat.filter(Boolean).length}/${flat.length} 帧亮)`,
        );
        // (a22) 停止 ⇒ ≤1s 熄灭(卡面点名)。这里直接算**上界**:熄灭时刻 =
        // max(停走+去抖, 写入+停走档),两项都 ≤ 停走+900,故恒 ≤ 1s。
        check(
            HE.HOST_ECHO_TRANSPORT_HOLD_MS <= 1000 &&
                HE.HOST_ECHO_RELEASE_STOPPED_MS <= 1000,
            `(a22) ★ 停止后 ≤1s 熄灭的算术保证:去抖 ${HE.HOST_ECHO_TRANSPORT_HOLD_MS}ms 与` +
                ` 停走档 ${HE.HOST_ECHO_RELEASE_STOPPED_MS}ms 都必须 ≤1000ms`,
        );
        // (a23) 事件流先后不保证:写入比本段播放起点**早一点**也算「本次播放里写过」,
        // 否则每次起播都会先灭一下(用户裁定里「不闪」当场破)。
        eq(
            [
                // 早 1ms:在宽限内 ⇒ 亮
                HE.hostEchoVisible(
                    play(T0, T0 - 1, T0),
                    T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 3,
                ),
                // 早 (停走档-1)ms:仍在宽限内 ⇒ 亮
                HE.hostEchoVisible(
                    play(T0, T0 - (HE.HOST_ECHO_RELEASE_STOPPED_MS - 1), T0),
                    T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 3,
                ),
                // 早 (停走档+1)ms:出宽限 ⇒ 回落窗口 ⇒ 该熄
                HE.hostEchoVisible(
                    play(T0, T0 - (HE.HOST_ECHO_RELEASE_STOPPED_MS + 1), T0),
                    T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS * 3,
                ),
            ],
            [true, true, false],
            // [SL-394 复审②] 宽限量与 `HOST_ECHO_RELEASE_STOPPED_MS` **取齐**(同一个常量),
            // 不再用走带去抖那一档:两个量回答的是不同的问题(一个是「走带抖动该吸收多久」,
            // 一个是「一笔写多久之内还算数」),而这里问的是后者。取齐之后,
            // 「起播前那一笔写还算不算本次播放」与「停走后它还亮多久」用的是同一把尺子。
            "(a23) ★ 起点宽限恰为停走档:早于它算本次播放、超出即不算(两侧边界各一格)",
        );
        // (a24) 记账口径:新的一段播放才刷新起点,同一段里的抖动**不**刷新。
        // 记反了(每帧都刷新)⇒ `at >= start` 恒假 ⇒ 闩锁永不生效,(a21) 会红。
        // [SL-394 复审] 签名多了 `prevPlayhead`(第三参):新的一段只能由**明确停走 → 播放**
        // 这个转换开启,而转换只有拿上一帧才看得出来。
        const PLAY = { isPlaying: true };
        const STOP = { isPlaying: false };
        eq(
            [
                // 本会话第一段(prevStartedAt=0)⇒ 开新段
                HE.playbackStartedAt(0, 0, null, PLAY, T0),
                // 同一段里继续播 ⇒ 沿用
                HE.playbackStartedAt(T0, T0 + 33, PLAY, PLAY, T0 + 66),
                // 明确停走 ⇒ 沿用(不清零,否则「停→立刻再播」会闪)
                HE.playbackStartedAt(T0, T0, PLAY, STOP, T0 + 100),
                // 明确停走**满去抖窗**后再播 ⇒ 开新段
                HE.playbackStartedAt(
                    T0,
                    T0,
                    STOP,
                    PLAY,
                    T0 + HE.HOST_ECHO_TRANSPORT_HOLD_MS,
                ),
                // 停走但**没满**去抖窗就回来(SL-356 那一幕)⇒ 同一段
                HE.playbackStartedAt(T0, T0 + 400, STOP, PLAY, T0 + 460),
                // 走带态未知(无 isPlaying)⇒ 不算停走,与 transportPlayingAt 同口径
                HE.playbackStartedAt(T0, T0 + 33, PLAY, {}, T0 + 66),
            ],
            [T0, T0, T0, T0 + HE.HOST_ECHO_TRANSPORT_HOLD_MS, T0, T0],
            "(a24) ★ 起点记账:第一段开、同段沿用、停走不清零、停满去抖再播才开新段、假停走不开、未知不当停走",
        );
        // (a24b) ★ **时间空洞不得开新段**(复审【行为错】①)。`scvb.playhead` 断流的路子
        // 有好几条且都与走带无关(面板切走整帧丢弃 / 载荷逐帧相同被两道去重挡掉 /
        // 消息线程堵住几帧挤着晚到)。按「距上次非停走多久」判的话,断流之后那一帧
        // `isPlaying:true` 会开出新段 ⇒ 起点跑到宿主那次写之后 ⇒ 闩锁当场掉。
        // ★ 删除式:把判据退回「!prev || now - prev >= HOLD ⇒ now」,本格当场红。
        eq(
            [
                // 断流 2s(上一帧仍是**播放**)⇒ 同一段,起点不动
                HE.playbackStartedAt(T0, T0, PLAY, PLAY, T0 + 2000),
                // 断流 30s 也一样
                HE.playbackStartedAt(T0, T0, PLAY, PLAY, T0 + 30000),
                // 上一帧是**未知**(不是明确停走)⇒ 同样不开新段
                HE.playbackStartedAt(T0, T0, {}, PLAY, T0 + 2000),
            ],
            [T0, T0, T0],
            "(a24b) ★ playhead 断流(2s / 30s / 上一帧未知)**不得**开新段 —— 断流期间保持闩锁",
        );
        // (a25) 闩锁与去抖**互不顶替**:把去抖拆掉(playingAt 记成 0 = 从未非停走)之后,
        // 一帧明确停走就该按停走结算 —— 闩锁不该把它救回来。
        // 少了这一格,「闩锁在停走时也生效」这种过宽实现会让 (a19)「真停 ≤900ms 熄灭」
        // 变成永不熄,而那一半是用户已经确认对的。
        eq(
            HE.hostEchoVisible(
                {
                    params: { hostEchoAt: T0 },
                    playhead: { isPlaying: false },
                    playingAt: 0,
                    playbackStartedAt: T0,
                },
                T0 + HE.HOST_ECHO_RELEASE_STOPPED_MS,
            ),
            false,
            "(a25) ★ 明确停走(且已停满会话)⇒ 闩锁不生效,按停走档熄灭",
        );
    }

    // ---- (a15..a20) [SL-356] 走带态**去抖**
    //
    // 用户实测(v5.6.7)原话:「停播后徽标及时熄灭没问题;但快速起停几次,播放中徽标
    // 还是会中途消失」—— SL-270 的两档只给了**熄侧**迟滞(亮立刻、熄延迟挂在
    // `hostEchoAt` 上),**走带态那一头一点迟滞都没有**:`hostEchoUseWideWindow` 上一版是
    // 「当前这一帧 isPlaying」的纯函数,一帧 false 就把释放窗口从 2500 瞬间收到 900。
    // 而播放中「距最后一次宿主写入超过 900ms」完全正常(2500 那一档就是为它设的),
    // 于是那一帧 false 到达的**当拍**徽标就熄 —— 与走带真的停没停无关。
    //
    // 本组的删除式(逐种退化各跑过一次,下面是**实测**读数,不是推断):
    //   • 拆掉去抖(`hostEchoUseWideWindow` 退回 `!ph || ph.isPlaying !== false`):
    //     (a17) 实得 [false,false,false]、(a18) 首次熄灭 **+924ms** ⇒ 两条红,别的全绿;
    //   • 记账反向(`transportPlayingAt` 连停走帧也刷新时刻):(a16) 实得
    //     [T0, T0+100, …] 第二项漂、(a19) 实得 **[900, -1, -1]** ⇒ 两条红。
    //     ⚠ **[SL-394 复测:这一条的读数与形态都翻了向。]** 旧记录写「2520 / 2220 / 1620ms
    //     ⇒ 退回**播放档**才熄,不是永不熄」—— 那是**播放档窗口还在**的年代量的:兜底那一拍
    //     (`hostEchoTimerWide`,排在 at+2550)把它接住了,所以只是「熄得晚」。那个窗口随
    //     SL-394 一起删掉之后没有那一拍了,退化形态变成**永不熄**(后两格的 -1);第一格恰好
    //     卡在 `<= 900` 的等号上仍绿。**别再照旧把 -1 读成「另一种可能的红法」** —— 现在它
    //     就是这一种的实测值。(复测:注入 `transportPlayingAt` 恒刷新 → 实得上面那三个数,
    //     复原后本组回绿。)
    //   • 去抖窗口放宽:**恰好 = 停走档(900)时只有 (a15) 红**,(a19) 三格算出来正好
    //     卡在 `<= 900` 的等号上仍绿;放到 1000 才是 (a15)+(a19) 同红(实得 900 / 1020 /
    //     1020ms)。所以 (a15) 不是 (a19) 的重复,它守的是 (a19) 守不到的那一个边界点。
    check(
        HE.HOST_ECHO_TRANSPORT_HOLD_MS < HE.HOST_ECHO_RELEASE_STOPPED_MS,
        `(a15) ★ 去抖窗口必须**窄于**停走档 —— 这是「停播后仍及时熄灭」(用户已确认对的` +
            `那一半)的算术保证:熄灭时刻 = max(停走时刻+去抖, 最后一次宿主写入+停走档)` +
            ` <= 停走时刻+停走档(实得 ${HE.HOST_ECHO_TRANSPORT_HOLD_MS} vs ${HE.HOST_ECHO_RELEASE_STOPPED_MS})`,
    );
    eq(
        [
            HE.transportPlayingAt(0, { isPlaying: true }, T0),
            HE.transportPlayingAt(T0, { isPlaying: false }, T0 + 100),
            HE.transportPlayingAt(T0, null, T0 + 100),
            HE.transportPlayingAt(T0, {}, T0 + 100),
            HE.transportPlayingAt(0, { isPlaying: false }, T0),
        ],
        [T0, T0, T0 + 100, T0 + 100, 0],
        "(a16) ★ 记账口径:非停走的一帧(播放中 / 走带态未知)刷新时刻,明确停走沿用旧值" +
            "(与 hostEchoUseWideWindow 第一条分支同口径 —— 把「未知」算成停走会冻住时间戳)",
    );
    eq(
        [
            // 刚停走一帧(33ms):还在去抖窗内 ⇒ **仍取宽档**
            HE.hostEchoUseWideWindow(
                { playhead: { isPlaying: false }, playingAt: T0 },
                T0 + 33,
            ),
            // 连续停走满去抖窗 ⇒ 收窄
            HE.hostEchoUseWideWindow(
                { playhead: { isPlaying: false }, playingAt: T0 },
                T0 + HE.HOST_ECHO_TRANSPORT_HOLD_MS,
            ),
            // 记账为 0 = 本会话从未观测到非停走的一帧 = 一直停着 ⇒ 直接窄档
            HE.hostEchoUseWideWindow(
                { playhead: { isPlaying: false }, playingAt: 0 },
                T0 + 33,
            ),
        ],
        [true, false, false],
        "(a17) ★ 明确停走要**连续满去抖窗口**才收窄(拆掉去抖 ⇒ 第一项变 false)",
    );

    // 逐帧模拟:把 app.js 那条链(scvb.playhead → transportPlayingAt → 存进 store →
    // hostEchoUseWideWindow → hostEchoOn)在纯函数层原样跑一遍。
    // ⚠ 只喂**走带帧**:`hostEchoAt` 停在 `at` 不动 = 「宿主这一段没再写」。这不是为了
    //   省事 —— 播放档 2500 存在的全部理由就是盖住这一段,缺陷也只在这一段里显形。
    //   宿主一直在写的话修前修后都亮,本组会变成空绿,所以下面 (a18) 专门有一格前置
    //   把「采样窗真的跨过了停走档」测出来,而不是靠这段话推断。
    function simulateBadge(at, frames) {
        const st = {
            playhead: null,
            playingAt: 0,
            playbackStartedAt: 0,
            params: { hostEchoAt: at },
        };
        let now = at;
        let offAt = -1;
        let crossedStoppedWhileStopped = false;
        for (const f of frames) {
            now += f.dt;
            const ph = { isPlaying: f.isPlaying };
            // [SL-394] 顺序照 app.js:起点用**覆写前**的 playingAt 算,再覆写 playingAt。
            // 两行调换的话「隔了超过去抖窗」恒不成立 ⇒ 永远开不出新的一段播放,
            // (a20) 会红 —— 那正是这两行顺序的删除式。
            st.playbackStartedAt = HE.playbackStartedAt(
                st.playbackStartedAt,
                st.playingAt,
                st.playhead, // [SL-394 复审] 覆写前的上一帧 —— 转换只有拿它才看得出来
                ph,
                now,
            );
            st.playingAt = HE.transportPlayingAt(st.playingAt, ph, now);
            st.playhead = ph;
            const on = HE.hostEchoVisible(st, now);
            if (!on && offAt < 0) offAt = now;
            if (
                f.isPlaying === false &&
                now - at >= HE.HOST_ECHO_RELEASE_STOPPED_MS
            ) {
                crossedStoppedWhileStopped = true;
            }
        }
        return { offAt, crossedStoppedWhileStopped, endNow: now };
    }

    // (a18) 「快速起停」场景:~600ms 播放 → 8 段 150ms 的 false/true 交错 → 稳定播放。
    {
        const frames = [];
        for (let i = 0; i < 18; i++) frames.push({ dt: 33, isPlaying: true });
        for (let seg = 0; seg < 8; seg++) {
            for (let k = 0; k < 5; k++) {
                frames.push({
                    dt: 30,
                    isPlaying: seg % 2 === 0 ? false : true,
                });
            }
        }
        for (let i = 0; i < 18; i++) frames.push({ dt: 33, isPlaying: true });
        const jit = simulateBadge(T0, frames);
        check(
            jit.crossedStoppedWhileStopped,
            "(a18) 前置:采样窗里确实出现过「停走帧 ∧ 距最后一次宿主写入已过停走档」的帧" +
                " —— 没有这一格,下面那条修前修后都绿(空绿)",
        );
        // [SL-394] 原先这一格断的是「整段仍落在**播放档窗口**内」,而播放档已删。
        // 它当时的作用是「别让采样窗长到连正确实现都该熄」——闩锁之下不再有这种上界,
        // 于是反过来断**下界**:采样窗必须**远超**停走档,这样任何退回窗口制的实现
        // 都会在这一段里熄掉。同一个「不空绿」的目的,换成对着仍然存在的常量说话。
        check(
            jit.endNow - T0 > HE.HOST_ECHO_RELEASE_STOPPED_MS * 2,
            `(a18) 前置:采样窗远超停走档(实得 ${jit.endNow - T0}ms > ` +
                `${HE.HOST_ECHO_RELEASE_STOPPED_MS * 2}ms)—— 退回窗口制的实现必然在此段熄灭`,
        );
        check(
            jit.offAt < 0,
            "(a18) ★ 快速起停(几帧 true/false 交错后稳定 true):徽标**全程不灭**" +
                `(实得首次熄灭于 ${jit.offAt < 0 ? "从未" : "+" + (jit.offAt - T0) + "ms"};` +
                "拆掉去抖后实测落在 +924ms)",
        );
    }

    // (a19) 「真停」场景:三种「最后一次宿主写入距停走多远」,熄灭都必须在停走后 900ms 内。
    // lead=0 是**上界那一格**(写入与停走同刻 ⇒ 熄灭恰好 = 停走档);另外两格钉的是
    // 「去抖那一档当家时也不会更晚」。
    {
        const stopped = [];
        for (const leadMs of [0, 300, 900]) {
            const frames = [];
            const leadFrames = Math.round(leadMs / 30);
            for (let i = 0; i < leadFrames; i++) {
                frames.push({ dt: 30, isPlaying: true });
            }
            for (let i = 0; i < 200; i++) {
                frames.push({ dt: 30, isPlaying: false });
            }
            const stopAt = T0 + leadFrames * 30;
            const r = simulateBadge(T0, frames);
            stopped.push({
                leadMs,
                offAfterStop: r.offAt < 0 ? -1 : r.offAt - stopAt,
            });
        }
        check(
            stopped.every(
                (s) =>
                    s.offAfterStop >= 0 &&
                    s.offAfterStop <= HE.HOST_ECHO_RELEASE_STOPPED_MS,
            ),
            `(a19) ★ 「真停」三格都在停走后 ${HE.HOST_ECHO_RELEASE_STOPPED_MS}ms 内熄灭` +
                `(实得 ${JSON.stringify(stopped)})。两种红法各是什么:数值超上界 = 去抖` +
                `把「停播后及时熄灭」拖慢了(记账反向时实测 2520/2220/1620ms);` +
                `-1 = 压根没熄(窄档永远进不去,那是另一种退化,本卡没跑出来过)`,
        );
    }

    // (a20) **接线**:纯函数全绿 ≠ app.js 真的在记账、真的在停走边沿排那一拍 render。
    // 断的是行为落点(赋值 / setTimeout 的实参),不断排版:先剥注释再匹配 —— 本仓
    // 已经为「注释里一句话顶替真调用」栽过三次(#188 同族),而本卡恰好在同一段里
    // 写了大量解释性注释。剥注释走 `scripts/lib/strip-comments.mjs`(全仓唯一那一份)。
    {
        const { stripJsComments } = await import(
            u("scripts/lib/strip-comments.mjs")
        );
        const appCode = stripJsComments(
            readFileSync(join(ROOT, "web/output/app.js"), "utf8"),
            "web/output/app.js",
        );
        check(
            /store\.playingAt\s*=\s*transportPlayingAt\(/.test(appCode),
            "(a20) ★ app.js 真的用 transportPlayingAt 推进 store.playingAt —— " +
                "少了这一行,判据永远读到 playingAt=0,一帧 false 就收窄(缺陷原样复活)",
        );
        check(
            /hostEchoTimerTransport\s*=\s*setTimeout\(\s*requestRender\s*,\s*HOST_ECHO_TRANSPORT_HOLD_MS\s*\+/.test(
                appCode,
            ),
            "(a20) ★ 停走边沿排了一拍 render 到去抖窗到期之后 —— 停走之后 samePlayhead " +
                "把 30Hz 帧全挡掉,没有这一拍就没人来把徽标熄掉(页面级删除式见 " +
                "smoke-output-dist-page ⑪(b))",
        );
    }

    // (a21) [SL-373] 建议类横幅的 ✕ —— **哪几条有、哪几条一定不能有**。
    // 行为面(关得掉 / 不再出现 / 条件变了再出现)由 smoke-output-stale-page ⑦ 承担,
    // 而那一套依赖无头浏览器、缺依赖时整套 SKIP;这里留下**不会 SKIP** 的那一半:
    // ⑧⑨⑩ 走 showDismissible、①-⑥ 一律仍走裸 show()。
    // 后半条是**契约面**:SCVB_CONTRACT §5.1 降级纪律② 写着「持续性条件(横幅①-⑥)
    // 不可手动关闭」—— 给它们中任何一条接上 ✕ 都是在改冻结契约的行为面,必须当场红。
    {
        const { stripJsComments } = await import(
            u("scripts/lib/strip-comments.mjs")
        );
        const appCode = stripJsComments(
            readFileSync(join(ROOT, "web/output/app.js"), "utf8"),
            "web/output/app.js",
        );
        const html = readFileSync(join(ROOT, "web/output/index.html"), "utf8");
        // 判据**不钉排版**:prettier 会按行宽把 `showDismissible("x", …)` 折成多行,
        // 钉在「同一行」上的话一次 reflow 就假红(本卡第一版就是这么红的)。
        // 先把空白全去掉再找子串 —— 于是折不折行都一样。
        const flat = appCode.replace(/\s+/g, "");
        // ✕ 接线名单那个数组的**字面文本**(切到 `]` 为止)。理由见下面用它那一格:
        // 全文件找锚点名会被 `showDismissible("x",` 喂饱。
        const listStart = flat.indexOf("DISMISSIBLE_BANNERS=[");
        const listEnd = flat.indexOf("]", listStart);
        const listSrc =
            listStart >= 0 && listEnd > listStart
                ? flat.slice(listStart, listEnd)
                : "";
        check(
            listSrc.length > 0,
            "(a21) 取到 DISMISSIBLE_BANNERS 那个数组(取不到就说明下面三格在空跑)",
        );
        for (const gb of [
            "banner-staleCapture",
            "banner-fpPausedByCapture",
            "banner-recaptureVoided",
        ]) {
            // ← 把任一条改回裸 show($(...), 条件),本格红。
            check(
                flat.includes(`showDismissible("${gb}"`),
                `(a21) ${gb} 走 showDismissible(带 ✕ 的那条路)`,
            );
            // ← 删掉 index.html 里对应的那枚钮,本格红(接线在,钮没了 ⇒ 页面上关不掉)。
            check(
                html.includes(`data-gb="${gb}-dismiss"`),
                `(a21) ${gb} 的 ✕ 钮在模板里`,
            );
            // 接线名单里也要有它:`showDismissible` 那一侧管「显不显」,这一侧管
            // 「✕ 有没有 handler」+「关掉之后焦点交给谁」(moveFocusOffDismiss 读同一份)。
            // 漏一条的话:钮在、横幅会按签名收起、但点它什么都不发生 —— 而 ⑦ 那套只点
            // ⑧ 那一枚,漏掉 ⑨⑩ 里任一条它照样全绿。
            // ← 从 DISMISSIBLE_BANNERS 里删掉任一条,本格红。
            // ⚠ 判据**必须切到那个数组里面再找**:锚点名在 `showDismissible("x",` 那一侧
            // 也逐字出现,全文件找的话渲染那一侧会把它喂饱(第一版就是这么写的,无牙)。
            check(
                listSrc.includes(`"${gb}"`),
                `(a21) ${gb} 在 DISMISSIBLE_BANNERS 接线名单里`,
            );
        }
        // ①-⑥:契约明令不可手动关闭 —— 既不许走 showDismissible,也不许有 ✕ 钮。
        // [复审第 1 轮] §5.1 那句「横幅①-⑥」用的是**本页的横幅编号**,不是错误码表行号:
        // ②-⑥ 各对应表里一行,而 ① 路由失准由 `scvb.conn` 的 misalignCount 派生、
        // **不是 code** —— 契约按本页编号把它一并收进持续性条件,所以它同样在这份名单里。
        // 名单没变,改的是理由(app.js renderBanners 头注同批订正)。
        // ⑦ printGuard 同样不给(它自带一枚「继续写入自动化」的待办动作钮,
        // 关掉横幅等于把待办藏起来)。
        // [SL-218] ⑪ stateNotFullyRestored:契约 §5.1 降级纪律② 已写成「横幅①-⑥、⑪」,同样不给 ✕。
        for (const gb of [
            "banner-misaligned",
            "banner-secondOutput",
            "banner-srMismatch",
            "banner-versionMismatch",
            "banner-sidecarMissing",
            "banner-noTimeline",
            "banner-printGuard",
            "banner-stateNotRestored",
        ]) {
            // [复审第 2 轮] **先断这条横幅还在,再断它没有 ✕。**
            // 下面那格是两个**纯否定**项:锚点名拼错 / 横幅被改名 / 横幅被删,三种情形
            // 它都自动为真 —— 契约边界从此无人守而没有任何东西会红。上面 ⑧⑨⑩ 那三格是
            // 正向 `includes`,名字一漂当场红,这一档缺的正是那个对称的锚。
            // ← 把这份名单里任一个名字改错一个字,本格红(而下面那格照绿 —— 那正是
            //   本格要补的洞;实测改成 `banner-versionMismatchX`,只红本格)。
            check(
                html.includes(`data-gb="${gb}"`),
                `(a21) ${gb} 这条横幅还在(锚点名漂了的话下面那格会恒真)`,
            );
            check(
                !flat.includes(`showDismissible("${gb}"`) &&
                    !html.includes(`data-gb="${gb}-dismiss"`),
                `(a21) ${gb} **没有** ✕(§5.1 降级纪律②:持续性条件不可手动关闭)`,
            );
        }
        // [SL-415] ⑤ `banner-sidecarMissing` **收起**(用户 2026-09-14 裁定「sidecar 不上了」)。
        // 上面那个循环保留了它**契约面**的两条(横幅还在 / 不给 ✕),这里补**收起面**:
        // 口子从「词条接线在」改成「即便触发条件成立也不产生布局盒」。
        //
        // ⚠ 本套无 DOM ⇒ 真实布局盒那一格在页面级 `smoke-ui-layout-page.mjs` G 节
        // (把 `scvb.error{code:"sidecarMissing"}` 真推进页面再量 `getClientRects()`),
        // 与 toast② 那一处同款分工。这里断的是三条 node 侧前提:
        //   ① 横幅锚点还在(隐藏 ≠ 删除;循环里那条已覆盖,这里只在 ②③ 之外再说一次);
        //   ② 模板里恒挂 `hidden`;
        //   ③ `app.js` 里那句 `show($("banner-sidecarMissing"), …)` **已经不在了**。
        // ⚠ ③ 用的是 `appCode`(**已剥注释**)—— 本卡把原句逐字留在 app.js 注释里当记录,
        // 拿裸源码找的话这条负向判据会被自己写的注释喂饱。
        {
            const tag = /<div\b[^>]*data-gb="banner-sidecarMissing"[^>]*>/.exec(
                html,
            );
            check(
                !!tag && /(^|\s)hidden(\s|$)/.test(tag[0]),
                `(a21) banner-sidecarMissing 模板里恒挂 hidden(实得 ${JSON.stringify(tag && tag[0])})—— ` +
                    "页面级 G 节断的就是它零布局盒",
            );
            check(
                !/show\(\s*\$\("banner-sidecarMissing"\)/.test(appCode),
                "(a21) ★ ⑤ 的 show() 已摘掉:sidecarMissing 到达也不再把它翻上来" +
                    "(SL-415;接回那一行 ⇒ 页面级 G 节红)",
            );
        }
        // 「关过没有」这道查表真的在显隐上生效(不是只记了个 Map 没人读)。
        // ← 把 `show(node, seen.get(gb) !== sig)` 改回 `show(node, true)`,本格红。
        check(
            /show\(\s*node,\s*seen\.get\(gb\)\s*!==\s*sig\s*\)/.test(appCode),
            "(a21) ★ 显隐真的过了「这一条关过没有」那道查表",
        );
        // 「条件为假就把记录删掉」—— 卡面点名的「条件消失再出现要能再显示」全靠这一句;
        // 没有它,⑨⑩ 那种无占位符文案(签名恒空)一关就永远不再出现。
        // ← 删掉 `seen.delete(gb)`,本格红(smoke-output-stale-page ⑦e 是它的行为面)。
        check(
            /seen\.delete\(gb\)/.test(appCode),
            "(a21) ★ 条件为假的那一帧连关掉记录一起删(「关掉」是这一次,不是永久)",
        );
        // 签名带轨数 —— 三条过期时关掉、之后变成五条要能再提醒。
        // ← 把它改成 `""`,本格红(行为面见 ⑦d)。
        check(
            /showDismissible\(\s*"banner-staleCapture",[\s\S]{0,120}?String\(staleTracks\)/.test(
                appCode,
            ),
            "(a21) ★ ⑧ 的内容签名带上了 stale 轨数(轨数变了 = 另一句话,要重新出现)",
        );
        for (const lang of ["zh", "en", "fr"]) {
            check(
                typeof T[lang]["banner.dismiss"] === "string" &&
                    T[lang]["banner.dismiss"].trim() !== "",
                `(a21) ✕ 的无障碍名 ${lang}.banner.dismiss 非空`,
            );
        }
    }

    // ---- (b) 源码级不变式:图表卡摘出 + 两 tab 共用同一条判据
    const tmSrc = readFileSync(join(ROOT, "web/output/tab-master.js"), "utf8");
    const ttSrc = readFileSync(join(ROOT, "web/output/tab-tracks.js"), "utf8");
    // [SL-394 复审④] (b6) 那两条也是**源码级**判据,而且方向各一个:正例
    // 「必须出现 `hostEchoVisible(st)`」能被一句注释蒙绿,负例「不得出现 `hostEchoOn(`」
    // 又会被一句解释性注释**误判红**(本卡给这两处都写了长注释)。两个方向都得剥注释再判。
    const { stripJsComments: stripTab } = await import(
        u("scripts/lib/strip-comments.mjs")
    );
    const tmCode = stripTab(tmSrc, "web/output/tab-master.js");
    const ttCode = stripTab(ttSrc, "web/output/tab-tracks.js");
    // [SL-394 复审④] 下面三条判的是 app.js 的**源码顺序 / 形状**(indexOf + 正则),而注释里
    // 一句形似的话就能满足它们 —— 本卡恰好在同一段里写了大量解释性注释(「注释顶替真调用」
    // 这一族本仓已栽过三次)。所以先剥注释再判,与上面 (a20) 那一组同一手法、同一份实现。
    const appSrc = (
        await import(u("scripts/lib/strip-comments.mjs"))
    ).stripJsComments(
        readFileSync(join(ROOT, "web/output/app.js"), "utf8"),
        "web/output/app.js",
    );

    // [SL-394] **接线**判据:两处记账的**先后**必须是「先算起点、后覆写 playingAt」。
    // 这是零件测不到的那一层 —— `playbackStartedAt()` 本身是纯函数、怎么测都对,
    // 而 app.js 里两行一调换,`prevPlayingAt` 永远是本帧时刻 ⇒「隔了超过去抖窗」恒不
    // 成立 ⇒ **永远开不出新的一段播放**,此后每段播放都拿上一段的写当成「本次写过」。
    // ⚠ 这一条是**删除式实跑逼出来的**:把 app.js 那两行调换之后,⑧ 组连同逐帧模拟
    // 全绿(模拟器有自己的一份顺序,替生产代码把这件事做对了)—— 典型的「测了零件、
    // 没测接线」。所以判据必须落在 app.js 的源码顺序上。
    {
        const iStart = appSrc.indexOf(
            "store.playbackStartedAt = playbackStartedAt(",
        );
        const iPlaying = appSrc.indexOf(
            "store.playingAt = transportPlayingAt(",
        );
        check(
            iStart >= 0 && iPlaying >= 0,
            `(b0) app.js 里两处记账都在(起点 ${iStart} / 走带 ${iPlaying})`,
        );
        check(
            iStart >= 0 && iPlaying >= 0 && iStart < iPlaying,
            "(b0) ★ app.js 必须**先**算本次播放起点、**后**覆写 playingAt" +
                `(实得起点@${iStart} < 走带@${iPlaying} = ${iStart < iPlaying})` +
                " —— 调换两行 ⇒ 闩锁永不生效,而纯函数用例全绿",
        );
        // [SL-394 复审【行为错】①] **上一帧必须是覆写前捞的局部变量,不能是 `store.playhead`。**
        // 上一版第三实参写的是 `store.playhead`,而 `store.playhead = p` 就在它上面几行,
        // 传进去的其实是本帧 ⇒ `prevPlayhead === playhead` ⇒ `wasStopped` 恒 false ⇒
        // 起点一个会话只写一次,闩锁退化成「自第一段播放起一直亮」。
        // 上面 (b0) 那一格**拦不住**它:它只钉「起点 vs playingAt」的先后,这条错在**另一个**
        // 实参上,而两处纯函数用例(含逐帧模拟)当时全绿 —— 又一次「测了零件、没测接线」。
        const iPrevCapture = appSrc.indexOf(
            "const prevPlayhead = store.playhead;",
        );
        const iPhOverwrite = appSrc.indexOf("store.playhead = p;");
        check(
            iPrevCapture >= 0 &&
                iPhOverwrite >= 0 &&
                iPrevCapture < iPhOverwrite,
            "(b0b) ★ `prevPlayhead` 必须在 `store.playhead = p` **之前**捞" +
                `(实得捞@${iPrevCapture} < 覆写@${iPhOverwrite} = ${iPrevCapture < iPhOverwrite})`,
        );
        check(
            /playbackStartedAt\([\s\S]{0,160}?prevPlayhead/.test(appSrc),
            "(b0c) ★ `playbackStartedAt()` 的上一帧实参必须是 `prevPlayhead`,不得是 `store.playhead`" +
                "(那时它已被覆写成本帧 ⇒ 转换永远看不出来)",
        );
    }
    check(
        /for \(const node of \[el\.widthCard, el\.msCard, el\.leadCard\]\)/.test(
            tmSrc,
        ),
        "(b1) 提示名单只剩三张参数卡 —— 图表卡(distCard)已摘出(J93 裁定②)",
    );
    check(
        !/el\.distCard,\s*\]\)/.test(tmSrc),
        "(b2) distCard 不再出现在那份名单里",
    );
    check(
        tmSrc.includes('setAttribute("data-host-driven"'),
        "(b3) 三张参数卡改挂新属性 data-host-driven(不复用 data-host-echo)",
    );
    // 断的是「不再**写**」,不是「源码里不许出现这个词」—— 解释为什么不复用它的那条注释
    // 本身就得提到它。用 setAttribute 落点判,才是行为面。
    check(
        !/setAttribute\(\s*"data-host-echo"/.test(tmSrc),
        "(b4) ★ Tab1 不再写 data-host-echo —— 那条 CSS 不带作用域,Tab2 每轨控件也在用,复用会误伤",
    );
    check(
        /setAttribute\(\s*"data-host-echo"/.test(ttSrc) ||
            /attr\(\s*n\.\w+,\s*"data-host-echo"/.test(ttSrc),
        "(b4) Tab2 仍在写 data-host-echo(灰显不动)",
    );
    check(
        /data-host-echo/.test(ttSrc),
        "(b5) Tab2 的 data-host-echo 灰显原样保留(J93 未裁轨道页)",
    );
    for (const [name, src] of [
        ["tab-master", tmCode],
        ["tab-tracks", ttCode],
    ]) {
        // [SL-394] 调用形状变了:两个 tab 现在调 `hostEchoVisible(st)`,把**整个 store**
        // 交给判据,不再在调用点拆成 `st.params` + 单独算一次走带态。
        check(
            /hostEchoVisible\(\s*st\s*\)/.test(src),
            `(b6) ${name} 用的是共享判据 hostEchoVisible(两处曾各存一份逐字副本)`,
        );
        // [SL-270 → SL-394] **接线**判据,不是零件判据。SL-270 那一版断的是「第三个实参
        // 传了没有」(少了它分档就是死代码,而纯函数用例照样全绿)。分档已删,但同一类
        // 断线换了个形态**照样可能发生**:调用点若退回 `hostEchoOn(st.params, …)`,
        // 播放期闩锁读不到 `playbackStartedAt`,SL-394 的缺陷原样复发而纯函数用例全绿。
        // 所以这一条改成钉「旧入口不得再出现在调用点」。
        check(
            !/hostEchoOn\(/.test(src),
            `(b6) ★ ${name} 不得再调旧入口 hostEchoOn(它读不到 playbackStartedAt ⇒ 闩锁失效)`,
        );
        check(
            !/hostEcho &&\s*$|hostEcho &&\n/.test(src),
            `(b6) ${name} 不再有 \`hostEcho &&\` 那条旧判据`,
        );
    }

    // ---- (c) 徽标的可及性与三语词条
    const htmlSrc = readFileSync(join(ROOT, "web/output/index.html"), "utf8");
    eq(
        (htmlSrc.match(/class="host-badge"/g) || []).length,
        3,
        "(c1) 三张参数卡各一枚徽标",
    );
    check(
        /\.host-badge\s*\{[^}]*visibility:\s*hidden/.test(htmlSrc),
        "(c2) 徽标常驻占位、只切 visibility(用 display:none 会把闪烁换成跳动)",
    );
    check(
        /\.host-badge\s*\{[^}]*pointer-events:\s*none/.test(htmlSrc),
        "(c3) 徽标不吃指针事件(裁定③:不挡操作)",
    );
    check(
        htmlSrc.includes('data-t-aria="master.hostEchoBadgeAria"'),
        "(c4) 徽标带 aria 词条(SVG 本体 aria-hidden)",
    );
    for (const lang of ["zh", "en", "fr"]) {
        check(
            typeof T[lang]["master.hostEchoBadgeAria"] === "string" &&
                T[lang]["master.hostEchoBadgeAria"].length > 0,
            `(c5) aria 词条三语齐:${lang}`,
        );
        check(
            typeof T[lang]["master.hostEchoHint"] === "string",
            `(c5) tooltip 词条仍在:${lang}`,
        );
    }
}

// =============================================================================
log(
    "=== [rc-misc h] Header 连接 pill:「· 采集中」后缀 + 点击跳 Tab2(05 §2.0 第 1 行)===",
);
{
    const on = { global: { capture_enabled: true } };
    const off = { global: { capture_enabled: false } };
    const playIn = { isPlaying: true, inRange: true };
    const playOut = { isPlaying: true, inRange: false };
    const stopped = { isPlaying: false, inRange: true };
    const m = (n, st, ph) => TM.connPillModel(n, st, ph);

    eq(
        m(3, off, playIn),
        {
            tone: "green",
            pulse: true,
            key: "state.connected",
            capturing: false,
        },
        "有连接、采集关 ⇒ 绿、无后缀(与此前逐字同款)",
    );
    eq(
        m(0, off, null),
        {
            tone: "gray",
            pulse: false,
            key: "state.notConnected",
            capturing: false,
        },
        "零连接 ⇒ 灰「未连接」",
    );
    check(
        m(3, on, playIn).capturing,
        "采集开 + 播放 + 在 range 内 ⇒ 挂「· 采集中」",
    );
    check(!m(3, on, stopped).capturing, "采集开但停着(已布防)⇒ 不挂");
    check(
        !m(3, on, playOut).capturing,
        "采集开、播放但出了 range(不写特征)⇒ 不挂",
    );
    check(m(0, on, playIn).pulse, "采集中即使零连接也脉冲");

    // 接线:渲染真的按模型切后缀;pill 真的挂了点击 / 键盘跳 Tab2。
    const appJs = readFileSync(join(ROOT, "web/output/app.js"), "utf8");
    const html = readFileSync(join(ROOT, "web/output/index.html"), "utf8");
    check(
        /const pm = connPillModel\(/.test(appJs) &&
            /capSuffix\.hidden = !pm\.capturing;/.test(appJs),
        "render:pill 走 connPillModel,后缀按 capturing 显隐",
    );
    check(
        /const goTracks = \(\) => activateTab\("tracks"\);\s*connPill\.addEventListener\("click", goTracks\);/.test(
            appJs,
        ),
        "pill 点击跳 Tab2(tracks)",
    );
    check(
        /data-gb="header-conn-pill"\s+role="button"\s+tabindex="0"/.test(
            html,
        ) &&
            /data-gb="header-conn-capturing" hidden[\s\S]{0,40}data-t="capturing"/.test(
                html,
            ),
        "index.html:pill 可聚焦(role=button)+ 后缀节点默认隐藏、文案走词条 capturing",
    );
}

// =============================================================================
if (fail > 0) {
    console.error(`\nsmoke-tab1-interactions 失败(${fail} 项)`);
    process.exit(1);
}
log("\nsmoke-tab1-interactions 通过");
process.exit(0);
