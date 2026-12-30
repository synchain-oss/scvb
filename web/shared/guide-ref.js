// SPDX-License-Identifier: GPL-3.0-or-later
// 九条红字句末的「(ADR-…)」编号单独包一层 span,让它整段不换行(样式在页面里)。
// 只改排版:元素的 textContent 与传进来的整条字符串逐字相同。
const REF_TAIL = /\([^()]*ADR-[^()]*\)$/;

export function setRuleText(el, value) {
    const full = value == null ? "" : String(value);
    const m = REF_TAIL.exec(full);
    if (!m) {
        el.textContent = full;
        return;
    }
    const ref = el.ownerDocument.createElement("span");
    ref.className = "guide-rule__ref";
    ref.textContent = m[0];
    el.replaceChildren(full.slice(0, m.index), ref);
}
