// SPDX-License-Identifier: GPL-3.0-or-later
// 死链检查(CI 的 docs-truth 末步)。要联网,所以本地 gates 不跑它。
//
// 逐个文件调用钉版的 markdown-link-check,把死链分两类:
//   - 临时故障(Status 0 = 连不上,或 5xx):先记下来。全部文件查完后只重查这些链接,最多 RETRY_WAITS_S 那么多轮,
//     每轮之前的停顿逐轮变长。各文件的链接合在一起重查,所以总停顿有上限,与文件数无关。
//   - 其余(404、410、锚点不存在……):当场算死链,不重试。
// 重试用尽仍不通的一样判红,信息里带最后一次的状态。
//
// 用法:node scripts/check-dead-links.mjs [--self-test]
//   --self-test:起一个本地 HTTP 服务,用真的 markdown-link-check 核两个方向(恢复的判绿,死的判红)。
import { spawn, execFileSync } from "node:child_process";
import { mkdtempSync, rmSync, writeFileSync } from "node:fs";
import { createServer } from "node:http";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";

const CHECKER = "markdown-link-check@3.15.0";
const CONFIG = ".markdown-link-check.json";
// 字节级只读归档(constitution / design)与 vendored 上游(third_party)不查。
const SKIP = /^(docs\/constitution|docs\/design|third_party)\//;
const RETRY_WAITS_S = [15, 45, 90];
const RUN_TIMEOUT_MS = 5 * 60 * 1000; // 单次调用的上限:检查器自己挂住也要有个头

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const isTransient = (status) =>
    status === 0 || (status >= 500 && status <= 599);

// 一次只给 CLI 一个文件:给多个时它遇到第一个含死链的文件就整体退出,后面的静默不查([SL-441])。
function runChecker(file, config) {
    return new Promise((done) => {
        const win = process.platform === "win32"; // Windows 上 npx 是 .cmd,只能经 shell 起
        const q = (s) => (win ? `"${s}"` : s);
        const child = spawn(
            "npx",
            ["--yes", CHECKER, "--config", q(config), q(file)],
            {
                shell: win,
                stdio: ["ignore", "pipe", "pipe"],
                timeout: RUN_TIMEOUT_MS,
            },
        );
        let out = "";
        child.stdout.setEncoding("utf8"); // 多字节的 ✖ / ✓ / → 可能被分块切开
        child.stderr.setEncoding("utf8");
        child.stdout.on("data", (d) => (out += d));
        child.stderr.on("data", (d) => (out += d));
        child.on("error", (e) => done({ code: -1, out: `${out}\n${e}` }));
        child.on("close", (code) => done({ code: code ?? -1, out }));
    });
}

// 返回 { dead: Map<链接, 状态>, alive: Set<链接> }。退出码非零却一条死链都认不出来 = 检查器自己没跑成,
// 抛错(不许当成「没有死链」)。
async function linksIn(file, config) {
    const { code, out } = await runChecker(file, config);
    const dead = new Map();
    for (const m of out.matchAll(/\[✖\]\s+(.+?)\s+→\s+Status:\s*(\d+)/g))
        dead.set(m[1], Number(m[2]));
    if (code !== 0 && dead.size === 0)
        throw new Error(`${CHECKER} 退出码 ${code},输出里没有死链行:\n${out}`);
    const alive = new Set(
        [...out.matchAll(/\[✓\]\s+(.+?)\s*(?:→.*)?$/gm)].map((m) => m[1]),
    );
    return { dead, alive };
}

async function check({ files, config, waits, log = console.log }) {
    const failures = []; // { file, url, status, tries }
    const pending = new Map(); // 链接 → { status, files }
    for (const file of files) {
        try {
            for (const [url, status] of (await linksIn(file, config)).dead) {
                if (!isTransient(status)) {
                    failures.push({ file, url, status, tries: 1 });
                    continue;
                }
                if (!pending.has(url)) pending.set(url, { status, files: [] });
                pending.get(url).files.push(file);
                log(`${file}: ${url} → ${status},稍后重试`);
            }
        } catch (e) {
            failures.push({ file, error: e.message });
        }
    }

    const dir = mkdtempSync(join(tmpdir(), "scvb-links-"));
    try {
        for (let i = 0; i < waits.length && pending.size > 0; ++i) {
            log(
                `第 ${i + 1}/${waits.length} 轮重试:${pending.size} 个链接,先等 ${waits[i]} 秒`,
            );
            await sleep(waits[i] * 1000);
            const list = join(dir, `retry-${i}.md`);
            writeFileSync(
                list,
                [...pending.keys()].map((u) => `- <${u}>\n`).join(""),
            );
            let result;
            try {
                result = await linksIn(list, config);
            } catch (e) {
                log(`这一轮没跑成:${e.message}`);
                continue; // 链接留在 pending 里,用尽后照样判红
            }
            for (const [url, p] of [...pending]) {
                // 只认明确的「通了」:链接若没被检查器从清单里认出来,两边都没有它,留着,用尽后照样判红。
                if (result.alive.has(url)) {
                    log(`恢复:${url}`);
                    pending.delete(url);
                    continue;
                }
                if (!result.dead.has(url)) continue;
                p.status = result.dead.get(url);
                if (isTransient(p.status)) continue;
                for (const file of p.files)
                    failures.push({
                        file,
                        url,
                        status: p.status,
                        tries: i + 2,
                    });
                pending.delete(url);
            }
        }
    } finally {
        rmSync(dir, { recursive: true, force: true });
    }
    for (const [url, p] of pending)
        for (const file of p.files)
            failures.push({
                file,
                url,
                status: p.status,
                tries: waits.length + 1,
            });
    return failures;
}

async function selfTest() {
    const hits = {};
    const server = createServer((req, res) => {
        const n = (hits[req.url] = (hits[req.url] ?? 0) + 1);
        if (req.url === "/reset-always") return req.socket.destroy();
        if (req.url === "/reset-once" && n <= 2) return req.socket.destroy(); // 连接断掉 → Status 0
        const code = {
            "/ok": 200,
            "/reset-once": 200,
            "/flaky": n <= 2 ? 503 : 200,
            "/flaky2": n <= 2 ? 503 : 200,
            "/down": 504,
            "/down?a=(b)&c=d": 504,
            "/gone": 410,
        }[req.url];
        res.writeHead(code ?? 404).end();
    });
    await new Promise((r) => server.listen(0, "127.0.0.1", r));
    const base = `http://127.0.0.1:${server.address().port}`;
    const dir = mkdtempSync(join(tmpdir(), "scvb-links-selftest-"));
    const config = join(dir, "config.json");
    writeFileSync(
        config,
        JSON.stringify({ timeout: "5s", aliveStatusCodes: [200] }),
    );
    const md = (name, ...paths) => {
        const f = join(dir, name);
        writeFileSync(f, paths.map((p) => `[x](${base}${p})\n`).join("\n"));
        return f;
    };
    let bad = 0;
    const expect = (what, got, want) => {
        const ok = JSON.stringify(got) === JSON.stringify(want);
        if (!ok) ++bad;
        console.log(
            `${ok ? "ok  " : "FAIL"} ${what}${ok ? "" : `\n     实得 ${JSON.stringify(got)}\n     应为 ${JSON.stringify(want)}`}`,
        );
    };
    const run = async (files) =>
        (await check({ files, config, waits: [0, 0, 0], log: () => {} })).map(
            (f) =>
                f.error
                    ? "error"
                    : `${f.url.slice(base.length)} ${f.status} x${f.tries}`,
        );
    try {
        expect("通的链接判绿", await run([md("ok.md", "/ok")]), []);
        expect(
            "先 503 / 先断连、后来恢复的判绿",
            await run([md("flaky.md", "/flaky", "/reset-once")]),
            [],
        );
        expect(
            "404 与 410 当场判红,不重试",
            (await run([md("dead.md", "/nope", "/gone", "/ok")])).sort(),
            ["/gone 410 x1", "/nope 404 x1"],
        );
        expect(
            "一直 504 的重试用尽后判红",
            await run([md("down.md", "/down", "/down?a=(b)&c=d")]),
            ["/down 504 x4", "/down?a=(b)&c=d 504 x4"],
        );
        expect(
            "一直连不上的重试用尽后判红",
            await run([md("reset.md", "/reset-always")]),
            ["/reset-always 0 x4"],
        );
        const space = join(dir, "space.md");
        writeFileSync(space, `[x](<no such file.md>)\n\n[y](${base}/flaky2)\n`);
        const mixed = await check({
            files: [space],
            config,
            waits: [0, 0, 0],
            log: () => {},
        });
        expect(
            "含空格的死链与临时故障在同一个文件里,不漏",
            mixed.map((f) => `${decodeURI(f.url ?? "error")} x${f.tries}`),
            ["no such file.md x1"],
        );
        expect(
            "前一个文件有死链,后一个照样查到",
            await run([md("a.md", "/gone"), md("b.md", "/nope")]),
            ["/gone 410 x1", "/nope 404 x1"],
        );
        expect(
            "检查器自己没跑成判红",
            await run([join(dir, "no-such-file.md")]),
            ["error"],
        );
    } finally {
        server.closeAllConnections();
        server.close();
        rmSync(dir, { recursive: true, force: true });
    }
    console.log(bad ? `自测失败:${bad} 条` : "自测通过");
    return bad ? 1 : 0;
}

async function main() {
    if (process.argv.includes("--self-test")) return selfTest();
    const files = execFileSync("git", ["ls-files", "-z", "*.md"], {
        encoding: "utf8",
    })
        .split("\0")
        .filter((f) => f && !SKIP.test(f));
    if (files.length === 0) {
        console.log("::error::no markdown files found");
        return 1;
    }
    const failures = await check({
        files,
        config: resolve(CONFIG),
        waits: RETRY_WAITS_S,
    });
    for (const f of failures)
        console.log(
            f.error
                ? `::error file=${f.file}::${f.error.replaceAll("%", "%25").replaceAll("\r", "%0D").replaceAll("\n", "%0A")}`
                : `::error file=${f.file}::dead link ${f.url} → Status: ${f.status}(试了 ${f.tries} 次)`,
        );
    console.log(`查了 ${files.length} 个文件,${failures.length} 处不通过`);
    return failures.length ? 1 : 0;
}

process.exitCode = await main();
