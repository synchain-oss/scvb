# SPDX-License-Identifier: GPL-3.0-or-later
# -*- coding: utf-8 -*-  (编码声明必须在前两行内,故 SPDX 头占第 1 行、它占第 2 行)
"""字体子集覆盖门禁(gates 3h / F12):重算所需字符集,逐字对着 web/fonts/*.woff2 断言。

**这道门禁存在的理由**:web/fonts/README.md 自己写着「不重跑 fetch_fonts.py 就会上屏方块,
而 CI 查不出」—— 那句话在 2026-08-17 到 2026-08-25 之间被兑现了:i18n.js 连改四批词条,
子集没重跑,feature/v1 主线带着 98 个无字形字符(96 个汉字,含「卡箍」;`’`/`✕` 四款全缺)
合入,没有任何一道机检发现。人眼审 PR diff 永远看不出「这个新汉字字体里没有」。

判定口径(与 tokens.css 的三条字体栈一致):
  三条栈都是「拉丁族 → 'Noto Sans SC' → 系统字体」,且 Noto 子集按请求含全部拉丁字符,
  故只要某字**四款里一款都没有**,运行期必然落到系统字体或方块 —— 这是 FAIL。
  某字仅拉丁三款没有、Noto 有,是**设计内的逐字回退**(如 `⚠`,见 README),记 [INFO] 不判红。

真源单一:所需字符集直接 import fetch_fonts.build_charsets(),与生成侧同一份代码。
本脚本另立一档而不并进 fetch_fonts.py,以便离线检查既有分发物；校验必须读 woff2 的
cmap 和度量表。

用法:
    python scripts/check-font-coverage.py            # 缺字即非零退出(gates 3h)
    python scripts/check-font-coverage.py --verbose  # 另打印每款字体的逐字亏空明细
    python -I scripts/check-font-coverage.py --self-test  # 只验证门禁能否拦住坏样例
"""
import io, os, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, HERE)

for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

try:
    from fontTools.ttLib import TTFont
    from fontTools.pens.boundsPen import BoundsPen
except ImportError:
    # 硬失败,不是跳过。缺依赖判绿 = 假绿,比判红危险得多(同 gates 3d/3e 的 python/node 守卫)。
    sys.exit(
        "!! 缺 fontTools:pip install fonttools brotli\n"
        "   (woff2 解压需要 brotli;两者缺一本门禁都跑不了,而跑不了必须判红。)"
    )

import fetch_fonts as ff

# 文件名的真源在 fetch_fonts.py(产出这些文件的那一侧),这里只**派生**:
# 手抄第二份的话,改名时漏改这里的症状是本门禁去扫一个不存在的文件 —— 而那会红在
# 「文件不存在」上,不是红在覆盖率上,排查要多走一圈。
LATIN_FONTS = [_fname for _fname, _family in ff.LATIN_OUTPUTS]
CJK_FONT = ff.CJK_OUTPUT
ALL_FONTS = LATIN_FONTS + [CJK_FONT]

# These are measurements on the pinned upstreams, not a permissive fallback.
# Every entry is checked both ways: it must still be absent and still be needed.
PER_FAMILY = {
    "ScvbSans.woff2": {"extra": set(ff.FORCED_WHITESPACE), "absent": set("⇕①②④ⓘ⚠✕")},
    "ScvbMono.woff2": {"extra": set(ff.FORCED_WHITESPACE), "absent": set("←→↔⇒⇕①②④ⓘ⚠✕")},
}


def check_family_coverage(latin, have):
    problems = []
    if set(PER_FAMILY) != set(ff.RENAME):
        problems.append("逐家族缺字表与本地改名字体清单不一致")
    for fname, rule in PER_FAMILY.items():
        required_family = set(latin) | rule["extra"]
        absent = rule["absent"]
        actual_gaps = {char for char in required_family if ord(char) not in have[fname]}
        missing = actual_gaps - absent
        stale_present = absent & {chr(codepoint) for codepoint in have[fname]}
        stale_unused = absent - set(latin)
        if missing:
            problems.append("%s subset lacks %s" % (fname, fmt(missing)))
        if stale_present:
            problems.append("%s absent table is stale (now covered): %s" % (fname, fmt(stale_present)))
        if stale_unused:
            problems.append("%s absent table is stale (not required): %s" % (fname, fmt(stale_unused)))
    return problems


VERTICAL_MVAR_TAGS = {"hasc", "hdsc", "hlgp", "vasc", "vdsc", "vlgp", "hcla", "hcld"}


def font_invariant_problems(font, fname):
    """Return structural failures for the generated local replacement fonts."""
    problems = []
    hhea = font["hhea"]
    os2 = font["OS/2"]
    if (hhea.ascent, hhea.descent, hhea.lineGap) != (1025, -275, 0):
        problems.append("%s hhea is not 1025/-275/0" % fname)
    if (os2.sTypoAscender, os2.sTypoDescender, os2.sTypoLineGap) != (1025, -275, 0):
        problems.append("%s OS/2 typo metrics are not 1025/-275/0" % fname)
    if not os2.fsSelection & (1 << 7):
        problems.append("%s does not set USE_TYPO_METRICS" % fname)
    glyph_y_min, glyph_y_max = None, None
    glyph_set = font.getGlyphSet()
    for glyph in glyph_set.values():
        pen = BoundsPen(glyph_set)
        glyph.draw(pen)
        if pen.bounds is None:
            continue
        _x_min, y_min, _x_max, y_max = pen.bounds
        glyph_y_min = y_min if glyph_y_min is None else min(glyph_y_min, y_min)
        glyph_y_max = y_max if glyph_y_max is None else max(glyph_y_max, y_max)
    if glyph_y_min is None or glyph_y_max is None:
        problems.append("%s has no drawable glyph bounds" % fname)
        glyph_y_min, glyph_y_max = 0, 0
    if os2.usWinAscent < glyph_y_max or os2.usWinDescent < -glyph_y_min:
        problems.append("%s Win metrics do not cover the glyph bounding box" % fname)
    if "MVAR" in font:
        tags = {record.ValueTag for record in font["MVAR"].table.ValueRecord}
        bad_tags = tags & VERTICAL_MVAR_TAGS
        if bad_tags:
            problems.append("%s MVAR retains vertical metrics %s" % (fname, sorted(bad_tags)))
    cmap = font.getBestCmap()
    for codepoint in (0x00A0, 0x202F):
        if codepoint not in cmap:
            problems.append("%s cmap lacks U+%04X" % (fname, codepoint))
    if fname == "ScvbMono.woff2" and {0x00A0, 0x202F}.issubset(cmap) and cmap[0x00A0] != cmap[0x202F]:
        problems.append("ScvbMono.woff2 U+202F is not the U+00A0 alias")
    if fname == "ScvbSans.woff2":
        if "fvar" not in font:
            problems.append("ScvbSans.woff2 lacks fvar")
        else:
            axes = {axis.axisTag: axis for axis in font["fvar"].axes}
            axis = axes.get("wght")
            if axis is None or (axis.minValue, axis.defaultValue, axis.maxValue) != (400, 400, 700):
                problems.append("ScvbSans.woff2 fvar wght is not 400/400/700")
    return problems

# ---- 四款上游家族本身就没有的字形 ------------------------------------------------
# 只放**重跑 fetch_fonts.py 也不可能补上**的字:实测 Space Grotesk 2.000 / Source Sans 3
# 3.052 / DM Mono 1.000 / Noto Sans SC 2.004 的上游 cmap 里都没有这两个码位。
# 它们现在靠宿主系统字体上屏(Windows/WebView2 = Segoe UI Symbol,画得出,但不是我们的字面),
# 真正的修法是把词条换成四款都有的字形(`✕`→`×` U+00D7,`⇕`→`↕` U+2195),属 UI 侧改动。
#
# 这张表会自己保鲜,不会烂成「加进去就永远绿」的白名单:下面两条反向断言都判红 ——
#   · 条目其实有字形了(换了字体/上游补了字)→ 必须删条目;
#   · 条目已不再被任何文案用到 → 必须删条目。
KNOWN_ABSENT_UPSTREAM = {
    "⇕": "纵向缩放读数(tab-wave.js 的「⇕ 34」);建议换 ↕ U+2195",
    # 出处一律 `grep -n "✕" web/output/index.html`，避免在此维护会漂移的逐条记账。
    "✕": "output/index.html 里各处关闭键;建议换 × U+00D7",
}


def format_problem(stream, fname):
    if stream.read(4) != b"wOF2":
        return "%s lacks wOF2 signature" % fname
    return None


def font_charset(path):
    """读 woff2 的 cmap,返回它真正有字形的码位集合。"""
    with TTFont(path, lazy=True) as f:
        return set(f.getBestCmap().keys())


def fmt(chars):
    """把缺字列表排成 `字(U+XXXX)` 串,评审能直接看出缺的是哪个字。"""
    return " ".join("%s(U+%04X)" % (c, ord(c)) for c in sorted(chars))


def run_self_test():
    """逐项改坏样例,验证格式、度量和单款覆盖断言都能判红。"""
    failures = []
    fonts_dir = os.path.join(ROOT, "web", "fonts")

    sans = "ScvbSans.woff2"
    with TTFont(os.path.join(fonts_dir, sans)) as font:
        raw = io.BytesIO()
        font.flavor = None
        font.save(raw)
        raw.seek(0)
        if format_problem(raw, sans) != "ScvbSans.woff2 lacks wOF2 signature":
            failures.append("raw TrueType was not rejected")

    def must_reject(label, fname, mutate, expected):
        font = TTFont(os.path.join(fonts_dir, fname))
        mutate(font)
        if fname + " " + expected not in font_invariant_problems(font, fname):
            failures.append(label + " did not report " + expected)

    for table, fields, expected in (
        ("hhea", ("ascent", "descent", "lineGap"), "hhea is not 1025/-275/0"),
        ("OS/2", ("sTypoAscender", "sTypoDescender", "sTypoLineGap"), "OS/2 typo metrics are not 1025/-275/0"),
        ("OS/2", ("usWinAscent", "usWinDescent"), "Win metrics do not cover the glyph bounding box"),
    ):
        for field in fields:
            must_reject(table + "." + field, sans, lambda font: setattr(font[table], field, 1), expected)
    must_reject("USE_TYPO_METRICS", sans,
                lambda font: setattr(font["OS/2"], "fsSelection", font["OS/2"].fsSelection & ~(1 << 7)),
                "does not set USE_TYPO_METRICS")
    must_reject("wght axis", sans, lambda font: setattr(font["fvar"].axes[0], "maxValue", 701),
                "fvar wght is not 400/400/700")

    def remove_codepoint(codepoint):
        def mutate(font):
            for table in font["cmap"].tables:
                if table.isUnicode():
                    table.cmap.pop(codepoint, None)
        return mutate

    must_reject("NBSP cmap", sans, remove_codepoint(0x00A0), "cmap lacks U+00A0")
    must_reject("NNBSP cmap", "ScvbMono.woff2", remove_codepoint(0x202F), "cmap lacks U+202F")
    must_reject("NNBSP alias", "ScvbMono.woff2",
                lambda font: font.getBestCmap().__setitem__(0x202F, "space"),
                "U+202F is not the U+00A0 alias")

    mvar_font = TTFont(os.path.join(fonts_dir, "ScvbSans.woff2"))
    if "MVAR" not in mvar_font or not mvar_font["MVAR"].table.ValueRecord:
        failures.append("MVAR fixture cannot be made")
    else:
        mvar_font["MVAR"].table.ValueRecord[0].ValueTag = "hasc"
        if "ScvbSans.woff2 MVAR retains vertical metrics ['hasc']" not in font_invariant_problems(mvar_font, sans):
            failures.append("MVAR vertical metric did not fail")

    # 用独立的最小字符集模拟缺字,避免分发物的真实缺字改变样例的预期报错。
    latin = {"A"}.union(*(rule["absent"] for rule in PER_FAMILY.values()))
    have = {
        name: {ord(c) for c in (latin | rule["extra"]) - rule["absent"]}
        for name, rule in PER_FAMILY.items()
    }
    broken = {name: set(chars) for name, chars in have.items()}
    broken["ScvbSans.woff2"].discard(ord("A"))
    if "ScvbSans.woff2 subset lacks A(U+0041)" not in check_family_coverage(latin, broken):
        failures.append("per-family missing glyph did not fail")
    stale = {name: set(chars) for name, chars in have.items()}
    stale["ScvbSans.woff2"].add(ord("⇕"))
    if "ScvbSans.woff2 absent table is stale (now covered): ⇕(U+21D5)" not in check_family_coverage(latin, stale):
        failures.append("per-family stale absent entry did not fail")
    unused = check_family_coverage(set(latin) - {"⇕"}, have)
    for fname in PER_FAMILY:
        if fname + " absent table is stale (not required): ⇕(U+21D5)" not in unused:
            failures.append(fname + " unused absent entry did not fail")
    return failures


def main():
    args = sys.argv[1:]
    verbose = "--verbose" in args
    self_test = "--self-test" in args
    for a in args:
        if a not in ("--verbose", "--self-test"):
            sys.exit("!! 无法识别的参数 %s\n用法: python scripts/check-font-coverage.py [--verbose] [--self-test]" % a)

    if self_test:
        failures = run_self_test()
        if failures:
            for problem in failures:
                print("[FAIL] 字体覆盖与度量自检失败: " + problem)
            return 1
        print("[PASS] 字体覆盖与度量自检通过")
        return 0

    fonts_dir = os.path.join(ROOT, "web", "fonts")
    missing_files = [f for f in ALL_FONTS if not os.path.isfile(os.path.join(fonts_dir, f))]
    if missing_files:
        sys.exit("!! web/fonts/ 缺文件: %s" % ", ".join(missing_files))

    format_problems = []
    for fname in ALL_FONTS:
        with open(os.path.join(fonts_dir, fname), "rb") as stream:
            problem = format_problem(stream, fname)
            if problem:
                format_problems.append(problem)
    if format_problems:
        for problem in format_problems:
            print("[FAIL] 字体格式错误: " + problem)
        return 1

    latin, cjk, _detail = ff.build_charsets()
    required = set(latin) | set(cjk)

    have = {}
    fonts = {}
    for f in ALL_FONTS:
        path = os.path.join(fonts_dir, f)
        have[f] = font_charset(path)
        if f in PER_FAMILY:
            fonts[f] = TTFont(path)

    family_problems = check_family_coverage(latin, have)
    for fname, font in fonts.items():
        family_problems.extend(font_invariant_problems(font, fname))

    union = set().union(*have.values())
    tofu = {c for c in required if ord(c) not in union}

    print("所需字符 %d(拉丁 %d + CJK %d);四款字体合计有字形 %d" % (len(required), len(latin), len(cjk), len(union)))
    for f in ALL_FONTS:
        print("   %-20s 字形 %5d" % (f, len(have[f])))

    # Noto 是三条栈共同的兜底,按请求应覆盖全部所需字符;它缺什么就是真缺什么
    noto_gap = {c for c in required if ord(c) not in have[CJK_FONT]}
    latin_only_gap = {c for c in set(latin) if all(ord(c) not in have[f] for f in LATIN_FONTS)}

    if latin_only_gap - tofu:
        print("[INFO] 拉丁三款无字形、由 Noto 逐字回退(设计内,见 web/fonts/README.md):%s"
              % fmt(latin_only_gap - tofu))
    if verbose:
        for f in ALL_FONTS:
            gap = {c for c in (set(latin) if f in LATIN_FONTS else required) if ord(c) not in have[f]}
            print("[明细] %s 亏空 %d:%s" % (f, len(gap), fmt(gap)))

    # ---- 白名单保鲜:两条反向断言,防它烂成「加进去就永远绿」 ----
    stale = []
    for c in sorted(KNOWN_ABSENT_UPSTREAM):
        if ord(c) in union:
            stale.append("%s(U+%04X)现在有字形了,请从 KNOWN_ABSENT_UPSTREAM 删除" % (c, ord(c)))
        elif c not in required:
            stale.append("%s(U+%04X)已无任何文案使用,请从 KNOWN_ABSENT_UPSTREAM 删除" % (c, ord(c)))
    if stale:
        print("[FAIL] 上游缺字白名单已过期:")
        for s in stale:
            print("       " + s)

    allowed = {c for c in tofu if c in KNOWN_ABSENT_UPSTREAM}
    if allowed:
        print("[INFO] 四款上游家族本身没有、由宿主系统字体上屏(白名单,重跑也补不上):")
        for c in sorted(allowed):
            print("       %s(U+%04X) — %s" % (c, ord(c), KNOWN_ABSENT_UPSTREAM[c]))

    tofu -= allowed
    if tofu:
        print("[FAIL] %d 个字符四款字体都没有字形,运行期必然上屏方块/回退系统字体:" % len(tofu))
        print("       %s" % fmt(tofu))
        print("       修复:python -I scripts/fetch_fonts.py（可用 --source-dir 离线）,再同步 web/fonts/README.md 的字符计数。")
    if family_problems:
        print("[FAIL] 字体属性或单款覆盖检查失败:")
        for problem in family_problems:
            print("       " + problem)
    if tofu or family_problems or stale:
        return 1
    if noto_gap - allowed:
        # 走不到这里(noto_gap ⊆ tofu ∪ allowed),留着防将来把 Noto 的请求集改窄而无人察觉
        print("[FAIL] Noto 兜底缺 %d 字:%s" % (len(noto_gap - allowed), fmt(noto_gap - allowed)))
        return 1
    print("[PASS] 所需 %d 个字符全部有字形(白名单 %d 个除外,见上)" % (len(required), len(allowed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
