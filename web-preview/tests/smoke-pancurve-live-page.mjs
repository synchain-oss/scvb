// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB Output pan 曲线**拖动实时预览** —— 页面级冒烟(无头 Chrome + CDP;[J157] / SL-447)
// -----------------------------------------------------------------------------
// 被测:`web/output/canvas/curve-editor.js` 在拖动 / Q 滑杆 / 中止 / 提交各条路径上**往桥上发了
// 什么、什么时候发**(契约 §1.37 `previewPanCurve(v, points)` 与 §1.17 `setPanCurve`)。
// 为什么必须页面级:节流与「末发必达」是**真定时器 × 真 pointer 事件**的组合,node 侧的纯函数与
// 源码正则一条都证不出来;判据读的是页内给 mock 装的**调用日志**(时刻 + 参数 + 回执),
// 不读画面 —— 画面分不出「发了预览」与「只在本地画了」。
//
// 用户裁定 J157 的四条约束,前两条落在这一侧(后两条在 C++:见 test_authority_params.cpp
// AUTH-PARAMS-15..21 与 test_host_harness.cpp 的 HOST J157 两格):
//   (1) 拖动中预览限速 ≤ 20 Hz、不逐帧 —— 本套 ② 的 (p2)(p3);
//   (2) 预览不进撤销栈、一次手势一次提交 —— 本套 ② 的 (p1)(p6)、③ 的 (q3);
//
// 跑什么(同一条会话上连续走完):
//   ① `?fixture=fifteen-tracks`(demo 快照:pan_curve 6 点)首帧,收掉 tour 罩层,断画布中心命中画布;
//   ② **拖点**:按住第 4 点(angle 0 / 0 dB,bell,离两侧邻点最远)连拖约 1 秒,再做一次「刚发完一份
//      就连动两下」然后停手 —— 断:拖动中零提交 / 拖动中确有预览且间隔 ≥ 50 ms / 每份都带当前版本号、
//      回执 ok / 停手后**最后那一下**被发出去(末发必达:与随后的提交点表逐字相同)/ 松手恰好一次提交 /
//      提交之后零预览 / 拖动期间 store 里的已提交点集一字没动;
//   ②b **松手时节流窗里还压着一份** ⇒ 提交必须把它收掉(否则它会在提交之后才发出去);
//   ③ **Q 滑杆**:拨一下 ⇒ 预览立刻发(不等 140 ms 防抖),防抖到点提交一次,提交之后零预览;
//   ④ **拖动中 Ctrl+Z** ⇒ 补发一次 `previewPanCurve(v, null)`(音频回到已提交曲线),松手零提交;
//   ⑤ **提交没被受理**(把 mock 的 setPanCurve 换成回 `{observer:true}`)⇒ 补发 null;
//   ⑤b **引擎已切版本、回声未到时松手**(SL-451)⇒ 提交带的是捕获时的版本 1,引擎回 staleVersion,
//      两版的曲线都不变,并补发 null;
//   ⑥ **拖动途中点集被远端改短**(`onPointerUp` 的 `idx >= cur.length` 早退,不会走到提交)⇒ 补发 null;
//   ⑦–⑩ [#457] 工具条与画布上的浮层,量的都是真页面里的矩形和 elementFromPoint:
//      ⑦ 三种形状 × 三语 × 左右两端 × 各缩放档:工具条整条在卡片里、每个按钮的中心都点得到;
//         换形状 / 语言 / 缩放之后不重新选点也成立;比卡片还宽时折行;拨 Q 时滑杆不挪位;
//         在形状钮上双击,第二下还落在同一个按钮上;
//      ⑧ 选中高处的点 ⇒ 工具条到底边、不盖住它;拖动途中工具条一动不动,松手才重新定位;
//      ⑨ 「请选择方向」的提示不盖住工具条,也不挡画布;
//      ⑩ 双击正好落在空态那行字上 ⇒ 照样加点、不选中文字;画布上没有别的东西接走鼠标;
//   每段零 console.error、零未捕获异常。
//
// 删除式(**注入未提交**,逐格实跑过;读数见 PR 描述)——被注入的是产品代码,不是本文件:
//   J1 onPointerMove 不调 schedulePreview ⇒ 红在 ② (p2);
//   J2 schedulePreview 去掉末发定时器(节流窗里来的直接丢)⇒ 红在 ② (p5);
//   J3 PREVIEW_MIN_INTERVAL_MS 改 0 ⇒ 红在 ② (p3);
//   J4 commit() 不调 stopPreview ⇒ 红在 ②b (b3);
//   J5 abortEdit() 不调 stopPreview(true) ⇒ 红在 ④ (c2);
//   J6 armCommit() 不调 schedulePreview ⇒ 红在 ③ (q1);
//   J7 commit() 未受理时不补发 null ⇒ 红在 ⑤ (r2);
//   J7b commit() 的 setPanCurve 不带 srcVersion ⇒ 红在 ⑤b (s2)(s3);
//   J8 onPointerUp 早退路径不调 stopPreview(true) ⇒ 红在 ⑥ (e3);
//   K1 left 改回「夹在 2%–78%」 / .curve-toolbar 去掉 width: max-content ⇒ 红在 ⑦ (t1);
//   K2 拿掉工具条自己的 ResizeObserver ⇒ 红在 ⑦ (t3);resize() 不重新定位 ⇒ 红在 ⑦ (t5);
//   K3 .curve-toolbar 去掉 max-width 或 flex-wrap ⇒ 红在 ⑦ (t3);
//   K4 .curve-toolbar__q-read 去掉 min-width ⇒ 红在 ⑦ (t4);
//   K4b placeToolbar 按此刻的宽度定位(不用 widestBar)⇒ 红在 ⑦ (t6);
//   K5 toolbarPlace 恒靠上 ⇒ 红在 ⑧ (h1)–(h4);
//   K6 placeToolbar 去掉 dragMoved 早退 ⇒ 红在 ⑧ (h3);
//   K7 去掉「工具条在底边时提示改到上面」⇒ 红在 ⑨ (o1);.curve-toast 去掉 pointer-events ⇒ 红在 ⑨ (o2);
//   K8 .curve-empty 去掉 pointer-events ⇒ 红在 ⑩ (d1)–(d3);去掉 user-select ⇒ 红在 ⑩ (d4)。
//
// 用法:node web-preview/tests/smoke-pancurve-live-page.mjs [仓库根绝对路径]
//   --chrome=<路径>  显式指定浏览器
// 退出码:0 = 全绿;1 = 有断言失败;2 = 环境里没有 Chrome/Edge;
//   3 = 浏览器在但这一次没起来/没连上(gates 打 [FLAKY-SKIP])。
//   (浏览器驱动部分照抄 smoke-undo-scope-page.mjs,只改了临时目录前缀。)
// =============================================================================

import { spawn } from "node:child_process";
import { createServer } from "node:http";
import { existsSync, readFileSync, statSync } from "node:fs";
import {
    dirname,
    extname,
    isAbsolute,
    join,
    relative,
    resolve,
} from "node:path";
import { fileURLToPath } from "node:url";
import { createProfileDir, disposeBrowser } from "./lib/browser-profile.mjs";

const ROOT =
    process.argv[2] && !process.argv[2].startsWith("--")
        ? process.argv[2]
        : resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");

const argv = new Map(
    process.argv
        .slice(2)
        .filter((a) => a.startsWith("--"))
        .map((a) => {
            const i = a.indexOf("=");
            return i < 0 ? [a.slice(2), "1"] : [a.slice(2, i), a.slice(i + 1)];
        }),
);

const ROOT_ABS = resolve(ROOT);

const CHROME_CANDIDATES = [
    "C:\\Program Files\\Google\\Chrome\\Application\\chrome.exe",
    "C:\\Program Files (x86)\\Google\\Chrome\\Application\\chrome.exe",
    `${process.env.LOCALAPPDATA || ""}\\Google\\Chrome\\Application\\chrome.exe`,
    "C:\\Program Files (x86)\\Microsoft\\Edge\\Application\\msedge.exe",
    "C:\\Program Files\\Microsoft\\Edge\\Application\\msedge.exe",
    "/usr/bin/google-chrome",
    "/usr/bin/chromium",
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
];

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

let fail = 0;
const log = (s) => console.log(s);
function check(cond, msg) {
    if (cond) return true;
    fail++;
    console.log(`  [FAIL] ${msg}`);
    return false;
}
function eq(got, want, msg) {
    const a = JSON.stringify(got);
    const b = JSON.stringify(want);
    if (a === b) return true;
    fail++;
    console.log(`  [FAIL] ${msg}\n         实得 ${a}\n         应为 ${b}`);
    return false;
}

// ---------------------------------------------------------------- 静态服务
const MIME = {
    ".html": "text/html; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".mjs": "text/javascript; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".woff2": "font/woff2",
};
const server = createServer((req, res) => {
    let p = decodeURIComponent(new URL(req.url, "http://x").pathname);
    if (p.endsWith("/")) p += "index.html";
    const abs = resolve(join(ROOT, p));
    const rel = relative(ROOT_ABS, abs);
    if (rel !== "" && (rel.startsWith("..") || isAbsolute(rel))) {
        res.writeHead(403).end("nope");
        return;
    }
    if (!existsSync(abs) || !statSync(abs).isFile()) {
        res.writeHead(404).end("not found");
        return;
    }
    res.writeHead(200, {
        "Content-Type":
            MIME[extname(abs).toLowerCase()] || "application/octet-stream",
        "Cache-Control": "no-store",
    });
    res.end(readFileSync(abs));
});
await new Promise((r) => server.listen(0, "127.0.0.1", r));
const base = `http://127.0.0.1:${server.address().port}`;

// ---------------------------------------------------------------- CDP 小客户端
function cdpConnect(wsUrl) {
    const ws = new WebSocket(wsUrl);
    const pending = new Map();
    const listeners = [];
    let id = 0;
    ws.addEventListener("message", (ev) => {
        const msg = JSON.parse(ev.data);
        if (msg.id && pending.has(msg.id)) {
            const { resolve: ok, reject: no } = pending.get(msg.id);
            pending.delete(msg.id);
            msg.error ? no(new Error(msg.error.message)) : ok(msg.result);
        } else if (msg.method) {
            for (const fn of listeners) fn(msg);
        }
    });
    const ready = new Promise((ok, no) => {
        ws.addEventListener("open", ok, { once: true });
        ws.addEventListener("error", () => no(new Error("CDP 连接失败")), {
            once: true,
        });
    });
    const CDP_DEFAULT_TIMEOUT_MS = 20000;
    return {
        ready,
        on: (fn) => listeners.push(fn),
        send(method, params, timeoutMs) {
            const mid = ++id;
            const budget = timeoutMs || CDP_DEFAULT_TIMEOUT_MS;
            return new Promise((ok, no) => {
                const timer = setTimeout(() => {
                    pending.delete(mid);
                    no(
                        new Error(
                            `CDP 调用超时 ${budget}ms:${method}(id=${mid})—— ` +
                                "响应没回来。多半是这一步之前的导航把渲染器换掉了;" +
                                "**不要**改成重试或调大超时,那只是把红拖慢",
                        ),
                    );
                }, budget);
                pending.set(mid, {
                    resolve: (v) => {
                        clearTimeout(timer);
                        ok(v);
                    },
                    reject: (e) => {
                        clearTimeout(timer);
                        no(e);
                    },
                });
                ws.send(
                    JSON.stringify({ id: mid, method, params: params || {} }),
                );
            });
        },
        close: () => ws.close(),
    };
}

function noBrowser(msg) {
    console.error(
        `❌ ${msg}\n` +
            "   页面级冒烟无法运行(退出码 2)。这**不是**通过:装一个 Chrome/Edge," +
            "或用 --chrome=<路径> 指定。",
    );
    try {
        server.close();
    } catch {}
    process.exit(2);
}

function browserFailed(msg) {
    console.error(
        `❌ ${msg}\n` +
            "   页面级冒烟**没跑成**(退出码 3):浏览器是在的,但这一次没起来 / 没连上。" +
            "这**不是**通过,也**不是**「本机没装浏览器」——重跑一次通常就好;" +
            "连续复现请查 CDP 端口占用、机器负载或 Chrome 版本。",
    );
    try {
        server.close();
    } catch {}
    process.exit(3);
}

function chromePath() {
    if (argv.has("chrome")) {
        const p = argv.get("chrome");
        if (!existsSync(p)) noBrowser(`--chrome 指定的路径不存在:${p}`);
        return p;
    }
    for (const p of CHROME_CANDIDATES) if (existsSync(p)) return p;
    noBrowser("本机找不到 Chrome/Edge");
    return null;
}

const exe = chromePath();
const CDP_PORT = Number(
    argv.get("cdp") || 9400 + Math.floor(Math.random() * 400),
);
const userDataDir = createProfileDir("scvb-pancurve-live-");
const chrome = spawn(
    exe,
    [
        "--headless=new",
        `--remote-debugging-port=${CDP_PORT}`,
        `--user-data-dir=${userDataDir}`,
        "--window-size=1400,1000",
        "--no-first-run",
        "--no-default-browser-check",
        "--disable-extensions",
        "--disable-background-timer-throttling",
        "--disable-backgrounding-occluded-windows",
        "--disable-renderer-backgrounding",
        "--force-device-scale-factor=1",
        ...(process.env.CI ? ["--no-sandbox"] : []),
        "about:blank",
    ],
    { stdio: "ignore" },
);

let tornDown = false;
function teardown() {
    if (tornDown) return;
    tornDown = true;
    try {
        cdp?.close();
    } catch {}
    try {
        server.close();
    } catch {}
    disposeBrowser(chrome, userDataDir);
}
process.on("exit", teardown);
for (const sig of ["SIGINT", "SIGTERM"]) {
    process.on(sig, () => {
        teardown();
        process.exit(130);
    });
}
for (const ev of ["uncaughtException", "unhandledRejection"]) {
    process.on(ev, (e) => {
        console.error(`  [FATAL] ${ev}:`, e && e.message ? e.message : e);
        teardown();
        process.exit(1);
    });
}

chrome.on("error", (e) => browserFailed(`浏览器启动失败:${e.message}`));

let cdp = null;
let bucket = { label: "启动", errors: [], exceptions: [] };
const newBucket = (label) => {
    bucket = { label, errors: [], exceptions: [] };
};

async function evaluate(expression, timeoutMs) {
    const r = await cdp.send(
        "Runtime.evaluate",
        { expression, returnByValue: true, awaitPromise: true },
        timeoutMs,
    );
    if (r.exceptionDetails) {
        throw new Error(
            "页内求值抛错:" +
                (r.exceptionDetails.exception?.description ||
                    r.exceptionDetails.text),
        );
    }
    return r.result?.value;
}

async function waitFor(expr, ms = 15000) {
    const t0 = Date.now();
    while (Date.now() - t0 < ms) {
        let v = null;
        try {
            v = await evaluate(
                expr,
                Math.max(1000, ms - (Date.now() - t0) - 250),
            );
        } catch {
            v = null;
        }
        if (v) return true;
        await sleep(120);
    }
    return false;
}

// 真源文档在 iframe 里(壳页只有工具条);一切选择器走它。
const IN = (js) => `(() => {
    const f = document.querySelector("iframe");
    const w = f && f.contentWindow;
    const d = f && f.contentDocument;
    if (!w || !d) return null;
    const q = (s) => d.querySelector(s);
    const gb = (n) => q('[data-gb="' + n + '"]');
    ${js}
})()`;

// 同上,但**异步**(要 await 页内 import)。
const IN_ASYNC = (js) => `(async () => {
    const f = document.querySelector("iframe");
    const w = f && f.contentWindow;
    const d = f && f.contentDocument;
    if (!w || !d) return null;
    const q = (s) => d.querySelector(s);
    const gb = (n) => q('[data-gb="' + n + '"]');
    ${js}
})()`;

// 首帧判据:曲线画布挂上了(mount 跑完会把 role/tabindex 写上去),
// 且诊断面已经挂出(app.js 末尾那句 `window.__SCVB_OUTPUT__ = {...}`)。
const READY = IN(`
    const c = gb("master-pancurve-canvas");
    return !!(c && c.getAttribute("role") === "application" &&
              w.__SCVB_OUTPUT__ && w.__SCVB_OUTPUT__.curve);
`);

function assertClean(label) {
    check(
        bucket.exceptions.length === 0,
        `${label}:零未捕获异常(实得 ${bucket.exceptions.length} 条:${bucket.exceptions.join(" | ").slice(0, 400)})`,
    );
    check(
        bucket.errors.length === 0,
        `${label}:零 console.error(实得 ${bucket.errors.length} 条:${bucket.errors.join(" | ").slice(0, 400)})`,
    );
}

const CDP_WAIT_TRIES = 300;
const CDP_WAIT_STEP_MS = 200;

// ---- 真 Ctrl+Z:走 CDP 的输入管线,不是页内 new KeyboardEvent -----------------
// `modifiers` 位 2 = Ctrl(CDP `Input.dispatchKeyEvent` 的约定)。
async function pressCtrlZ() {
    for (const type of ["keyDown", "keyUp"]) {
        await cdp.send("Input.dispatchKeyEvent", {
            type,
            modifiers: 2,
            key: "z",
            code: "KeyZ",
            windowsVirtualKeyCode: 90,
            nativeVirtualKeyCode: 90,
        });
    }
}

async function mouse(type, x, y, button, clickCount) {
    await cdp.send("Input.dispatchMouseEvent", {
        type,
        x,
        y,
        button: button || "left",
        buttons: type === "mouseReleased" ? 0 : 1,
        clickCount: clickCount || 1,
        pointerType: "mouse",
    });
}
async function clickAt(pt, clickCount) {
    await mouse("mousePressed", pt.x, pt.y, "left", clickCount);
    await mouse("mouseReleased", pt.x, pt.y, "left", clickCount);
}

const curveDiag = () => evaluate(IN(`return w.__SCVB_OUTPUT__.curve();`));

// ---- [J157] 页内调用日志:给 mock 的 previewPanCurve / setPanCurve 各包一层 -----------------
// 记 {n, t(页内 performance.now), a(参数深拷贝), r(回执,异步填)}。`w.__liveRejectCommit` 为真时
// setPanCurve 不落 mock、直接回 `{observer:true}`(⑤ 用:模拟「提交没被受理」)。
// 原函数留在 `w.__liveOrig`,⑥ 的「远端改点集」直接调它,不进日志。
const installLog = () =>
    evaluate(
        IN(`const mk = w.__SCVB_MOCK__;
            if (!mk || typeof mk.previewPanCurve !== "function") return false;
            if (!w.__liveLog) {
                w.__liveLog = [];
                w.__liveOrig = {};
                w.__liveRejectCommit = false;
                for (const n of ["previewPanCurve", "setPanCurve"]) {
                    const orig = mk[n];
                    w.__liveOrig[n] = orig;
                    mk[n] = function (...a) {
                        const e = { n, t: w.performance.now(), a: JSON.parse(JSON.stringify(a)) };
                        w.__liveLog.push(e);
                        if (n === "setPanCurve" && w.__liveRejectCommit) {
                            e.r = { observer: true };
                            return { observer: true };
                        }
                        const r = orig.apply(mk, a);
                        Promise.resolve(r).then((x) => { e.r = x; });
                        return r;
                    };
                }
            }
            return true;`),
    );
const logMark = () => evaluate(IN(`return w.__liveLog.length;`));
const logSince = (k) => evaluate(IN(`return w.__liveLog.slice(${k});`));
const previewsOf = (entries) =>
    entries.filter((e) => e.n === "previewPanCurve");
const commitsOf = (entries) => entries.filter((e) => e.n === "setPanCurve");

// 画布上某个逻辑点(angle, gain_db)此刻的页面坐标;换算走真模块,不在测试里抄第二份。
const pointXY = (angle, db) =>
    evaluate(
        IN_ASYNC(`
        const m = await import("${base}/web/output/canvas/curve-editor.js");
        const c = gb("master-pancurve-canvas");
        const r = c.getBoundingClientRect();
        const fr = f.getBoundingClientRect();
        return {
            x: fr.left + r.left + (m.angleToX(${angle}) / m.PLOT_W) * r.width,
            y: fr.top + r.top + (m.dbToY(${db}) / m.PLOT_H) * r.height,
        };
    `),
    );

// mock 的 §2.1 回声是异步的(SL-357):上一段提交之后等本地抄本清掉再开下一段。
const settled = () =>
    waitFor(
        IN(`const cd = w.__SCVB_OUTPUT__.curve();
            return cd.hasPreview === false && cd.dragging === false && cd.livePreviewPending === false;`),
        5000,
    );

// 按下之前:收掉可能晚到的 tour 询问卡,并断按下点此刻命中的是画布本身(不是罩层 / 工具条)。
const ensureHit = (pt) =>
    waitFor(
        IN(`const later = gb("tour-ask-later");
            const ov = gb("tour-ask");
            if (later && ov && !ov.hidden) later.click();
            const c = gb("master-pancurve-canvas");
            const fr = f.getBoundingClientRect();
            return d.elementFromPoint(${pt.x} - fr.left, ${pt.y} - fr.top) === c;`),
        5000,
    );
// 画布在页面上的位置连续 600 ms 不变(每 100 ms 采一次),或 8 s 超时。
async function stableCanvas() {
    const t0 = Date.now();
    let last = "";
    let same = 0;
    while (Date.now() - t0 < 8000) {
        const r = await evaluate(
            IN(`const c = gb("master-pancurve-canvas");
                const fr = f.getBoundingClientRect();
                const r = c.getBoundingClientRect();
                return [fr.left + r.left, fr.top + r.top, r.width, r.height].map((v) => v.toFixed(1)).join(",");`),
        );
        same = r === last ? same + 1 : 0;
        last = r;
        if (same >= 6) return true;
        await sleep(100);
    }
    return false;
}

// 诊断:按下点此刻是什么元素(前提格红了时打出来,别让「没进拖动态」只剩一句话)。
const whatIsAt = (pt) =>
    evaluate(
        IN(`const fr = f.getBoundingClientRect();
            const el = d.elementFromPoint(${pt.x} - fr.left, ${pt.y} - fr.top);
            return el ? el.tagName + "." + el.className + "[" + (el.getAttribute("data-gb") || "") + "]" : null;`),
    );

// ---- [#457] 工具条的摆放(⑦–⑩)------------------------------------------------
/** 把点表直接写进引擎(绕过 UI),等它回到 store。 */
async function setPoints(pts) {
    const sig = pts
        .map((p) => [p.angle, p.gain_db, p.shape, p.q, p.side].join(":"))
        .join("|");
    await evaluate(
        IN(`w.__SCVB_MOCK__.setPanCurve(${JSON.stringify(pts)}); return true;`),
    );
    return waitFor(
        IN(`const cd = w.__SCVB_OUTPUT__.curve();
            return cd.curveSig === ${JSON.stringify(sig)} && !cd.hasPreview && !cd.dragging;`),
        5000,
    );
}
/** 真鼠标点一下 (angle, db) 处的点,把它选中。 */
async function pick(angle, db) {
    const pt = await pointXY(angle, db);
    check(await ensureHit(pt), `前提:(${angle}°, ${db} dB) 处命中画布`);
    await clickAt(pt);
}
/**
 * 换语言,等这一次的状态回声到了才算换完。回声晚一拍才到,不等就接着换的话,前一次的会把页面短暂带回旧语言,
 * 工具条跟着重新定位,刚量好的坐标就点空了(CI 上红过)。
 */
async function setLang(lang) {
    await evaluate(`(() => {
        const mock = window.__SCVB_PREVIEW_MOCK__;
        window.__langEcho = "";
        if (window.__langEchoOf === mock) return;
        window.__langEchoOf = mock;
        mock.addEventListener("scvb.state", (s) => {
            if (s.ui && s.ui.language) window.__langEcho = s.ui.language;
        });
    })()`);
    const set = await evaluate(
        IN(`gb("header-lang-${lang}").click();
            return d.documentElement.lang === "${lang}";`),
    );
    return (
        set &&
        (await waitFor(`window.__langEcho === "${lang}"`, 5000)) &&
        (await evaluate(IN(`return d.documentElement.lang === "${lang}";`)))
    );
}
/** 壳页扮宿主改缩放档位(窗口 = 设计盒 × 档位),等页面倍率跟上、画布稳住。 */
async function setZoom(f) {
    await evaluate(`window.__SCVB_PREVIEW_MOCK__.setUiScale(${f}), true`);
    const ok = await waitFor(
        IN(`return Math.abs(Number(q("#card").style.zoom) - ${f}) < 0.01;`),
        6000,
    );
    return ok && (await stableCanvas());
}
/**
 * 工具条此刻的样子(`bar` 是页面坐标,`at` 是左上角在卡片里的位置)。`miss` 是「中心点命中的不是自己」的控件,
 * `out` 是工具条伸出卡片多少 px(≤ 0.5 = 没伸出);`low` 是下缘离绘图区底边多远。
 */
const barProbe = () =>
    evaluate(
        IN(`const fr = f.getBoundingClientRect();
            const R = (e) => {
                const r = e.getBoundingClientRect();
                return { l: fr.left + r.left, t: fr.top + r.top, r: fr.left + r.right, b: fr.top + r.bottom };
            };
            const bar = gb("master-pancurve-toolbar");
            if (!bar || bar.hidden) return null;
            const c = R(gb("master-pancurve"));
            const b = R(bar);
            const ctl = [...bar.querySelectorAll("button, input")].filter((e) => e.offsetWidth > 0);
            const miss = [];
            for (const e of ctl) {
                const r = e.getBoundingClientRect();
                const hit = d.elementFromPoint((r.left + r.right) / 2, (r.top + r.bottom) / 2);
                if (!e.contains(hit)) miss.push(e.textContent.trim() || e.getAttribute("aria-label"));
            }
            return {
                bar: b,
                at: [+(b.l - c.l).toFixed(1), +(b.t - c.t).toFixed(1)],
                n: ctl.length,
                miss,
                out: Math.max(c.l - b.l, c.t - b.t, b.r - c.r, b.b - c.b),
                low: Math.abs(R(q(".curve-plot")).b - b.b),
                h: bar.offsetHeight,
            };`),
    );
/** 工具条上某个形状钮的中心(页面坐标)。 */
const shapeXY = (shape) =>
    evaluate(
        IN(`const fr = f.getBoundingClientRect();
            const r = q('[data-curve-shape="${shape}"]').getBoundingClientRect();
            return { x: fr.left + (r.left + r.right) / 2, y: fr.top + (r.top + r.bottom) / 2 };`),
    );
/** 真鼠标点工具条上的形状钮。 */
async function clickShape(shape) {
    await clickAt(await shapeXY(shape));
    return evaluate(
        IN(
            `return q('[data-curve-shape="${shape}"]').getAttribute("aria-pressed") === "true";`,
        ),
    );
}
const twoFrames = () =>
    evaluate(
        IN_ASYNC(
            `await new Promise((r) => w.requestAnimationFrame(() => w.requestAnimationFrame(r))); return true;`,
        ),
    );
// 每种形状露出来的控件数:形状 3 +(方向 3)+ Q 滑杆 1 或斜率 4 + 删除 1。
const CONTROLS = { bell: 5, shelf: 8, cut: 11 };
const bellAt = (angle, gain_db) => ({
    angle,
    gain_db,
    shape: "bell",
    q: 1,
    side: "out",
});
/** 两个矩形是否相交。 */
const overlap = (a, b) => a.l < b.r && b.l < a.r && a.t < b.b && b.t < a.b;

const minGap = (ps) => {
    let g = Infinity;
    for (let i = 1; i < ps.length; i++) g = Math.min(g, ps[i].t - ps[i - 1].t);
    return g;
};

try {
    let targets = null;
    for (let i = 0; i < CDP_WAIT_TRIES && !targets; i++) {
        try {
            const res = await fetch(`http://127.0.0.1:${CDP_PORT}/json/list`);
            const list = await res.json();
            targets = list.find((t) => t.type === "page") ? list : null;
        } catch {
            targets = null;
        }
        if (!targets) await sleep(CDP_WAIT_STEP_MS);
    }
    if (!targets) {
        browserFailed(
            `Chrome 未在 ${Math.round((CDP_WAIT_TRIES * CDP_WAIT_STEP_MS) / 1000)}s 内开出 CDP 端口`,
        );
    }
    cdp = cdpConnect(
        targets.find((t) => t.type === "page").webSocketDebuggerUrl,
    );
    await cdp.ready;
    await cdp.send("Page.enable");
    await cdp.send("Runtime.enable");
    cdp.on((m) => {
        if (m.method === "Runtime.exceptionThrown") {
            const d = m.params.exceptionDetails;
            bucket.exceptions.push(
                (d.exception?.description || d.text || "").split("\n")[0],
            );
        } else if (
            m.method === "Runtime.consoleAPICalled" &&
            m.params.type === "error"
        ) {
            bucket.errors.push(
                (m.params.args || [])
                    .map((a) => a.value ?? a.description ?? "")
                    .join(" "),
            );
        }
    });
    log(`(站点根 ${ROOT} → ${base};CDP ${CDP_PORT})`);

    // =========================================================================
    log("=== ① 首帧(fixture=fifteen-tracks:pan_curve 6 点、非只读)===");
    newBucket("首帧");
    await cdp.send("Page.navigate", {
        url: `${base}/web-preview/output.html?fixture=fifteen-tracks`,
    });
    check(await waitFor(READY), "页面装载、曲线编辑器已 mount、诊断面已挂出");
    // demo 快照的 tour 询问卡连着一整块 scrim,真鼠标事件会全落在罩子上 —— 先收掉,再断画布中心
    // 真的命中画布(少了这一断,「拖动没跑起来」会长得和「没发预览」一模一样)。
    check(
        await evaluate(
            IN(`const later = gb("tour-ask-later");
                if (later) later.click();
                const ov = gb("tour-ask");
                return !ov || ov.hidden === true;`),
        ),
        "tour 询问卡已收起",
    );
    check(
        await waitFor(
            IN(`const c = gb("master-pancurve-canvas");
                if (!c) return false;
                const r = c.getBoundingClientRect();
                return d.elementFromPoint(r.left + r.width / 2,
                                          r.top + r.height / 2) === c;`),
            6000,
        ),
        "画布中心点此刻命中画布本身(无遮挡)",
    );
    // 点集与画布尺寸都到位再动手:首帧 READY 只说明编辑器挂上了,demo 的 6 个点经异步回声进 store、
    // 画布经 ResizeObserver 定尺寸都可能晚一拍 —— 早按下去 hitTest 落空,整段「没进拖动态」,
    // 与「没发预览」长得一样(实测 10 次里有 2 次)。
    check(
        await waitFor(
            IN(`const c = gb("master-pancurve-canvas");
                const r = c.getBoundingClientRect();
                return w.__SCVB_OUTPUT__.curve().curveSig.split("|").length === 6 &&
                       r.width > 50 && r.height > 20;`),
            8000,
        ),
        "(p0a)demo 的 6 个点已进 store、画布已布局出真实尺寸",
    );
    check(await installLog(), "(p0)页内调用日志装上(mock 有 previewPanCurve)");
    assertClean("① 首帧");

    // =========================================================================
    log(
        "=== ② 拖点:拖动中实时预览(≤20 Hz、末发必达),拖动中零提交,松手恰好一次 ===",
    );
    newBucket("拖点");
    {
        // 第 4 点(angle 0 / 0 dB,bell):离两侧邻点(-24° / 28°)最远,纵向拖不会越过谁。
        // 先等画布位置稳住:首帧之后页面还会异步出 / 收横幅,画布整体上下挪几十 px ——
        // elementFromPoint 仍落在画布上,可按下点已经不在那个点的 12 px 命中半径里
        // (实测:按下点页面坐标 y=660.9、画布收到的 clientY=622.4,diag 显示编辑器没进拖动态)。
        check(
            await stableCanvas(),
            "(p0d)画布位置已稳定(连续 600 ms 不再挪动)",
        );
        const start = await pointXY(0, 0);
        check(await ensureHit(start), "(p0c)按下点此刻命中画布本身(无罩层)");
        // 诊断探针:画布实际收到的 pointerdown(捕获阶段,先于编辑器自己的监听)。
        await evaluate(
            IN(`const c = gb("master-pancurve-canvas");
                w.__livePd = [];
                if (!c.__livePdHook) {
                    c.__livePdHook = true;
                    c.addEventListener("pointerdown", (e) => {
                        w.__livePd.push({ x: e.clientX, y: e.clientY, b: e.button, t: e.pointerType });
                    }, true);
                }
                return true;`),
        );
        const d0 = await curveDiag();
        const k0 = await logMark();
        await mouse("mousePressed", start.x, start.y);
        const pressed = await curveDiag();
        if (
            !check(
                pressed.dragging === true,
                "(p0b)pointerdown 后确实进了拖动态",
            )
        ) {
            log(
                `  诊断:按下点 ${JSON.stringify(start)} 处是 ${await whatIsAt(start)};画布收到的 pointerdown=${JSON.stringify(await evaluate(IN("return w.__livePd;")))};diag=${JSON.stringify(pressed)}`,
            );
        }
        // 约 1 秒连续拖:每 ~16 ms 一步,往上抬增益,横向 ±3 px 抖动。
        const tLoop = Date.now();
        let step = 0;
        let x = start.x;
        let y = start.y;
        while (Date.now() - tLoop < 1000) {
            step++;
            x = start.x + ((step % 7) - 3);
            y = start.y - Math.min(36, step * 0.6);
            await mouse("mouseMoved", x, y);
            await sleep(16);
        }
        const loopMs = Date.now() - tLoop;
        const inLoop = previewsOf(await logSince(k0));

        // 末发必达的确定性构造:先停 150 ms(节流窗走空),再连动两下 —— 第一下走「窗口空着立刻发」,
        // 第二下落在它刚打开的 50 ms 窗口里,只能靠末发定时器送出去。然后停手不动。
        await sleep(150);
        await mouse("mouseMoved", x + 2, y - 3);
        await mouse("mouseMoved", x + 4, y - 6);
        const mid = await curveDiag();
        check(
            mid.livePreviewPending === true,
            `(p5a)前提:第二下确实落在节流窗里、在等末发(实得 ${JSON.stringify(mid)})`,
        );
        await sleep(250);
        eq(
            (await curveDiag()).curveSig,
            d0.curveSig,
            "(p8)拖动期间 store 里的已提交点集一字没动(预览不写 state、不回推)",
        );
        const beforeRelease = await logSince(k0);
        eq(
            commitsOf(beforeRelease).length,
            0,
            "(p1)拖动中零提交(不逐帧提交,撤销栈不因拖动增长)",
        );

        await mouse("mouseReleased", x + 4, y - 6);
        await sleep(300);
        const all = await logSince(k0);
        const ps = previewsOf(all.filter((e) => e.t <= all[all.length - 1].t));
        const commits = commitsOf(all);

        check(
            inLoop.length >= 8,
            `(p2)约 1 秒的拖动里确有实时预览(≥ 8 份;实得 ${inLoop.length} 份 / ${loopMs} ms)`,
        );
        const gap = minGap(previewsOf(all));
        log(
            `  (拖动 ${loopMs} ms:预览 ${inLoop.length} 份,最小间隔 ${gap.toFixed(1)} ms,全程预览 ${previewsOf(all).length} 份 / 提交 ${commits.length} 次)`,
        );
        check(
            gap >= 49.9,
            `(p3)相邻两份预览间隔 ≥ 50 ms(≤ 20 Hz;实得最小间隔 ${gap.toFixed(1)} ms)`,
        );
        check(
            inLoop.length <= Math.ceil(loopMs / 50) + 1,
            `(p3b)份数不超过 20 Hz 的上限(实得 ${inLoop.length} 份 / ${loopMs} ms)`,
        );
        check(
            ps.length > 0 &&
                ps.every(
                    (e) =>
                        e.a[0] === 1 &&
                        Array.isArray(e.a[1]) &&
                        e.r &&
                        e.r.ok === true,
                ),
            `(p4)每份预览都带当前版本号 1、整表、回执 ok(实得 ${JSON.stringify(ps.slice(0, 2).map((e) => [e.a[0], e.r]))})`,
        );
        eq(commits.length, 1, "(p6)松手恰好一次提交(一次手势一步)");
        const iCommit = all.findIndex((e) => e.n === "setPanCurve");
        const lastPreviewBeforeCommit = previewsOf(all.slice(0, iCommit)).pop();
        eq(
            lastPreviewBeforeCommit && lastPreviewBeforeCommit.a[1],
            commits[0] && commits[0].a[0],
            "(p5)停手前最后那一下被发了出去:最后一份预览与松手提交的点表逐字相同(末发必达)",
        );
        eq(
            previewsOf(all.slice(iCommit + 1)).length,
            0,
            "(p6b)提交之后零预览(提交收掉了预览)",
        );
        check(
            commits[0] && commits[0].a[0][3].gain_db > 0.5,
            `(p7)拖动真的抬了增益(提交的第 4 点 gain_db > 0.5;实得 ${commits[0] && commits[0].a[0][3].gain_db})`,
        );
        check(await settled(), "(p9)回显到位,本地抄本与预览节流态已清");
    }
    assertClean("② 拖点");

    // =========================================================================
    log("=== ②b 松手时节流窗里还压着一份 ⇒ 提交必须把它收掉 ===");
    newBucket("松手收掉末发");
    {
        // 第 5 点(angle 28 / 1.8 dB,bell),② 没碰过它。
        const p = await pointXY(28, 1.8);
        const kb = await logMark();
        await mouse("mousePressed", p.x, p.y);
        await mouse("mouseMoved", p.x, p.y - 6); // 窗口空着:立刻发
        await mouse("mouseMoved", p.x, p.y - 12); // 落在窗口里:等末发
        const d = await curveDiag();
        check(
            d.dragging === true && d.livePreviewPending === true,
            `(b1)前提:松手前节流窗里压着一份(实得 ${JSON.stringify(d)})`,
        );
        await mouse("mouseReleased", p.x, p.y - 12);
        await sleep(300); // > 50 ms:末发定时器若没被收掉,此时已经开过火
        const all = await logSince(kb);
        eq(commitsOf(all).length, 1, "(b2)松手恰好一次提交");
        const iCommit = all.findIndex((e) => e.n === "setPanCurve");
        eq(
            previewsOf(all.slice(iCommit + 1)).length,
            0,
            "(b3)**提交之后零预览** —— 压着的那一份被提交收掉了(否则它会在松手之后才发出去)",
        );
        check(await settled(), "(b4)回显到位");
    }
    assertClean("②b 松手收掉末发");

    // =========================================================================
    log("=== ③ Q 滑杆:拨一下 ⇒ 预览立刻发,140 ms 防抖到点提交一次 ===");
    newBucket("Q 滑杆");
    {
        // ②b 松手后选中的是第 5 点(bell)⇒ 工具条的 Q 滑杆可见。
        check(
            await waitFor(
                IN(`const qs = q('[data-curve-q]');
                    return !!(qs && qs.offsetParent !== null);`),
                3000,
            ),
            "(q0)前提:Q 滑杆可见(选中的是 bell 点)",
        );
        const kq = await logMark();
        await evaluate(
            IN(`const qs = q('[data-curve-q]');
                qs.value = "2.5";
                qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                return true;`),
        );
        const right = await logSince(kq);
        check(
            previewsOf(right).length === 1 && commitsOf(right).length === 0,
            `(q1)拨完立刻有一份预览、还没有提交(实得 ${JSON.stringify(right.map((e) => e.n))})`,
        );
        await sleep(400); // > 140 ms 防抖窗
        const all = await logSince(kq);
        eq(commitsOf(all).length, 1, "(q2)防抖到点提交一次");
        const iCommit = all.findIndex((e) => e.n === "setPanCurve");
        eq(previewsOf(all.slice(iCommit + 1)).length, 0, "(q3)提交之后零预览");
        const pv = previewsOf(all)[0];
        check(
            pv && pv.a[1].some((pt) => Math.abs(pt.q - 2.5) < 1e-9),
            "(q4)预览里带的就是新 Q 值 2.5",
        );
        check(await settled(), "(q5)回显到位");
    }
    assertClean("③ Q 滑杆");

    // =========================================================================
    log("=== ④ 拖动中 Ctrl+Z ⇒ 补发 previewPanCurve(v, null),松手零提交 ===");
    newBucket("拖动中 Ctrl+Z");
    {
        // 第 3 点(angle -24 / 1.5 dB,bell)。
        const p = await pointXY(-24, 1.5);
        // 真 Ctrl+Z 走 CDP 的输入管线,只送到**有焦点的那个 frame**:先把焦点放进 iframe 里的画布
        // (pointerdown 被 preventDefault,不会顺带给焦点),并断它真的在那儿 —— 焦点不在的话
        // 这一段测的是壳页的 <body>,「没中止」会长得和「中止了但没补发 null」一样。
        check(
            await evaluate(
                IN(`const c = gb("master-pancurve-canvas");
                    w.focus();
                    c.focus();
                    return d.activeElement === c;`),
            ),
            "(c0)前提:焦点在 iframe 里的曲线画布上",
        );
        const dc = await curveDiag();
        const kc = await logMark();
        await mouse("mousePressed", p.x, p.y);
        await mouse("mouseMoved", p.x + 2, p.y - 10);
        check(
            previewsOf(await logSince(kc)).length >= 1,
            "(c1)前提:拖动已发出预览(音频此刻按预览在响)",
        );
        await pressCtrlZ();
        const after = await curveDiag();
        eq(after.dragging, false, "(c1b)Ctrl+Z 中止了拖动");
        const mid = await logSince(kc);
        const nulls = previewsOf(mid).filter((e) => e.a[1] === null);
        check(
            nulls.length === 1 && nulls[0].a[0] === 1,
            `(c2)**补发了一次 previewPanCurve(1, null)** —— 音频回到已提交曲线(实得 ${JSON.stringify(previewsOf(mid).map((e) => (e.a[1] === null ? "null" : "pts")))})`,
        );
        eq(
            after.livePreviewCancels - dc.livePreviewCancels,
            1,
            "(c2b)诊断计数同步 +1",
        );
        await mouse("mouseReleased", p.x + 2, p.y - 10);
        await sleep(300);
        const all = await logSince(kc);
        eq(commitsOf(all).length, 0, "(c3)中止之后那一记松手零提交");
        const iNull = all.findIndex(
            (e) => e.n === "previewPanCurve" && e.a[1] === null,
        );
        eq(
            previewsOf(all.slice(iNull + 1)).length,
            0,
            "(c4)撤回之后不再有任何预览",
        );
        check(await settled(), "(c5)本地态已清");
    }
    assertClean("④ 拖动中 Ctrl+Z");

    // =========================================================================
    log("=== ⑤ 提交没被受理(observer)⇒ 补发 null ===");
    newBucket("提交未受理");
    {
        await evaluate(IN(`w.__liveRejectCommit = true; return true;`));
        const p = await pointXY(-24, 1.5); // ④ 中止了,点还在原处
        const dr = await curveDiag();
        const kr = await logMark();
        await mouse("mousePressed", p.x, p.y);
        await mouse("mouseMoved", p.x + 2, p.y - 10);
        await sleep(80);
        await mouse("mouseReleased", p.x + 2, p.y - 10);
        await sleep(300);
        const all = await logSince(kr);
        const cm = commitsOf(all);
        check(
            cm.length === 1 && cm[0].r && cm[0].r.observer === true,
            `(r1)前提:这次提交被回了 {observer:true}(实得 ${JSON.stringify(cm.map((e) => e.r))})`,
        );
        const iCommit = all.findIndex((e) => e.n === "setPanCurve");
        const tail = previewsOf(all.slice(iCommit + 1));
        check(
            tail.length === 1 && tail[0].a[1] === null,
            `(r2)**提交没被受理 ⇒ 补发 null**(引擎不会替我们撤预览;实得 ${JSON.stringify(tail.map((e) => (e.a[1] === null ? "null" : "pts")))})`,
        );
        eq(
            (await curveDiag()).livePreviewCancels - dr.livePreviewCancels,
            1,
            "(r3)诊断计数同步 +1",
        );
        await evaluate(IN(`w.__liveRejectCommit = false; return true;`));
        check(await settled(), "(r4)本地态已清");
    }
    assertClean("⑤ 提交未受理");

    // =========================================================================
    log(
        "=== ⑤b 引擎已切到 V2、回声未到时松手 ⇒ staleVersion,两版曲线都不变(SL-451)===",
    );
    newBucket("过期版本的提交");
    {
        const curves = () =>
            evaluate(`JSON.stringify(window.__SCVB_PREVIEW__.ctl.model.snapshot
                .versions.map((v) => v.pan_curve))`);
        const p = await pointXY(-24, 1.5);
        const ks = await logMark();
        await mouse("mousePressed", p.x, p.y);
        await mouse("mouseMoved", p.x + 2, p.y - 10);
        await sleep(80);
        const c0 = await curves();
        // 切换与松手放在**同一次 evaluate**(同一个 tick):回声是异步的(SL-357),此刻必然没到,
        // 不靠墙钟赌 250 ms 的窗。切换直接打 mock,绕过 UI 的 switchVersion。
        const seen = await evaluate(
            IN(`const c = gb("master-pancurve-canvas");
                const r = c.getBoundingClientRect();
                const fr = f.getBoundingClientRect();
                w.__SCVB_MOCK__.setVersionActive(2);
                const ui = w.__SCVB_OUTPUT__.curve().activeVersion;
                c.dispatchEvent(new w.PointerEvent("pointerup", {
                    bubbles: true, pointerId: 1, pointerType: "mouse", button: 0,
                    clientX: ${p.x + 2} - fr.left, clientY: ${p.y - 10} - fr.top,
                }));
                return { ui };`),
        );
        eq(
            seen.ui,
            1,
            "(s1)前提:引擎已在 V2,UI 仍以为是 V1(UI 侧守卫此刻比不出来)",
        );
        await sleep(300);
        await mouse("mouseReleased", p.x + 2, p.y - 10);
        const all = await logSince(ks);
        const cm = commitsOf(all);
        check(
            cm.length === 1 &&
                cm[0].a[1] === 1 &&
                cm[0].r &&
                cm[0].r.reason === "staleVersion",
            `(s2)**提交带着捕获时的版本 1,引擎回 staleVersion**(实得 ${JSON.stringify(cm.map((e) => [e.a[1], e.r]))})`,
        );
        eq(await curves(), c0, "(s3)**V1 / V2 的曲线都一字未动**");
        const iCommit = all.findIndex((e) => e.n === "setPanCurve");
        const tail = previewsOf(all.slice(iCommit + 1));
        check(
            tail.length === 1 && tail[0].a[1] === null,
            `(s4)没受理 ⇒ 补发 null 撤预览(实得 ${JSON.stringify(tail.map((e) => (e.a[1] === null ? "null" : "pts")))})`,
        );
        // 还原到 V1,⑥ 照旧在 demo 曲线上做。
        await evaluate(IN(`w.__SCVB_MOCK__.setVersionActive(1); return true;`));
        check(
            await waitFor(
                IN(`const cd = w.__SCVB_OUTPUT__.curve();
                    return cd.activeVersion === 1 && cd.curveSig.split("|").length === 6;`),
                5000,
            ),
            "(s5)已切回 V1,6 点仍在",
        );
        check(await settled(), "(s6)本地态已清");
    }
    assertClean("⑤b 过期版本的提交");

    // =========================================================================
    log(
        "=== ⑥ 拖动途中点集被远端改短(松手走 idx 越界早退、不提交)⇒ 补发 null ===",
    );
    newBucket("远端改短");
    {
        // 第 6 点(angle 72 / -2.2 dB,shelf right)—— 下标 5,远端改成 2 点后必越界。
        const p = await pointXY(72, -2.2);
        const de = await curveDiag();
        const ke = await logMark();
        await mouse("mousePressed", p.x, p.y);
        check((await curveDiag()).dragging === true, "(e0)前提:按住了第 6 点");
        await mouse("mouseMoved", p.x - 2, p.y - 8);
        check(
            previewsOf(await logSince(ke)).length >= 1,
            "(e1)前提:拖动已发出预览",
        );
        // 远端改点集(绕过 UI、不进日志):只剩 2 点。等回声进 store(指纹里只剩 2 段)。
        await evaluate(
            IN(`w.__liveOrig.setPanCurve.call(w.__SCVB_MOCK__, [
                    { angle: -40, gain_db: -3, shape: "bell", q: 1, side: "out" },
                    { angle: 40, gain_db: -3, shape: "bell", q: 1, side: "out" },
                ]);
                return true;`),
        );
        check(
            await waitFor(
                IN(
                    `return w.__SCVB_OUTPUT__.curve().curveSig.split("|").length === 2;`,
                ),
                5000,
            ),
            "(e1b)前提:远端改短的点集已进 store(此刻拖动下标 5 越界)",
        );
        await mouse("mouseReleased", p.x - 2, p.y - 8);
        await sleep(300);
        const all = await logSince(ke);
        eq(commitsOf(all).length, 0, "(e2)越界早退:不提交");
        const nulls = previewsOf(all).filter((e) => e.a[1] === null);
        check(
            nulls.length === 1,
            `(e3)**没有提交来收预览 ⇒ 就地补发 null**(实得 ${nulls.length} 次)`,
        );
        eq(
            (await curveDiag()).livePreviewCancels - de.livePreviewCancels,
            1,
            "(e4)诊断计数同步 +1",
        );
        eq((await curveDiag()).dragging, false, "(e5)拖动态已退出");
    }
    assertClean("⑥ 远端改短");

    // =========================================================================
    log("=== ⑦ [#457] 工具条不出卡片,每个按钮都点得到 ===");
    newBucket("工具条不出卡片");
    // 重新装一次页面;staleFullEvery=0:这几段不测过期回声,别让它插进来。
    await cdp.send("Page.navigate", {
        url: `${base}/web-preview/output.html?fixture=fifteen-tracks&staleFullEvery=0`,
    });
    check(await waitFor(READY), "页面重新装载");
    {
        const good = (p, shape, label) =>
            check(
                p &&
                    p.out <= 0.5 &&
                    p.miss.length === 0 &&
                    p.n === CONTROLS[shape] &&
                    p.h < 50,
                `(t1)${label}:一行、整条在卡片里、${CONTROLS[shape]} 个控件都点得到(实得 ${JSON.stringify(p && { 伸出: +p.out.toFixed(1), 点不到: p.miss, 控件: p.n, 高: p.h })})`,
            );
        for (const [zoom, angles] of [
            [1, [-95, 50, 95]],
            [0.65, [-95, 95]],
        ]) {
            check(await setZoom(zoom), `前提:缩放到 ${zoom}`);
            for (const angle of angles) {
                await setLang("zh");
                check(await setPoints([bellAt(angle, 0)]), "前提:点表就位");
                check(await stableCanvas(), "前提:画布位置稳定");
                await pick(angle, 0);
                // 点从头到尾没再选过:换语言、换形状之后都要自己重新定位。
                for (const lang of ["zh", "en", "fr"]) {
                    const at = `${zoom * 100}% / ${lang} / ${angle}°`;
                    check(await setLang(lang), `前提:切到 ${lang}`);
                    await twoFrames();
                    good(await barProbe(), "bell", `${at} / bell(刚换语言)`);
                    for (const shape of ["shelf", "cut", "bell"]) {
                        check(
                            await clickShape(shape),
                            `(t2)${at}:真鼠标点得中 ${shape}`,
                        );
                        good(await barProbe(), shape, `${at} / ${shape}`);
                    }
                }
            }
        }
        // 换形状时工具条一个像素都不许横着挪:连点两下,第二下要落在同一个按钮上。
        // 坐标只在点之前量一次,点完不重新量。
        for (const [lang, angles] of [
            ["zh", [30, 50, 95]],
            ["fr", [0, 50, 95]],
        ]) {
            await setLang(lang);
            for (const angle of angles) {
                check(await setPoints([bellAt(angle, 0)]), "前提:点表就位");
                await pick(angle, 0);
                const left = (await barProbe()).at[0];
                for (const shape of ["shelf", "cut", "bell", "cut", "shelf"]) {
                    const at = `${lang} / ${angle}° / → ${shape}`;
                    const pt = await shapeXY(shape);
                    await clickAt(pt);
                    await clickAt(pt, 2);
                    check(await settled(), `前提:${at} 回显到位`);
                    const got = await evaluate(
                        IN(`const fr = f.getBoundingClientRect();
                            const e = d.elementFromPoint(${pt.x} - fr.left, ${pt.y} - fr.top);
                            return {
                                under: e && e.getAttribute("data-curve-shape"),
                                pts: w.__SCVB_OUTPUT__.curve().curveSig.split("|").map((s) => s.split(":")[2]),
                            };`),
                    );
                    eq(
                        got,
                        { under: shape, pts: [shape] },
                        `(t6)${at}:双击之后鼠标下还是这个按钮,只有一个点、就是这个形状`,
                    );
                    eq((await barProbe()).at[0], left, `(t6)${at}:左缘不动`);
                }
            }
        }

        // 最宽的一种(法语 + 切除)选着不动,把缩放档位全走一遍。
        check(await clickShape("cut"), "前提:切到 cut");
        for (const zoom of [0.5, 0.8, 1.25, 1.5, 2, 1]) {
            check(await setZoom(zoom), `前提:缩放到 ${zoom}`);
            good(await barProbe(), "cut", `缩放改到 ${zoom * 100}% / fr / 95°`);
        }

        // 眼下没有哪种语言宽过卡片。人为把按钮撑宽:要折行,不能伸出去。
        const h1 = (await barProbe()).h;
        await evaluate(
            IN(`const st = d.createElement("style");
                st.id = "t457-wide";
                st.textContent = ".curve-toolbar__opt { padding: 3px 14px !important }";
                d.head.appendChild(st);
                return true;`),
        );
        await twoFrames();
        const wide = await barProbe();
        check(
            wide.h > h1 * 1.5 && wide.out <= 0.5 && wide.miss.length === 0,
            `(t3)比卡片还宽 ⇒ 折行,仍在卡片里、都点得到(原高 ${h1},实得 ${JSON.stringify(wide)})`,
        );
        await evaluate(
            IN(`d.getElementById("t457-wide").remove(); return true;`),
        );
        await twoFrames();
        eq((await barProbe()).h, h1, "撑宽撤掉 ⇒ 回到一行");

        // 靠右时工具条右端贴边:Q 从一位数拨到 10,滑杆不许在手底下挪开。
        check(await clickShape("bell"), "前提:切回 bell");
        const sliderX = async (v) => {
            await evaluate(
                IN(`const qs = q("[data-curve-q]");
                    qs.value = "${v}";
                    qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                    return true;`),
            );
            await twoFrames();
            return evaluate(
                IN(
                    `return +q("[data-curve-q]").getBoundingClientRect().left.toFixed(1);`,
                ),
            );
        };
        eq(await sliderX(10), await sliderX(5), "(t4)Q 拨到 10 滑杆不挪位");
        check(await settled(), "回显到位");

        // 点选着不动,卡片自己变小(窗口、横幅、RANGE 换档都会):跟着重新定位。
        check(await setPoints([bellAt(95, 9)]), "前提:点表就位");
        await pick(95, 9);
        const inset = (css) =>
            evaluate(
                IN(
                    `gb("master-pancurve").style.margin = "${css}"; return true;`,
                ),
            );
        await inset("12px 80px 0 0");
        await twoFrames();
        const small = await barProbe();
        check(
            small.out <= 0.5 && small.miss.length === 0 && small.low <= 1,
            `(t5)卡片变小 ⇒ 工具条仍在卡片里、贴着绘图区底边(实得 ${JSON.stringify(small)})`,
        );
        await inset("");
        await twoFrames();
    }
    assertClean("⑦ 工具条不出卡片");

    // =========================================================================
    log("=== ⑧ [#457] 高处的点:工具条让到底边;拖动途中不挪 ===");
    newBucket("工具条让位");
    {
        // 点中心和它上下左右 6 px 都要能按到(手柄画出来的半径约 5 px)。
        const reachable = (angle, db) =>
            evaluate(
                IN_ASYNC(`
                const m = await import("${base}/web/output/canvas/curve-editor.js");
                const c = gb("master-pancurve-canvas");
                const r = c.getBoundingClientRect();
                const x = r.left + (m.angleToX(${angle}) / m.PLOT_W) * r.width;
                const y = r.top + (m.dbToY(${db}) / m.PLOT_H) * r.height;
                return [[0, 0], [-6, 0], [6, 0], [0, -6], [0, 6]].every(
                    ([dx, dy]) => d.elementFromPoint(x + dx, y + dy) === c);`),
            );
        // 法语下卡片最矮、工具条最宽,最挤。
        for (const lang of ["zh", "fr"]) {
            check(await setLang(lang), `前提:切到 ${lang}`);
            for (const db of [12, 9, 6, 4, 3, 2, 1, 0, -12]) {
                check(await setPoints([bellAt(60, db)]), "前提:点表就位");
                await pick(60, db);
                const p = await barProbe();
                check(
                    p && p.out <= 0.5 && p.miss.length === 0,
                    `${lang} / ${db} dB:工具条仍整条在卡片里(实得 ${JSON.stringify(p)})`,
                );
                check(
                    await reachable(60, db),
                    `(h1)${lang} / ${db} dB:选中之后点没被工具条盖住`,
                );
            }
        }

        // 从 +9 拖到 −9,再拖回去:按住期间工具条的位置一个像素不变,松手才换边。
        check(await setPoints([bellAt(60, 9)]), "前提:点表就位");
        for (const [from, to] of [
            [9, -9],
            [-9, 9],
        ]) {
            const a = await pointXY(60, from);
            const b = await pointXY(60, to);
            check(await ensureHit(a), `(h2)${from} dB 处按得到点`);
            await mouse("mousePressed", a.x, a.y);
            const at0 = (await barProbe()).at;
            const seen = [];
            for (let i = 1; i <= 8; i++) {
                await mouse("mouseMoved", a.x, a.y + ((b.y - a.y) * i) / 8);
                // 拖动途中整页重画、工具条和卡片还变了尺寸(换语言是最省事的触发),再换回来。
                if (i === 2) await setLang("en");
                if (i === 4) await setLang("fr");
                await twoFrames();
                seen.push((await barProbe()).at);
            }
            check(
                (await curveDiag()).dragging === true,
                "前提:一直在拖,没有中止",
            );
            eq(
                seen,
                seen.map(() => at0),
                `(h3)${from} → ${to} dB:拖动途中工具条不动(每一步的左上角)`,
            );
            await mouse("mouseReleased", b.x, b.y);
            check(await settled(), "回显到位");
            const at1 = (await barProbe()).at;
            check(
                to > from ? at1[1] > at0[1] + 5 : at1[1] < at0[1] - 5,
                `(h4)${from} → ${to} dB:松手后换到另一边(上缘 ${at0[1]} → ${at1[1]})`,
            );
        }
    }
    assertClean("⑧ 工具条让位");

    // =========================================================================
    log("=== ⑨ [#457]「请选择方向」的提示:不盖住工具条,不挡画布 ===");
    newBucket("提示不挡");
    for (const db of [12, -12]) {
        check(await setPoints([bellAt(2, db)]), "前提:点表就位");
        await pick(2, db);
        check(await clickShape("shelf"), "前提:中心的点改成 shelf");
        const toast = await evaluate(
            IN(`const el = q(".curve-toast");
                if (!el || el.hidden) return null;
                const fr = f.getBoundingClientRect();
                const r = el.getBoundingClientRect();
                const c = gb("master-pancurve-canvas").getBoundingClientRect();
                const y = Math.min(Math.max(r.top + 1, c.top + 1), c.bottom - 1);
                return {
                    l: fr.left + r.left, t: fr.top + r.top, r: fr.left + r.right, b: fr.top + r.bottom,
                    onCanvas: y > r.top && y < r.bottom,
                    canvasHit: d.elementFromPoint((r.left + r.right) / 2, y) === gb("master-pancurve-canvas"),
                };`),
        );
        const p = await barProbe();
        check(toast !== null, "前提:提示出来了");
        check(
            toast && !overlap(toast, p.bar) && p.miss.length === 0,
            `(o1)${db} dB:提示不盖工具条(实得 ${JSON.stringify({ toast, bar: p.bar, 点不到: p.miss })})`,
        );
        check(
            toast && toast.onCanvas && toast.canvasHit,
            `(o2)${db} dB:提示压着画布的那一截不接鼠标(实得 ${JSON.stringify(toast)})`,
        );
    }
    assertClean("⑨ 提示不挡");

    // =========================================================================
    log("=== ⑩ [#457] 双击正好落在空态那行字上 ⇒ 加点、不选中文字 ===");
    newBucket("双击空态提示");
    for (const lang of ["zh", "en"]) {
        check(await setLang(lang), `前提:切到 ${lang}`);
        check(await setPoints([]), "前提:曲线清空");
        // 点表先进 store,那行字要等下一帧 render() 才显示。
        check(
            await waitFor(
                IN(`return gb("master-pancurve-emptyhint").offsetWidth > 20;`),
                3000,
            ),
            "前提:空态那行字显示着",
        );
        const hint = await evaluate(
            IN(`const el = gb("master-pancurve-emptyhint");
                const r = el.getBoundingClientRect();
                const fr = f.getBoundingClientRect();
                const c = gb("master-pancurve-canvas");
                const k = c.getBoundingClientRect();
                // 整块画布打一遍网格:空态下不许有别的东西盖在上面。
                const over = new Set();
                for (let i = 0; i <= 40; i++)
                    for (let j = 0; j <= 16; j++) {
                        const e = d.elementFromPoint(k.left + 1 + ((k.width - 2) * i) / 40, k.top + 1 + ((k.height - 2) * j) / 16);
                        if (e !== c) over.add(e ? e.className || e.tagName : "null");
                    }
                return {
                    select: w.getComputedStyle(el).userSelect,
                    x: fr.left + (r.left + r.right) / 2,
                    y: fr.top + (r.top + r.bottom) / 2,
                    over: [...over],
                };`),
        );
        eq(hint.over, [], `(d1)${lang}:画布上没有别的元素接走鼠标`);
        eq(hint.select, "none", `(d4)${lang}:那行字选不中`);
        await clickAt(hint);
        await clickAt(hint, 2);
        const after = await evaluate(
            IN(
                `return { sel: String(w.getSelection()), bar: !gb("master-pancurve-toolbar").hidden };`,
            ),
        );
        check(
            await waitFor(
                IN(
                    `return /^[^|]+:bell:1:out$/.test(w.__SCVB_OUTPUT__.curve().curveSig);`,
                ),
                3000,
            ),
            `(d2)${lang}:**双击字上 ⇒ 加了一个点**(实得 ${JSON.stringify((await curveDiag()).curveSig)})`,
        );
        eq(
            after,
            { sel: "", bar: true },
            `(d3)${lang}:没有选中文字,新点已选中`,
        );
    }
    assertClean("⑩ 双击空态提示");
} catch (e) {
    fail++;
    console.log(`  [FAIL] 冒烟过程抛错:${e && e.message ? e.message : e}`);
} finally {
    teardown();
}

if (fail > 0) {
    console.log(`\n❌ ${fail} 条断言失败`);
    process.exit(1);
}
console.log("\n✅ pan 曲线拖动实时预览(J157)页面级冒烟全绿");
process.exit(0);
