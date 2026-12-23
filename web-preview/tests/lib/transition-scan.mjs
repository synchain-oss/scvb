// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// 冒烟共用助手:分布图柱体 / 张开横线的 CSS 过渡集里**只许有 opacity**(issue #138)。
//
// 为什么守它:柱体几何由 rAF 逐帧写进 CSS 变量,几何属性一旦进过渡集,就在补间下游
// 再叠一层 ~300ms 低通,屏幕上的柱子追不上写入值(SL-192 / SL-203)。
//
// 扫描面 = 选择器里含 `.dist-bar` / `.dist-span` 的**全部**规则块:重复声明的同名规则、
// 派生选择器(`[data-hi="0"]`、`::after` …)、`@media` 等 at-rule 内层都算;
// 从容器选进去的写法(`.dist-bars > *`、`.dist-bars div`,含 CSS 嵌套)也算:容器里只有柱体和横线。
// 简写 `transition` 与长手 `transition-property` 都查。
// 反向例子常驻在 smoke-transition-scan.mjs。
//
// 边界:只看页内 `<style>`,不看外链的 shared/tokens.css 与 base.css(柱体规则都写在页内,
// 要往共享样式表里加柱体规则时,得先把它们纳入扫描)。JS 写进内联样式的过渡也看不见,
// 那一面由 smoke-monitor-page 与 smoke-output-dist-page 量渲染位置兜底。
// =============================================================================

export const DIST_BASES = [".dist-bar", ".dist-span"];

// 后面不许再跟标识符字符:`.dist-bars` 是容器,不是柱体。
const TARGET = /\.dist-(?:bar|span)(?![\w-])/;

// 容器后面接后代 / 子代组合符。容器自己(含 `:hover`、`::after`)与它的兄弟元素不算。
const INSIDE_BARS = /\.dist-bars(?![\w-])[^\s>+~]*(?:\s*>\s*|\s+)[^\s>+~]/;

/** 按**顶层**逗号拆:括号里的逗号属于 cubic-bezier() / :is() 这类函数记法,不是分隔符。 */
function topLevelSplit(s) {
    const out = [];
    let depth = 0;
    let cur = "";
    for (const c of s) {
        if (c === "(") depth++;
        else if (c === ")") depth--;
        if (c === "," && depth === 0) {
            out.push(cur.trim());
            cur = "";
        } else cur += c;
    }
    out.push(cur.trim());
    return out;
}

/** 取全部规则块:`{ path: 由外到内的选择器 / at-rule, decls: 本层自己的声明 }`。 */
function cssRules(html) {
    // HTML 注释整段认掉:output 页头的说明里有字面的 `<style>`,不认就会从那里开始取。
    const css = [
        ...html.matchAll(/<!--[\s\S]*?-->|<style\b[^>]*>([\s\S]*?)<\/style>/gi),
    ]
        .map((m) => m[1] ?? "")
        .join("\n")
        // **先剥注释再找花括号**:页面里讲这个坑的注释逐字写着 `transition: all`,
        // 注释里也可能出现 `}`。
        .replace(/\/\*[\s\S]*?\*\//g, "")
        // 引号串里的 `{` `}` `;` 不是语法(如 `content: "}"`)。
        .replace(/"[^"\n]*"|'[^'\n]*'/g, (s) => s.replace(/[{};]/g, "_"));
    const rules = [];
    const stack = [{ path: [], decls: [] }];
    let cur = "";
    // 规则块最后一条声明可以省略尾分号,所以遇到 `}` 也要收一次。
    const flush = () => {
        if (cur.trim()) stack[stack.length - 1].decls.push(cur.trim());
        cur = "";
    };
    for (const c of css) {
        if (c === "{") {
            const path = [
                ...stack[stack.length - 1].path,
                cur.trim().replace(/\s+/g, " "),
            ];
            const rule = { path, decls: [] };
            rules.push(rule);
            stack.push(rule);
            cur = "";
        } else if (c === "}") {
            flush();
            if (stack.length > 1) stack.pop();
        } else if (c === ";") flush();
        else cur += c;
    }
    return rules;
}

/** 把嵌套规则还原成完整选择器:有 `&` 就代入父选择器,没有就按后代接上。 */
function resolvedSelectors(path) {
    let out = [""];
    for (const p of path) {
        if (p.startsWith("@")) continue;
        const own = topLevelSplit(p);
        out = out.flatMap((parent) =>
            own.map((s) =>
                s.includes("&")
                    ? s.replaceAll("&", () => parent)
                    : `${parent} ${s}`.trim(),
            ),
        );
    }
    return out;
}

/** 选择器是否从 `.dist-bars` 选到了它里面的元素。 */
function selectsInsideBars(selector) {
    // 属性值里的空格和组合符不是选择器结构,先换成占位 `[]`(不能删空:`.dist-bars > [data-hi]`
    // 后面那一截就是被选中的元素)。
    // 再由内到外处理函数记法:`:not()` 的参数选的是别处,同样换成占位;其余的参数逐项先判
    // (`:is(.dist-bars > *)`),再把里面的空格和组合符压成 `_`,免得被当成外层的组合符。
    let s = selector.replace(/\[[^\]]*\]/g, "[]");
    let hit = false;
    for (let prev = ""; prev !== s;) {
        prev = s;
        s = s.replace(/(:not)?\(([^()]*)\)/g, (_, not, arg) => {
            if (not) return "[]";
            hit ||= topLevelSplit(arg).some((a) => INSIDE_BARS.test(a));
            return `[${arg.replace(/[\s>+~]+/g, "_")}]`;
        });
    }
    return hit || INSIDE_BARS.test(s);
}

/**
 * 扫一份页面 HTML,返回问题清单(空 = 合格)。
 * 用**白名单**而不是黑名单:`all`、translate、padding …… 黑名单永远补不全。
 * 整条写 `none` 放行(它不过渡任何东西)。基础规则至少要有一条 opacity 过渡,
 * 否则「规则改名 / 找不到」会让判据空转成绿;派生规则可以没有过渡声明。
 */
export function distTransitionProblems(html) {
    const problems = [];
    const seen = new Set();
    for (const { path, decls } of cssRules(html)) {
        if (
            !path.some((p) => !p.startsWith("@") && TARGET.test(p)) &&
            !resolvedSelectors(path).some(selectsInsideBars)
        )
            continue;
        for (const d of decls) {
            const m =
                /^(?:-webkit-)?transition(?:-property)?\s*:([\s\S]*)$/i.exec(d);
            if (!m) continue;
            const value = m[1].replace(/!\s*important\s*$/i, "").trim();
            if (/^none$/i.test(value)) continue;
            if (
                !topLevelSplit(value).every((s) => /^opacity(?![\w-])/i.test(s))
            ) {
                problems.push(
                    `${path.join(" › ")} 的过渡集里有 opacity 以外的属性("${d}")`,
                );
            } else if (path.length === 1) {
                for (const sel of topLevelSplit(path[0])) seen.add(sel);
            }
        }
    }
    for (const sel of DIST_BASES) {
        if (!seen.has(sel))
            problems.push(`没找到 ${sel} 基础规则上的 opacity 过渡`);
    }
    return problems;
}
