// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB Output 撤销作用面 —— **页面级**冒烟(无头 Chrome + CDP;SL-450)
// -----------------------------------------------------------------------------
// 两个**今天就存在**的撤销缺陷,一套里一起守。两件都只在真 DOM 上分辨得出来,
// node 侧的纯函数 / 源码正则一条都证不出:
//
//   ① **Ctrl+Z 豁免对滑杆 / 勾选框过宽**(用户可感知)。
//      `app.js` 那道「焦点在文本输入框时不拦截」的闸原先只看 `tagName === "INPUT"`
//      ⇒ `<input type="range">`(曲线工具条 Q 滑杆)与 `<input type="checkbox">`
//      (自动停、导览「不再显示」)一并落进豁免,焦点停在它们身上按 Ctrl+Z 直接
//      漏给**宿主撤销栈**,到不了插件。判据面是 `el.closest(选择器)` 的 CSS 语义 ——
//      仓内零 node_modules、没有 jsdom,自己写个 `closest` 桩就是在测那个桩;
//      真语义只有真浏览器给得出。
//   ② **拖动中按 Ctrl+Z,撤销被松手那一下抹掉**。曲线编辑器在 pointerdown 时把点集
//      抄进 `local.dragPoints`,pointerup 提交的是**那份抄本**。要分辨它必须有真
//      pointer capture + 真的一记松手,而且要断的是「那一次提交**没有发生**」——
//      一件没发生的事:看画面分不出「没提交」与「提交了但 mock 回显还没到」,
//      故读 `__SCVB_OUTPUT__.curve().commits` 这个**计数**,并配一条「本该 +1」的
//      对照臂(同样的拖动不按 Ctrl+Z ⇒ commits 必须 +1)。没有对照臂的话,
//      这一套在「拖动根本没跑起来」时同样全绿。
//
// 跑什么(同一条会话上连续走完):
//   ① `?fixture=fifteen-tracks`(demo 快照:pan_curve 6 点、非只读)首帧;
//   ② **豁免矩阵 × 真 closest**:在页内 import 真的 `web/shared/context-menu.js`,
//      对**真造出来的**元素逐格判定 —— text / number / 缺省无 type 放行(回归格,
//      防止收窄把立意一起收掉),range / checkbox / select / contenteditable="false"
//      拦截;并对**生产页上那 10 个真控件**逐个核一遍
//      (**本卡收回 3 + 1 回归格 + 6 保留** —— 那个回归格是档位下拉:base 上的闸按
//       tagName 判,`<select>` 本来就不在豁免面内,本卡对它**零行为改动**);
//      外加 select 在右键那一侧仍放行(两处用途正当不同,别被「统一」掉);
//   ③ **真键路径**:CDP `Input.dispatchKeyEvent` 发真 Ctrl+Z,焦点先落到各类控件上
//      (发之前断言 `activeElement` 真的是它 —— 焦点没进去的话这一格测的是 `<body>`,
//      会静默变成假绿),读 `defaultPrevented` 判「拦没拦」;
//   ④ **拖动中 Ctrl+Z**:对照臂(不按 ⇒ commits +1)+ 实验臂(按 ⇒ commits 不变、
//      aborts +1、dragging=false);
//   ④b **Q 滑杆的 140ms 防抖在飞时按 Ctrl+Z** ⇒ [SL-460] 那一发**先冲刷落地、undo 后发**
//      (对照臂:不按 ⇒ 照常提交;SL-450 时这一格断的是「被掐掉」,已翻转);
//   ④c **防抖已经落地之后**按 Ctrl+Z ⇒ abortEdit 必须空跑、`aborts` 不涨
//      (钉 `commitTimer` 开火后清零;测量窗覆盖「拨动 -> 落地」全程,只跨 Ctrl+Z 会被自愈吃掉);
//   ④d 同 ④c,但走**滚轮**那一处 arm —— 两处 arm 各验一次,不外推(C11 就是这么漏过的);
//   ⑤ **拖动中换版本**:同一个 `abortEdit()` 的第二条触发路径,但**失效面不同** ——
//      §1.17 的 `setPanCurve` 写「当前激活版本」,不中止就是把 V1 的
//      抄本**整表写进 V2**,用户丢的是 V2 的曲线。故这一段除计数外还断**数据**:
//      V1 按住 -> 切 V2 -> 松手,V2 的点集指纹必须一字不变。
//      ⚠ 夹具要先 copyVersion 把 V2 填成 6 点:空 V2 上 `onPointerUp` 的
//      `idx >= cur.length` 早退会**替版本闸兜住**提交,只看计数的判据分辨不出闸在不在;
//   ⑥ **跨版本落地守卫:每一类在飞写者各一格**(拖动 / 滚轮 / Q 滑杆)—— 本地那一路由
//      `switchVersion()` 发前的 `settlePendingEdits()` 关死([SL-460] 起防抖那两类是**按 V1
//      冲刷落地再切**,断 setPanCurve 先于 setVersionActive、V2 不变、V1 收到);各配对照臂;
//   ⑦ **远端换版本**(直接打 mock 后端、绕过 UI 的 `switchVersion`)⇒ `render()` 的回声闸
//      必须在回声到达那一刻中止 —— 这是那道闸**唯一**可达的路径,⑥ 里它一次都没被执行到;
//   ⑦b [SL-460] 远端换版本时 **Q 滑杆防抖在飞** ⇒ 只能丢弃(定时器被清、commit() 零调用)——
//      Ctrl+Z / 本地切版本改成冲刷之后,abortEdit 那行 clearTimeout 只剩这一条路径;
//   ⑧ **commit 在途窗**:松手后**不换版本**时版本闸不许开火(钉 `pendingVersion` 不再被
//      提前清成哨兵 0)。⚠ 这一段要先把 mock 的 `setPanCurve` 包成**跨宏任务**才测得出来 ——
//      默认 mock 是纯微任务解析,在途窗几乎不存在;并配反向对照(在途窗里真换版本 ⇒ 闸照常开火);
//   ⑧b **真鼠标点一次形状按钮**:逐帧记高亮,点一次就变、状态回来之前不跳回去;只点一下点、点已经
//      选着的形状都零提交;状态没回来就连点两下,两下都在。各种先后(没受理 / 撤销 / 载入工程 /
//      换版本)在 smoke-curve-editor.mjs ⑭ 里用手动推进的桥逐格走;
//   ⑨ 每段零 console.error、零未捕获异常。
// ⚠ 这份清单此前只列到 ⑥,而正文已经跑到 ⑧ —— **同一份头注里有两张清单**(这张 + 下面
//   删除式网格那张),复审轮 4 只同步了后者。改判据面时**两张都要同步**。
//
// 删除式网格(**注入未提交**,逐格实跑过;**24 格全部按设计转红 / 0 格未红**,且红在
// 设计接住它的那条断言上 —— 不是「红了就算」)。被注入的是**产品代码**,不是本文件。
// ⚠ 这个数按**最近一次整套实跑**(gates r6 那一轮)同步:本文件此前写着「15 格」,
//   而判据面在复审轮 1/2/3 各扩过一次,15 是轮 1 的旧数 —— **头注是本卡删除式验证的
//   唯一书面口径,它漂了就没有第二处能对出来**。改判据面之后必须连这个数一起更新。
//   下面分组按 24 格展开:
//   白名单本体(8 格,红在 ②③):range / checkbox / select 各自放回文本族白名单;
//     删掉 `input:not([type])` / `input[type=number]` / `input[type=text]` 三条回归项;
//     contenteditable 三条换成裸 `[contenteditable]`(`="false"` 被放行);
//     `EDITABLE_SELECTOR` 丢掉 `, select`(拆分把右键那不该动的一半也动了)。
//   Ctrl+Z 闸接线(1 格,红在 ③):判据换回 `a.tagName === "INPUT"` 旧形态。
//   中止在飞编辑那一族(13 格,红在 ④④b④c④d⑤⑥⑦⑧):
//     · 摘掉 runHistory 里的 `abortEdit()`;
//     · `abortEdit()` 里逐条去掉 `dragging=false` / `clearTimeout` /
//       `releasePointerCapture` / `dragPoints=null`(4 格,各红各的);
//     · 摘掉 `render()` 里的版本闸(⇒ ⑦ 的 (h6)(h7)(h9));
//     · 把 `render()` 闸的条件退回只看 `dragging`(⇒ ⑧ 的 (k10));
//     · 摘掉 `switchVersion()` 发前的 abortEdit(⇒ ⑥ 两臂);
//     · 滚轮 / Q 滑杆各自不记 `pendingVersion`(⇒ 各自的**对照臂** (g6c) / (f1));
//     · 滚轮 / Q 滑杆的防抖回调各自不清 `commitTimer`(⇒ (j4) / (i4));
//     · `onPointerUp` 里提前把 `pendingVersion` 清成哨兵 0(⇒ ⑧ 的 (k4)(k6))。
//   node 侧源码不变式(2 格,判据 = smoke-undo-redo.mjs):旧 `tagName` 形态回来;
//     `EDITABLE_SELECTOR` 不再由 `EDITABLE_TEXT_SELECTOR` 派生。
//   ⇒ 8 + 1 + 13 + 2 = **24**。
//   ⚠ **[SL-460] 订正(批 2-C)**:撤销 / 本地切版本从「中止在飞防抖」改成「先冲刷」之后,
//     上面「中止在飞编辑那一族」里有几格的**落点与红点变了**,别照上面的原文去注入:
//     · 「runHistory / switchVersion 里的 abortEdit()」两格 → 现在那两处是
//       `await settlePendingEdits()`,摘掉它分别红在 ④b 的 (f2)/(f2c) 与 ⑥ 的 (g5)/(g12);
//     · 「abortEdit() 去掉 clearTimeout」原红在 ④b —— ④b 已不经过它,改由 ⑦b 的 (n6) 接;
//     · 「滚轮 / Q 滑杆各自不记 pendingVersion」「各自不清 commitTimer」:两处已合进
//       `armCommit()`,各只剩**一个**落点(不再能分开注入);清 commitTimer 那一句现在在
//       `commit()` 开头。
//     · 「摘掉 render() 里的版本闸 / 把条件退回只看 dragging」:那道闸的代码搬进了
//       `reconcile()`(render() 每次调它),照旧注入那一句。
//     本次按新面重跑的结果与新增格(flushPending 本体、⑦b)记在批 2-C 的 PR 描述里;
//     上面那个 24 是 SL-450 当时的数,**未按新面重数**。
//   ⚠ **一处订正(复审轮 3)**:这里曾写着「C8(把 render 闸退回只看 `dragging`)
//     钉不住、造不出确定性输入」——**那句是假的,已删**。真因是 mock 的桥**纯微任务
//     解析**、commit 的在途窗几乎不存在,于是没有任何一格观测得到那半边。
//     ⑧ 造出跨宏任务的桥桩之后 **C8 当场转红**(红在 (k10))。
//     ⇒ 「钉不住」常常只是**尺子还没造出来**,不是真的不可达 —— 下这个结论之前
//     先问「我的夹具有没有把那个时间窗做出来」。
//     (至今仍未被任何一格钉住的只剩 commit() 里那道消费点守卫,原因写在它自己的
//      注释里:在途窗内 UI 的版本号本身是陈旧的,属契约层残余。)
// ⚠ 一条实测教训写在这里:`lostpointercapture` 是**排任务**派发的,不在
//   `releasePointerCapture()` 那一行同步发出 —— (d8b) 起初写成即刻读,结果被一个
//   与捕获毫无关系的注入(去掉 `dragPoints=null`)带红。现在是有界 waitFor。
//
// 用法:node web-preview/tests/smoke-undo-scope-page.mjs [仓库根绝对路径]
//   --chrome=<路径>  显式指定浏览器
// 退出码:0 = 全绿;1 = 有断言失败;2 = 环境里没有 Chrome/Edge;
//   3 = 浏览器在但这一次没起来/没连上(gates 打 [FLAKY-SKIP])。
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
const userDataDir = createProfileDir("scvb-undo-scope-");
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

// 取画布坐标之前先等布局停下来(拼进 IN_ASYNC 的片段,用到其中的 c / d / f / w)。
//
// 为什么:坐标在页内算好、再由 CDP 按下,中间布局一动就按空,表现是「没进拖动态」且
// commits / aborts 都是 0。实测会动它的有两件事,到得早晚都看机器忙不忙:
//   · demo 的第一份状态到了,「采集中」横幅上屏:画布下移约 45 px,曲线点约 22 px,
//     超过 12 px 的命中半径。①末尾已专门等它上屏;
//   · 自带字体是 `font-display: swap`,加载完时曲线点动约 11 px,贴着命中半径的边。
//
// 条件 = 字体加载完,且画布位置与尺寸**持续 400 ms 不变**(与 smoke-zoom-legacy-page 同一口径)。
// 等不到就抛错,不带着一个不可靠的坐标往下走。页面不出帧时这里的 10 秒上界走不到,
// 由 cdp.send 的 20 秒截止时间(CDP_DEFAULT_TIMEOUT_MS)兜住,同样抛错判红。
const SETTLED = `{
    w.__undoScopeDown = null; // 清掉上一次按下的记录:这次若没进 iframe,downInfo 要显示 null
    const t0 = w.performance.now();
    let last = "";
    let since = t0;
    for (;;) {
        await new Promise((ok) => w.requestAnimationFrame(ok));
        const b = c.getBoundingClientRect();
        const now = [b.left, b.top, b.width, b.height].join(",");
        const t = w.performance.now();
        if (now !== last || d.fonts.status !== "loaded") since = t;
        last = now;
        if (t - since >= 400) {
            const fr = f.getBoundingClientRect();
            w.__undoScopeAim = { left: fr.left + b.left, top: fr.top + b.top, w: b.width, h: b.height };
            break;
        }
        if (t - t0 > 10000)
            throw new Error("画布 10s 内没停下来:" + last + ",字体 " + d.fonts.status);
    }
}`;

// 「没进拖动态」时附在失败信息里:按下点、取坐标时的画布、按下那一刻的画布、真正命中的元素。
// 位置全部是顶层页面坐标,可以直接对比。
const downInfo = async (aim) =>
    `按下点 ${JSON.stringify(aim)};取坐标时的画布与实际按下 ` +
    JSON.stringify(
        await evaluate(
            IN(
                `return { aimCanvas: w.__undoScopeAim || null, down: w.__undoScopeDown || null };`,
            ),
        ),
    );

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

async function mouse(type, x, y, button) {
    await cdp.send("Input.dispatchMouseEvent", {
        type,
        x,
        y,
        button: button || "left",
        buttons: type === "mouseReleased" ? 0 : 1,
        clickCount: 1,
        pointerType: "mouse",
    });
}

const curveDiag = () => evaluate(IN(`return w.__SCVB_OUTPUT__.curve();`));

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

    // demo 快照的 `ui.tour_seen=false` ⇒ tour 询问卡连着一整块 `.sc-scrim` 罩在页上,
    // 真鼠标事件会全部落到那块罩子上、一记都到不了画布。先按「暂不」收掉它。
    // ⚠ 收完**必须**断 `elementFromPoint` 真的落回画布:少了这一断,④⑤ 里
    // 「pointerdown 没进拖动态」会长得和「中止逻辑起了作用」一模一样,
    // 而后者恰恰是本套要证的东西 —— 遮挡会把这一套整段变成假绿。
    check(
        await evaluate(
            IN(`const later = gb("tour-ask-later");
                if (later) later.click();
                const ov = gb("tour-ask");
                return !ov || ov.hidden === true;`),
        ),
        "tour 询问卡已收起(它的 scrim 会吃掉所有真鼠标事件)",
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
        "画布中心点此刻**命中画布本身**(无遮挡;④⑤ 的真鼠标事件由此才有意义)",
    );
    // demo 的第一份状态什么时候到不固定,到了之后横幅上屏、画布下移。等它真的上屏,
    // 后面取的坐标才不会被它顶掉(见 SETTLED 头注)。
    check(
        await waitFor(
            IN(`const b = gb("banner-fpPausedByCapture");
                return !!b && b.getBoundingClientRect().height > 0;`),
        ),
        "demo 的第一份状态已到(「采集中」横幅已上屏)",
    );
    await evaluate(
        IN(`w.addEventListener("pointerdown", (ev) => {
                const r = gb("master-pancurve-canvas").getBoundingClientRect();
                const t = ev.target;
                // 换成顶层页面坐标,与 CDP 按下用的(即「取坐标」那一组)同一套,才好直接对比。
                const fr = f.getBoundingClientRect();
                w.__undoScopeDown = {
                    x: fr.left + ev.clientX,
                    y: fr.top + ev.clientY,
                    hit: (t.getAttribute && t.getAttribute("data-gb")) || t.className || t.tagName,
                    canvas: { left: fr.left + r.left, top: fr.top + r.top, w: r.width, h: r.height },
                    fonts: d.fonts.status,
                };
            }, true);
            return true;`),
    );
    assertClean("① 首帧");

    // =========================================================================
    log("=== ② 豁免矩阵 × 真 closest(页内 import 真模块,判真造出来的元素)===");
    newBucket("豁免矩阵");
    {
        // 七格矩阵。前三格是**回归格** —— 收窄很容易把「焦点在文本框时别拦」这个
        // 立意一起收掉,那才是豁免存在的全部理由。
        const MATRIX = [
            ["input", { type: "text" }, true, "text 放行(立意本身)"],
            ["input", { type: "number" }, true, "number 放行(立意本身)"],
            ["input", {}, true, "缺省无 type 放行(缺省即 text)"],
            ["input", { type: "range" }, false, "range **拦截**(本卡新增行为)"],
            [
                "input",
                { type: "checkbox" },
                false,
                "checkbox **拦截**(本卡新增行为)",
            ],
            ["select", {}, false, "select **拦截**(下拉无文本撤销语义)"],
            // ⚠ 这一格是**预防格**:`web/output` 全仓今天**零 contenteditable**
            // (grep 零命中),所以它守的不是某个现存元素,而是**将来**有人加一块
            // `contenteditable="false"` 时别被裸 `[contenteditable]` 属性选择器放行。
            // 别把它读成「页面上有这么个区域」。
            [
                "div",
                { contenteditable: "false", tabindex: "0" },
                false,
                'contenteditable="false" 拦截(预防格:今天页面上没有这种元素)',
            ],
        ];
        const got = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/shared/context-menu.js");
            const cases = ${JSON.stringify(MATRIX.map(([tag, attrs]) => [tag, attrs]))};
            const out = [];
            for (const [tag, attrs] of cases) {
                const el = d.createElement(tag);
                for (const [k, v] of Object.entries(attrs)) el.setAttribute(k, v);
                d.body.appendChild(el);
                out.push({
                    text: m.isEditableTextTarget(el),
                    any: m.isEditableTarget(el),
                });
                el.remove();
            }
            return out;
        `),
        );
        check(
            Array.isArray(got) && got.length === MATRIX.length,
            `矩阵取到 ${MATRIX.length} 格读数(实得 ${Array.isArray(got) ? got.length : got})`,
        );
        if (Array.isArray(got) && got.length === MATRIX.length) {
            MATRIX.forEach(([, , want, label], i) => {
                eq(got[i].text, want, `(a${i + 1})Ctrl+Z 豁免:${label}`);
            });
            // 右键那一侧:select **仍放行**(两处用途正当不同,别被「统一」掉)。
            // 这一格是本次拆分的唯一回归风险面,单独钉住。
            eq(
                got[5].any,
                true,
                "(a8)右键菜单仍放行 select —— 下拉的右键菜单归宿主系统,与文本撤销无关",
            );
            // 其余六格两侧同值 ⇒ 拆分没有改到右键侧任何别的判定。
            for (const i of [0, 1, 2, 3, 4, 6]) {
                eq(
                    got[i].any,
                    got[i].text,
                    `(a9.${i})除 select 外两侧判定逐格相同(第 ${i} 格)`,
                );
            }
        }

        // ---- 生产页上的真控件:**本卡收回 3 + 1 回归格 + 6 保留**,逐个核 ----
        // 这一组与上面的矩阵**不重复**:矩阵钉的是「哪些 type 该拦」,这一组钉的是
        // 「本页面上那些控件确实是那些 type」——枚举漂了(有人把 Q 滑杆换成 number
        // 输入框、把勾选框换成 div)上面全绿、这里才红。
        const PROD = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/shared/context-menu.js");
            const pick = (sel) => {
                const el = q(sel);
                return el ? m.isEditableTextTarget(el) : "缺失";
            };
            return {
                // ---- 本卡收回的(3)----
                qSlider: pick('[data-curve-q]'),
                autostop: pick('.wave-autostop__input'),
                dontShow: pick('[data-gb="guide-overlay-dontshow"]'),
                // ---- 回归格(1)----
                // ⚠ [复审轮 4 记账订正] scaleSelect **不是本卡收回的**:base 上那道闸是
                // \`tagName === "INPUT" || "TEXTAREA" || isContentEditable\`,而 <select>
                // 的 tagName 是 SELECT ⇒ **它本来就不在豁免面内、本来就被拦截**。
                // 本卡对它**零行为改动**,这一格钉的是「改成白名单之后它仍被拦」。
                // [UI-1] 起这个锚点是共享缩放下拉的根节点(div,web/shared/scale-select.js),
                // 不再是 <select>;它同样不是可编辑文本 ⇒ 仍被拦,这一格的判据不变。
                scaleSelect: pick('[data-gb="settings-scale-select"]'),
                // ---- 该保留(6:豁免的立意本身)----
                verRename: pick('.ver-rename__input'),
                tcStart: pick('[data-gb="master-range-start-bars"]'),
                tcEnd: pick('[data-gb="master-range-end-bars"]'),
                inspPan: pick('[data-gb="inspector-pan-input"]'),
                inspVol: pick('[data-gb="inspector-vol-input"]'),
                trackLabel: pick('.tracks-row__label-input'),
            };
        `),
        );
        // ⚠ 先断「十列都取到了布尔值」:任何一列写错选择器都会变成 "缺失",
        // 而 "缺失" 不等于 false —— 不先拦这一道,选择器打错字会让判据静默变空。
        for (const [k, v] of Object.entries(PROD || {})) {
            check(
                typeof v === "boolean",
                `(b0)生产控件 ${k} 在页面上找得到(实得 ${JSON.stringify(v)})`,
            );
        }
        for (const k of ["qSlider", "autostop", "dontShow"]) {
            eq(PROD[k], false, `(b1)生产控件 ${k}:Ctrl+Z **拦截**(本卡收回)`);
        }
        // 回归格:本卡对它零行为改动 —— base 上就不在豁免面内(见上面 PROD 里的注释)。
        eq(
            PROD.scaleSelect,
            false,
            "(b1r)生产控件 scaleSelect:Ctrl+Z **仍拦截**(**回归格**,不是本卡收回的)",
        );
        for (const k of [
            "verRename",
            "tcStart",
            "tcEnd",
            "inspPan",
            "inspVol",
            "trackLabel",
        ]) {
            eq(PROD[k], true, `(b2)生产控件 ${k}:Ctrl+Z 放行(文本族,保留)`);
        }
    }
    assertClean("② 豁免矩阵");

    // =========================================================================
    log("=== ③ 真键路径(CDP 发真 Ctrl+Z;先断焦点真的进去了)===");
    newBucket("真键路径");
    {
        // 探针挂在**冒泡**阶段的 document 上:产品那道闸是 capture 阶段的,
        // 冒泡这一轮跑在它之后,读到的 defaultPrevented 才是它的处置结果。
        await evaluate(
            IN(`
            if (!w.__undoScopeProbe) {
                w.__undoScopeProbe = { seen: 0, prevented: null, active: "" };
                d.addEventListener("keydown", (ev) => {
                    if (!(ev.ctrlKey || ev.metaKey)) return;
                    if (String(ev.key).toLowerCase() !== "z") return;
                    w.__undoScopeProbe.seen++;
                    w.__undoScopeProbe.prevented = ev.defaultPrevented;
                }, false);
            }
            return true;
        `),
        );

        const KEYS = [
            ["input", { type: "text" }, true, "text:不拦(留给文本框自己撤销)"],
            ["input", { type: "range" }, false, "range:**拦截**"],
            ["input", { type: "checkbox" }, false, "checkbox:**拦截**"],
            ["select", {}, false, "select:**拦截**"],
        ];
        for (const [tag, attrs, expectPass, label] of KEYS) {
            // 造元素 + 真 focus;**发键之前**断言 activeElement 就是它 ——
            // 焦点没进去的话这一格测的是 <body>(恒被拦),会静默假绿。
            const focused = await evaluate(
                IN(`
                const el = d.createElement(${JSON.stringify(tag)});
                for (const [k, v] of Object.entries(${JSON.stringify(attrs)}))
                    el.setAttribute(k, v);
                el.id = "__undoScopeProbeEl";
                d.body.appendChild(el);
                w.focus();
                el.focus();
                w.__undoScopeProbe.seen = 0;
                w.__undoScopeProbe.prevented = null;
                w.__undoScopeProbe.active = d.activeElement === el
                    ? "ok"
                    : (d.activeElement ? d.activeElement.tagName : "null");
                return w.__undoScopeProbe.active;
            `),
            );
            check(
                focused === "ok",
                `(c0)${label}:焦点真的落到了该控件上(实得 ${focused})`,
            );
            await pressCtrlZ();
            const probe = await evaluate(
                IN(`
                const el = d.getElementById("__undoScopeProbeEl");
                if (el) el.remove();
                return { ...w.__undoScopeProbe };
            `),
            );
            // 键真的到页面了吗 —— 到不了的话 prevented 恒 null,四格会一起「假通过」。
            check(
                probe.seen === 1,
                `(c1)${label}:真 Ctrl+Z 到达页面一次(实得 seen=${probe.seen})`,
            );
            eq(
                probe.prevented,
                !expectPass,
                `(c2)${label}:${expectPass ? "不 preventDefault(漏给文本框)" : "preventDefault(不漏给宿主撤销栈)"}`,
            );
        }
    }
    assertClean("③ 真键路径");

    // =========================================================================
    log("=== ④ 拖动中 Ctrl+Z ⇒ 中止在飞拖动,松手不再提交陈旧抄本 ===");
    newBucket("拖动中 Ctrl+Z");
    {
        // 画布上一个**一定命中**的点:直接问页面「第 3 个点此刻画在哪」。
        // 逻辑→CSS 的换算走真模块(PLOT_W / angleToX / dbToY),不在测试里抄第二份。
        const where = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            // 点集从**下行状态**取:预览 mock 的 demo 快照是 6 点,取中间那个
            // (angle=0, gain_db=0)——离两侧邻点最远,命中最稳。
            const p = { angle: 0, gain_db: 0 };
            return {
                x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
                w: r.width,
                h: r.height,
            };
        `),
        );
        check(
            where && where.w > 50 && where.h > 20,
            `画布已布局出真实尺寸(实得 ${JSON.stringify(where)})`,
        );

        // ---- 对照臂:同样的拖动,**不按** Ctrl+Z ⇒ commits 必须 +1 ----------
        // 没有这一臂,整个 ④ 在「拖动压根没跑起来」时同样全绿 —— 那时实验臂的
        // 「commits 没变」是因为什么都没发生,不是因为中止逻辑起了作用。
        const before0 = await curveDiag();
        await mouse("mousePressed", where.x, where.y);
        const dragging0 = await curveDiag();
        check(
            dragging0.dragging === true,
            `(d1)对照臂:pointerdown 后确实进了拖动态(实得 ${JSON.stringify(dragging0)};${await downInfo(where)})`,
        );
        await mouse("mouseMoved", where.x + 30, where.y - 18);
        await mouse("mouseReleased", where.x + 30, where.y - 18);
        const after0 = await curveDiag();
        eq(
            after0.commits - before0.commits,
            1,
            "(d2)对照臂:松手提交了一次(这一臂证明本套看得见一次提交)",
        );
        eq(after0.aborts - before0.aborts, 0, "(d3)对照臂:零中止");

        // mock 的 §2.1 回声是**异步**的(SL-357)——等它落地再算下一臂的坐标。
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().hasPreview === false;`),
                5000,
            ),
            "(d4)对照臂:回显到位,本地预览态已清",
        );

        // ---- 实验臂:拖到一半按 Ctrl+Z ⇒ 中止;随后那记松手不许再提交 --------
        const where2 = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            // 换一个**上一臂没碰过**的点(demo 快照第 5 点:angle=28, gain_db=1.8)。
            // 不去追上一臂那个点的新位置:它经 movePointTo 归一化+重排之后,落点要
            // 反推才知道,而反推错了表现出来就是「没进拖动态」—— 与本格要测的
            // 「中止生效」长得一样。换个干净的点,歧义就不存在。
            const p = { angle: 28, gain_db: 1.8 };
            return {
                x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
            };
        `),
        );
        const before1 = await curveDiag();
        // 指针捕获的释放是 abortEdit 的第二件事,而它在「提交没提交」上看不出来:
        // 隐式释放在 pointerup 时也会发生,所以只看结果分辨不出有没有显式放。
        // 闩住 `lostpointercapture` 并在**松手之前**读它 —— 这个时刻只有显式释放
        // 才可能让它合上。
        await evaluate(
            IN(`const c = gb("master-pancurve-canvas");
                w.__undoScopeLostCapture = false;
                if (!c.__undoScopeCapHook) {
                    c.__undoScopeCapHook = true;
                    c.addEventListener("lostpointercapture", () => {
                        w.__undoScopeLostCapture = true;
                    });
                }
                return true;`),
        );
        await mouse("mousePressed", where2.x, where2.y);
        const dragging1 = await curveDiag();
        check(
            dragging1.dragging === true,
            `(d5)实验臂:pointerdown 后确实进了拖动态(实得 ${JSON.stringify(dragging1)};${await downInfo(where2)})`,
        );
        await mouse("mouseMoved", where2.x + 25, where2.y - 12);
        const midCommits = (await curveDiag()).commits;

        await pressCtrlZ(); // ← 拖动中按下

        const aborted = await curveDiag();
        eq(aborted.dragging, false, "(d6)Ctrl+Z ⇒ 在飞拖动被中止(dragging)");
        eq(aborted.hasPreview, false, "(d7)Ctrl+Z ⇒ 本地预览抄本被丢弃");
        eq(
            aborted.aborts - before1.aborts,
            1,
            "(d8)Ctrl+Z ⇒ abortEdit() 确实认领了这一次(计数 +1)",
        );

        // ⚠ 用**有界 waitFor**、不用即刻读:`lostpointercapture` 按规范是**排一个任务**
        // 派发的,不在 releasePointerCapture() 那一行同步发出。即刻读会把「事件还在队列里」
        // 读成「没放捕获」—— 删除式网格里一个与捕获无关的注入(去掉丢弃抄本那一行)
        // 就把它带红过一次,那是假红。仍然是有牙的断言:真不放捕获的话,松手之前这个
        // 闩锁永远合不上,3s 到点转红(C4 那一格实测如此)。
        check(
            await waitFor(
                IN(`return w.__undoScopeLostCapture === true;`),
                3000,
            ),
            "(d8b)Ctrl+Z ⇒ 指针捕获已被显式放掉(**松手之前**就判定,隐式释放还没轮到)",
        );

        // 关键的一记:松手。旧行为在这里把陈旧抄本整表提交上去,把 undo 抹掉。
        await mouse("mouseReleased", where2.x + 25, where2.y - 12);
        await sleep(200); // 给「若真发生了提交」一个上屏窗口,避免读得太早
        const after1 = await curveDiag();
        eq(
            after1.commits - midCommits,
            0,
            "(d9)**中止之后那一记松手零提交** —— 陈旧抄本没有被写回去(缺陷一的落点)",
        );
    }
    assertClean("④ 拖动中 Ctrl+Z");

    // =========================================================================
    log(
        "=== ④b Q 滑杆的 140ms 防抖在飞时 Ctrl+Z ⇒ [SL-460] 先冲刷落地、再发 undo ===",
    );
    newBucket("Q 滑杆防抖");
    {
        // [SL-460] **本格语义已翻转**。SL-450 时这里断的是「Ctrl+Z 把在飞的那一发掐掉」
        // (abortEdit 丢弃);那等于用户拨完 Q 滑杆 140ms 内按 Ctrl+Z ⇒ Q 值弹回去、
        // undo 还撤掉了更早那一笔 = 撤多了。现在 runHistory 先走 settlePendingEdits():
        // 那一发**先按原样提交**、等它回来,undo 才发出去 ⇒ 撤掉的正是这一下。
        // 断三件事:恰提交一次(不是零、也不是定时器再补一次)、冲刷计数 +1、
        // 桥面上 setPanCurve **排在** undo 之前(读页内调用日志的下标,不读时间)。
        // abortEdit 里那行 clearTimeout 原先由本格钉着,现在改由 ⑦b(远端换版本时
        // 防抖在飞 ⇒ 只能丢弃)钉 —— Ctrl+Z 这一路已不再经过它。
        const ready = await evaluate(
            IN(`const qs = q('[data-curve-q]');
                const wrap = q('.curve-toolbar__q');
                if (!qs || !wrap || wrap.hidden) return "工具条 Q 滑杆不可用";
                return "ok";`),
        );
        check(ready === "ok", `(f0)Q 滑杆此刻在工具条上(实得 ${ready})`);

        if (ready === "ok") {
            const bump = (v) =>
                evaluate(
                    IN(`const qs = q('[data-curve-q]');
                        qs.value = ${JSON.stringify(String(v))};
                        qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                        return qs.value;`),
                );

            // ---- 对照臂:拨一下、**不按** Ctrl+Z ⇒ 140ms 后必须提交一次 ----
            const b0 = await curveDiag();
            await bump(2.0);
            await sleep(400); // > 140ms 防抖窗
            eq(
                (await curveDiag()).commits - b0.commits,
                1,
                "(f1)对照臂:拨完滑杆,防抖窗到点提交一次(证明本格看得见这条路径)",
            );

            // ---- 实验臂:拨一下、140ms 内按 Ctrl+Z ⇒ 那一发先落地、undo 后发 ----
            check(
                await evaluate(
                    IN(`const mk = w.__SCVB_MOCK__;
                        if (!w.__scopeLog) {
                            w.__scopeLog = [];
                            for (const n of ["setPanCurve", "undo", "setVersionActive"]) {
                                const orig = mk[n];
                                mk[n] = function (...a) {
                                    w.__scopeLog.push(n);
                                    return orig.apply(mk, a);
                                };
                            }
                        }
                        return true;`),
                ),
                "(f1b)调用日志装上(setPanCurve / undo / setVersionActive)",
            );
            const b1 = await curveDiag();
            const L1 = await evaluate(IN(`return w.__scopeLog.length;`));
            await bump(3.0);
            await pressCtrlZ();
            check(
                await waitFor(
                    IN(`return w.__scopeLog.slice(${L1}).includes("undo");`),
                    3000,
                ),
                "(f2a)undo 到达桥面",
            );
            const f2 = await curveDiag();
            eq(
                f2.commits - b1.commits,
                1,
                "(f2)**Ctrl+Z 之前在飞的防抖提交被冲刷落地**(提交恰一次,不是丢弃)",
            );
            eq(f2.flushes - b1.flushes, 1, "(f2b)flushPending 认领了这一发");
            {
                const seq = await evaluate(
                    IN(`return w.__scopeLog.slice(${L1});`),
                );
                const iP = seq.indexOf("setPanCurve");
                const iU = seq.indexOf("undo");
                check(
                    iP >= 0 && iU >= 0 && iP < iU,
                    `(f2c)**setPanCurve 先于 undo 到桥面**(undo 撤的是这一下;实得 ${JSON.stringify(seq)})`,
                );
            }
            await sleep(400); // 把防抖窗整段走完:定时器若没被清掉,这里会再提交一次
            eq(
                (await curveDiag()).commits - b1.commits,
                1,
                "(f2d)防抖窗走完后仍恰一次(冲刷时定时器已清,不会再补发)",
            );

            // ---- 「等回执」:undo 要等冲刷那一发**落地**才发 ----
            // 只看调用顺序的话,flushPending 不 await 回执也照样「先调 setPanCurve 后调 undo」
            // (调用本身是同步发出的),这一格就钉不住 await。把 mock 的 setPanCurve 包成晚
            // 300ms 才回,记下「回来了」的时刻,断它排在 undo 之前。
            check(
                await evaluate(
                    IN(`const mk = w.__SCVB_MOCK__;
                        if (!mk.__origSPC3) mk.__origSPC3 = mk.setPanCurve;
                        mk.setPanCurve = function (...a) {
                            return new Promise((r) => setTimeout(() => {
                                w.__scopeLog.push("setPanCurve:done");
                                r(mk.__origSPC3.apply(mk, a));
                            }, 300));
                        };
                        return true;`),
                ),
                "(f3a)setPanCurve 已包成晚 300ms 回执",
            );
            await sleep(300);
            const L3 = await evaluate(IN(`return w.__scopeLog.length;`));
            await bump(2.5);
            await pressCtrlZ();
            check(
                await waitFor(
                    IN(`return w.__scopeLog.slice(${L3}).includes("undo");`),
                    3000,
                ),
                "(f3b)undo 到达桥面",
            );
            {
                const seq = await evaluate(
                    IN(`return w.__scopeLog.slice(${L3});`),
                );
                const iD = seq.indexOf("setPanCurve:done");
                const iU = seq.indexOf("undo");
                check(
                    iD >= 0 && iU >= 0 && iD < iU,
                    `(f3c)**undo 等到冲刷那一发的回执之后才发**(实得 ${JSON.stringify(seq)})`,
                );
            }
            check(
                await evaluate(
                    IN(`const mk = w.__SCVB_MOCK__;
                        if (mk.__origSPC3) { mk.setPanCurve = mk.__origSPC3; delete mk.__origSPC3; }
                        return true;`),
                ),
                "(f3d)已还原 mock 的 setPanCurve",
            );
            await sleep(600);
        }
    }
    assertClean("④b Q 滑杆防抖");

    // =========================================================================
    log(
        "=== ④c 防抖**已经落地**之后按 Ctrl+Z ⇒ abortEdit 必须空跑(aborts 不涨)===",
    );
    newBucket("防抖落地后的空跑");
    {
        // [复审轮 2【重要】] `setTimeout` 返回正整数,回调里不清零的话
        // `!!local.commitTimer` 从第一次防抖提交起**恒真** ⇒ hasPendingEdit() 永久为真
        // ⇒ abortEdit() 的早退再也挡不住空跑,`aborts` 退化成「按了几次 undo」。
        // 那会让 (h8)/(n5) 的 `>= 1` **恒真、失去分辨力** —— 判据还在,牙没了。
        // ([SL-460] 前这里还点名 (g5b)/(g12b);那两格已改断 flushes,不再读 aborts。)
        // 这一格钉的就是「**什么都没在飞的时候,abortEdit 必须什么都不做**」。
        const ready = await evaluate(
            IN(`const qs = q('[data-curve-q]');
                const wrap = q('.curve-toolbar__q');
                return qs && wrap && !wrap.hidden ? "ok" : "不可用";`),
        );
        check(ready === "ok", `(i0)Q 滑杆此刻可用(实得 ${ready})`);
        if (ready === "ok") {
            const i0 = await curveDiag();
            await evaluate(
                IN(`const qs = q('[data-curve-q]');
                    qs.value = "5.5";
                    qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                    return true;`),
            );
            // ⚠ 等那一发**真的落地**(不是只等 140ms):commits 涨了才算落地,
            // 否则下面断的就成了「防抖还在飞时按 Ctrl+Z」——那是 ④b 已经测过的另一件事。
            check(
                await waitFor(
                    IN(
                        `return w.__SCVB_OUTPUT__.curve().commits > ${i0.commits};`,
                    ),
                    5000,
                ),
                "(i1)那一发防抖提交确实落地了(commits 涨过)",
            );
            check(
                await waitFor(
                    IN(
                        `return w.__SCVB_OUTPUT__.curve().hasPreview === false;`,
                    ),
                    5000,
                ),
                "(i2)回显到位,本地抄本已清 —— 此刻**什么都没在飞**",
            );
            const i1 = await curveDiag();
            // ⚠ [复审轮 3 后补] 测量窗必须覆盖**拨滑杆 -> 落地**这一整段,不能只跨
            // Ctrl+Z 那一下:若 commitTimer 开火后没清零,render() 的版本闸会在
            // 在途窗里**自己先开一次火**并顺手把 commitTimer 清掉 —— 等测到 Ctrl+Z
            // 那一步时现场已经打扫干净,只跨 Ctrl+Z 的判据读到 0、当成「没事」。
            // 实测:删除式 C12 在只跨 Ctrl+Z 的写法下 rc=0 不红。
            eq(
                i1.aborts - i0.aborts,
                0,
                "(i4)**拨滑杆 -> 落地全程零中止**(在途窗里版本闸不许自己开火)",
            );
            await pressCtrlZ();
            const i2 = await curveDiag();
            eq(
                i2.aborts - i1.aborts,
                0,
                "(i3)**什么都没在飞时按 Ctrl+Z,abortEdit 空跑、aborts 不涨**(少那行 commitTimer=0 这里就红)",
            );
        }
    }
    assertClean("④c 防抖落地后的空跑");

    // =========================================================================
    log("=== ④d 同 ④c,但走**滚轮**那一处 arm(两处各验一次,不外推)===");
    newBucket("滚轮防抖落地后的空跑");
    {
        // ⚠ 为什么不能只有 ④c:`local.commitTimer = 0;` 是**两处**分别加的
        // (滚轮一处、Q 滑杆一处)。④c 只驱动 Q 滑杆 ⇒ 删掉**滚轮**那一行时
        // ④c 照样绿。实测:删除式 C11 第一次跑就是这么漏过去的,而 C12 红了 ——
        // 「只验一处就外推」当场现形。两处各给一格。
        const wXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            return {
                x: fr.left + r.left + r.width / 2,
                y: fr.top + r.top + r.height / 2,
            };
        `),
        );
        const j0 = await curveDiag();
        await cdp.send("Input.dispatchMouseEvent", {
            type: "mouseWheel",
            x: wXY.x,
            y: wXY.y,
            deltaX: 0,
            deltaY: -120,
        });
        // 等那一发**真的落地**(commits 涨 + 回显清空),不是只等 140ms。
        const landed = await waitFor(
            IN(`return w.__SCVB_OUTPUT__.curve().commits > ${j0.commits};`),
            5000,
        );
        check(landed, "(j1)滚轮那一发防抖提交确实落地了(commits 涨过)");
        if (landed) {
            check(
                await waitFor(
                    IN(
                        `return w.__SCVB_OUTPUT__.curve().hasPreview === false;`,
                    ),
                    5000,
                ),
                "(j2)回显到位,本地抄本已清 —— 此刻什么都没在飞",
            );
            const j1 = await curveDiag();
            // 同 (i4):测量窗覆盖「滚轮 -> 落地」全程,理由见那一格的注释。
            eq(
                j1.aborts - j0.aborts,
                0,
                "(j4)**滚轮 -> 落地全程零中止**(在途窗里版本闸不许自己开火)",
            );
            await pressCtrlZ();
            const j2 = await curveDiag();
            eq(
                j2.aborts - j1.aborts,
                0,
                "(j3)**滚轮路径落地后按 Ctrl+Z,abortEdit 空跑、aborts 不涨**(少滚轮那行 commitTimer=0 就红)",
            );
        }
    }
    assertClean("④d 滚轮防抖落地后的空跑");

    // =========================================================================
    log("=== ⑤ 拖动中换版本 ⇒ V2 的点集一个字节都不许变 ===");
    newBucket("拖动中换版本");
    {
        // ---- 夹具前置:先把 V1 复制进 V2,让 V2 有 6 个点 --------------------
        // ⚠ **不这么做这一段测不出东西**:demo 快照里 V2 是空版本(0 点),而
        // `onPointerUp` 有一道 `idx >= cur.length` 早退 —— 目标版本点数不足时,
        // 陈旧抄本的提交会被那道早退顺手挡掉,**版本闸在不在都不会提交**。
        // 实测过:摘掉 render() 里的版本闸,空 V2 上「松手零提交」那格照样绿。
        // 那是本仓「判据不可分辨」的典型形态 —— 另一条路径在兜底,而判据名字不变。
        // 复制之后 V2 有 6 点、下标在范围内,漏掉的提交才真的会把 V1 的抄本写进 V2。
        check(
            await evaluate(
                IN(`const b = gb("header-version-copy");
                    if (!b || b.getAttribute("data-disabled") === "1") return false;
                    b.click();
                    const ok = gb("header-version-copy-ok");
                    if (!ok) return false;
                    ok.click();
                    return true;`),
            ),
            "(e-pre1)触发了 copyVersion(V1 -> V2)",
        );
        // 切到 V2 读它此刻的指纹(这就是「本次操作之后必须一字不变」的基准)。
        check(
            await evaluate(
                IN(`const c2 = gb("header-version-chip-2");
                    if (!c2 || c2.getAttribute("data-disabled") === "1") return false;
                    c2.click();
                    return true;`),
            ),
            "(e-pre2)切到 V2",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`),
                6000,
            ),
            "(e-pre3)激活版本 = V2",
        );
        const sigV2Before = (await curveDiag()).curveSig;
        // 先断基准**非空**:V2 还是空版本的话,这一整段恒绿而什么都没测到
        // (正是上面注释里说的那种不可分辨)。数点数不数字符串 —— 指纹用 | 分隔。
        check(
            typeof sigV2Before === "string" &&
                sigV2Before.split("|").filter(Boolean).length === 6,
            `(e-pre4)V2 基准指纹有 6 个点(实得 ${
                typeof sigV2Before === "string"
                    ? sigV2Before.split("|").filter(Boolean).length
                    : JSON.stringify(sigV2Before)
            } 个)—— 空 V2 会让本段恒绿`,
        );
        // 切回 V1 再开始拖。
        check(
            await evaluate(
                IN(`const c1 = gb("header-version-chip-1");
                    if (!c1 || c1.getAttribute("data-disabled") === "1") return false;
                    c1.click();
                    return true;`),
            ),
            "(e-pre5)切回 V1",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                6000,
            ),
            "(e-pre6)激活版本 = V1",
        );

        const where3 = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            // 上面两臂都没动 angle=-72 那个点,拿它当锚。
            return {
                x: fr.left + r.left + (m.angleToX(-72) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(-2.5) / m.PLOT_H) * r.height,
            };
        `),
        );
        const before2 = await curveDiag();
        eq(before2.activeVersion, 1, "(e0)起手停在 V1");
        await mouse("mousePressed", where3.x, where3.y);
        const dragging2 = await curveDiag();
        check(
            dragging2.dragging === true,
            `(e1)pointerdown 后确实进了拖动态(实得 ${JSON.stringify(dragging2)};${await downInfo(where3)})`,
        );
        eq(dragging2.pendingVersion, 1, "(e2)抄本记下了它属于 V1");
        await mouse("mouseMoved", where3.x + 20, where3.y - 10);

        // 换版本。用 chip 的 click()(直达 switchVersion):此刻画布持着 pointer
        // capture,真鼠标点不到 header —— 而本格要测的是**中止逻辑**,不是点击路由。
        check(
            await evaluate(
                IN(`const c2 = gb("header-version-chip-2");
                    if (!c2 || c2.getAttribute("data-disabled") === "1") return false;
                    c2.click();
                    return true;`),
            ),
            "(e3)点到了 V2 chip(未被置灰)",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`),
                6000,
            ),
            "(e4)激活版本已切到 V2(§2.1 回声到位)",
        );
        // ⚠ 不能读完 activeVersion 就立刻断 dragging:版本闸落在 `render()` 里,
        // 而 render 是 **rAF 合帧**的 —— store 已是新版本、render 还没轮到跑,
        // 这中间有一整帧的窗口。这里等的是**效果**本身,并给一个有界超时:
        // 闸被删掉的话 dragging 会一直是 true,这条 waitFor 就超时转红(非空断言)。
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().dragging === false;`),
                6000,
            ),
            "(e5)换版本 ⇒ 在飞拖动被中止(等 render() 那一帧,上界 6s)",
        );
        const afterSwitch = await curveDiag();
        eq(afterSwitch.hasPreview, false, "(e6)换版本 ⇒ 本地预览抄本被丢弃");
        eq(
            afterSwitch.aborts - before2.aborts,
            1,
            "(e7)换版本 ⇒ abortEdit() 认领了这一次(计数 +1)",
        );

        const mid2 = afterSwitch.commits;
        await mouse("mouseReleased", where3.x + 20, where3.y - 10);
        // 给「若真发生了提交」把回声走完的时间(mock 的 §2.1 回声是异步的,SL-357)。
        await sleep(1000);
        const after2 = await curveDiag();
        eq(after2.commits - mid2, 0, "(e8)换版本后那一记松手零提交(计数面)");
        // ---- 数据面:这才是这一段真正要守的东西 -----------------------------
        // 与 (e8) 是**不同的失效面**:计数说的是「有没有发起提交」,这一条说的是
        // 「V2 的数据有没有被改掉」。用户丢的是 V2 的曲线,不是一次计数。
        eq(after2.activeVersion, 2, "(e9)读指纹时仍停在 V2(读对了版本)");
        eq(
            after2.curveSig,
            sigV2Before,
            "(e10)**V2 的点集一个字节都没变** —— V1 的抄本没有被整表写进 V2",
        );
    }
    assertClean("⑤ 拖动中换版本");

    // =========================================================================
    log("=== ⑥ 跨版本落地守卫:**每一类在飞写者各一格** ===");
    newBucket("跨版本守卫逐写者");
    {
        let wheelV1Before = null; // 滚轮臂起手时 V1 的指纹(对照臂里核「V1 真的收到了」)
        // 为什么要逐写者:`local.dragPoints` 有**三类**能跨版本在飞的写者 ——
        // 拖动(抄本在 pointerdown 捕获)、滚轮 140ms 防抖、Q 滑杆 140ms 防抖。
        // ⑤ 只走了拖动那一条,而**第一版的版本闸正是只盖住了它**(闸挂在
        // `local.dragging` 上,两条防抖路径它根本看不见)。只测拖动就是上一轮漏掉
        // 这两条的原因,所以这里各给一格。
        //
        // 同步写者(addAt / deleteAt / onKeyDown / setShape / setSide / setSlope)
        // **不在此列,且不是漏测**:它们推表与提交在同一个 tick 里,JS 单线程下
        // 版本不可能中途改变 —— 没有可跨的窗口,造不出会红的输入。这一句是结论,
        // 不是省略:要它们也红,得先造出一个它们并不存在的异步窗口。
        const armSwitchBack = async (toV) =>
            evaluate(
                IN(`const c = gb("header-version-chip-${toV}");
                    if (!c || c.getAttribute("data-disabled") === "1") return false;
                    c.click();
                    return true;`),
            );

        // 现在停在 V2(⑤ 的尾态)。先回 V1,并确认 V1 上有可选中的点。
        check(await armSwitchBack(1), "(g0)切回 V1");
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                6000,
            ),
            "(g1)激活版本 = V1",
        );

        // 选中一个点,让工具条(Q 滑杆)出来 —— 两条防抖路径都要它。
        const pXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            const p = { angle: -50, gain_db: -12 };
            return {
                x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
            };
        `),
        );

        // ---- 写者 B:滚轮 140ms 防抖 --------------------------------------
        {
            const b0 = await curveDiag();
            // 滚轮要先有选中点:点一下(没拖动,不提交)
            await mouse("mousePressed", pXY.x, pXY.y);
            await mouse("mouseReleased", pXY.x, pXY.y);
            await sleep(400);
            const b1 = await curveDiag();
            check(
                b1.activeVersion === 1,
                `(g2)滚轮臂:起手仍在 V1(实得 ${b1.activeVersion})`,
            );
            eq(b1.commits - b0.commits, 0, "(g2b)滚轮臂:只点一下选中 ⇒ 零提交");
            // 滚一下 ⇒ 排一个 140ms 的提交;**不等它到点**就换版本
            const L1 = await evaluate(IN(`return w.__scopeLog.length;`));
            await cdp.send("Input.dispatchMouseEvent", {
                type: "mouseWheel",
                x: pXY.x,
                y: pXY.y,
                deltaX: 0,
                deltaY: -120,
            });
            check(await armSwitchBack(2), "(g3)滚轮臂:防抖在飞时切到 V2");
            check(
                await waitFor(
                    IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`),
                    6000,
                ),
                "(g4)滚轮臂:激活版本 = V2",
            );
            const sigV2 = (await curveDiag()).curveSig;
            await sleep(600); // 把 140ms 防抖窗整段走完,给它开火的机会
            const b2 = await curveDiag();
            // [SL-460] 观测量从「这一发被取消」翻成「**这一发先按 V1 落地、再切**」:
            // switchVersion() 在发出切换之前 await settlePendingEdits(),此刻引擎仍在 V1。
            // crossVersionDrops **本来就该是 0**(落地时版本没变,消费点守卫不开火)。
            eq(
                b2.commits - b1.commits,
                1,
                "(g5)**滚轮臂:那一发防抖提交在切版本之前冲刷落地**(恰一次)",
            );
            eq(
                b2.flushes - b1.flushes,
                1,
                "(g5b)滚轮臂:flushPending 认领了这一发",
            );
            eq(
                b2.crossVersionDrops - b1.crossVersionDrops,
                0,
                "(g5c)滚轮臂:消费点守卫零开火(落地时引擎仍在 V1)",
            );
            {
                const seq = await evaluate(
                    IN(`return w.__scopeLog.slice(${L1});`),
                );
                const iP = seq.indexOf("setPanCurve");
                const iV = seq.indexOf("setVersionActive");
                check(
                    iP >= 0 && iV >= 0 && iP < iV,
                    `(g5d)**滚轮臂:setPanCurve 先于 setVersionActive**(实得 ${JSON.stringify(seq)})`,
                );
            }
            eq(b2.curveSig, sigV2, "(g6)**滚轮臂:V2 的点集一个字节都没变**");
            wheelV1Before = b1.curveSig;
        }

        // ---- 写者 B 的**对照臂**:同样滚一下,**不换版本** ⇒ 必须照常提交 -----
        // ⚠ 没有这一臂,「滚轮推表时记 pendingVersion」那一行删掉不会有任何用例变红:
        // 它的作用之一是**别让上一次编辑留下的陈旧 pendingVersion 触发误中止**,
        // 而那只有在「本该正常提交的一发」上才看得出来(Q 滑杆侧由 ④b 的 (f1) 担这个角色)。
        {
            check(await armSwitchBack(1), "(g6a)滚轮对照臂:回到 V1");
            check(
                await waitFor(
                    IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                    6000,
                ),
                "(g6b)滚轮对照臂:激活版本 = V1",
            );
            // [SL-460] 数据面:滚轮臂那一发落在 **V1**(它本来的那一版)上。
            check(
                wheelV1Before !== null &&
                    (await curveDiag()).curveSig !== wheelV1Before,
                "(g6b2)**滚轮臂冲刷的那一发落在了 V1 上**(V1 指纹变了)",
            );
            await mouse("mousePressed", pXY.x, pXY.y);
            await mouse("mouseReleased", pXY.x, pXY.y);
            await sleep(400);
            const k0 = await curveDiag();
            await cdp.send("Input.dispatchMouseEvent", {
                type: "mouseWheel",
                x: pXY.x,
                y: pXY.y,
                deltaX: 0,
                deltaY: -120,
            });
            await sleep(600); // 走完 140ms 防抖窗
            const k1 = await curveDiag();
            eq(
                k1.commits - k0.commits,
                1,
                "(g6c)**滚轮对照臂:不换版本时那一发防抖提交照常发生**(证明没有被误中止)",
            );
        }

        // ---- 写者 C:Q 滑杆 140ms 防抖 ------------------------------------
        {
            check(await armSwitchBack(1), "(g7)Q 滑杆臂:切回 V1");
            check(
                await waitFor(
                    IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                    6000,
                ),
                "(g8)Q 滑杆臂:激活版本 = V1",
            );
            // 选中一个 bell 点(Q 滑杆只在非 cut 时可见)
            const qXY = await evaluate(
                IN_ASYNC(`
                const m = await import("${base}/web/output/canvas/curve-editor.js");
                const c = gb("master-pancurve-canvas");
                ${SETTLED}
                const r = c.getBoundingClientRect();
                const fr = f.getBoundingClientRect();
                const p = { angle: -24, gain_db: 1.5 };
                return {
                    x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                    y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
                };
            `),
            );
            await mouse("mousePressed", qXY.x, qXY.y);
            await mouse("mouseReleased", qXY.x, qXY.y);
            await sleep(400);
            const c0 = await curveDiag();
            const ready = await evaluate(
                IN(`const qs = q('[data-curve-q]');
                    const wrap = q('.curve-toolbar__q');
                    return qs && wrap && !wrap.hidden ? "ok" : "不可用";`),
            );
            check(ready === "ok", `(g9)Q 滑杆臂:滑杆可用(实得 ${ready})`);
            if (ready === "ok") {
                const L2 = await evaluate(IN(`return w.__scopeLog.length;`));
                await evaluate(
                    IN(`const qs = q('[data-curve-q]');
                        qs.value = "4.5";
                        qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                        return true;`),
                );
                check(
                    await armSwitchBack(2),
                    "(g10)Q 滑杆臂:防抖在飞时切到 V2",
                );
                check(
                    await waitFor(
                        IN(
                            `return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`,
                        ),
                        6000,
                    ),
                    "(g11)Q 滑杆臂:激活版本 = V2",
                );
                const sigV2b = (await curveDiag()).curveSig;
                await sleep(600);
                const c1 = await curveDiag();
                // 同滚轮臂([SL-460]):观测量是「先按 V1 冲刷落地、再切」。
                eq(
                    c1.commits - c0.commits,
                    1,
                    "(g12)**Q 滑杆臂:那一发防抖提交在切版本之前冲刷落地**(恰一次)",
                );
                eq(
                    c1.flushes - c0.flushes,
                    1,
                    "(g12b)Q 滑杆臂:flushPending 认领了这一发",
                );
                {
                    const seq = await evaluate(
                        IN(`return w.__scopeLog.slice(${L2});`),
                    );
                    const iP = seq.indexOf("setPanCurve");
                    const iV = seq.indexOf("setVersionActive");
                    check(
                        iP >= 0 && iV >= 0 && iP < iV,
                        `(g12c)**Q 滑杆臂:setPanCurve 先于 setVersionActive**(实得 ${JSON.stringify(seq)})`,
                    );
                }
                eq(
                    c1.curveSig,
                    sigV2b,
                    "(g13)**Q 滑杆臂:V2 的点集一个字节都没变**",
                );
                // 数据面:Q=4.5 落在 V1 上(它本来的那一版)。
                check(await armSwitchBack(1), "(g13a)Q 滑杆臂:切回 V1 核数据");
                check(
                    await waitFor(
                        IN(
                            `return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`,
                        ),
                        6000,
                    ),
                    "(g13b)Q 滑杆臂:激活版本 = V1",
                );
                check(
                    (await curveDiag()).curveSig.includes("bell:4.5"),
                    "(g13c)**Q 滑杆臂冲刷的 Q=4.5 落在了 V1 上**",
                );
            }
        }
    }
    assertClean("⑥ 跨版本守卫逐写者");

    // =========================================================================
    log("=== ⑦ **远端**换版本(不经 UI)⇒ render() 的闸必须在回声那一刻中止 ===");
    newBucket("远端换版本");
    {
        // ⚠ 为什么必须有这一段:⑥ 的两臂点的是 header 的 chip,走 `switchVersion()`,
        // 而那条路已经在**发出切换之前**就 abortEdit 了 —— 于是 `render()` 里那道闸
        // 在 ⑥ 里**一次都没被执行到**。实测证据:摘掉那道闸、或把它的条件退回
        // 只看 `dragging`,⑥ 全绿(删除式 C6/C8 当场未红)。
        // (这句说的是**⑥ 这一段**的局限,不是说那两格至今没人管:
        //  C6 现由本段 ⑦ 钉住,C8 由 ⑧ 的 (k10) 钉住 —— 两格今天都会红。)
        // 远端切换(ARMED 轻确认 / 另一侧实例 / §2.1 增量)掐不到源头,只能靠这道闸。
        //
        // 造法:直接调 mock 后端的 `setVersionActive` —— **绕过 UI 的 switchVersion**,
        // 引擎当场换版本、UI 只能等 `scvb.state` 回声知道。这正是远端切换的形状。
        // armSwitchBack 定义在 ⑥ 的块作用域里,这里不复用它(跨块引用会 ReferenceError,
        // 实测踩过一次),就地点 chip。
        check(
            await evaluate(
                IN(`const c1 = gb("header-version-chip-1");
                    if (!c1 || c1.getAttribute("data-disabled") === "1") return false;
                    c1.click();
                    return true;`),
            ),
            "(h0)回到 V1",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                6000,
            ),
            "(h1)激活版本 = V1",
        );
        const hXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            const p = { angle: 72, gain_db: -2.2 };
            return {
                x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
            };
        `),
        );
        const h0 = await curveDiag();
        await mouse("mousePressed", hXY.x, hXY.y);
        const hDrag = await curveDiag();
        check(
            hDrag.dragging === true,
            `(h2)pointerdown 后进了拖动态(实得 ${JSON.stringify(hDrag.dragging)};${await downInfo(hXY)})`,
        );
        eq(hDrag.pendingVersion, 1, "(h3)在飞编辑记下了它属于 V1");
        await mouse("mouseMoved", hXY.x - 25, hXY.y - 12);

        // **远端**换版本:直接打 mock 后端,UI 完全不知情
        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    if (!mk || typeof mk.setVersionActive !== "function") return false;
                    mk.setVersionActive(2);
                    return true;`),
            ),
            "(h4)远端把激活版本切到 V2(绕过 UI 的 switchVersion)",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`),
                6000,
            ),
            "(h5)回声到达,UI 侧也看到 V2 了",
        );
        // 闸落在 rAF 合帧的 render() 里,等**效果**并给上界(闸被删就超时转红)
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().dragging === false;`),
                6000,
            ),
            "(h6)**远端换版本 ⇒ render() 的闸中止了在飞拖动**(上界 6s)",
        );
        const hAfter = await curveDiag();
        eq(hAfter.hasPreview, false, "(h7)远端换版本 ⇒ 本地预览抄本被丢弃");
        check(
            hAfter.aborts - h0.aborts >= 1,
            `(h8)远端换版本 ⇒ abortEdit 认领了这一次(实得 +${hAfter.aborts - h0.aborts})`,
        );
        const sigV2h = hAfter.curveSig;
        const midH = hAfter.commits;
        await mouse("mouseReleased", hXY.x - 25, hXY.y - 12);
        await sleep(1000);
        const hEnd = await curveDiag();
        eq(hEnd.commits - midH, 0, "(h9)远端换版本后那一记松手零提交");
        eq(hEnd.activeVersion, 2, "(h10)读指纹时仍停在 V2");
        eq(
            hEnd.curveSig,
            sigV2h,
            "(h11)**V2 的点集一个字节都没变** —— V1 的抄本没有被写进 V2",
        );
    }
    assertClean("⑦ 远端换版本");

    // =========================================================================
    log(
        "=== ⑦b **远端**换版本时 Q 滑杆防抖在飞 ⇒ 只能丢弃(引擎已在新版本上)===",
    );
    newBucket("远端换版本 × 防抖");
    {
        // [SL-460] Ctrl+Z / 本地切版本已改成「先冲刷」,不再经过 abortEdit 的 clearTimeout;
        // 那一行唯一还在起作用的路径是这里:远端切换回声到达时引擎**已经**在新版本上,
        // 冲刷只会写错版本,只能丢弃。钉的是「定时器被清、commit() 一次都没被调用」——
        // 少了停表那两行(clearTimeout + commitTimer = 0),定时器照样开火,commit() 被调用
        // (消费点守卫会丢掉它,所以数据不坏,但 commits 会 +1)。
        check(
            await evaluate(
                IN(`const c1 = gb("header-version-chip-1");
                    if (!c1 || c1.getAttribute("data-disabled") === "1") return false;
                    c1.click();
                    return true;`),
            ),
            "(n0)回到 V1",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                6000,
            ),
            "(n1)激活版本 = V1",
        );
        const nXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const pts = (w.__SCVB_OUTPUT__.curve().curveSig || "").split("|")
                .map((s) => s.split(":"));
            const bell = pts.find((p) => p[2] === "bell");
            if (!bell) return null;
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            return {
                x: fr.left + r.left + (m.angleToX(Number(bell[0])) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(Number(bell[1])) / m.PLOT_H) * r.height,
            };
        `),
        );
        check(!!nXY, "(n2)V1 上找得到一个 bell 点");
        await mouse("mousePressed", nXY.x, nXY.y);
        await mouse("mouseReleased", nXY.x, nXY.y);
        await sleep(400);
        const ready = await evaluate(
            IN(`const qs = q('[data-curve-q]');
                const wrap = q('.curve-toolbar__q');
                return qs && wrap && !wrap.hidden ? "ok" : "不可用";`),
        );
        check(
            ready === "ok",
            `(n3)Q 滑杆可用(实得 ${ready};${await downInfo(nXY)})`,
        );
        // ⚠ mock 的 §2.1 回声默认晚 250ms(SL-357),比 140ms 防抖窗长 ⇒ 定时器会**先于**
        // 回声开火,那一档由引擎按版本号拒掉(SL-451;见 smoke-pancurve-live-page ⑤b),不是本格
        // 要测的东西。临时把回声切成同步(`caps.syncStateEcho`,壳页会话上的 mock 模型),
        // 让回声赶在 140ms 之内到 —— 这才是「回声闸中止在飞防抖」那条路径。
        eq(
            await evaluate(`(() => {
                const s = window.__SCVB_PREVIEW__;
                if (!s || !s.ctl || !s.ctl.model || !s.ctl.model.caps) return "no-caps";
                s.ctl.model.caps.syncStateEcho = true;
                return "ok";
            })()`),
            "ok",
            "(n3b)回声临时切成同步",
        );
        const n0 = await curveDiag();
        await evaluate(
            IN(`const qs = q('[data-curve-q]');
                qs.value = "6.5";
                qs.dispatchEvent(new w.Event("input", { bubbles: true }));
                w.__SCVB_MOCK__.setVersionActive(2);
                return true;`),
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 2;`),
                6000,
            ),
            "(n4)远端切到 V2,回声到达",
        );
        await sleep(600); // 走完 140ms 防抖窗
        await evaluate(`(() => {
            window.__SCVB_PREVIEW__.ctl.model.caps.syncStateEcho = false;
            return true;
        })()`);
        const n1 = await curveDiag();
        check(
            n1.aborts - n0.aborts >= 1,
            `(n5)回声闸中止了在飞的防抖(aborts 实得 +${n1.aborts - n0.aborts})`,
        );
        eq(
            n1.commits - n0.commits,
            0,
            "(n6)**定时器已被清,commit() 一次都没被调用**(少 abortEdit 里停表那两行就红)",
        );
        eq(
            n1.flushes - n0.flushes,
            0,
            "(n7)远端那一路不冲刷(引擎已在新版本上)",
        );
    }
    assertClean("⑦b 远端换版本 × 防抖");

    // =========================================================================
    log("=== ⑧ commit 在途窗:松手后**不换版本**时,版本闸不许开火 ===");
    newBucket("在途窗不误中止");
    {
        // ⚠⚠ **这一格今天的 mock 钉不住,必须先把尺子造出来。**
        // `web/shared/bridge.js` 的 mock 路径是
        //     const call = (name) => async (...args) => mock[name](...args);
        // —— **纯微任务解析**,await 回来不跨宏任务、rAF 排不进去 ⇒「commit 已发出、
        // 回显还没到」这一窗在 mock 里几乎不存在,整套网格与冒烟都看不见它。
        // 真桥走 getNativeFunction() 跨进程,**必然跨帧**。这与 SL-357「同步 mock 让
        // 产品代码永远绿、到真桥才炸」是同一形态。
        // ⇒ 就地把 mock 的 setPanCurve 包成**跨宏任务**(setTimeout),让在途窗真的存在。
        const WINDOW_MS = 600;
        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    if (!mk || typeof mk.setPanCurve !== "function") return false;
                    if (!mk.__origSetPanCurve) mk.__origSetPanCurve = mk.setPanCurve;
                    mk.setPanCurve = async (...a) => {
                        await new Promise((r) => setTimeout(r, ${WINDOW_MS}));
                        return mk.__origSetPanCurve(...a);
                    };
                    return true;`),
            ),
            "(k0)已把 mock 的 setPanCurve 包成跨宏任务(制造真实的在途窗)",
        );

        // 回到 V1(它有 6 个点),挑一个上面几段没动过的点
        check(
            await evaluate(
                IN(`const c1 = gb("header-version-chip-1");
                    if (!c1 || c1.getAttribute("data-disabled") === "1") return false;
                    c1.click();
                    return true;`),
            ),
            "(k1)切回 V1",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().activeVersion === 1;`),
                6000,
            ),
            "(k2)激活版本 = V1",
        );
        const kXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            ${SETTLED}
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            const p = { angle: -72, gain_db: -2.5 };
            return {
                x: fr.left + r.left + (m.angleToX(p.angle) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(p.gain_db) / m.PLOT_H) * r.height,
            };
        `),
        );

        // ---- 正向:松手后**不换版本**,在途窗里闸不许开火 ----
        const k0 = await curveDiag();
        await mouse("mousePressed", kXY.x, kXY.y);
        check(
            (await curveDiag()).dragging === true,
            `(k3)进了拖动态(${await downInfo(kXY)})`,
        );
        await mouse("mouseMoved", kXY.x + 18, kXY.y - 9);
        await mouse("mouseReleased", kXY.x + 18, kXY.y - 9);
        // ⚠ 先断**在途窗真的存在**:抄本还挂着 = commit 已发出、回显没到。
        // 这一断言不成立的话,下面那条 `aborts === 0` 就是空的(什么都没发生也等于 0)。
        check(
            await evaluate(
                IN(`return w.__SCVB_OUTPUT__.curve().hasPreview === true;`),
            ),
            "(k4)**在途窗确实存在**(抄本仍挂着,commit 已发出、回显未到)",
        );
        // 抄本从松手一直留到**状态**回来(回执之后还有一拍),等条件,不写死时长。
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().hasPreview === false;`),
                WINDOW_MS + 5000,
            ),
            "(k5)在途窗已结束(回显到位,抄本清掉)",
        );
        const k1 = await curveDiag();
        eq(
            k1.aborts - k0.aborts,
            0,
            "(k6)**松手后不换版本 ⇒ 版本闸零开火**(把 onPointerUp 里那行 pendingVersion=0 加回去这里就红)",
        );

        // ---- 反向对照:在途窗里**真的换一次版本** ⇒ 闸必须照常开火 ----
        // ⚠ 没有这一臂,上面那条可以靠「把闸修成永不开火」作弊通过。
        const k2 = await curveDiag();
        await mouse("mousePressed", kXY.x + 18, kXY.y - 9);
        check(
            (await curveDiag()).dragging === true,
            `(k7)反向臂:进了拖动态(${await downInfo({ x: kXY.x + 18, y: kXY.y - 9 })})`,
        );
        await mouse("mouseMoved", kXY.x + 30, kXY.y - 16);
        await mouse("mouseReleased", kXY.x + 30, kXY.y - 16);
        check(
            await evaluate(
                IN(`return w.__SCVB_OUTPUT__.curve().hasPreview === true;`),
            ),
            "(k8)反向臂:在途窗存在",
        );
        // 在途窗里远端换版本(绕过 UI 的 switchVersion,免得它在源头就掐了)
        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    mk.setVersionActive(2);
                    return true;`),
            ),
            "(k9)反向臂:在途窗里远端切到 V2",
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().aborts > ${k2.aborts};`),
                6000,
            ),
            "(k10)**在途窗里真换版本 ⇒ 闸照常开火**(证明 (k6) 不是靠把闸修死换来的)",
        );

        // 还原 mock,别把跨宏任务留给后面的段
        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    if (mk.__origSetPanCurve) {
                        mk.setPanCurve = mk.__origSetPanCurve;
                        delete mk.__origSetPanCurve;
                    }
                    return typeof mk.setPanCurve === "function";`),
            ),
            "(k11)已还原 mock 的 setPanCurve",
        );
    }
    assertClean("⑧ 在途窗不误中止");

    // =========================================================================
    log("=== ⑧b 点一次形状按钮:当场显示,一直显示到状态回来 ===");
    newBucket("工具条单击");
    {
        // 真桥与默认 mock 都是回执先到、状态晚一拍。此前点一下按钮,高亮要到**第二下**才变:
        // 按钮处理里先提交再刷工具条,而两者读的都还是 store 里的旧点表,状态到了之后又没人
        // 再刷。这里用真鼠标点一次,逐帧记下按钮上的高亮。
        check(
            await evaluate(
                IN(`const c1 = gb("header-version-chip-1");
                    if (!c1 || c1.getAttribute("data-disabled") === "1") return false;
                    c1.click();
                    return true;`),
            ),
            "(p0)切回 V1",
        );
        check(
            await waitFor(
                IN(`const cd = w.__SCVB_OUTPUT__.curve();
                    return cd.activeVersion === 1 && cd.hasPreview === false;`),
                6000,
            ),
            "(p1)激活版本 = V1,没有在飞的编辑",
        );
        const pXY = await evaluate(
            IN_ASYNC(`
            const m = await import("${base}/web/output/canvas/curve-editor.js");
            const c = gb("master-pancurve-canvas");
            // 先收起上一段留下的工具条,免得它盖住要点的那个点。
            c.dispatchEvent(new w.KeyboardEvent("keydown", { key: "Escape", bubbles: true }));
            ${SETTLED}
            const pts = (w.__SCVB_OUTPUT__.curve().curveSig || "").split("|")
                .map((s) => s.split(":"));
            const bell = pts.find((p) => p[2] === "bell");
            if (!bell) return null;
            const r = c.getBoundingClientRect();
            const fr = f.getBoundingClientRect();
            return {
                x: fr.left + r.left + (m.angleToX(Number(bell[0])) / m.PLOT_W) * r.width,
                y: fr.top + r.top + (m.dbToY(Number(bell[1])) / m.PLOT_H) * r.height,
            };
        `),
        );
        check(!!pXY, "(p2)V1 上找得到一个 bell 点");
        const p0 = await curveDiag();
        await mouse("mousePressed", pXY.x, pXY.y);
        await mouse("mouseReleased", pXY.x, pXY.y);
        const SHOWN = `(() => {
            const b = d.querySelector('[data-curve-shape][aria-pressed="true"]');
            return b ? b.getAttribute("data-curve-shape") : null;
        })()`;
        check(
            await waitFor(
                IN(`const t = gb("master-pancurve-toolbar");
                    return !!t && !t.hidden && ${SHOWN} === "bell";`),
                3000,
            ),
            `(p3)点一下选中 bell 点,工具条出来(${await downInfo(pXY)})`,
        );
        eq(
            (await curveDiag()).commits - p0.commits,
            0,
            "(p4)**只点一下、没拖动 ⇒ 零提交**(空提交会多出一步空撤销)",
        );

        const btn = await evaluate(
            IN(`const b = d.querySelector('[data-curve-shape="shelf"]');
                const r = b.getBoundingClientRect();
                const fr = f.getBoundingClientRect();
                const x = r.left + r.width / 2, y = r.top + r.height / 2;
                w.__shapeSeen = [];
                w.__shapeWatch = true;
                const tick = () => {
                    const v = ${SHOWN};
                    const s = w.__shapeSeen;
                    if (s[s.length - 1] !== v) s.push(v);
                    if (w.__shapeWatch) w.requestAnimationFrame(tick);
                };
                tick();
                return { x: fr.left + x, y: fr.top + y, hit: d.elementFromPoint(x, y) === b };`),
        );
        check(btn.hit, "(p5)「搁架」按钮的中心点得到它自己");
        await mouse("mousePressed", btn.x, btn.y);
        await mouse("mouseReleased", btn.x, btn.y);
        check(
            await waitFor(
                IN(`const cd = w.__SCVB_OUTPUT__.curve();
                    return cd.commits > ${p0.commits} && cd.hasPreview === false;`),
                5000,
            ),
            "(p6)提交出去了,状态也回来了",
        );
        const p1 = await evaluate(
            IN_ASYNC(`
            // 状态回来之后再过两帧才停:要看到放掉本地点表那一帧。
            for (let i = 0; i < 2; i++)
                await new Promise((ok) => w.requestAnimationFrame(ok));
            w.__shapeWatch = false;
            return { seen: w.__shapeSeen, sig: w.__SCVB_OUTPUT__.curve().curveSig,
                     commits: w.__SCVB_OUTPUT__.curve().commits };`),
        );
        eq(
            p1.seen,
            ["bell", "shelf"],
            "(p7)**点一次就变成搁架,中途没有跳回去**(逐帧记录)",
        );
        eq(p1.commits - p0.commits, 1, "(p8)恰好提交一次");
        check(p1.sig !== p0.curveSig, "(p9)引擎里的曲线确实改了");

        // 再点一次已经选着的形状;然后状态没回来就连点两下别的。
        const p2 = await evaluate(
            IN(`const hit = (a, v) => d.querySelector("[" + a + '="' + v + '"]').click();
                hit("data-curve-shape", "shelf");
                const same = w.__SCVB_OUTPUT__.curve().commits;
                hit("data-curve-shape", "cut");
                hit("data-curve-side", "left");
                return { same: same, shown: ${SHOWN} };`),
        );
        eq(p2.same - p1.commits, 0, "(p10)**点已经选着的形状 ⇒ 零提交**");
        eq(p2.shown, "cut", "(p11)连点两下,当场显示的是新形状");
        check(
            await waitFor(
                IN(
                    `return /:cut:[^:|]+:left/.test(w.__SCVB_OUTPUT__.curve().curveSig);`,
                ),
                5000,
            ),
            `(p12)**状态没回来就连点两下 ⇒ 两下都在**(实得 ${(await curveDiag()).curveSig})`,
        );
        check(
            await waitFor(
                IN(`return w.__SCVB_OUTPUT__.curve().hasPreview === false;`),
                5000,
            ),
            "(p13)状态都回来了,本地点表已放掉",
        );
    }
    assertClean("⑧b 工具条单击");

    // =========================================================================
    log("=== ⑨ [SL-536 / J140] 参数 / 配置入栈后的页面接线 ===");
    newBucket("SL-536");
    {
        // 桩:把 mock 的五个名字包一层记调用序(bridge.js 的 mock 路径按名**调用时**取
        // `mock[name]`,所以就地替换即生效);undo 仍回 mock 原值(栈空 ok:false),
        // 这里只看「调没调到、按什么次序」。
        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    mk.__sl536 = { log: [], orig: {} };
                    for (const n of ["undo", "beginParamGesture", "setParam",
                                     "endParamGesture", "setChannelConfig"]) {
                        const f = mk[n];
                        mk.__sl536.orig[n] = f;
                        mk[n] = (...a) => { mk.__sl536.log.push([n, ...a]); return f.apply(mk, a); };
                    }
                    return true;`),
            ),
            "(s0)已给 mock 的 undo / gesture 三段 / setChannelConfig 装上调用记录",
        );
        const logOf = () =>
            evaluate(
                IN(`return w.__SCVB_MOCK__.__sl536.log.map((e) => e.slice());`),
            );
        const clearLog = () =>
            evaluate(
                IN(`w.__SCVB_MOCK__.__sl536.log.length = 0; return true;`),
            );
        const boxOf = (name, fx) =>
            evaluate(
                IN(`const n = gb(${JSON.stringify(name)});
                    if (!n || !n.offsetParent) return null;
                    n.scrollIntoView({ block: "center" });
                    const fr = f.getBoundingClientRect();
                    const r = n.getBoundingClientRect();
                    return { x: fr.left + r.left + r.width * ${fx}, y: fr.top + r.top + r.height / 2, w: r.width };`),
            );

        // --- (a) 证据③:配置写回执 ok ⇒ undo 钮置亮 -----------------------------
        // 先用一次空栈 Ctrl+Z 把 undo 钮置灰(回执 ok:false ⇒ 灰本向),否则起手常亮,
        // 「被点亮」无从分辨。
        await evaluate(
            IN(
                `if (d.activeElement && d.activeElement.blur) d.activeElement.blur(); return true;`,
            ),
        );
        await pressCtrlZ();
        check(
            await waitFor(
                IN(
                    `return gb("header-undo").getAttribute("data-disabled") === "1";`,
                ),
                4000,
            ),
            "(s1)前提:空栈 Ctrl+Z 之后 undo 钮灰",
        );
        check(
            await evaluate(IN(`gb("tabnav-tracks").click(); return true;`)),
            "(s2)切到轨道页",
        );
        check(
            await waitFor(
                IN(
                    `const n = gb("tracks-row-1-leadlock"); return !!(n && n.offsetParent);`,
                ),
                6000,
            ),
            "(s3)轨道页第 1 行的主唱锁定开关可见",
        );
        await clearLog();
        await evaluate(IN(`gb("tracks-row-1-leadlock").click(); return true;`));
        check(
            await waitFor(
                IN(
                    `return w.__SCVB_MOCK__.__sl536.log.some((e) => e[0] === "setChannelConfig");`,
                ),
                4000,
            ),
            "(s4)点开关 ⇒ 发出 setChannelConfig",
        );
        check(
            await waitFor(
                IN(
                    `return gb("header-undo").getAttribute("data-disabled") === "0";`,
                ),
                4000,
            ),
            "(s5)**setChannelConfig 回执 ok ⇒ undo 钮置亮**(无段表事件可认,靠 app.js 包的回执证据)",
        );

        // --- (b) 焦点在轨道页开关上按 Ctrl+Z ⇒ 到插件的 undo -----------------------
        await clearLog();
        await evaluate(
            IN(`gb("tracks-row-1-freezepan").focus(); return true;`),
        );
        check(
            await evaluate(
                IN(`return d.activeElement === gb("tracks-row-1-freezepan");`),
            ),
            "(s6)前提:焦点真的在冻结 P 开关上",
        );
        await pressCtrlZ();
        check(
            await waitFor(
                IN(
                    `return w.__SCVB_MOCK__.__sl536.log.some((e) => e[0] === "undo");`,
                ),
                4000,
            ),
            "(s7)焦点在冻结开关上按 Ctrl+Z ⇒ 调到插件 undo()",
        );

        // --- (c) Tab2 width 旋钮按住拖动中按 Ctrl+Z ⇒ 先中止(回抓握值 + end)再 undo --
        const stereo = await evaluate(
            IN_ASYNC(`const m = await import("${base}/web/shared/mock-data.js");
                      return m.DEMO_STEREO_CHANNELS[0] || 0;`),
        );
        check(stereo > 0, "(s8)前提:fixture 里有立体声轨(width 旋钮可拖)");
        const wBox =
            stereo > 0 ? await boxOf(`tracks-row-${stereo}-width`, 0.5) : null;
        check(!!wBox, "(s9)width 旋钮可见、坐标可取");
        if (wBox) {
            // 版本前缀不写死:前几段切过版本,此刻激活的未必是 V1。
            const widSuffix = `_t${String(stereo).padStart(2, "0")}_width`;
            // 抓握值 = 按下前旋钮的读数(aria-valuenow 取整;width 步进为 1,取整无损)。
            const grabbed = await evaluate(
                IN(
                    `return Number(gb("tracks-row-${stereo}-width").getAttribute("aria-valuenow"));`,
                ),
            );
            await clearLog();
            await mouse("mousePressed", wBox.x, wBox.y);
            for (let k = 1; k <= 4; k++) {
                // 向下拖 = 减小(width 出厂在上限 100,往上拖全被钳住、发不出不同的值)
                await mouse("mouseMoved", wBox.x, wBox.y + k * 12);
                await sleep(40);
            }
            await pressCtrlZ();
            await sleep(250);
            await mouse("mouseReleased", wBox.x, wBox.y + 48);
            await sleep(250);
            const lg = await logOf();
            const isW = (e) =>
                typeof e[1] === "string" && e[1].endsWith(widSuffix);
            const sets = lg.filter((e) => e[0] === "setParam" && isW(e));
            const ends = lg.filter((e) => e[0] === "endParamGesture" && isW(e));
            const iEnd = lg.findIndex(
                (e) => e[0] === "endParamGesture" && isW(e),
            );
            const iUndo = lg.findIndex((e) => e[0] === "undo");
            check(
                lg.some((e) => e[0] === "beginParamGesture" && isW(e)) &&
                    sets.some((e) => e[2] !== grabbed),
                `(s10)前提:拖动真的开了 gesture 且中途发过值(日志 ${JSON.stringify(lg).slice(0, 300)})`,
            );
            check(
                iEnd >= 0 && iUndo >= 0 && iEnd < iUndo,
                "(s11)**Ctrl+Z 先收束 width gesture、再发 undo**",
            );
            check(
                sets.length >= 1 && sets[sets.length - 1][2] === grabbed,
                `(s12)**收束前回到抓握值**(抓握 ${grabbed},末发 ${sets.length ? sets[sets.length - 1][2] : "无"})`,
            );
            check(ends.length === 1, "(s13)松手不再补发 end(只收束一次)");
        }

        // --- (d) Tab1 MS BALANCE 滑轨按住拖动中按 Ctrl+Z ⇒ 同款中止 --------------------
        check(
            await evaluate(IN(`gb("tabnav-master").click(); return true;`)),
            "(s14)切回总览页",
        );
        await sleep(200);
        const mBox = await boxOf("master-msbalance-slider", 0.5);
        check(!!mBox, "(s15)MS BALANCE 滑轨可见");
        if (mBox) {
            await clearLog();
            await mouse("mousePressed", mBox.x, mBox.y);
            await sleep(60);
            await mouse("mouseMoved", mBox.x + mBox.w * 0.3, mBox.y);
            await sleep(80);
            await pressCtrlZ();
            await sleep(250);
            await mouse("mouseReleased", mBox.x + mBox.w * 0.3, mBox.y);
            await sleep(250);
            const lg = await logOf();
            const isMs = (e) => e[1] === "ms_balance";
            const sets = lg.filter((e) => e[0] === "setParam" && isMs(e));
            const ends = lg.filter(
                (e) => e[0] === "endParamGesture" && isMs(e),
            );
            const iEnd = lg.findIndex(
                (e) => e[0] === "endParamGesture" && isMs(e),
            );
            const iUndo = lg.findIndex((e) => e[0] === "undo");
            check(
                sets.length >= 2 && sets[1][2] !== sets[0][2],
                `(s16)前提:按下 + 拖动发过两个不同的值(日志 ${JSON.stringify(lg).slice(0, 300)})`,
            );
            check(
                iEnd >= 0 && iUndo >= 0 && iEnd < iUndo,
                "(s17)**Ctrl+Z 先收束 MS BALANCE gesture、再发 undo**",
            );
            check(
                sets.length >= 2 && sets[sets.length - 1][2] === sets[0][2],
                "(s18)**收束前回到抓握值**(最后一发 setParam = 按下那一发)",
            );
            check(ends.length === 1, "(s19)松手不再补发 end(只收束一次)");
        }

        check(
            await evaluate(
                IN(`const mk = w.__SCVB_MOCK__;
                    for (const [n, fn] of Object.entries(mk.__sl536.orig)) mk[n] = fn;
                    delete mk.__sl536;
                    return true;`),
            ),
            "(s20)已还原 mock",
        );
    }
    assertClean("⑨ SL-536 接线");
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
console.log("\n✅ Output 撤销作用面(SL-450 / SL-536)页面级冒烟全绿");
process.exit(0);
