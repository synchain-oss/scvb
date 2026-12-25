// SPDX-License-Identifier: GPL-3.0-or-later
// #454 / #455 字体分工;另查 #457 / #460 / #461:三页逐语言的副标不写插件格式、控件有无障碍名。
// node web-preview/tests/smoke-latin-font-roles-page.mjs [仓库根] [--chrome=路径]
// 退出码 1 断言失败,2 未安装浏览器,3 浏览器启动或 CDP 连接失败。
import { spawn } from "node:child_process";
import { createServer } from "node:http";
import { existsSync, readFileSync, statSync } from "node:fs";
import { dirname, extname, join, resolve, sep } from "node:path";
import { setTimeout as pollDelay } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { T } from "../../web/shared/i18n.js";
import { createProfileDir, disposeBrowser } from "./lib/browser-profile.mjs";

// 仅按词元豁免。混合文本里还有任何普通词就必须检查整个文字节点。
const unitsAndAbbreviations = new Set([
    "dB", // 电平单位
    "ms", // 过渡时间与波形参数的毫秒读数
    "s", // 时轴与心跳的秒读数
    "ST", // stereo 角标缩写
]);
function hasWord({ text, coverage, cls }) {
    // 只豁免标记本身,避免漏掉英语冠词 A。
    if (
        /^[A-H]$/.test(text) &&
        /\b(group-pill|ipt-group__pill|tracks-row__pair-text)\b/.test(cls)
    )
        return false; // 组号、配对代号
    if (/^[EC]$/.test(text) && cls === "wave-seg-badge") return false; // Edited / Created
    if (/^[LCRGD](?:\s*[+−-]?\d+)?$/.test(text)) return false; // 声像刻度 L/C/R 或 G/C/D
    // v 是版本号前缀,只接受紧贴数字的写法。
    const words = text.replace(/\bv(?=\d)/gu, "").match(/\p{L}+/gu) || [];
    return words.some((word) => {
        if (unitsAndAbbreviations.has(word)) return false;
        if (coverage && word === "seg") return false; // 仅 wave-lane 覆盖率的段数单位
        return true;
    });
}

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

let fail = 0;
const log = (s) => console.log(s);
function check(cond, msg) {
    if (cond) return true;
    fail++;
    console.log(`  [FAIL] ${msg}`);
    return false;
}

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
    if (!abs.startsWith(resolve(ROOT) + sep)) {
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

function cdpConnect(wsUrl) {
    const ws = new WebSocket(wsUrl);
    const pending = new Map();
    let id = 0;
    ws.addEventListener("message", (ev) => {
        const msg = JSON.parse(ev.data);
        if (msg.id && pending.has(msg.id)) {
            const { resolve: ok, reject: no } = pending.get(msg.id);
            pending.delete(msg.id);
            msg.error ? no(new Error(msg.error.message)) : ok(msg.result);
        }
    });
    const CDP_DEFAULT_TIMEOUT_MS = 20000;
    const ready = new Promise((ok, no) => {
        const timer = setTimeout(
            () => no(new Error("CDP 连接超时")),
            CDP_DEFAULT_TIMEOUT_MS,
        );
        ws.addEventListener(
            "open",
            () => {
                clearTimeout(timer);
                ok();
            },
            { once: true },
        );
        ws.addEventListener("error", () => no(new Error("CDP 连接失败")), {
            once: true,
        });
    });
    return {
        ready,
        send(method, params, timeoutMs) {
            const mid = ++id;
            const budget = timeoutMs || CDP_DEFAULT_TIMEOUT_MS;
            return new Promise((ok, no) => {
                const timer = setTimeout(() => {
                    pending.delete(mid);
                    no(
                        new Error(
                            `CDP 调用超时 ${budget}ms: ${method}(id=${mid})`,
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
    console.error(msg);
    process.exit(2);
}

function browserFailed(msg) {
    console.error(msg);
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
// 让浏览器分配空闲端口,从本套的独立临时目录取回,避免并发时误连其他实例。
const CDP_PORT = Number(argv.get("cdp") || 0);
const userDataDir = createProfileDir("scvb-latin-font-roles-");
const chrome = spawn(
    exe,
    [
        "--headless=new",
        `--remote-debugging-port=${CDP_PORT}`,
        `--user-data-dir=${userDataDir}`,
        "--window-size=1900,1300",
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
chrome.on("error", (e) => browserFailed(`浏览器启动失败:${e.message}`));

let cdp = null;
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

async function waitFor(expr, ms = 8000) {
    const t0 = Date.now();
    for (;;) {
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
        if (Date.now() - t0 >= ms) return false;
        await pollDelay(80);
    }
}
const IN = (js) => `(() => {
    const f = document.querySelector("iframe");
    const w = f && f.contentWindow;
    const d = f && f.contentDocument;
    if (!w || !d) return null;
    const q = (s) => d.querySelector(s);
    const gb = (n) => q('[data-gb="' + n + '"]');
    ${js}
})()`;

async function collect(d) {
    const w = d.defaultView;
    // activateTab 先更新 data-tab,随后由 requestRender 在下一帧投影活动面板。
    await new Promise((resolve) => w.requestAnimationFrame(resolve));
    await d.fonts.ready;
    function style(el) {
        const css = w.getComputedStyle(el);
        return {
            family: css.fontFamily.split(",")[0].trim().replace(/["']/g, ""),
            weight: css.fontWeight,
            spacing: css.letterSpacing,
            transform: css.textTransform,
            size: parseFloat(css.fontSize),
            token: css
                .getPropertyValue(
                    el.classList.contains("sc-eyebrow--wide")
                        ? "--eyebrow-ls-wide"
                        : "--eyebrow-ls",
                )
                .trim(),
        };
    }
    // checkVisibility 检查祖先的隐藏/透明状态。再把文字行框与视口、滚动容器取交集。
    function visible(el, rect) {
        let left = Math.max(0, rect.left),
            top = Math.max(0, rect.top);
        let right = Math.min(w.innerWidth, rect.right),
            bottom = Math.min(w.innerHeight, rect.bottom);
        for (
            let p = el;
            p && right > left && bottom > top;
            p = p.parentElement
        ) {
            const css = w.getComputedStyle(p);
            if (css.overflowX === "visible" && css.overflowY === "visible")
                continue;
            const box = p.getBoundingClientRect();
            if (css.overflowX !== "visible") {
                left = Math.max(left, box.left);
                right = Math.min(right, box.right);
            }
            if (css.overflowY !== "visible") {
                top = Math.max(top, box.top);
                bottom = Math.min(bottom, box.bottom);
            }
        }
        return right > left && bottom > top;
    }
    const texts = [];
    const walker = d.createTreeWalker(d.body, w.NodeFilter.SHOW_TEXT);
    const range = d.createRange();
    while (walker.nextNode()) {
        const node = walker.currentNode;
        const text = node.data.trim();
        const el = node.parentElement;
        if (
            !text ||
            el.closest("script,style,noscript,.sr-only,.visually-hidden") ||
            !el.checkVisibility({
                opacityProperty: true,
                visibilityProperty: true,
            })
        )
            continue;
        range.selectNodeContents(node);
        if (!Array.from(range.getClientRects()).some((r) => visible(el, r)))
            continue;
        texts.push({
            text,
            family: style(el).family,
            cls:
                el.getAttribute("class") ||
                el.closest("[data-gb]")?.dataset.gb ||
                el.localName,
            coverage: !!el.closest(".wave-lane__covseg"),
        });
    }
    const read = (selector) =>
        Array.from(d.querySelectorAll(selector), (el) => ({
            text: el.textContent.trim(),
            ...style(el),
        }));
    const version = d.querySelector('[data-gb="settings-version-value"]');
    return {
        lang: d.documentElement.lang,
        tab: d.querySelector("#content")?.dataset.tab,
        texts,
        eyebrows: read(".sc-eyebrow:not(.ipt-brand__subtitle)"),
        brand: Array.from(
            d.querySelectorAll(".brand__subtitle,.ipt-brand__subtitle"),
            (el) => ({ rendered: el.innerText, ...style(el) }),
        ),
        // 无障碍名:aria-labelledby 优先于 aria-label,与浏览器的取名顺序一致。
        names: Object.fromEntries(
            ["master-pancurve-canvas", "input.group.pills"].flatMap((gb) => {
                const el = d.querySelector(`[data-gb="${gb}"]`);
                if (!el) return [];
                const ref = el.getAttribute("aria-labelledby");
                const name = ref
                    ? d.getElementById(ref)?.textContent.trim()
                    : el.getAttribute("aria-label");
                return [[gb, name ?? null]];
            }),
        ),
        values: read('[data-gb="settings-version-value"] .sc-v'),
        parent: version && style(version),
    };
}

// 两种拉丁语言的实测最少词节点数依次为 76、56、46、49、46、27。
// 行尾截断和滚动条占宽随平台变化,逐屏保留余量,不允许用别页凑数。
const wordFloor = {
    master: 70,
    tracks: 50,
    wave: 40,
    settings: 45,
    input: 40,
    monitor: 25,
};
const eyebrowFloor = { output: 21, input: 3, monitor: 3 };

function inspect(sample, role, tab, lang, zhSpacing) {
    const label = `${lang}/${tab}`;
    const { texts, eyebrows, brand, names, values, parent } = sample;
    const latin = lang !== "zh";
    check(
        sample.lang === lang && (role !== "output" || sample.tab === tab),
        `${label} 取样时实际语言/页签 ${sample.lang}/${sample.tab}`,
    );
    if (latin) {
        const words = texts.filter(hasWord);
        log(`${label} A: ${words.length} / ${texts.length} 可见文字节点含词`);
        check(
            words.length >= wordFloor[tab],
            `A ${label} 词节点不足 ${wordFloor[tab]}`,
        );
        for (const n of words) {
            check(
                n.family && n.family !== "SCVB Mono",
                `A ${label} .${n.cls} 「${n.text}」首族 ${n.family}`,
            );
        }
    }

    // Output 四个面板常驻同一文档,连隐藏面板一起查,每轮都按独立元素数设下限。
    const group = latin ? "B" : "D";
    check(
        eyebrows.length >= eyebrowFloor[role],
        `${group} ${label} 小标仅 ${eyebrows.length} 个`,
    );
    for (const n of eyebrows) {
        const em = latin ? 0.025 : parseFloat(n.token);
        const spacing = em * n.size;
        const fontOK = latin
            ? n.family === "SCVB Sans" &&
              n.weight === "600" &&
              n.transform === "none"
            : n.family === "SCVB Mono" &&
              n.transform === "uppercase" &&
              n.token.endsWith("em");
        check(
            n.text &&
                fontOK &&
                Math.abs(parseFloat(n.spacing) - spacing) < 0.001,
            `${group} ${label} 小标应为 ${em}em,实得 ${JSON.stringify(n)}`,
        );
    }

    check(
        brand.length === 1,
        `C ${label} 品牌副标应有 1 个,实得 ${brand.length}`,
    );
    if (latin && brand.length === 1) {
        const n = brand[0];
        // Output / Monitor 文案本身大写,Input 还用 CSS uppercase。innerText 包含变换结果。
        check(
            n.family === "SCVB Sans" &&
                /[A-Z]/.test(n.rendered) &&
                n.rendered === n.rendered.toUpperCase() &&
                n.spacing === zhSpacing,
            `C ${label} 品牌副标(中文间距 ${zhSpacing}) ${JSON.stringify(n)}`,
        );
    }

    // F:同一份页面既进 VST3 也进 AU,页面拿不到自己是哪种格式,所以哪里都不写(#457)。
    for (const n of [
        ...texts.map((t) => t.text),
        ...brand.map((b) => b.rendered),
    ])
        check(!/\b(?:VST3?|AU)\b/.test(n), `F ${label} 写死了插件格式「${n}」`);

    // G:无障碍名是当前语言的词条,切换语言后跟着变(#460 / #461)。
    const wantNames = {
        output: { "master-pancurve-canvas": T[lang]["curve.canvasLabel"] },
        input: { "input.group.pills": T[lang]["group.label"] },
        monitor: {},
    }[role];
    check(
        JSON.stringify(names) === JSON.stringify(wantNames),
        `G ${label} 无障碍名 ${JSON.stringify(names)},应为 ${JSON.stringify(wantNames)}`,
    );

    if (tab === "settings") {
        check(
            values.length === 2 &&
                /^v\d/.test(values[0].text) &&
                /^\d+$/.test(values[1].text),
            `E ${label} 版本号和 ABI 应有两个 .sc-v,实得 ${JSON.stringify(values)}`,
        );
        for (const n of values) {
            const ok = latin
                ? n.family === "SCVB Mono" &&
                  n.weight === "500" &&
                  ["normal", "0px"].includes(n.spacing)
                : ["family", "weight", "spacing"].every(
                      (key) => n[key] === parent[key],
                  );
            check(
                ok,
                `E ${label} .sc-v ${JSON.stringify(n)} 父元素 ${JSON.stringify(parent)}`,
            );
        }
    }
}

async function connect() {
    const end = Date.now() + 60000;
    let targets = null;
    while (Date.now() < end && chrome.exitCode === null) {
        try {
            const port =
                CDP_PORT ||
                parseInt(
                    readFileSync(
                        join(userDataDir, "DevToolsActivePort"),
                        "utf8",
                    ),
                    10,
                );
            const res = await fetch(`http://127.0.0.1:${port}/json/list`, {
                signal: AbortSignal.timeout(2000),
            });
            const list = await res.json();
            targets = list.some((t) => t.type === "page") ? list : null;
        } catch {
            // CDP 尚未监听。
        }
        if (targets) break;
        await pollDelay(150);
    }
    if (!targets) {
        browserFailed(`浏览器未提供 CDP 页面,退出码 ${chrome.exitCode}`);
    }
    const target = targets.find((t) => t.type === "page");
    cdp = cdpConnect(target.webSocketDebuggerUrl);
    await cdp.ready;
    await cdp.send("Runtime.enable");
    await cdp.send("Page.enable");
}

const pages = {
    output: [
        "fixture=fifteen-tracks",
        'gb("footer-version")?.textContent.trim()',
    ],
    input: [
        "fixture=fifteen-tracks",
        'd.querySelectorAll(".ipt-chcard__label").length === 16',
    ],
    monitor: [
        "scenario=monitor-online",
        'gb("monitor-scale-confirm-revert")?.textContent.trim()',
    ],
};
const tabs = {
    master: '[data-gb="master-group-A"]',
    tracks: ".tracks-row",
    wave: ".wave-lane__covseg",
    settings: '[data-gb="settings-version-value"]',
};

async function until(expr, label) {
    if (!(await waitFor(IN(expr), 15000)))
        throw new Error(`等待超时 ${label}: ${expr}`);
}

async function runPage(role) {
    const [query, ready] = pages[role];
    const url = `${base}/web-preview/${role}.html?${query}`;
    await cdp.send("Page.navigate", { url });
    await until(
        `return location.href === ${JSON.stringify(url)} && document.querySelector('.pv-status[data-ok="1"]') && (${ready});`,
        role,
    );
    await evaluate(
        IN(
            'const later = gb("tour-ask-later"); if (later?.offsetWidth) later.click();',
        ),
    );
    // 等待异步 scvb.state 回推。只等点击后的本地选中态,上一笔回推可能覆盖下一次切换。
    await evaluate(
        IN(`
        window.echo = {
            language: d.documentElement.lang,
            active_tab: q("#content")?.dataset.tab,
        };
        w.__SCVB_MOCK__.addEventListener("scvb.state", frame => Object.assign(window.echo, frame.ui));
    `),
    );
    const zhSpacing = new Map();
    for (const lang of ["zh", "en", "fr"]) {
        await evaluate(
            IN(
                `if (d.documentElement.lang !== "${lang}") q('[data-lang="${lang}"]').click();`,
            ),
        );
        await until(
            `return d.documentElement.lang === "${lang}" && window.echo.language === "${lang}";`,
            role + "/" + lang,
        );
        for (const tab of role === "output" ? Object.keys(tabs) : [role]) {
            const label = `${lang}/${tab}`;
            if (role === "output") {
                await evaluate(
                    IN(
                        `if (q("#content").dataset.tab !== "${tab}") q('[data-tab-btn="${tab}"]').click();`,
                    ),
                );
                await until(
                    `return window.echo.active_tab === "${tab}" && q("#content")?.dataset.tab === "${tab}" && q('${tabs[tab]}')?.offsetWidth;`,
                    label,
                );
            }
            const sample = await evaluate(IN(`return (${collect})(d);`));
            if (lang === "zh") zhSpacing.set(tab, sample.brand[0]?.spacing);
            inspect(sample, role, tab, lang, zhSpacing.get(tab));
        }
    }
}

try {
    await connect();
} catch (e) {
    browserFailed(e.message);
}
for (const role of Object.keys(pages)) await runPage(role);
log(`smoke-latin-font-roles-page: ${fail ? fail + " failed" : "OK"}`);
process.exit(fail ? 1 : 0);
