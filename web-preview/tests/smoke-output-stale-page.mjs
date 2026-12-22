// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// SCVB web-preview —— Output「采集数据已过期」提示的**页面级**冒烟(SL-177)
// =============================================================================
// 为什么要页面级:04 §4.5 的提示面是三处 DOM(横幅 ⑧ / tab 导航琥珀点 / 泳道 ⚠),
// 它们的显隐由 `renderBanners()` 与 tab-wave 的 `render()` 在真事件里翻 —— node 侧
// 的纯函数断言只能证明「reducer 会算」,证明不了「算出来的东西真的进了 DOM」。
// 本仓已经栽过三次「三层机检全绿、窗口是白的」,所以这条提示的启用分支必须真渲染一次。
//
// 跑什么:
//   ① `?scenario=stale`(fingerprint watchdog 摆开三条轨)⇒ 横幅 ⑧ 可见且写着 3 轨、
//      tab 导航琥珀点亮、泳道 2/5/11 的 ⚠ 可见且带整句 tooltip、其余 12 轨的 ⚠ 收起;
//   ② **反向** `?scenario=connected`(素材没变)⇒ 三处提示全部收起;
//   ②b [SL-239] 横幅 ⑨「采集开着 ⇒ 上游改动比对已暂停」的三档(判据四项,后两项是
//      「不说反话」的护栏):`connected`(采集 ON + 段表 + 无 stale + 未布防)⇒ 亮起且文案
//      带得动作;`stale`(采集**同样** ON,只是 ⚠ 已挂)⇒ 让位只留 ⑧;
//      `recapture-armed`(布防期,采集是被 §1.23 裁定① 替用户打开的)⇒ 收起 ——
//      此刻用户正应当保持采集开着播完那一段,⑨ 的「先关掉采集」是反向指令;
//   ②c [SL-247] `no-timeline`:⑨ 让位给 ⑥ —— noTimeline 下比对停摆的真因不是采集开关,
//      ⑨ 的「先关掉采集」把因果说反了(照做也没有时间线可播);
//      [SL-509] 同一档:采集开着时采集开关**仍可点关**,关掉之后才挡「再打开」;输出开关两向都挡;
//   ③ 各场景都要零未捕获异常、零 console.error;
//   ④ 提示不阻断任何操作(04 §4.5「只提示,不自动失效」):stale 场景下采集/输出开关、
//      分析按钮一个都不许被 disable。
//   (文件末尾的 [J152] 那一节是借住的:Tab1「当前范围内无采集数据」这句原因句同属
//    Output 的提示面 —— 停着重开已采未析的工程不许再出现它;停着清光覆盖要让它回来。)
//
// 用法:node web-preview/tests/smoke-output-stale-page.mjs [仓库根绝对路径]
//   --chrome=<路径>  显式指定浏览器
// 退出码:0 = 全绿;1 = 有断言失败;**2 = 环境里没有 Chrome/Edge**(口径同
//   smoke-monitor-page.mjs 与 CLAUDE.md §6:可选依赖缺席不判红,但也绝不算通过);
//   **3 = 浏览器在,但这一次没起来 / 没连上**([SL-297],见 `browserFailed()`)——
//   同样不判红,但在 gates 汇总里打 `[FLAKY-SKIP]`,免得「没跑成」被读成「跑过了」。
//
// CDP 连接那 30 行与 smoke-monitor-page.mjs 同源(node 内置 fetch + WebSocket,
// 零依赖 —— 仓库红线是不引 puppeteer)。同样没有抽公共模块:那份断的是 Monitor 的
// 投影面,本份断的是 Output 的提示面,合并只会让两边被对方的参数面绑住。
// =============================================================================

import { spawn } from "node:child_process";
import { createServer } from "node:http";
import {
    existsSync,
    mkdtempSync,
    readFileSync,
    rmSync,
    statSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { dirname, extname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";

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

const STALE_CHANNELS = [2, 5, 11];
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
    if (!abs.startsWith(resolve(ROOT))) {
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
    // ⚠ CDP 截止时间**按调用点取,不取一个文件级常数**([SL-287],本机实测逼出来的)。
    //
    // 两类调用的合法时长根本不同,一个常数满足不了:
    //   · `waitFor` 内部的 evaluate —— 上界必须**小于该次 waitFor 自己的预算**,
    //     否则一次超时就吃穿整个预算,把「丢一次响应下一轮补上」变成硬红。
    //   · 一次性的直接 evaluate —— 里面可能是**故意跑很久**的在页探针。
    //     实测 smoke-output-dist-page 的 `measureOff` 合法跑满 12s,而同一文件最紧的
    //     `waitFor` 预算也是 12s:两个约束互相矛盾,任何单一常数都满足不了。
    //
    // 所以:`waitFor` 内部的 evaluate 传**本次还剩多少预算**(见下面 waitFor —— 第一版写的是
    // 「预算的一半」,被复审指出那会把耗时落在 (ms/2, ms) 的**合法**调用从过变成必红,
    // 等于新增一类红;按剩余预算取则不改变任何原本能过的行为)。其余调用用这个宽的默认值 ——
    // 它只负责兜住**真挂死**,不负责区分快慢。
    const CDP_DEFAULT_TIMEOUT_MS = 20000;
    return {
        ready,
        on: (fn) => listeners.push(fn),
        send(method, params, timeoutMs) {
            const mid = ++id;
            const budget = timeoutMs || CDP_DEFAULT_TIMEOUT_MS;
            return new Promise((ok, no) => {
                // 每条 CDP 调用都必须有截止时间:原版把 resolve 塞进 `pending` 就返回,
                // 响应不来就**永远不 resolve**。SL-274 在同源的 seg-diff-fold 上实测挂过
                // 75 分钟零输出(Chrome 与 node 都还活着)。
                // ⚠ 因果限定在**当时**:那次还赶上 [SL-277] 拆锁**之前**的形态 ——
                // 整条 gates 被外部目录锁包着,所以一套挂死会把整批 agent 一起堵住。
                // [SL-301] 起 3e 也持 `Local\SCVB-ipc-tests` 了(它的 Chrome 负载会把同机
                // 别人的 gate 6 拖红)⇒ **一套挂死会堵住全场**,不再只停死本轮。
                // 这正是本文件那条 CDP 截止时间与 gates 3e 的 300s/套上界现在更要紧的原因。
                // 那仍然是一整轮,所以超时照加;但别照着旧说法去推断锁的作用域。
                // CI 上则是一路烧到 job 超时才红。
                //
                // 超时**抛错而不重试**:响应不来说明页面或渲染器已经不对了,
                // 重试只会把一个确定的红拖成一个更慢的红。错误里带 method 与 id,
                // 红出来直接指到是哪一条卡住。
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

// [SL-297] **浏览器在,但没起来 / 没连上** —— 与 `noBrowser()` 分开走 **退出码 3**。
// 为什么必须分开:gates 3e 与 CI 都把 **2 读成「本机没有浏览器」** 并按可选依赖记 SKIP、
// 照算 PASS。而「装着 Chrome、这一次没连上」是**一次失败的运行**,不是缺依赖 ——
// 压成同一个码之后,一台装着 Chrome 的机器上一次瞬时超时就会让整套判据**无声消失**,
// 汇总行还写着全 PASS(SL-293 实测撞到三次,每次掉的套件还不一样)。
// **仍然不判红**(理由见调用点):判红会把每个 PR 卡在与改动无关的环境抖动上。
// 3 的语义就是「这一轮没跑成,而且不是因为没装浏览器」——由 gates 打成 [FLAKY-SKIP]。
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
const userDataDir = mkdtempSync(join(tmpdir(), "scvb-output-stale-"));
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

// ⚠ 收尾必须走**所有**退出路径,不只是跑完那一条([SL-287])。
// 本文件原有的 try/finally 只包住**主断言体**,而 Chrome 是在进入那个 try **之前**就 spawn 的 ——
// 那段窗口里抛错(CDP 连接、Page.enable、首次导航,恰好是上面新加的超时最可能开火的地方)
// 就会把 headless Chrome 留在机器上。
// 而且信号完全没人接:SL-287 同时给 gates 3e 加了整套超时,超时会向本进程发信号。
//
// ⚠ **本机(Windows)实测的边界,别把这段的作用说大**:
//   · 浏览器进程:node 一死,Windows 会把 spawn 出来的 Chrome 一起收掉 —— 实测原版在
//     SIGTERM 下也能从 10 个进程回到 0。所以在 Windows 上这段对**进程**是双保险,不是唯一解。
//     它真正吃劲的地方是 **Linux**:`web-smoke` 跑在 ubuntu-latest,而 POSIX 下父进程退出
//     **不会**自动收掉 spawn 的子进程 —— 而本文件的 try/finally 只包住主断言体,
//     spawn 到进 try 之间那段窗口(CDP 连接、Page.enable、首次导航)在 Linux 上没人收。
//   · 临时目录:`chrome.kill()` 之后文件句柄未必立刻释放,紧跟的 `rmSync` 在 Windows 上
//     **会失败**,留下一个空壳目录 —— 实测本 PR 版本与原版在注入失败时**同样各留 1 个**。
//     这一点不吹:本机 temp 下现有 981 个 `scvb-*` 残留目录,这段收不干净它们。
//     它保证的是「每条退出路径都**尝试过**收尾」,以及在 Linux 上真的收得掉。
let tornDown = false;
function teardown() {
    if (tornDown) return;
    tornDown = true;
    try {
        cdp?.close();
    } catch {}
    try {
        chrome?.kill();
    } catch {}
    try {
        server.close();
    } catch {}
    try {
        rmSync(userDataDir, { recursive: true, force: true });
    } catch {}
}
// `exit` 处理器只能同步收尾(Node 规范),所以这里不等句柄、不重试 rmSync ——
// 留一个空壳目录是可接受的残渣(系统会清),而**跑着的 headless Chrome 不是**。
process.on("exit", teardown);
for (const sig of ["SIGINT", "SIGTERM"]) {
    process.on(sig, () => {
        teardown();
        process.exit(130);
    });
}
// 未捕获异常 / 未处理拒绝:先打印再收尾,否则 Chrome 会跟着一起漏。
// 新加的 CDP 超时是**定时器里 reject**,那条 promise 当时若没人 await,
// 就会以 unhandledRejection 形式到这里 —— 这一支不是摆设。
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
        {
            expression,
            returnByValue: true,
            awaitPromise: true,
        },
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
            // 这次 evaluate 的上界 = **本次 waitFor 还剩多少预算**(留 250ms 收尾),
            // 不是「预算的一半」。第一版写成 ms/2,被复审指出**把语义改窄了**:
            // 一次耗时落在 (ms/2, ms) 区间的**合法**调用,改动前能过、改动后必红 ——
            // 而 monitor 这一套的实测最慢单次是 3020ms、上界只有 5000ms,余量 1.65 倍,
            // 在与别的 job 抢 CPU 的 ubuntu runner 上抖一下就会把慢但合法判成红。
            // (PR 里那次「未复现的 monitor exit=1」很可能就是这个,首要假设。)
            // 按剩余预算取则**不改变任何原本能过的行为**:慢调用可以用掉几乎整个预算,
            // 真挂死仍会在预算到点前被砍断,由下面的 while 条件收尾。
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

// 页面已经吃到首帧 §2.8(段表落地)的判据:泳道轨名被填过。
const READY = IN(`
    const lane = gb("wave-lane-2-label");
    return !!(lane && lane.textContent && lane.textContent.length > 0);
`);

const PROBE = IN(`
    const vis = (el) => !!el && !el.hidden;
    const lanes = [];
    for (let ch = 1; ch <= 15; ch++) {
        const n = gb("wave-lane-" + ch + "-stale");
        lanes.push({ ch: ch, present: !!n, shown: vis(n), title: n ? (n.getAttribute("title") || "") : null });
    }
    const banner = gb("banner-staleCapture");
    const text = gb("banner-staleCapture-text");
    const paused = gb("banner-fpPausedByCapture");
    const pausedText = gb("banner-fpPausedByCapture-text");
    const disabled = (name) => { const el = gb(name); return !!el && !!el.disabled; };
    return {
        banner: vis(banner),
        bannerDisplay: banner ? w.getComputedStyle(banner).display : "(缺节点)",
        bannerText: text ? text.textContent.trim() : null,
        captureEnabled: (() => {
            const sw = gb("master-capture-toggle-switch");
            return !!sw && sw.getAttribute("aria-checked") === "true";
        })(),
        noTimelineBanner: vis(gb("banner-noTimeline")),
        voided: vis(gb("banner-recaptureVoided")),
        voidedPresent: !!gb("banner-recaptureVoided"),
        voidedText: (() => {
            const n = gb("banner-recaptureVoided-text");
            return n ? n.textContent.trim() : null;
        })(),
        // 采集开关的写闸在 DOM 上是 data-disabled(它是 div 不是表单控件,没有 .disabled)。
        // tab-master.js 的 isCaptureSwitchBlocked() = readOnly || (noTimeline && 采集是关的)([SL-509];
        // [SL-478] 起到 SL-509 前与输出开关共用 isSwitchBlocked(),再往前叫 isWriteBlocked)。
        captureSwitchBlocked: (() => {
            const sw = gb("master-capture-toggle-switch");
            return !!sw && sw.getAttribute("data-disabled") === "1";
        })(),
        // [SL-478] 另一把开关与「分析」按钮:前者该被挡(isSwitchBlocked() = readOnly || noTimeline),
        // 后者不该(§5.1 noTimeline 只挡两把开关)。
        outputSwitchBlocked: (() => {
            const sw = gb("master-output-toggle-switch");
            return !!sw && sw.getAttribute("data-disabled") === "1";
        })(),
        analyzeState: (() => {
            const f = gb("master-flow");
            return f ? f.getAttribute("data-analyze") : "(缺节点)";
        })(),
        pausedPresent: !!paused,
        paused: vis(paused),
        pausedDisplay: paused ? w.getComputedStyle(paused).display : "(缺节点)",
        pausedText: pausedText ? pausedText.textContent.trim() : null,
        tabDot: vis(gb("tabnav-wave-stale-dot")),
        lanesShown: lanes.filter((l) => l.shown).map((l) => l.ch),
        lanesPresent: lanes.every((l) => l.present),
        laneTitle: (lanes.find((l) => l.shown) || {}).title || "",
        captureToggleDisabled: disabled("master-capture-toggle"),
        outputToggleDisabled: disabled("master-output-toggle"),
    };
`);

async function open(scenario) {
    newBucket(scenario);
    await cdp.send("Page.navigate", {
        url: `${base}/web-preview/output.html?scenario=${scenario}`,
    });
    const ok = await waitFor(READY);
    check(ok, `${scenario}:页面装载并吃到首帧段表`);
    // 切到「波形与分段」页 —— 泳道 ⚠ 的显隐由 tab-wave 的 render 翻,得让它真渲染一次。
    await evaluate(
        IN(`const b = gb("tabnav-wave"); if (b) b.click(); return true;`),
    );
    await sleep(400);
    // [#486] 浏览器冷启动后的第一页,横幅与泳道 ⚠ 实测要 616–727ms 才齐(之后约 50–170ms),
    // 400ms 不够。等到两样都出来再取快照;等不到也照常取,由下面各条断言判红。
    if (scenario === "stale") {
        await waitFor(
            IN(`const b = gb("banner-staleCapture");
                const n = gb("wave-lane-2-stale");
                return !!b && !b.hidden && !!n && !n.hidden;`),
            3000,
        );
    }
    return await evaluate(PROBE);
}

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

try {
    let targets = null;
    for (let i = 0; i < CDP_WAIT_TRIES && !targets; i++) {
        try {
            const res = await fetch(`http://127.0.0.1:${CDP_PORT}/json/list`);
            const list = await res.json();
            targets = list.find((t) => t.type === "page") ? list : null;
        } catch {
            await sleep(CDP_WAIT_STEP_MS);
        }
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
    log("=== ① scenario=stale:三处提示真的进了 DOM(04 §4.5)===");
    {
        const p = await open("stale");
        check(p !== null, "取到页内 DOM 快照");
        check(p.lanesPresent, "15 条泳道都有 ⚠ 角标节点(模板真的加了这一件)");
        check(p.banner, "横幅 ⑧「采集数据已过期」可见");
        check(
            p.bannerDisplay !== "none",
            `横幅 ⑧ 的 computed display 不是 none(实得 ${p.bannerDisplay})`,
        );
        check(
            /\b3\b/.test(p.bannerText || ""),
            `横幅文案填进了轨数 3(实得「${p.bannerText}」)`,
        );
        check(
            !/\{m\}/.test(p.bannerText || ""),
            "横幅占位符 {m} 已被替换(不是把模板原样显示出来)",
        );
        check(p.tabDot, "tab 导航「波形与分段」的琥珀点亮起");
        eq(
            p.lanesShown,
            STALE_CHANNELS,
            "只有 2/5/11 三条泳道挂 ⚠(其余 12 条收起)",
        );
        check(
            (p.laneTitle || "").length > 0,
            `泳道 ⚠ 带整句 tooltip(实得「${p.laneTitle}」)`,
        );
        check(
            /重新采集|re-capture|recapture/i.test(p.laneTitle || ""),
            `tooltip 说的是「建议重新采集」(实得「${p.laneTitle}」)`,
        );
        // 04 §4.5:只提示,不自动失效、不阻断任何操作。
        check(
            !p.captureToggleDisabled,
            "stale 不 disable 采集开关(只提示,不阻断)",
        );
        check(
            !p.outputToggleDisabled,
            "stale 不 disable 输出开关(只提示,不阻断)",
        );
        // [SL-239] ⑨ 的**反向**,而且是**有牙齿的那一种**:本场景采集是 **ON**、段表也在,
        // 唯一差别就是 stale 已置位 —— ⑨ 必须让位,只留 ⑧。
        //
        // 这个组合真机可达(stale 是闩住的,`setCaptureEnabled` 不清它):
        // 「看到 ⚠ → 打开采集准备重采 → 还没按播放」。若 ⑨ 不让位,用户会同时收到
        // 「建议重新采集」和「先关掉采集」两条互相打架的指令 —— 那正是本卡要修的那类毛病。
        check(p.pausedPresent, "横幅 ⑨ 的节点在模板里(不是选择器写错了)");
        check(
            p.captureEnabled,
            `前置:本场景采集确实是 ON(否则下一条退化成白测,实得 ${p.captureEnabled}）`,
        );
        check(!p.paused, "stale 已挂 ⇒ 横幅 ⑨ 让位,只留 ⑧(采集 ON 也不出)");
        check(
            !p.voided,
            "未布防 ⇒ 横幅 ⑩ 收起(反向:它只在布防在 ∧ 采集关时出)",
        );
        assertClean("scenario=stale");
    }

    // =========================================================================
    log("=== ② 反向 scenario=connected:素材没变 ⇒ 三处提示全部收起 ===");
    {
        const p = await open("connected");
        check(p !== null, "取到页内 DOM 快照");
        check(!p.banner, "横幅 ⑧ 收起");
        check(!p.tabDot, "tab 导航琥珀点熄灭");
        eq(p.lanesShown, [], "没有任何泳道挂 ⚠");
        // [SL-239] 而本场景采集是 **ON** 且段表已在 ⇒ 横幅 ⑨ 必须亮,并把可执行动作说出来。
        // 这正是用户 v5.6.2 实测所处的那一态:他改狠了上游 EQ 却什么都没等到,
        // 而真因是采集还开着(采集 ON 期间 Input 一条 fp_report 都不发)。
        check(p.paused, "采集 ON + 已有段表 ⇒ 横幅 ⑨「比对已暂停」亮起");
        check(
            p.pausedDisplay !== "none",
            `横幅 ⑨ 的 computed display 不是 none(实得 ${p.pausedDisplay})`,
        );
        check(
            /关掉采集|turn capture off|désactivez la capture/i.test(
                p.pausedText || "",
            ),
            `横幅 ⑨ 说出了可执行动作「先关掉采集」(实得「${p.pausedText}」)`,
        );
        assertClean("scenario=connected");
    }

    // =========================================================================
    // [SL-239] ③ 布防期:采集是 §1.23 裁定① **替用户打开**的,⑨ 必须收起。
    //
    // 这一档是 #158 复审【重要】1:此刻用户正应当保持采集开着把选区播完,而 ⑨ 会叫他
    // 「先关掉采集」——**指令方向正好相反**;照做还会被记成「用户接管」(裁定③),
    // 连撤防恢复原值都一并作废。判据里 `!recapture.armed` 那一项守的就是这里。
    log("=== ③ scenario=recapture-armed:布防期 ⑨ 必须收起(否则是反向指令)===");
    {
        const p = await open("recapture-armed");
        check(p !== null, "取到页内 DOM 快照");
        check(
            p.captureEnabled,
            `前置:布防已替用户打开采集(否则本档退化成白测,实得 ${p.captureEnabled}）`,
        );
        eq(
            p.lanesShown,
            [],
            "布防期没有 stale 轨(前置:⑨ 的收起不是被 ⑧ 顶掉的)",
        );
        check(
            !p.paused,
            "布防期 ⇒ 横幅 ⑨ 收起(采集 ON + 段表在 + 无 stale,只差布防位)",
        );
        assertClean("scenario=recapture-armed");
    }

    // =========================================================================
    // [SL-247] ④ `noTimeline` 在场:⑨ 必须让位给 ⑥,否则是**归因说反**的动作。
    //
    // 来自 #158 复审(deepseek)。与只读态**不同类**:只读态下「比对暂停是因为采集开着」
    // 仍然为真(只是他关不了),而 noTimeline 下真因是**没有时间线** —— ⑨ 若还在,
    // 就把停摆归因到采集开关上;照做关掉采集也没得播,⚠ 不会回来。
    // [SL-509] 同一档接着钉「允许关、拒绝开」([J107]):采集开着 ⇒ 开关可点;点一下真的关掉;
    // 关掉之后 ⇒ 开关挡「再打开」;输出开关始终两向都挡。
    log(
        "=== ④ scenario=no-timeline:⑨ 让位给 ⑥;采集开关允许关、拒绝开(SL-509)===",
    );
    {
        const p = await open("no-timeline");
        check(p !== null, "取到页内 DOM 快照");
        check(
            p.captureEnabled,
            `前置:本场景采集确实是 ON(否则 ⑨ 本来就不该出,这一档退化成白测,实得 ${p.captureEnabled}）`,
        );
        check(
            p.noTimelineBanner,
            "横幅 ⑥「宿主未提供时间线」在场(它才是说真因的那条)",
        );
        check(!p.paused, "noTimeline ⇒ 横幅 ⑨ 让位,只留 ⑥");
        // 下面读的都是 Tab1 的节点,而 open() 把页面切到了「波形与分段」,app.js 只投影当前激活 tab
        // (`switch (content.getAttribute("data-tab"))` 那段)。切走之前 Tab1 有没有赶上投影到 noTimeline,
        // 看 scvb.error 和点击谁先到,所以这里曾偶发红。先回 Tab1,再轮询到开关投影出 noTimeline。
        await evaluate(
            IN(`const b = gb("tabnav-master"); if (b) b.click(); return true;`),
        );
        // [SL-478] §5.1 noTimeline 的 UI 落点只有采集 / 输出这两把开关。
        // 真桥对分析/参数/过渡/范围都照常受理,Tab1 的写闸此前把它们一并灰掉
        // (那时 noTimeline 恒 false,走不到);生产者接上后必须收窄,否则 Tab1 大面积灰死。
        check(
            await waitFor(
                IN(`const n = gb("master-output-toggle-switch");
                    return !!n && n.getAttribute("data-disabled") === "1";`),
            ),
            "[SL-478] 输出开关同样被挡(data-disabled=1)",
        );
        const m = await evaluate(PROBE);
        check(m !== null, "取到页内 DOM 快照(回 Tab1 之后)");
        // [SL-509] 采集开着 ⇒ 这把开关不挡(只挡「打开」)。改前这里是 data-disabled=1,用户关不掉采集。
        check(
            m !== null && m.captureEnabled && !m.captureSwitchBlocked,
            "[SL-509] 采集开着时采集开关可点(data-disabled=0)—— noTimeline 只挡「打开」",
        );
        check(
            m !== null &&
                m.analyzeState !== "disabled" &&
                m.analyzeState !== "(缺节点)",
            `[SL-478] 分析按钮不因 noTimeline 变 disabled(§1.6 无此拒绝态),实得 ${m === null ? null : m.analyzeState}`,
        );
        // [SL-509] 真点一下:采集关掉(mock 与真桥同口径,noTimeline 下受理 on=false)。
        // 取 DOM 节点 .click():走 onActivate 的 click 监听,即开关自己的闸。
        // 不写死 sleep(CLAUDE.md §10):点完之后轮询到「开关已显示为关」再取快照,
        // 上界是 waitFor 的默认预算;没等到就当场判红,不靠 mock 的回声常数。
        await evaluate(
            IN(
                `const n = gb("master-capture-toggle-switch"); if (n) n.click(); return true;`,
            ),
        );
        const closed = await waitFor(
            IN(`const n = gb("master-capture-toggle-switch");
                return !!n && n.getAttribute("aria-checked") === "false";`),
        );
        check(
            closed,
            "[SL-509] 无时间线下点采集开关 ⇒ 采集真的关掉了(改前点击被开关闸吞掉)",
        );
        const q = await evaluate(PROBE);
        check(q !== null, "取到页内 DOM 快照(点关之后)");
        check(
            q !== null && q.captureSwitchBlocked,
            "[SL-509] 关掉之后采集开关挡「再打开」(data-disabled=1)",
        );
        check(
            q !== null && q.outputSwitchBlocked,
            "[SL-509] 输出开关不受影响,仍两向都挡",
        );
        assertClean("scenario=no-timeline");
    }

    // =========================================================================
    // [SL-247 / J92a] ⑤ 布防还在、采集已关 ⇒ 横幅 ⑩「这次重采集不会记录任何东西」。
    //
    // 这一态**早于本卡就可达**(布防期手动关采集 = §1.23 裁定③ 的接管),而此前界面上
    // 一个字都没有 —— 用户只会觉得「布防着却什么都没采到」。J92a 又给它加了第二条路
    // (布防期手动开跟随引擎,互斥把采集关了),两条路对页面是同一态。
    log("=== ⑤ scenario=recapture-voided:布防在、采集关 ⇒ ⑩ 亮 ===");
    {
        const p = await open("recapture-voided");
        check(p !== null, "取到页内 DOM 快照");
        check(p.voidedPresent, "横幅 ⑩ 的节点在模板里");
        check(!p.captureEnabled, "前置:本场景采集确实是 OFF(⑩ 的判据之一)");
        check(p.voided, "布防在 ∧ 采集关 ⇒ 横幅 ⑩ 亮");
        check(
            /重新打开采集|Turn capture back on|Réactivez la capture/i.test(
                p.voidedText || "",
            ),
            `横幅 ⑩ 给出了出路(实得「${p.voidedText}」)`,
        );
        // ⑨ 在这一档必须收起 —— 判据里 capture_enabled 为假,它本来就不该出;
        // 断上一句是为了钉住两条横幅不会同框说两套话。
        check(!p.paused, "⑩ 在场时 ⑨ 收起(采集是关的,⑨ 的前提本就不成立)");
        assertClean("scenario=recapture-voided");
    }

    // =========================================================================
    // [SL-247 / J92a] ⑥ 「写入双后果」确认板:开引擎 ⇒ 真的出现;再开采集 ⇒ 收起。
    //
    // 本档守的是**行为**:板子该出现时出现、互斥拨掉引擎时收起。
    //
    // ⚠ **它分辨不了「与门写对了」与「与门把板子吃了」** —— 这一句是订正:本卡曾在
    // commit message 与 PR 处置帖里宣称「退回单判与门 ⇒ 本档当场红」,那是**半命中注入**
    // 造成的假红,不成立(#162 复审第三轮 deepseek 提出质疑,本卡精确还原第一版后核实)。
    // 机理:`call()` 虽是 async,但 `bridge[name](...)` 在第一个 await 之前**同步求值**,
    // 而 mock 的 `patchState → emit` 也是同步派发 —— 预览世界里 `output_enabled` 在
    // `showWriteConfirm()` 渲染之前就已翻真,状态单判的与门根本不会 hide。
    // **那个回归是真机时序独有的,自动化套件结构上测不出。**
    // 守它的是 `smoke-tab3-interactions` 的源码级断言(「showWriteConfirm 不直写 hidden」)。
    log("=== ⑥ 写入确认板:开引擎 ⇒ 出现;开采集(互斥关引擎)⇒ 收起 ===");
    {
        const p0 = await open("connected");
        check(p0 !== null, "取到页内 DOM 快照");
        // 回到 Tab1(前面几档把页面切到了「波形与分段」)。
        await evaluate(
            IN(`const b = gb("tabnav-master"); if (b) b.click(); return true;`),
        );
        await sleep(200);

        const confirmHidden = () =>
            evaluate(
                IN(
                    `const n = gb("master-write-confirm"); return n ? !!n.hidden : null;`,
                ),
            );

        check((await confirmHidden()) === true, "前置:确认板初始收起");

        // 开跟随引擎 —— 本工程会话首次 OFF→ON,05 §2.0 要求就地展开双后果。
        await evaluate(
            IN(
                `const n = gb("master-output-toggle-switch"); if (n) n.click(); return true;`,
            ),
        );
        // [#486] 板子要等 mock 的 scvb.state 回声(250ms)带回 output_enabled 与守卫位才显示
        // (空闲机器上实测约 265ms),等到为止,不睡定长只看一眼。下面「收起」同理。
        check(
            await waitFor(
                IN(
                    `const n = gb("master-write-confirm"); return !!n && !n.hidden;`,
                ),
                3000,
            ),
            "★ 开引擎 ⇒ 确认板真的出现在 DOM 上(守行为;分辨不了单判与门那一版,见档头)",
        );

        // 再开采集 —— J92a 互斥把引擎拨掉 ⇒ 板子必须跟着收起。
        await evaluate(
            IN(
                `const n = gb("master-capture-toggle-switch"); if (n) n.click(); return true;`,
            ),
        );
        check(
            await waitFor(
                IN(`const n = gb("master-capture-toggle-switch");
                    return !!n && n.getAttribute("aria-checked") === "true";`),
                3000,
            ),
            "前置:采集确实开起来了(否则下一条是空转)",
        );
        check(
            await waitFor(
                IN(
                    `const n = gb("master-write-confirm"); return !!n && n.hidden;`,
                ),
                3000,
            ),
            "★ 互斥把引擎关掉 ⇒ 确认板跟着收起(不再摊着讲已不成立的双后果)",
        );
        assertClean("scenario=connected(写入确认板序列)");
    }

    // =========================================================================
    // [J166] ⑥b 首次开输出:点「知道了,开始」之前**不写**(用户 rc.1 实测:「没点知道了开始,
    // 自动化还是写入了」)。本档钉的是**钮的接线**与**界面落点**;「守卫在场 ⇒ 引擎零写入」由
    // host harness 的 [J166] 两格钉(真 processor + 宿主替身 listener),这里不重复。
    //
    // 本窗口「确认过」(`session.writeConfirmSeen`)只在 §1.34 confirmPrintGuard **成功回执之后**记
    // (确认条「知道了,开始」与横幅⑦「继续写入自动化」两处);板子上过屏、点了撤销、调用失败都不算。
    // 「零写入」在本档的落点 = 守卫待确认 + 播放中 ∧ 在区间内时页脚**不**进写入(outputPhase 止于 ARMED);
    // 引擎侧「守卫在场 ⇒ 零 gesture」由 host harness 的 [J166] 格钉。
    //
    //   a. 首次点开关 ⇒ 桥调用带 `{requireConfirm:true}`,状态回推 print_guard = {pending, firstEnable};
    //      确认板出现,横幅⑦**不**出现(它说的是「随工程恢复」,来由不对);
    //   b. 点「知道了,开始」⇒ 调 §1.34 confirmPrintGuard,守卫解除,板子收起;
    //      b2. 此后同一窗口关、再开 ⇒ 不带 requireConfirm、不置守卫、不出板、页脚进写入(确认过 ⇒ 开了就写);
    //   c. 新页面(= 关窗再开)点「撤销」⇒ 关输出,守卫随之解除;
    //   d. 新页面上**没有意图位**、只有 C++ 侧的首次开输出守卫(关窗再开时的真实处境)⇒ 板子照样
    //      出现、横幅⑦照样不亮,点「开始」照样确认;之后在同一窗口再关、再开 ⇒ 不重复出板、
    //      不带 requireConfirm(点过「开始」= 本窗口确认过);
    //   e. 首次那一下被拒 ⇒ 板子没上屏,第二次拨开仍带 requireConfirm;
    //   f. **没点「开始」就把输出关掉再打开**(#337 独立复核;J166 用户原话「能不能不点开始就不开这个开关」):
    //      板子出现后不点开始,依次经 f1 开关直接关 / f2 开 01 采集(J92a 连带关)/ f3 宿主重灌出 OFF 把输出
    //      关掉,每次再拨开 ⇒ 仍带 requireConfirm、守卫待确认(firstEnable)、板子再出现、播放中页脚不进写入;
    //      最后点「开始」⇒ 页脚这时才进写入(对照:同一个观测量分辨得出写与不写),之后关再开 ⇒ 开了就写;
    //   g. 板子挂着时宿主重灌出 ON(守卫来由换成 restore,横幅⑦与板子并存),点横幅⑦的钮确认 ⇒
    //      守卫解除、开始写,板子跟着收起;g 尾:横幅⑦点过也算确认过 ⇒ 开采集连带关、再拨开 ⇒ 不带
    //      requireConfirm、不置守卫,板子**不许**凭残留的意图位(横幅⑦的钮不清它)重新上屏;
    //   h. 点「开始」但 §1.34 调用失败(桥抛错,`call()` 回 null)⇒ 不算确认过:关、再开仍带 requireConfirm。
    // 删除式(各只动一处,见 PR):去掉 `{ requireConfirm: true }` ⇒ a 红(没有守卫就不出板,
    // 所以 c/e/f/g/h 的「确认板出现」与 ⑥ 的「开引擎 ⇒ 出现」也一起红);去掉 ok 钮里的
    // `call("confirmPrintGuard")` ⇒ b、d 红;横幅⑦改回只看 pending ⇒ a、d 的「横幅⑦不亮」红;
    // render 里去掉 `guardAsks` ⇒ d 红;把「确认过」的记号挪回 renderFlow 板子上屏时置 ⇒ f、h 红;
    // 去掉 ok 钮里置记号那句 ⇒ b2、d 末尾红;去掉 app.js 横幅⑦置记号那句 ⇒ g 尾红;
    // ok 钮里的 `res && res.ok !== false` 改回 `!res || …` ⇒ h 红(app.js 横幅⑦那处同样改法本档不红,
    // 由 smoke-tab1 源码格钉);去掉 hideWriteConfirm 里的 `writeConfirmDismissed = true` ⇒ b、c 的「当拍收起」
    // 与 h 的「板子收起」红;在首次分支里提前置 `writeConfirmSeen` ⇒ e、f、h 红;render 显隐里去掉
    // `&& guardHeld` ⇒ g、g 尾的 ★ 红;mock `setCaptureEnabled` 去掉连带清守卫那一支 ⇒ f2 的「守卫随之解除」
    // 与「仍带 requireConfirm」红(g 尾不红:开采集之前守卫已由横幅⑦解除)。
    log(
        "=== ⑥b [J166] 首次开输出:点「开始」之前守卫在场;开始 / 撤销的接线 ===",
    );
    {
        const shell = (body) =>
            evaluate(`(() => {
                const s = window.__SCVB_PREVIEW__;
                if (!s || !s.ctl || !s.mock) return null;
                ${body}
            })()`);
        // 包住两个桥函数记实参(UI 走 bridge.js 的 `mock[name](...)` 动态取,包在 s.mock 上即生效)。
        const spy = () =>
            shell(`
                const calls = [];
                window.__j166Calls = calls;
                for (const name of ["setOutputEnabled", "confirmPrintGuard"]) {
                    const orig = s.mock[name];
                    s.mock[name] = function (...a) {
                        calls.push({ name, args: JSON.parse(JSON.stringify(a)) });
                        return orig.apply(this, a);
                    };
                }
                return true;`);
        const calls = async () =>
            (await evaluate(`window.__j166Calls || null`)) || [];
        const guard = () =>
            shell(
                `return JSON.parse(JSON.stringify(s.ctl.model.snapshot.print_guard || null));`,
            );
        const outOn = () =>
            shell(`return !!s.ctl.model.snapshot.global.output_enabled;`);
        const boardShown = IN(
            `const n = gb("master-write-confirm"); return !!n && !n.hidden;`,
        );
        const boardHidden = IN(
            `const n = gb("master-write-confirm"); return !!n && n.hidden;`,
        );
        const bannerShown = () =>
            evaluate(
                IN(
                    `const n = gb("banner-printGuard"); return !!n && !n.hidden;`,
                ),
            );
        const click = (name) =>
            evaluate(
                IN(
                    `const n = gb(${JSON.stringify(name)}); if (!n) return false; n.click(); return true;`,
                ),
            );
        const toMaster = async () => {
            await click("tabnav-master");
            await sleep(200);
        };
        // 点钮并在**同一个 JS 回合里**读板子的 hidden:回推(mock 250ms 一帧)不可能插进同一回合,
        // 所以读到的是「点下当拍」的状态,不靠计时。守的是 `writeConfirmDismissed`:
        // 没有它,点完到回推之间守卫位还是旧的,板子会多挂一帧。
        const clickHidesNow = (name) =>
            evaluate(
                IN(
                    `const b = gb(${JSON.stringify(name)}); if (!b) return null; b.click();
                     const n = gb("master-write-confirm"); return !!n && n.hidden;`,
                ),
            );
        const switchIs = (v) =>
            IN(
                `const n = gb("master-output-toggle-switch"); return !!n && n.getAttribute("aria-checked") === "${v}";`,
            );
        const lastSetOutput = async () => {
            const c = (await calls())
                .filter((x) => x.name === "setOutputEnabled")
                .pop();
            return c ? c.args : null;
        };
        // 「零写入」的页面级观测量:页脚 data-mode 进 "print" / "follow" = outputPhase 判 PRINT(写入中)。
        // 守卫待确认时 outputPhase 止于 armed,页脚留在 "default"。前提是 mock 走带真在播、且在区间内 ——
        // 否则「页脚没进写入」只是因为没在播,不分辨守卫(见 playingInRange 前置格)。
        const footerWriting = IN(
            `const ft = gb("footer"); const m = ft && ft.getAttribute("data-mode");
             return m === "print" || m === "follow";`,
        );
        const footerNotWriting = IN(
            `const ft = gb("footer"); const m = ft && ft.getAttribute("data-mode");
             return !!ft && m !== "print" && m !== "follow";`,
        );
        const playingInRange = () =>
            shell(
                `const t = s.ctl.model.transport; return t.isPlaying === true && s.ctl.inRangeAt(t.timeS) === true;`,
            );
        const guardFirstEnable = `(() => { const s = window.__SCVB_PREVIEW__;
            const g = s && s.ctl.model.snapshot.print_guard;
            return !!g && g.pending === true && g.reason === "firstEnable"; })()`;
        const guardReleased = `(() => { const s = window.__SCVB_PREVIEW__;
            return !!s && !(s.ctl.model.snapshot.print_guard || {}).pending; })()`;

        // ---- a / b:首次开 → 开始
        check((await open("connected")) !== null, "⑥b 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b 前置:桥函数装上记录器");
        check((await outOn()) === false, "⑥b 前置:输出开关初始是关的");
        check(await click("master-output-toggle-switch"), "⑥b 点输出开关");
        check(await waitFor(boardShown, 5000), "⑥b-a 确认板出现");
        const c1 = await calls();
        eq(
            c1.map((c) => [c.name, c.args]),
            [["setOutputEnabled", [true, { requireConfirm: true }]]],
            "⑥b-a ★ 首次开输出的桥调用带 {requireConfirm:true}(同一次调用里置守卫)",
        );
        eq(
            await guard(),
            { pending: true, reason: "firstEnable" },
            "⑥b-a ★ 状态回推:写入守卫待确认、来由 firstEnable",
        );
        check(
            (await bannerShown()) === false,
            "⑥b-a ★ 横幅⑦(「随工程恢复」)不亮 —— 这不是重开工程",
        );
        check(
            (await clickHidesNow("master-write-confirm-ok")) === true,
            "⑥b-b 点「知道了,开始」⇒ 板子当拍收起(不等回推)",
        );
        check(await waitFor(boardHidden, 5000), "⑥b-b 确认板收起");
        check(
            (await calls()).some((c) => c.name === "confirmPrintGuard"),
            "⑥b-b ★ 「开始」调了 §1.34 confirmPrintGuard",
        );
        check(
            await waitFor(
                `(() => { const s = window.__SCVB_PREVIEW__;
                    return !!s && !(s.ctl.model.snapshot.print_guard || {}).pending; })()`,
                5000,
            ),
            "⑥b-b ★ 守卫解除(此后播放才会写)",
        );
        check((await outOn()) === true, "⑥b-b 输出仍开着");

        // ---- b2:点过「开始」(§1.34 成功)= 本窗口确认过 ⇒ 关、再开:开了就写,不再出板(保持原行为)。
        //      去掉 ok 钮里置记号那句 ⇒ 下面三个 ★ 红(再开又算首次:带 requireConfirm、置守卫、出板)。
        check(await waitFor(switchIs("true"), 5000), "⑥b-b2 前置:开关显示为开");
        check(await click("master-output-toggle-switch"), "⑥b-b2 关输出");
        check(await waitFor(switchIs("false"), 5000), "⑥b-b2 开关显示为关");
        check(await click("master-output-toggle-switch"), "⑥b-b2 再开输出");
        check(await waitFor(switchIs("true"), 5000), "⑥b-b2 开关显示为开");
        await sleep(400);
        eq(
            await lastSetOutput(),
            [true],
            "⑥b-b2 ★ 点过「开始」⇒ 再开不带 requireConfirm(开了就写)",
        );
        check(
            await evaluate(guardReleased),
            "⑥b-b2 ★ 点过「开始」⇒ 再开不置守卫",
        );
        check(
            (await evaluate(boardHidden)) === true,
            "⑥b-b2 ★ 点过「开始」⇒ 再开不出确认条",
        );
        check(
            await playingInRange(),
            "⑥b-b2 前置:mock 走带在播且在区间内(页脚那一格才分辨得出写不写)",
        );
        check(
            await waitFor(footerWriting, 5000),
            "⑥b-b2 页脚进写入(outputPhase = print)",
        );
        assertClean("⑥b a/b/b2(首次开 → 开始 → 关再开)");

        // ---- c:新页面,首次开 → 撤销
        check((await open("connected")) !== null, "⑥b-c 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-c 前置:桥函数装上记录器");
        check(await click("master-output-toggle-switch"), "⑥b-c 点输出开关");
        check(await waitFor(boardShown, 5000), "⑥b-c 确认板出现");
        check(
            (await clickHidesNow("master-write-confirm-undo")) === true,
            "⑥b-c 点「撤销」⇒ 板子当拍收起(不等回推)",
        );
        check(await waitFor(boardHidden, 5000), "⑥b-c 确认板收起");
        check(
            await waitFor(
                `(() => { const s = window.__SCVB_PREVIEW__;
                    return !!s && !s.ctl.model.snapshot.global.output_enabled
                        && !(s.ctl.model.snapshot.print_guard || {}).pending; })()`,
                5000,
            ),
            "⑥b-c ★ 撤销 ⇒ 输出关回跟随宿主,守卫随之解除",
        );
        eq(
            (await calls()).map((c) => [c.name, c.args]),
            [
                ["setOutputEnabled", [true, { requireConfirm: true }]],
                ["setOutputEnabled", [false]],
            ],
            "⑥b-c 撤销走 setOutputEnabled(false),不调 confirmPrintGuard",
        );
        assertClean("⑥b c(首次开 → 撤销)");

        // ---- d:新页面、没有意图位,只有 C++ 侧的首次开输出守卫(= 关窗再开)
        check((await open("connected")) !== null, "⑥b-d 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-d 前置:桥函数装上记录器");
        // 绕过 UI 直接调桥:页面上的意图位保持为假,板子只能靠状态里的守卫出现。
        eq(
            await shell(
                `return s.mock.setOutputEnabled(true, { requireConfirm: true });`,
            ),
            { ok: true },
            "⑥b-d 前置:直接置出首次开输出守卫(页面没点过开关)",
        );
        check(
            await waitFor(boardShown, 5000),
            "⑥b-d ★ 没有意图位,确认板照样按守卫出现",
        );
        check((await bannerShown()) === false, "⑥b-d ★ 横幅⑦照样不亮");
        check(await click("master-write-confirm-ok"), "⑥b-d 点「知道了,开始」");
        check(await waitFor(boardHidden, 5000), "⑥b-d 确认板收起");
        check(
            await waitFor(
                `(() => { const s = window.__SCVB_PREVIEW__;
                    return !!s && !(s.ctl.model.snapshot.print_guard || {}).pending; })()`,
                5000,
            ),
            "⑥b-d ★ 「开始」照样确认了守卫",
        );
        // 这个窗口里点过「开始」(确认成功;板子是按守卫显示出来的那一次也一样)= 本窗口确认过 ⇒
        // 再关、再开输出开关不重复出板,也不再带 requireConfirm。删掉 ok 钮里置记号那句 ⇒ 下面两个 ★ 红。
        check(await waitFor(switchIs("true"), 5000), "⑥b-d 前置:开关显示为开");
        check(await click("master-output-toggle-switch"), "⑥b-d 关输出");
        check(await waitFor(switchIs("false"), 5000), "⑥b-d 开关显示为关");
        check(await click("master-output-toggle-switch"), "⑥b-d 再开输出");
        check(await waitFor(switchIs("true"), 5000), "⑥b-d 开关显示为开");
        await sleep(400);
        check(
            (await evaluate(boardHidden)) === true,
            "⑥b-d ★ 本窗口点过「开始」⇒ 再开不重复出板",
        );
        eq(
            await lastSetOutput(),
            [true],
            "⑥b-d ★ 再开不带 requireConfirm(开了就写)",
        );
        assertClean("⑥b d(关窗再开时的确认板)");

        // ---- e:首次那一下被拒(store 里 noTimeline / 只读还没回推时开关的闸会放行)⇒ 板子没上屏,
        //      不算确认过,下一次拨开仍带 requireConfirm(#337 复审【重要】)。
        //      在首次分支里提前置 `writeConfirmSeen` ⇒ 下面两个 ★ 红,「这一次确认板照常出现」也红
        //      (显隐与上了「守卫待确认」:第二下不带 requireConfirm、不置守卫,残留意图位不再能把板子
        //      顶上屏。与上那一项之前,这格是绿的 —— 板子挂着却在写,正是 g 尾那一族)。
        check((await open("connected")) !== null, "⑥b-e 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-e 前置:桥函数装上记录器");
        // 记录器外再包一层:第一次 setOutputEnabled 回 noTimeline、不改状态(真桥 §1.3 拒绝态同形)。
        check(
            await shell(`
                const inner = s.mock.setOutputEnabled;
                let n = 0;
                s.mock.setOutputEnabled = function (...a) {
                    n += 1;
                    if (n === 1) {
                        window.__j166Calls.push({ name: "rejected", args: JSON.parse(JSON.stringify(a)) });
                        return { ok: false, reason: "noTimeline" };
                    }
                    return inner.apply(this, a);
                };
                return true;`),
            "⑥b-e 前置:第一次开输出将被拒",
        );
        check(
            await click("master-output-toggle-switch"),
            "⑥b-e 第一次点输出开关(被拒)",
        );
        await sleep(600);
        check((await outOn()) === false, "⑥b-e 被拒 ⇒ 输出仍关");
        check((await evaluate(boardHidden)) === true, "⑥b-e 被拒 ⇒ 板子没上屏");
        check(
            await click("master-output-toggle-switch"),
            "⑥b-e 再点一次输出开关",
        );
        check(await waitFor(boardShown, 5000), "⑥b-e 这一次确认板照常出现");
        eq(
            (await calls()).map((c) => [c.name, c.args]),
            [
                ["rejected", [true, { requireConfirm: true }]],
                ["setOutputEnabled", [true, { requireConfirm: true }]],
            ],
            "⑥b-e ★ 首次被拒之后,第二次拨开仍带 {requireConfirm:true}",
        );
        eq(
            await guard(),
            { pending: true, reason: "firstEnable" },
            "⑥b-e ★ 守卫照常置上(板子挂着时不写)",
        );
        assertClean("⑥b e(首次开输出被拒)");

        // ---- f:**没点「开始」就把输出关掉再打开**(#337 独立复核;J166 用户原话「能不能不点开始就不开
        //      这个开关」)。确认条出现后不点「开始」,依次经三条路把输出关掉,每次再拨开都必须仍是「首次」:
        //      带 requireConfirm、置守卫(firstEnable)、确认条再出现、播放中页脚不进写入。三条路:
        //        f1 开关直接关(走 hideWriteConfirm,意图位清掉);
        //        f2 开 01 采集 ⇒ J92a 连带关输出,C++ applyOutputEnabled(false) 清守卫(意图位不清,残留);
        //        f3 宿主重灌出 OFF(带插件状态的 DAW 撤销 / A/B / 载入预设)⇒ setStateInformation 置 None。
        //      把「确认过」的记号挪回 renderFlow 板子上屏时置 ⇒ f1 起再开就不带 requireConfirm、开了就写 ⇒ ★ 红。
        //      最后点「开始」⇒ 页脚这时才进写入:同一个观测量分辨得出写与不写(不是恒绿的空判据)。
        const outOffCapOn = `(() => { const s = window.__SCVB_PREVIEW__;
            return !!s && !s.ctl.model.snapshot.global.output_enabled
                && !!s.ctl.model.snapshot.global.capture_enabled; })()`;
        // 从第 n0 条起新增的 setOutputEnabled 实参 —— 只看新增的,点开关若没产生调用就是空数组(不会拿到
        // 上一次那条带 requireConfirm 的调用冒充)。
        const newSetOutputs = async (n0) =>
            (await calls())
                .slice(n0)
                .filter((c) => c.name === "setOutputEnabled")
                .map((c) => c.args);
        const reopenStillAsks = async (tag) => {
            // 同步点:等**页面**收到「输出关」的回推(mock 250ms 一帧)再点开关 —— 页面 store 还是「开」时
            // 再点就成了关。
            check(
                await waitFor(switchIs("false"), 5000),
                `⑥b-${tag} 前置:页面上开关已显示为关`,
            );
            check(
                await waitFor(guardReleased, 5000),
                `⑥b-${tag} 输出关 ⇒ 守卫随之解除(mock 与真桥 applyOutputEnabled(false) / setStateInformation 同款)`,
            );
            check(
                await waitFor(boardHidden, 5000),
                `⑥b-${tag} 输出关 ⇒ 板子收起`,
            );
            const n0 = (await calls()).length;
            check(
                await click("master-output-toggle-switch"),
                `⑥b-${tag} 再拨开输出`,
            );
            check(
                await waitFor(switchIs("true"), 5000),
                `⑥b-${tag} 开关显示为开`,
            );
            eq(
                await newSetOutputs(n0),
                [[true, { requireConfirm: true }]],
                `⑥b-${tag} ★ 没点过「开始」⇒ 再开仍带 {requireConfirm:true}`,
            );
            check(
                await waitFor(guardFirstEnable, 5000),
                `⑥b-${tag} ★ 守卫待确认(来由 firstEnable)`,
            );
            check(
                await waitFor(boardShown, 5000),
                `⑥b-${tag} ★ 确认条再次出现`,
            );
            check(
                await playingInRange(),
                `⑥b-${tag} 前置:mock 走带在播且在区间内(页脚那一格才分辨得出写不写)`,
            );
            await sleep(400);
            check(
                (await evaluate(footerNotWriting)) === true,
                `⑥b-${tag} ★ 播放中页脚不进写入(点「开始」之前零写入)`,
            );
        };
        check((await open("connected")) !== null, "⑥b-f 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-f 前置:桥函数装上记录器");
        check(
            await click("master-output-toggle-switch"),
            "⑥b-f 首次点输出开关",
        );
        check(await waitFor(boardShown, 5000), "⑥b-f 确认板出现(不点「开始」)");
        // f1:开关直接关
        check(
            await click("master-output-toggle-switch"),
            "⑥b-f1 开关直接关输出",
        );
        await reopenStillAsks("f1");
        // f2:开 01 采集,连带关输出
        check(
            await click("master-capture-toggle-switch"),
            "⑥b-f2 开 01 采集(J92a 连带关输出)",
        );
        check(await waitFor(outOffCapOn, 5000), "⑥b-f2 前置:采集开、输出关");
        await reopenStillAsks("f2");
        // f3:宿主重灌出 OFF 的替身(照 OutputProcessor::setStateInformation:恢复出 OFF ⇒ 守卫 None,整帧回推)
        check(
            await shell(`
                const sn = s.ctl.model.snapshot;
                sn.global.output_enabled = false;
                sn.print_guard = { pending: false };
                s.ctl.emit("scvb.state", s.ctl.fullStatePayload());
                return true;`),
            "⑥b-f3 宿主重灌出 OFF",
        );
        await reopenStillAsks("f3");
        // 对照:这时才点「开始」⇒ 守卫解除,页脚进写入。
        check(
            await click("master-write-confirm-ok"),
            "⑥b-f 最后点「知道了,开始」",
        );
        check(
            await waitFor(guardReleased, 5000),
            "⑥b-f 点了「开始」⇒ 守卫解除",
        );
        check(
            await waitFor(footerWriting, 5000),
            "⑥b-f 对照:点了「开始」⇒ 页脚这时才进写入(上面的「不进写入」不是恒绿)",
        );
        assertClean("⑥b f(没点开始 → 关输出三条路 → 再开)");

        // ---- g:板子挂着时宿主重灌出 ON(带插件状态的 DAW 撤销 / A/B 对比 / 载入预设)⇒ C++ 的
        //      setStateInformation 把守卫置成 Restore,横幅⑦出现,同一窗口里板子凭意图位并存。点横幅⑦的
        //      「继续写入自动化」确认 ⇒ 守卫解除、开始写 —— 板子必须跟着收起,不能挂着说「点开始前不写」。
        check((await open("connected")) !== null, "⑥b-g 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-g 前置:桥函数装上记录器");
        check(
            await click("master-output-toggle-switch"),
            "⑥b-g 首次点输出开关",
        );
        check(await waitFor(boardShown, 5000), "⑥b-g 确认板出现");
        // 宿主重灌的替身:照 OutputProcessor::setStateInformation 恢复出 ON ⇒ Restore,整帧回推。
        check(
            await shell(`
                const sn = s.ctl.model.snapshot;
                sn.global.output_enabled = true;
                sn.global.capture_enabled = false;
                sn.print_guard = { pending: true, reason: "restore" };
                s.ctl.emit("scvb.state", s.ctl.fullStatePayload());
                return true;`),
            "⑥b-g 前置:宿主重灌出 ON(守卫来由换成 restore)",
        );
        const bannerUp = IN(
            `const n = gb("banner-printGuard"); return !!n && !n.hidden;`,
        );
        const bannerDown = IN(
            `const n = gb("banner-printGuard"); return !!n && n.hidden;`,
        );
        check(await waitFor(bannerUp, 5000), "⑥b-g 前置:横幅⑦出现");
        check(
            (await evaluate(boardShown)) === true,
            "⑥b-g 前置:板子与横幅⑦并存(守卫仍挂着,板上的话此刻成立)",
        );
        check(
            await click("banner-printGuard-confirm"),
            "⑥b-g 点横幅⑦「继续写入自动化」",
        );
        check(
            await waitFor(guardReleased, 5000),
            "⑥b-g 前置:守卫解除(此后播放就写)",
        );
        check(await waitFor(bannerDown, 5000), "⑥b-g 横幅⑦收起");
        check(
            await waitFor(boardHidden, 5000),
            "⑥b-g ★ 板子跟着收起(守卫已确认,不能再挂着说「点开始前不写」)",
        );
        // g 尾:横幅⑦点过 = 本窗口确认过(app.js 那一处置位)。开 01 采集连带关输出、再拨开 ⇒ 非首次:
        //      不带 requireConfirm、不置守卫、开了就写;意图位还残留着(横幅⑦的钮不走 hideWriteConfirm),
        //      板子不许凭它重新上屏讲「点开始前不写」(renderFlow 与上 guardHeld)。
        //      去掉 app.js 横幅⑦置记号那句 ⇒「不带 requireConfirm」红;去掉 `&& guardHeld` ⇒「不重新上屏」红。
        check(
            await click("master-capture-toggle-switch"),
            "⑥b-g 尾 开 01 采集(J92a 连带关输出)",
        );
        check(await waitFor(outOffCapOn, 5000), "⑥b-g 尾 前置:采集开、输出关");
        check(
            await waitFor(switchIs("false"), 5000),
            "⑥b-g 尾 前置:页面上开关已显示为关",
        );
        check(
            await waitFor(guardReleased, 5000),
            "⑥b-g 尾 连带关输出时守卫随之解除",
        );
        const gN0 = (await calls()).length;
        check(await click("master-output-toggle-switch"), "⑥b-g 尾 再拨开输出");
        check(await waitFor(switchIs("true"), 5000), "⑥b-g 尾 开关显示为开");
        await sleep(400);
        eq(
            await newSetOutputs(gN0),
            [[true]],
            "⑥b-g 尾 ★ 横幅⑦确认过 ⇒ 再开不带 requireConfirm(开了就写)",
        );
        check(await evaluate(guardReleased), "⑥b-g 尾 前置:守卫没挂");
        check(
            (await evaluate(boardHidden)) === true,
            "⑥b-g 尾 ★ 板子不凭残留的意图位重新上屏(守卫没挂,不能说「点开始前不写」)",
        );
        assertClean("⑥b g(板子与横幅⑦并存 → 点横幅⑦确认 → 关再开)");

        // ---- h:点「开始」但 §1.34 调用失败(桥抛错 ⇒ `call()` 回 null;真 handler 恒回 ok,这是兜底路径)
        //      ⇒ 守卫还挂着,不算确认过:关、再开仍带 requireConfirm。ok 钮里的 `res && res.ok !== false`
        //      改回 `!res || …`(null 也算确认)⇒ 下面的 ★ 红。
        check((await open("connected")) !== null, "⑥b-h 取到页内 DOM 快照");
        await toMaster();
        check(await spy(), "⑥b-h 前置:桥函数装上记录器");
        check(
            await shell(`
                s.mock.confirmPrintGuard = function () {
                    window.__j166Calls.push({ name: "confirmFailed", args: [] });
                    throw new Error("smoke: bridge call failed");
                };
                return true;`),
            "⑥b-h 前置:confirmPrintGuard 将抛错",
        );
        check(
            await click("master-output-toggle-switch"),
            "⑥b-h 首次点输出开关",
        );
        check(await waitFor(boardShown, 5000), "⑥b-h 确认板出现");
        check(
            await click("master-write-confirm-ok"),
            "⑥b-h 点「知道了,开始」(调用失败)",
        );
        check(await waitFor(boardHidden, 5000), "⑥b-h 板子收起");
        await sleep(300);
        check(
            (await calls()).some((c) => c.name === "confirmFailed"),
            "⑥b-h 前置:「开始」真的调了(失败的)confirmPrintGuard",
        );
        check(
            await evaluate(guardFirstEnable),
            "⑥b-h 前置:确认没成功,守卫仍待确认",
        );
        check(await click("master-output-toggle-switch"), "⑥b-h 关输出");
        check(
            await waitFor(switchIs("false"), 5000),
            "⑥b-h 前置:页面上开关已显示为关",
        );
        check(await waitFor(guardReleased, 5000), "⑥b-h 关输出 ⇒ 守卫随之解除");
        const hN0 = (await calls()).length;
        check(await click("master-output-toggle-switch"), "⑥b-h 再拨开输出");
        check(await waitFor(switchIs("true"), 5000), "⑥b-h 开关显示为开");
        eq(
            await newSetOutputs(hN0),
            [[true, { requireConfirm: true }]],
            "⑥b-h ★ 确认调用失败不算确认过 ⇒ 再开仍带 {requireConfirm:true}",
        );
        check(
            await waitFor(guardFirstEnable, 5000),
            "⑥b-h ★ 守卫待确认(来由 firstEnable)",
        );
        check(await waitFor(boardShown, 5000), "⑥b-h ★ 确认条再次出现");
        assertClean("⑥b h(确认调用失败 → 关再开)");
    }

    // =========================================================================
    // [SL-373] ⑦ 建议类横幅的 ✕:关得掉、本会话内同一条不再出现、条件变了要能再出现。
    //
    // 用户 v5.6.8 原话:「上方的黄色警告横幅加一个 x 可以关掉,不然一直在很烦」。
    //
    // 为什么必须页面级:这条链是「点击 → 会话记忆 → 下一帧 renderBanners 重算显隐」,
    // 而 renderBanners 每帧都跑 —— 只把 hidden 设一次的实现在源码级看得见、在页面上
    // 下一帧就被打回来。三段里只有最后一段是肉眼可见的那一段。
    //
    // 夹具:直接改 mock 的段表并补发一帧 `scvb.segments`,reason 取 `snapshot`
    // ——**不取 `analyze`**:那个 reason 在 `UNDOABLE_REASONS` 里,会把 header 的撤销钮
    // 置亮,给本档掺进一个与判据无关的副作用。
    // `__SCVB_PREVIEW__` 挂在**壳页**上(shell.js:session),所以这几条不走 IN()。
    log("=== ⑦ scenario=stale:横幅 ✕ 的三条判据(SL-373)===");
    {
        const p0 = await open("stale");
        check(p0 !== null, "取到页内 DOM 快照");
        // 首启遮挡(引导页 / tour 询问框)必须先点掉:本档有一格用 `elementFromPoint`
        // 问「这一点命中的是谁」,而 `.sc-scrim` 盖在整页之上 —— 不点掉的话命中的永远是
        // 遮罩,那一格恒红且红得与它要守的东西无关(实测第一版就是 `tour-ask`)。
        // 前面几档只读 hidden 属性,遮罩不碍事,所以 open() 里没有这一步。
        await evaluate(
            IN(`for (const n of ["guide-overlay-start", "tour-ask-later"]) {
                    const b = gb(n);
                    if (b && !b.disabled) b.click();
                }
                return true;`),
        );
        await sleep(300);
        check(
            await evaluate(
                IN(`for (const n of ["guide-overlay", "tour-ask"]) {
                        const o = gb(n);
                        if (o && !o.hidden) return false;
                    }
                    return true;`),
            ),
            "⑦ 前置:首启遮挡都收掉了(elementFromPoint 那一格才问得到真正的命中者)",
        );
        check(p0.banner, "⑦ 前置:横幅 ⑧ 可见(有东西可关)");
        check(p0.tabDot, "⑦ 前置:tab 导航琥珀点亮着");
        check(
            p0.lanesShown.join(",") === STALE_CHANNELS.join(","),
            `⑦ 前置:泳道 ⚠ 在 ${STALE_CHANNELS.join("/")} 三条上(实得 ${p0.lanesShown.join("/")})`,
        );

        // [复审第 1 轮] 几何那半原来读 `getBoundingClientRect()` —— 取的是 button 的
        // **border box**(≈18×16),绝对定位的 `::after` **不计入**,而注释却声称
        // 「量的是钮面 + 两侧扩展」「钉住横轴那一半」:把 `::after` 的 left/right 改成 0、
        // RE-06 的横轴 48px 当场破,那一格照绿。改成拿 `elementFromPoint` 在**钮面左侧
        // 15px**(落在 `::after` 的 −17px 扩展里、还没到钮面)问一句「这一点命中的是谁」——
        // 命中扩展没了就返回横幅正文的 span,当场红。
        // 坐标取 iframe 内文档坐标(`elementFromPoint` 就是这个坐标系),y 取钮面竖中线。
        const DISMISS = IN(`
            const b = gb("banner-staleCapture-dismiss");
            if (!b) return null;
            const r = b.getBoundingClientRect();
            const probeX = r.left - 15;
            const probeY = r.top + r.height / 2;
            const hit = d.elementFromPoint(probeX, probeY);
            return {
                name: b.getAttribute("aria-label") || "",
                w: Math.round(r.width),
                h: Math.round(r.height),
                probeX: Math.round(probeX),
                probeY: Math.round(probeY),
                hitIsDismiss: hit === b,
                hitGb: hit ? hit.getAttribute("data-gb") || hit.tagName : null,
            };
        `);
        const bannerShown = IN(
            `const n = gb("banner-staleCapture"); return !!n && !n.hidden;`,
        );
        const bannerHidden = IN(
            `const n = gb("banner-staleCapture"); return !!n && n.hidden;`,
        );
        const tabDotOff = IN(
            `const n = gb("tabnav-wave-stale-dot"); return !!n && n.hidden;`,
        );
        const bannerText = IN(`
            const n = gb("banner-staleCapture-text");
            return n ? n.textContent.trim() : null;
        `);
        // ★ **每换一次夹具,先等一个与本卡无关的「这一帧真到了 UI」信号,再看横幅。**
        // 理由是实测出来的(D6 那次注入照出来的):横幅此刻**本来就是收起的**,于是
        // `waitFor(bannerHidden)` 当场返回 true、一次都没等,下一条 setStale 就可能抢在
        // 上一帧渲染之前发出去 —— 「条件为假」那一帧根本没被渲染过,`seen.delete` 也就
        // 没跑,本档随机变红。取的信号是**泳道 ⚠ 集合**与 **tab 导航琥珀点**:两者同样
        // 由 §2.8 的 stale 位派生,但渲染在别的函数里(tab-wave / app.js 的 tab 点那行),
        // 与 showDismissible 这条路无关 —— 它们变了 = 这一帧确实到了 UI。
        const lanesNow = IN(`
            const out = [];
            for (let ch = 1; ch <= 15; ch++) {
                const n = gb("wave-lane-" + ch + "-stale");
                if (n && !n.hidden) out.push(ch);
            }
            return out.join(",");
        `);
        const lanesAre = async (chs, label) => {
            const want = chs.join(",");
            const ok = await waitFor(
                IN(`
                    const out = [];
                    for (let ch = 1; ch <= 15; ch++) {
                        const n = gb("wave-lane-" + ch + "-stale");
                        if (n && !n.hidden) out.push(ch);
                    }
                    return out.join(",") === ${JSON.stringify(want)};
                `),
                3000,
            );
            check(ok, `${label}(实得 ${await evaluate(lanesNow)})`);
            return ok;
        };
        // 段表就地改 stale 位 + 补发一帧 §2.8。返回**这一帧真的带了几条 stale**,
        // 用它当正证据:没有它的话「横幅没出现」分不清「判据挡住了」与「夹具没生效」。
        const setStale = (chs) =>
            evaluate(`(() => {
                const s = window.__SCVB_PREVIEW__;
                if (!s || !s.ctl || !s.ctl.model || !s.ctl.model.segByCh) return null;
                const want = ${JSON.stringify(chs)};
                const all = [];
                for (const [ch, entry] of s.ctl.model.segByCh) {
                    entry.stale = want.indexOf(ch) >= 0;
                    all.push(ch);
                }
                all.sort((a, b) => a - b);
                const frame = s.ctl.segmentsPayload("snapshot", all);
                s.ctl.emit("scvb.segments", frame);
                return frame.channels.filter((c) => c.stale).length;
            })()`);

        // ---- ⑦a ✕ 在、有可访问名,且三语各不相同(data-t-aria 真的被 applyI18n 刷到)
        const dz = await evaluate(DISMISS);
        if (check(dz, "⑦a 横幅 ⑧ 上有 ✕ 钮")) {
            check(
                dz.name.length > 0 && !dz.name.startsWith("banner."),
                `⑦a ✕ 的无障碍名取自字典(实得 ${JSON.stringify(dz.name)})`,
            );
            check(
                dz.w > 0 && dz.h > 0,
                `⑦a ✕ 真的上屏了(钮面 ${dz.w}×${dz.h} CSS px —— 这是 border box,不含命中扩展)`,
            );
            // 横轴命中扩展**真的生效**:钮面左 15px 那一点仍命中这枚钮。
            // 横轴合计 = 17(左扩)+ 18(钮面)+ 13(右扩)= 48 CSS px = 0.5 档 24 物理 px;
            // 纵轴只有 36(18 物理 px),是 base.css 里写明的**明知欠达标**(纵向再扩会盖住
            // 相邻横幅的同名钮),本格只钉横轴那一半。
            // ← 把 base.css 里 `.sc-banner__dismiss::after` 的 left/right 改成 0,本格红。
            check(
                dz.hitIsDismiss,
                `⑦a 钮面左 15px 仍命中这枚 ✕(命中扩展生效;实得命中 ${JSON.stringify(dz.hitGb)} @ ${dz.probeX},${dz.probeY})`,
            );
        }
        const names = { zh: dz ? dz.name : "" };
        for (const lang of ["en", "fr"]) {
            await evaluate(
                IN(
                    `const b = gb("header-lang-${lang}"); if (b) b.click(); return true;`,
                ),
            );
            await sleep(300);
            const d2 = await evaluate(DISMISS);
            names[lang] = d2 ? d2.name : "";
            check(
                names[lang].length > 0 && !names[lang].startsWith("banner."),
                `⑦a ${lang} 的无障碍名非空且取自字典(实得 ${JSON.stringify(names[lang])})`,
            );
        }
        // 三语两两不等 —— 只断「非空」的话,fr 整块缺失回退到 en / zh 也会全绿。
        check(
            names.zh !== names.en &&
                names.en !== names.fr &&
                names.zh !== names.fr,
            `⑦a 三语无障碍名两两不同(zh/en/fr = ${JSON.stringify([names.zh, names.en, names.fr])})`,
        );
        await evaluate(
            IN(
                `const b = gb("header-lang-zh"); if (b) b.click(); return true;`,
            ),
        );
        await sleep(300);

        // ---- ⑦b 点 ✕ ⇒ 横幅收起,而**同条件的另外两处提示照旧**
        //   ← 把 showDismissible() 里那句 `show(node, seen.get(gb) !== sig)` 改回
        //     `show(node, true)`(= 拆掉「关过没有」这道查表),本格与 ⑦c 一起红。
        //   ⚠ 这里**先 focus 再 click**:焦点在钮上是「下一帧把它藏起来」这一幕的前提,
        //   ⑦b-f 那一格断的正是焦点被交出去了。纯 `b.click()` 不走焦。
        await evaluate(
            IN(
                `const b = gb("banner-staleCapture-dismiss");
                 if (b) { b.focus(); b.click(); }
                 return true;`,
            ),
        );
        check(await waitFor(bannerHidden, 3000), "⑦b 点 ✕ ⇒ 横幅 ⑧ 收起");
        const after = await evaluate(PROBE);
        if (check(after, "⑦b 关掉之后取到页内快照")) {
            // 正证据:条件本身**一点没变**(⚠ 还在三条泳道上、tab 点还亮着),
            // 所以「横幅没了」只可能是这枚 ✕ 干的,不是条件消失了。
            check(after.tabDot, "⑦b tab 导航琥珀点**不受影响**(仍亮着)");
            check(
                after.lanesShown.join(",") === STALE_CHANNELS.join(","),
                `⑦b 泳道 ⚠ **不受影响**(仍是 ${STALE_CHANNELS.join("/")};实得 ${after.lanesShown.join("/")})`,
            );
        }

        // ---- ⑦b-f [复审第 1 轮,统筹裁定] **焦点不许掉回 `<body>`。**
        //   下一帧 showDismissible 给横幅挂 hidden,而焦点正落在它里面这枚钮上 ⇒
        //   Chromium 把焦点丢给 `<body>`,键盘用户得从卡片开头重走一遍 Tab
        //   (与 tab-settings.js `doReanalyzeFromAsk` 头注 ② 记的是同一类)。
        //   本档只有 ⑧ 一条建议类横幅在场(⑨ 让位、⑩ 条件不成立),所以交接目标落在
        //   「当前那枚 tab」——它在 DOM 里紧跟横幅区、恒可见、恒可聚焦。
        //   ← 把 app.js 里那句 `moveFocusOffDismiss(gb);` 删掉,本格红
        //     (`activeElement` 变成 `BODY`)。
        const c7f = await evaluate(
            IN(`const a = d.activeElement;
                if (!a) return null;
                return {
                    tag: a.tagName,
                    gb: a.getAttribute("data-gb") || null,
                    role: a.getAttribute("role") || null,
                };`),
        );
        if (check(c7f, "⑦b-f 取到 activeElement")) {
            check(
                c7f.tag !== "BODY",
                `⑦b-f 关掉横幅之后焦点没有掉回 <body>(实得 ${JSON.stringify(c7f)})`,
            );
            check(
                c7f.role === "tab",
                `⑦b-f 焦点落在横幅区之后那枚当前 tab 上(实得 role=${JSON.stringify(c7f.role)})`,
            );
        }

        // ---- ⑦c 之后每一帧都不再出现(renderBanners 每帧重算显隐,不是设一次 hidden)
        await sleep(900);
        check(
            await evaluate(bannerHidden),
            "⑦c 近 1s 的多帧渲染之后仍不出现(本会话内同一条不再弹回来)",
        );

        // ---- ⑦d **内容签名变了 ⇒ 再出现**:3 轨 → 2 轨,这是另一句话。
        //   ← 把 renderBanners ⑧ 传给 showDismissible 的 `String(staleTracks)` 改成 `""`
        //     (= 签名不带轨数),本格红,而 ⑦b/⑦c/⑦e 照绿。
        const n2 = await setStale([2, 5]);
        check(n2 === 2, `⑦d 夹具生效:这一帧带 2 条 stale(实得 ${n2})`);
        await lanesAre(
            [2, 5],
            "⑦d 正证据:这一帧真的到了 UI —— 泳道 ⚠ 只剩 2/5",
        );
        check(
            await waitFor(bannerShown, 3000),
            "⑦d 轨数从 3 变 2 ⇒ 横幅**再次出现**(签名变了 = 另一句话)",
        );
        const t2 = await evaluate(bannerText);
        check(
            /(^|[^0-9])2([^0-9]|$)/.test(t2 || ""),
            `⑦d 横幅文案写的是 2 轨(实得「${t2}」)`,
        );

        // ---- ⑦e **条件消失 ⇒ 记录清掉 ⇒ 同样的签名也要能再出现**
        //   序列:再关一次(记下签名「2」)→ 清光 stale(条件为假)→ 摆回**同样那 2 条**。
        //   最后一步必须再出现;记录不清的话签名逐字相同 ⇒ 永远不再出现。
        //   ← 把 showDismissible() 里 `!on` 那支的 `seen.delete(gb)` 删掉,只红本格最后一条
        //     (⑦b/⑦c/⑦d 全绿 —— 那正是「永久关闭」这个错误实现的样子)。
        await evaluate(
            IN(
                `const b = gb("banner-staleCapture-dismiss"); if (b) b.click(); return true;`,
            ),
        );
        check(await waitFor(bannerHidden, 3000), "⑦e 再关一次(记下签名「2」)");
        const n0 = await setStale([]);
        check(n0 === 0, `⑦e 夹具生效:这一帧零 stale(实得 ${n0})`);
        // ★ 这两条**必须在下一次 setStale 之前**把「零 stale 那一帧渲染过了」钉死:
        // 横幅此刻已经收着,拿 bannerHidden 等于没等(见上面 lanesAre 那段注释)。
        check(
            await waitFor(tabDotOff, 3000),
            "⑦e 正证据:零 stale 那一帧真的渲染过了(tab 导航琥珀点灭)—— 于是关掉记录也删了",
        );
        await lanesAre([], "⑦e 正证据:泳道 ⚠ 全部收起");
        check(
            await evaluate(bannerHidden),
            "⑦e 条件消失 ⇒ 横幅收起(这一帧同时把关掉记录删了)",
        );
        const n2b = await setStale([2, 5]);
        check(n2b === 2, `⑦e 夹具生效:又摆回同样的 2 条(实得 ${n2b})`);
        await lanesAre([2, 5], "⑦e 正证据:这一帧也到了 UI —— 泳道 ⚠ 回到 2/5");
        check(
            await waitFor(bannerShown, 3000),
            "⑦e 条件重新成立 ⇒ **同一个签名照样再出现**(关掉是这一次,不是永久)",
        );
        // ---- ⑦-tour [复审第 2 轮] **开一次导览不许把关掉的横幅弹回来。**
        //   导览期 `viewStore()` 换成 demo store,而 demo 世界里 ⑧⑨⑩ 三条条件**全是假**
        //   (`mock-data.js` 的 stale:false / capture_enabled:false / recapture.armed:false)
        //   ⇒ 每一帧都走 `showDismissible` 里「条件为假就删记录」那一支。上一版那一支删的是
        //   **真** `store.session` 的记录,于是开一次导览 = 用户关掉的横幅全部弹回来。
        //   ← 把 showDismissible / ✕ handler 里的 `viewStore().session` 改回 `store.session`
        //     (= 上一版),本格最后一条红:退出导览后横幅又出现了。
        //   ⚠ 判据取**退出导览之后**,不取导览进行中:导览期条件本来就假、横幅本来就该收着,
        //   那一刻两种实现长得一模一样(记录已被删,但还没有哪一帧的条件为真去把它显出来)。
        // 前置:⑦e 结束时横幅是**显着**的(那一格断的就是「再出现」),先关掉一次,
        // 否则本格测的是「本来就没关过」——两种实现下都不会红。
        await evaluate(
            IN(
                `const b = gb("banner-staleCapture-dismiss"); if (b) b.click(); return true;`,
            ),
        );
        check(
            await waitFor(bannerHidden, 3000),
            "⑦-tour 前置:横幅已被关掉(有一条真会话记录可供导览去误删)",
        );
        const tourStarted = await evaluate(
            IN(
                `const b = gb("tabnav-settings"); if (b) b.click(); return true;`,
            ),
        );
        check(tourStarted, "⑦-tour 切到设置页");
        await sleep(300);
        check(
            await evaluate(
                IN(
                    `const b = gb("settings-reopentour"); if (!b) return false; b.click(); return true;`,
                ),
            ),
            "⑦-tour 点「重看引导」开导览",
        );
        // 导览的 DOM 是 tour.js 自己 append 的,没有 data-gb 锚点 —— 判据走它的
        // `[data-tour-overlay]`(overlay 本体)与 header 那枚 demo chip:后者是
        // 「viewStore() 真的换成 demo store 了」的独立信号,不是同一个东西的两种读法。
        check(
            await waitFor(
                IN(`const o = q("[data-tour-overlay]");
                    const chip = gb("header-demo-chip");
                    return !!o && !o.hidden && !!chip && !chip.hidden;`),
                6000,
            ),
            "⑦-tour 正证据:导览真的起来了(overlay 上屏 + demo chip 亮 ⇒ viewStore() 已换 demo store)",
        );
        await sleep(800); // 让导览期真的跑过若干帧 renderBanners
        check(
            await evaluate(
                IN(`const b = q('[data-tour-btn="skip"]');
                    if (!b) return false; b.click(); return true;`),
            ),
            "⑦-tour 点「跳过」退出导览",
        );
        check(
            await waitFor(
                IN(`const o = q("[data-tour-overlay]");
                    const chip = gb("header-demo-chip");
                    return !!o && o.hidden && !!chip && chip.hidden;`),
                6000,
            ),
            "⑦-tour 导览已退出(viewStore() 换回真 store)",
        );
        await evaluate(
            IN(`const b = gb("tabnav-wave"); if (b) b.click(); return true;`),
        );
        await sleep(600);
        check(
            await evaluate(bannerHidden),
            "⑦-tour 退出导览后横幅**仍然是关着的**(导览没有动真会话里那条关闭记录)",
        );
        assertClean("scenario=stale(SL-373 ✕)");
    }

    // =========================================================================
    // [J125] ⑧ toast③「已重采集 X.Xs,建议重分析该范围」+「立即重分析」。
    //
    // 为什么页面级:这条链是「§2.1 撤防那一跳 + §2.6 播放头累计 → 会话态 → 下一帧
    // renderBanners 显隐 + 填秒数 → 钮点下去走 §1.6 analyze」。node 侧那套
    // (smoke-recapture-toast.mjs)只证明记账会算,证明不了事件真被喂进去、秒数真进了 DOM、
    // 钮真调到了桥。
    //
    // 夹具:布防 / 撤防走 mock 的**契约函数本身**(`__SCVB_PREVIEW__.mock.recaptureArm`,
    // 与页面点开关调的是同一个函数,state 回推照真桥时序异步到达);走带走壳页的
    // `ctl.setTransport`(driver 按 30Hz 推 §2.6)。期望秒数 = driver 自己的播放头
    // 从起播到停播走过的时长 —— 与页面读的是同一串 timeS,容差只留一位小数的舍入。
    //
    // 删除式(每条都在本节红):
    //   · app.js 里删掉 `trackRecapDone();` 那一行 ⇒ ⑧b「toast 出现」红;
    //   · renderBanners 里删掉 `fill($("toast-recaptured-text"), …)` ⇒ ⑧b 秒数那一格红
    //     (文案停在带 {s} 的原串上);
    //   · 「立即重分析」handler 里删掉 `tabWave.reanalyzeRange(...)` ⇒ ⑧c 调用数红;
    //   · ✕ 的 handler 里删掉 `store.session.recapDone = null;` ⇒ ⑧d「✕ 收起」红。
    log(
        "=== ⑧ [J125] toast③:撤防后弹出、秒数对、立即重分析调 analyze、✕ 收起 ===",
    );
    {
        await open("connected");
        await evaluate(
            IN(`for (const n of ["guide-overlay-start", "tour-ask-later"]) {
                    const b = gb(n);
                    if (b && !b.disabled) b.click();
                }
                return true;`),
        );
        // 本节的「布防态到了页面」看 Tab3 的布防行,而 app.js 只投影**当前激活**的 tab ——
        // 所以全程要停在 Tab3(open() 已切过去;⑧c 的「立即重分析」也会切回来)。先断一次,
        // 以后谁在前面插了切 tab,红在这一格而不是「布防态没到」。
        const onWave = IN(
            `const c = d.getElementById("content"); return !!c && c.getAttribute("data-tab") === "wave";`,
        );
        check(
            await evaluate(onWave),
            "⑧ 前置:停在波形页(布防行只在 Tab3 前台刷新)",
        );
        const MASK = (1 << 2) | (1 << 3); // 轨 3、4
        const toastShown = IN(
            `const n = gb("toast-recaptured"); return !!n && !n.hidden;`,
        );
        const toastHidden = IN(
            `const n = gb("toast-recaptured"); return !!n && n.hidden;`,
        );
        const toastText = IN(
            `const n = gb("toast-recaptured-text"); return n ? n.textContent.trim() : null;`,
        );
        // 「布防态到了页面」看的是**布防行** `wave-recapture-row`,不是行里那枚 badge:
        // badge 本体从不挂 hidden(显隐在外层行上),拿它当信号恒真 —— 第一版就这么写,
        // 结果起播抢在布防回推之前,⑧c 的起点差了两帧才被照出来。
        const badgeShown = IN(
            `const n = gb("wave-recapture-row"); return !!n && !n.hidden;`,
        );
        const badgeHidden = IN(
            `const n = gb("wave-recapture-row"); return !!n && n.hidden;`,
        );
        const shell = (body) =>
            evaluate(`(() => {
                const s = window.__SCVB_PREVIEW__;
                if (!s || !s.ctl || !s.mock) return null;
                ${body}
            })()`);
        const transportT = () => shell(`return s.ctl.model.transport.timeS;`);
        const setPlaying = (on) =>
            shell(
                `s.ctl.setTransport({ isPlaying: ${on ? "true" : "false"} }); return true;`,
            );
        const arm = () =>
            shell(`return s.mock.recaptureArm(${MASK}, 0, 290, false);`);
        const disarm = () => shell(`return s.mock.recaptureArm(0, 0, 0);`);
        // 播 ≥ secs 秒(按 driver 自己的播放头量,不按墙钟),停下,返回 [t0, t1]。
        const playFor = async (secs) => {
            await setPlaying(false);
            await sleep(200); // 让停走帧先落到页面:起播前一帧必须是停着的那一帧
            const t0 = await transportT();
            await setPlaying(true);
            check(
                await waitFor(
                    `(() => { const s = window.__SCVB_PREVIEW__;
                        return s.ctl.model.transport.timeS >= ${t0} + ${secs}; })()`,
                    Math.max(8000, secs * 4000),
                ),
                `⑧ 走带真的走了 ${secs}s(driver 播放头)`,
            );
            await setPlaying(false);
            await sleep(300); // 停播那一拍的 §2.6 落到页面
            const t1 = await transportT();
            return [t0, t1];
        };

        check(
            (await shell(
                `return typeof s.mock.recaptureArm === "function";`,
            )) === true,
            "⑧ 前置:壳页预览会话可用(__SCVB_PREVIEW__.mock.recaptureArm)",
        );
        check(await evaluate(toastHidden), "⑧ 前置:初始 toast③ 收起");

        // ---- ⑧a 布防后没播就撤防 ⇒ 不弹(0.0s 没有信息量)
        await setPlaying(false);
        const a0 = await arm();
        check(
            a0 && a0.armed === true,
            `⑧a 布防受理(实得 ${JSON.stringify(a0)})`,
        );
        check(
            await waitFor(badgeShown, 3000),
            "⑧a 布防态到了页面(Tab3 布防行亮)",
        );
        await disarm();
        // 布防行与 toast 在同一次 render() 里投影(renderBanners 在 tab render 之前),
        // 布防行熄了 = 撤防那一帧已经渲染过,不再另等。
        check(await waitFor(badgeHidden, 3000), "⑧a 撤防态到了页面(布防行熄)");
        check(await evaluate(toastHidden), "⑧a 没播过 ⇒ 撤防后 toast 仍收起");

        // ---- ⑧b 布防 → 播 ~1.5s → 停 → 撤防 ⇒ toast 出现,秒数 = 播放头走过的时长
        await arm();
        check(await waitFor(badgeShown, 3000), "⑧b 布防态到了页面");
        const [t0, t1] = await playFor(1.5);
        const want = t1 - t0;
        check(
            want > 1 && want < 60,
            `⑧b 前置:播放头从 ${t0} 走到 ${t1}(没绕回片头,否则期望值不成立)`,
        );
        check(
            await evaluate(toastHidden),
            "⑧b 布防还在 ⇒ toast 还不出(信号是撤防那一跳)",
        );
        await disarm();
        check(await waitFor(toastShown, 3000), "⑧b 撤防后 toast③ 出现");
        const txt = (await evaluate(toastText)) || "";
        const m = /(\d+\.\d)\s*s/.exec(txt);
        check(
            !!m && !txt.includes("{s}"),
            `⑧b 文案填了秒数、没有裸占位符(实得「${txt}」)`,
        );
        if (m) {
            check(
                Math.abs(Number(m[1]) - want) <= 0.15,
                `⑧b 秒数 ${m[1]} ≈ 播放头走过的 ${want.toFixed(3)}s(容差 0.15:一位小数舍入)`,
            );
        }
        check(
            /已重采集/.test(txt) && /建议重分析该范围/.test(txt),
            `⑧b 中文文案取自 05 §2.0(实得「${txt}」)`,
        );
        // 切语言后秒数照填(applyI18n 先写整串,render 再填 —— 少了后一步就是裸 {s})
        const byLang = {};
        for (const lang of ["en", "fr", "zh"]) {
            await evaluate(
                IN(
                    `const b = gb("header-lang-${lang}"); if (b) b.click(); return true;`,
                ),
            );
            // setLang → refreshI18n → render 同一 tick 同步完成,{s} 当拍就回填,不用等。
            byLang[lang] = (await evaluate(toastText)) || "";
            check(
                !!m &&
                    byLang[lang].includes(m[1]) &&
                    !byLang[lang].includes("{s}"),
                `⑧b ${lang}:秒数照填(实得「${byLang[lang]}」)`,
            );
        }
        check(
            byLang.zh !== byLang.en &&
                byLang.en !== byLang.fr &&
                byLang.zh !== byLang.fr,
            "⑧b 三语文案两两不同(没有整块回退到另一语)",
        );

        // ---- ⑧e 真上屏:有布局盒,且整块落在卡片里(不是只挂没挂 hidden)。
        //   ← 去掉 index.html 里 `#toast-region .sc-toast { position: relative; }`
        //     ⇒ toast 以 region 的零尺寸原点往右下长、出卡片,本格红。
        const geo = await evaluate(
            IN(`const t = gb("toast-recaptured");
                const c = d.getElementById("card");
                const g = gb("toast-recaptured-goto");
                if (!t || !c || !g) return null;
                const r = t.getBoundingClientRect();
                const k = c.getBoundingClientRect();
                const b = g.getBoundingClientRect();
                return {
                    boxes: t.getClientRects().length,
                    inside: r.left >= k.left - 0.5 && r.right <= k.right + 0.5 &&
                        r.top >= k.top - 0.5 && r.bottom <= k.bottom + 0.5,
                    btnInside: b.left >= r.left && b.right <= r.right &&
                        b.top >= r.top && b.bottom <= r.bottom,
                    r: [Math.round(r.left), Math.round(r.top), Math.round(r.right), Math.round(r.bottom)],
                    k: [Math.round(k.left), Math.round(k.top), Math.round(k.right), Math.round(k.bottom)],
                };`),
        );
        check(
            !!geo && geo.boxes > 0 && geo.inside && geo.btnInside,
            `⑧e toast 有布局盒、整块在卡片内、钮在 toast 内(实得 ${JSON.stringify(geo)})`,
        );

        // ---- ⑧f 只读观察态(第二个 Output)不显:那边「立即重分析」会被写闸挡回,是死钮。
        //   ← 把 renderBanners 里 `!!done && !vs.readOnly` 改回 `!!done` ⇒ 本格红。
        const pushSecond = (active) =>
            shell(`const err = { code: "secondOutput", active: ${active ? "true" : "false"} };
                s.ctl.emit("scvb.error", err); return true;`);
        await pushSecond(true);
        check(
            await waitFor(toastHidden, 3000),
            "⑧f 只读观察态 ⇒ toast 收起(钮点了不会有反应,不给)",
        );
        await pushSecond(false);
        check(
            await waitFor(toastShown, 3000),
            "⑧f 只读位撤掉 ⇒ toast 回来(记账没丢)",
        );

        // ---- ⑧c 「立即重分析」⇒ 跳 Tab3 + 调一次 §1.6 analyze,范围 = 刚重采的那一块
        await shell(`
            const calls = [];
            const orig = s.mock.analyze;
            window.__toast3Calls = calls;
            s.mock.analyze = function (...a) {
                calls.push(JSON.parse(JSON.stringify(a)));
                return orig.apply(this, a);
            };
            return true;`);
        await evaluate(
            IN(`const b = gb("tabnav-master"); if (b) b.click(); return true;`),
        );
        await sleep(200);
        check(
            await evaluate(
                IN(
                    `const b = gb("toast-recaptured-goto"); if (!b) return false; b.click(); return true;`,
                ),
            ),
            "⑧c 点「立即重分析」",
        );
        check(await waitFor(toastHidden, 3000), "⑧c 点完 toast 收起");
        check(
            await waitFor(
                IN(
                    `const c = d.getElementById("content"); return !!c && c.getAttribute("data-tab") === "wave";`,
                ),
                3000,
            ),
            "⑧c 跳到了波形页(05 §2.0「一键跳 §2.3 重分析」)",
        );
        await sleep(300);
        const calls = (await evaluate(`window.__toast3Calls || null`)) || [];
        check(
            calls.length === 1,
            `⑧c analyze 恰好调了一次(实得 ${calls.length} 次)`,
        );
        const sc = calls[0] && calls[0][0];
        check(
            !!sc &&
                sc.tracksMask === MASK &&
                Math.abs(sc.startS - t0) <= 0.02 &&
                Math.abs(sc.endS - t1) <= 0.02,
            `⑧c scope = {轨 3/4, ${t0}–${t1}}(实得 ${JSON.stringify(sc)})`,
        );

        // ---- ⑧d 再来一次,这次点 ✕ ⇒ 收起,且不调 analyze
        await arm();
        check(await waitFor(badgeShown, 3000), "⑧d 布防态到了页面");
        await playFor(0.5);
        await disarm();
        check(
            await waitFor(toastShown, 3000),
            "⑧d 第二次撤防后 toast 再次出现",
        );
        check(
            await evaluate(
                IN(
                    `const b = gb("toast-recaptured-close"); if (!b) return false; b.click(); return true;`,
                ),
            ),
            "⑧d 点 ✕",
        );
        check(await waitFor(toastHidden, 3000), "⑧d ✕ 之后 toast 收起");
        await sleep(300);
        check(
            ((await evaluate(`window.__toast3Calls || null`)) || []).length ===
                1,
            "⑧d ✕ 不触发 analyze(调用数仍是 1)",
        );
        assertClean("scenario=connected(J125 toast③)");
    }

    // =========================================================================
    // [J152] 停着重开一个「采过、还没分析」的工程:Tab1 的覆盖率行要有数,
    // 「当前范围内无采集数据」不许出现;停着清光覆盖 ⇒ 数字归零、原因句回来。
    //
    // 修复前这一态恒显示原因句:§2.7 的覆盖帧只在播放中发,段表又是空的,分析行
    // 「覆盖 ∪ 段表」判空两边都空。本格的覆盖只可能来自**就绪首帧那一次全量**——
    // 场景里走带停着(下面先断这一条),周期帧一帧都不会发。
    //   ← 删掉 state-driver `firstFrames` 里那行 `scvb.captureProgress` ⇒ J152a 红;
    //   ← 把 tab-master 的 analyzeNoData 改成只看段表 ⇒ J152a 红(原因句回来);
    //   ← 把 mock clearCoverage 的全量帧删掉 ⇒ J152b 红(数字不动)。
    log(
        "=== [J152] scenario=captured-unanalyzed:停着也有覆盖率;停着清除数字跟着变 ===",
    );
    {
        newBucket("captured-unanalyzed");
        await cdp.send("Page.navigate", {
            url: `${base}/web-preview/output.html?scenario=captured-unanalyzed`,
        });
        check(
            await waitFor(READY),
            "captured-unanalyzed:页面装载并吃到首帧段表",
        );
        await evaluate(
            IN(`const b = gb("tabnav-master"); if (b) b.click(); return true;`),
        );
        // 不写死等待时长(SL-357):等到分析行翻成「有数据」那一帧(等不到就超时,下面的断言照样红)。
        await waitFor(
            IN(`const f = gb("master-flow");
                return !!f && f.getAttribute("data-analyze-nodata") === "0";`),
            5000,
        );
        const T1 = IN(`
            const s = window.__SCVB_PREVIEW__;
            const m = s && s.ctl && s.ctl.model;
            const flow = gb("master-flow");
            const cov = gb("master-analyze-coverage");
            const reason = gb("master-analyze-preview-nodata");
            const disp = (el) => (el ? w.getComputedStyle(el).display : "(缺节点)");
            const pcts = m ? Array.from(m.coveragePct.values()).filter((v) => v > 0) : [];
            let segs = 0;
            if (m) for (const e of m.segByCh.values()) segs += (e.segments || []).length;
            return {
                playing: m ? m.transport.isPlaying : null,
                segs,
                wantP: pcts.length ? Math.round(pcts.reduce((a, v) => a + v, 0) / pcts.length) : null,
                allP: m && m.coveragePct.size ? Math.round(Array.from(m.coveragePct.values()).reduce((a, v) => a + v, 0) / m.coveragePct.size) : null,
                nodata: flow ? flow.getAttribute("data-analyze-nodata") : "(缺节点)",
                covDisplay: disp(cov),
                covText: cov ? cov.textContent.trim() : null,
                reasonDisplay: disp(reason),
            };
        `);
        const a = await evaluate(T1);
        if (check(a !== null, "J152 取到页内 DOM 快照")) {
            check(a.playing === false, "J152 前置:走带停着(周期帧不会发)");
            check(a.segs === 0, `J152 前置:段表全空(实得 ${a.segs} 段)`);
            check(
                Number.isInteger(a.wantP) && a.wantP > 0,
                `J152 前置:场景里确有覆盖(实得 ${a.wantP})`,
            );
            // J152a 就绪首帧那一次全量到了
            check(
                a.nodata === "0",
                `J152a 分析行不判「无数据」(data-analyze-nodata 实得 ${a.nodata})`,
            );
            check(
                a.reasonDisplay === "none",
                `J152a 「当前范围内无采集数据」原因句收起(display 实得 ${a.reasonDisplay})`,
            );
            const m = /(\d+)\s*%/.exec(a.covText || "");
            check(
                a.covDisplay !== "none" && !!m && Number(m[1]) === a.wantP,
                `J152a 覆盖率行上屏且数字 = 有覆盖轨的均值 ${a.wantP}%(实得 display=${a.covDisplay}、「${a.covText}」)`,
            );
        }
        // J152c 停着只把第 1 轨整轨清光:它**采过**,必须留在分母里 ⇒ 数字 = 15 轨(含这条 0)的均值,
        // 而不是剩下 14 轨的均值(那样清光一整轨数字反而不动)。
        //   ← app.js 不记 `coverageSeen`,或 tab-master 调 coveragePercent 时不传它 ⇒ 本格红。
        const cleared1 = await evaluate(`(() => {
            const s = window.__SCVB_PREVIEW__;
            if (!s || !s.mock || typeof s.mock.clearCoverage !== "function") return null;
            return s.mock.clearCoverage(1 << 0, 0, 100000); // tracksMask:bit0 = 第 1 轨
        })()`);
        check(
            !!cleared1 && cleared1.ok === true,
            `J152c clearCoverage(第 1 轨)受理(实得 ${JSON.stringify(cleared1)})`,
        );
        await waitFor(
            IN(`const m = window.__SCVB_PREVIEW__ && window.__SCVB_PREVIEW__.ctl.model;
                const cov = gb("master-analyze-coverage");
                if (!m || !cov) return false;
                const v = Array.from(m.coveragePct.values());
                const allP = Math.round(v.reduce((a, x) => a + x, 0) / v.length);
                const mm = /([0-9]+)%/.exec(cov.textContent);
                return !!mm && Number(mm[1]) === allP;`),
            5000,
        );
        const c = await evaluate(T1);
        if (check(c !== null, "J152c 取到页内 DOM 快照")) {
            const mc = /(\d+)\s*%/.exec(c.covText || "");
            check(
                c.allP !== c.wantP,
                `J152c 前置:两种分母算出来的数不同(15 轨 ${c.allP}% / 14 轨 ${c.wantP}%),否则本格分不出`,
            );
            check(
                c.covDisplay !== "none" && !!mc && Number(mc[1]) === c.allP,
                `J152c 清光的那一轨仍在分母里:应为 ${c.allP}%(实得 display=${c.covDisplay}、「${c.covText}」)`,
            );
        }
        // J152b 停着清光全部覆盖:受理后那一次全量把 15 轨都报成 0 ⇒ 原因句回来、覆盖率行收起。
        const cleared = await evaluate(`(() => {
            const s = window.__SCVB_PREVIEW__;
            if (!s || !s.mock || typeof s.mock.clearCoverage !== "function") return null;
            return s.mock.clearCoverage(0x7fff, 0, 100000);
        })()`);
        check(
            !!cleared && cleared.ok === true,
            `J152b clearCoverage 受理(实得 ${JSON.stringify(cleared)})`,
        );
        await waitFor(
            IN(`const f = gb("master-flow");
                return !!f && f.getAttribute("data-analyze-nodata") === "1";`),
            5000,
        );
        const b = await evaluate(T1);
        if (check(b !== null, "J152b 取到页内 DOM 快照")) {
            check(b.playing === false, "J152b 前置:仍然停着");
            check(
                b.nodata === "1",
                `J152b 清光之后分析行判「无数据」(data-analyze-nodata 实得 ${b.nodata})`,
            );
            check(
                b.reasonDisplay !== "none",
                `J152b 原因句回来了(display 实得 ${b.reasonDisplay})`,
            );
            check(
                b.covDisplay === "none",
                `J152b 覆盖率行收起(display 实得 ${b.covDisplay})`,
            );
        }
        assertClean("scenario=captured-unanalyzed");
    }
} catch (e) {
    fail++;
    console.log(`  [FAIL] 冒烟过程抛错:${e && e.message ? e.message : e}`);
} finally {
    try {
        if (cdp) cdp.close();
    } catch {}
    try {
        chrome.kill();
    } catch {}
    try {
        server.close();
    } catch {}
    try {
        rmSync(userDataDir, { recursive: true, force: true });
    } catch {}
}

if (fail > 0) {
    console.log(`\n❌ ${fail} 条断言失败`);
    process.exit(1);
}
console.log("\n✅ Output stale 提示页面级冒烟全绿");
process.exit(0);
