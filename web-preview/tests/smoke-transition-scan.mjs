// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// 过渡集扫描器的反向验证(issue #138;node,无 DOM)
// =============================================================================
// smoke-monitor 与 smoke-tab1-interactions 用 lib/transition-scan.mjs 断言「柱体过渡集
// 只有 opacity」。那两处平时恒绿,分不清「页面没问题」和「扫描面缩水了」;本套把坏改动
// 逐条注入两份**真实页面**的样式里,每条都必须被抓到,合法写法必须保持绿。
//
// 用法:node web-preview/tests/smoke-transition-scan.mjs [仓库根绝对路径]
// 退出码:0 = 全绿;1 = 有断言失败(逐条打印 [FAIL])。
// =============================================================================

import { fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import { readFileSync } from "node:fs";
import { distTransitionProblems } from "./lib/transition-scan.mjs";

const ROOT =
    process.argv[2] ||
    resolve(dirname(fileURLToPath(import.meta.url)), "..", "..");

let fail = 0;
let cells = 0;
function check(cond, msg) {
    cells++;
    if (!cond) {
        fail++;
        console.error("  [FAIL]", msg);
    }
}

const EASE = "transition: opacity var(--dur-1) var(--ease);";

// [名字, 追加到样式表末尾的 CSS]
const RED = [
    [
        "派生选择器带几何过渡",
        '.dist-bar[data-hi="0"] { transition: left .3s; }',
    ],
    ["伪元素带几何过渡", ".dist-bar::after { transition: height .3s; }"],
    ["同名规则再声明一条", ".dist-bar { transition: left .3s; }"],
    [
        "@media 里覆盖",
        "@media (min-width: 1px) { .dist-bar { transition: left .3s; } }",
    ],
    [
        "简写在前、长手在后",
        ".dist-bar { transition: opacity .3s; transition-property: left; }",
    ],
    [
        "同一条里混进几何属性",
        ".dist-span { transition: opacity .3s, width .3s; }",
    ],
    ["transition: all", ".dist-span { transition: all .3s; }"],
    ["省略尾分号", ".dist-span{transition:left .3s}"],
    ["选择器列表的后一项", ".x,\n.dist-span { transition: left .3s; }"],
    ["CSS 嵌套", ".dist-bar { &:hover { transition: left .3s; } }"],
    ["从容器选子元素", ".dist-bars > * { transition: left .3s; }"],
    ["从容器选后代", ".dist-bars:hover div { transition: left .3s; }"],
    ["容器里嵌套子代", ".dist-bars { > * { transition: left .3s; } }"],
    ["容器包在 :is() 里", ":is(.dist-bars) > * { transition: left .3s; }"],
    ["整段包在 :is() 里", ":is(.dist-bars > *) { transition: left .3s; }"],
    ["从容器按属性选", '.dist-bars > [data-hi="0"] { transition: left .3s; }'],
    ["从容器按 :not() 选", ".dist-bars :not(.x) { transition: left .3s; }"],
    ["容器里嵌套后代", ".dist-bars { & div { transition: left .3s; } }"],
];
const GREEN = [
    ["容器 .dist-bars 不在扫描面里", ".dist-bars { transition: left .3s; }"],
    [
        "容器自己的派生规则",
        ".dist-bars { &:not(.a .b):hover { transition: left .3s; } }",
    ],
    [
        "容器和别的元素一起包在 :is() 里",
        ":is(.dist-bars, .x) { transition: left .3s; }",
    ],
    ["排除容器的 :not()", ":not(.dist-bars) > * { transition: left .3s; }"],
    ["属性值里有空格", '.dist-bars[title="a b"] { transition: left .3s; }'],
    ["容器的兄弟元素", ".dist-bars + .x { transition: left .3s; }"],
    ["注释里的 transition: all", "/* .dist-bar { transition: all .3s; } */"],
    [
        "减弱动效时关掉过渡",
        "@media (prefers-reduced-motion: reduce) { .dist-bar { transition: none; } }",
    ],
];

for (const page of ["web/monitor/index.html", "web/output/index.html"]) {
    const html = readFileSync(join(ROOT, page), "utf8");
    const at = html.lastIndexOf("</style>");
    const problems = (css) =>
        distTransitionProblems(html.slice(0, at) + css + html.slice(at));

    check(at > 0, `${page} 找得到 </style>(注入点)`);
    const now = distTransitionProblems(html);
    check(now.length === 0, `${page} 现状应为绿,实得:${now.join(";")}`);

    for (const [name, css] of RED)
        check(
            problems(css).length === 1,
            `${page} 注入「${name}」应恰好报一处`,
        );
    for (const [name, css] of GREEN) {
        const p = problems(css);
        check(p.length === 0, `${page}「${name}」误红:${p.join(";")}`);
    }

    // HTML 注释里的 `<style>` 与不成对的 `{` 不是样式,不得让后面的规则错位。
    const pc = distTransitionProblems("<!-- <style> { -->" + html);
    check(pc.length === 0, `${page} HTML 注释误红:${pc.join(";")}`);

    // `var(--ease)` 内联成字面 cubic-bezier:括号里的逗号不得被当成分隔符。
    const inlined = html.replaceAll(
        EASE,
        "transition: opacity var(--dur-1) cubic-bezier(0.2, 0.7, 0.2, 1);",
    );
    check(inlined !== html, `${page} 找得到要内联的 var(--ease)`);
    const pi = distTransitionProblems(inlined);
    check(pi.length === 0, `${page} 内联 cubic-bezier 误红:${pi.join(";")}`);

    // 基础规则改名 / 丢了过渡:不得空转成绿。
    check(
        distTransitionProblems(html.replaceAll(EASE, "")).length === 2,
        `${page} 去掉两条基础过渡应报两处`,
    );
}

if (fail) {
    console.error(`smoke-transition-scan: ${fail}/${cells} 条失败`);
    process.exit(1);
}
console.log(`smoke-transition-scan: ${cells} 条全过`);
