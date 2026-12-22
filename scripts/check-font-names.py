# SPDX-License-Identifier: GPL-3.0-or-later
# -*- coding: utf-8 -*-
"""字体保留名门禁(gates 3k),核验随插件分发的 woff2 呈现名和网页字体栈。

子集化属于修改。按 OFL-1.1 §3,修改版不能沿用上游保留字体名(RFN)。
Source Sans 3 的 RFN 是单词 "Source"。DM Mono 没有 RFN,但改名为 SCVB Mono
后也要清除上游族名。已退役的 IBM Plex 仍在网页字体栈的禁止名单里。

文件名和 CSS 里的 family 改过,系统字体册、DevTools 或 PDF 导出仍可能从字体
内部读到旧名。woff2 经 brotli 压缩,直接 grep 二进制无法证明旧名已清除。
生成时 fetch_fonts.rename_font() 会复核,这里还要独立解出已分发字体的 name 表,
逐平台、逐语言检查,这样不重新生成字体的提交也有检查。

nameID 0(版权)、7(商标)、13(许可声明)、14(许可网址)是随字体保留的署名信息。
版权行可能明列 RFN,Noto Sans SC 的商标声明也写着 "Source is a trademark of Adobe"。
把这些记录当作呈现名会误报,还会诱使人删掉 OFL-1.1 §2 要求随附的声明。
其余记录一律检查,包括版本串、设计者、描述和可变字体实例名。

只改 CSS 的 @font-face 或 JS 的备用字体栈就能重新引入上游名,此时字体文件毫无变化。
因此还要扫进包的 CSS、JS、HTML。判据限于字体名上下文,因为 "Source" 是常用词,
整文件 grep 会误伤 source_channels 和 renderSource() 等普通标识符。
非 UTF-8 文件必须判红,替换或忽略坏字节可能恰好破坏要查的名字,造成漏报。

依赖为 fontTools 和 brotli。用法如下
    python -I scripts/check-font-names.py              # 扫 web/fonts 的字体和 web 的文本资源
    python -I scripts/check-font-names.py --self-test  # 只验证坏样例被拦截、合法样例不误报
    python -I scripts/check-font-names.py <目录>       # 同一目录须有字体和文本资源
"""
import glob
import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

for _stream in (sys.stdout, sys.stderr):
    if hasattr(_stream, "reconfigure"):
        _stream.reconfigure(encoding="utf-8", errors="replace")

try:
    from fontTools.ttLib import TTFont
    import brotli  # noqa: F401  在打开 woff2 前就报告缺依赖,避免跳过检查
except ImportError as exc:
    sys.exit("!! 缺少依赖 %s,请运行 pip install fonttools brotli" % exc.name)

import fetch_fonts as ff

# 按 THIRD-PARTY-NOTICES.md 逐款核验 RFN。None 表示上游未声明保留名,仍须登记文件。
RESERVED = {
    "SpaceGrotesk.woff2": None,
    "ScvbSans.woff2": "Source",
    "ScvbMono.woff2": None,
    "NotoSansSC.woff2": "Source",  # 分发名本来就不含此词,仍须防止回退
}
# 上游族名与 RFN 分开登记,才能同时查出无 RFN 的 DM Mono 和连写的 DMMono。
UPSTREAM_FAMILY = {
    "ScvbSans.woff2": "Source Sans",
    "ScvbMono.woff2": "DM Mono",
}
EXPECTED_NAMES = {
    "ScvbSans.woff2": {1: "SCVB Sans", 4: "SCVB Sans Regular", 6: "ScvbSans-Regular", 16: "SCVB Sans", 17: "Regular"},
    "ScvbMono.woff2": {1: "SCVB Mono", 4: "SCVB Mono Medium", 6: "ScvbMono-Medium", 16: "SCVB Mono", 17: "Medium"},
}
ATTRIBUTION_IDS = (0, 7, 13, 14)  # 只豁免模块头注所列的署名记录
REQUIRED_IDS = (1, 4, 6)
# 对齐 cmake/ScvbWebAssets.cmake 的进包类型。原样引入的 JUCE 前端库不维护本项目的字体栈。
TEXT_ASSET_EXTS = (".css", ".js", ".html")
TEXT_ASSET_SKIP_DIRS = (os.path.join("js", "juce"),)
# JS 的备用字体栈可能没有声明前缀,靠通用族关键字识别这类字符串。
GENERIC_FAMILIES = (
    "sans-serif", "serif", "monospace", "ui-monospace", "ui-sans-serif",
    "system-ui", "cursive", "fantasy",
)
# 声明值可跨行。冒号覆盖 CSS 和对象属性,等号覆盖 DOM 的 fontFamily 和画布的 font 赋值。
_DECL_RE = re.compile(r"(?:font-family|fontFamily|--ff-[\w-]*|font)\s*[:=]\s*([^;{}]{0,400})", re.S)
# 包含反引号模板串,跳过转义引号,避免把字体栈从中间截断。
_STRING_RE = re.compile(r"""(['\"`])((?:\\.|(?!\1)[^\n]){0,400})\1""")
# src 的 local() 也能直接指定上游字体,既无字体声明前缀,也不必带通用族关键字。
_LOCAL_RE = re.compile(r"""local\(\s*(?:(['\"])(.{0,200}?)\1|([^)]{0,200}?))\s*\)""", re.S)


def squash(value):
    """忽略大小写和空白,使家族名与 PostScript 名中的连写形式都能命中。"""
    return "".join(value.split()).casefold()


def _assert_configuration():
    """导入时逐款核对独立登记的判据,避免生成侧和门禁侧各自改名却都报通过。"""
    # 键集也要比对,这样新增的字体即使尚未生成,漏登记也会立即报错。
    produced = {name for name, _family in ff.LATIN_OUTPUTS} | {ff.CJK_OUTPUT}
    if set(RESERVED) != produced:
        sys.exit("!! RESERVED 与生成清单不一致,缺登记 %s,多登记 %s"
                 % (sorted(produced - set(RESERVED)), sorted(set(RESERVED) - produced)))
    if set(UPSTREAM_FAMILY) != set(ff.RENAME):
        sys.exit("!! UPSTREAM_FAMILY 与 fetch_fonts.RENAME 的文件清单不一致")
    if set(EXPECTED_NAMES) != set(ff.RENAME):
        sys.exit("!! EXPECTED_NAMES 与 fetch_fonts.RENAME 的文件清单不一致")
    for fname, (family, ps_name, reserved, subfamily, upstream, instance_family) in ff.RENAME.items():
        if RESERVED[fname] != reserved:
            sys.exit("!! %s 的保留名不一致,RESERVED 为 %r,fetch_fonts.RENAME 为 %r"
                     % (fname, RESERVED[fname], reserved))
        if UPSTREAM_FAMILY[fname] != upstream:
            sys.exit("!! %s 的上游族名不一致,UPSTREAM_FAMILY 为 %r,fetch_fonts.RENAME 为 %r"
                     % (fname, UPSTREAM_FAMILY[fname], upstream))
        if instance_family and instance_family != dict(ff.LATIN_OUTPUTS)[fname]:
            sys.exit("!! %s 的实例族名与 fetch_fonts.LATIN_OUTPUTS 不一致" % fname)
        names = EXPECTED_NAMES[fname]
        if (names[1], names[4], names[6], names[16], names[17]) != (
            family, family + " " + subfamily, ps_name, family, subfamily
        ):
            sys.exit("!! %s 的 nameID 1/4/6/16/17 与 fetch_fonts.RENAME 不一致" % fname)
    if ATTRIBUTION_IDS != ff.NAME_IDS_ATTRIBUTION:
        sys.exit("!! 署名记录 ATTRIBUTION_IDS 与 fetch_fonts.NAME_IDS_ATTRIBUTION 不一致")


_assert_configuration()


def scan_font(path, reserved):
    """返回含 RFN 的非署名记录。双侧忽略大小写并查子串,以免漏掉连写或带后缀的名字。"""
    records = TTFont(path)["name"].names
    # 即使上游无 RFN,缺家族名或 PostScript 名也不能算检查通过。
    missing = [name_id for name_id in (1, 6) if not any(r.nameID == name_id for r in records)]
    if missing:
        raise ValueError("%s 的 name 表缺少 nameID %s,无从核验" % (os.path.basename(path), missing))
    if reserved is None:
        return []
    needle = reserved.casefold()
    return [
        (r.nameID, r.platformID, r.platEncID, r.langID, r.toUnicode())
        for r in records
        if r.nameID not in ATTRIBUTION_IDS and needle in r.toUnicode().casefold()
    ]


def upstream_family_hits(path, family):
    """单独检查上游族名,覆盖没有 RFN 的家族。"""
    needle = squash(family)
    return [
        (r.nameID, r.toUnicode())
        for r in TTFont(path)["name"].names
        if r.nameID not in ATTRIBUTION_IDS and needle in squash(r.toUnicode())
    ]


def expected_name_problems(path, fname):
    """逐条核对分发名。非 Regular 子族还必须明确给出排版家族与子族名。"""
    if fname not in EXPECTED_NAMES:
        return []
    records = TTFont(path)["name"].names
    problems = []
    names = EXPECTED_NAMES[fname]
    required = REQUIRED_IDS if names[17] == "Regular" else REQUIRED_IDS + (16, 17)
    for name_id, expected in names.items():
        values = [record.toUnicode() for record in records if record.nameID == name_id]
        if not values and name_id in required:
            problems.append("%s 缺少必需的 nameID %d" % (fname, name_id))
        elif any(value != expected for value in values):
            problems.append("%s 的 nameID %d 应为 %r,实际为 %r" % (fname, name_id, expected, values))
    return problems


def font_contexts(text):
    """提取字体声明、含通用族的字符串和 local() 实参,避开普通标识符。"""
    out = [match.group(1) for match in _DECL_RE.finditer(text)]
    out.extend(
        match.group(2) for match in _STRING_RE.finditer(text)
        if any(generic in match.group(2) for generic in GENERIC_FAMILIES)
    )
    out.extend(match.group(2) or match.group(3) or "" for match in _LOCAL_RE.finditer(text))
    return out


def check_text_assets(root, verbose=True):
    # 字体栈无法可靠对应到某个 woff2,故按全部保留名、上游族名及已退役的 Plex 检查。
    forbidden = set(RESERVED.values()) | set(UPSTREAM_FAMILY.values()) | {"Plex"}
    needles = sorted({squash(value) for value in forbidden if value})
    problems = []
    scanned = 0
    for dirpath, dirnames, filenames in os.walk(root):
        rel_dir = os.path.relpath(dirpath, root)
        if any(rel_dir == skip or rel_dir.startswith(skip + os.sep) for skip in TEXT_ASSET_SKIP_DIRS):
            dirnames[:] = []
            continue
        for fname in sorted(filenames):
            if not fname.endswith(TEXT_ASSET_EXTS):
                continue
            path = os.path.join(dirpath, fname)
            rel = os.path.relpath(path, root)
            try:
                with open(path, encoding="utf-8") as handle:
                    text = handle.read()
            except UnicodeDecodeError as exc:
                problems.append("%s 不是有效的 UTF-8,无法核验字体名(字节偏移 %d)" % (rel, exc.start))
                continue
            scanned += 1
            for context in font_contexts(text):
                normalized = squash(context)
                for needle in needles:
                    if needle in normalized:
                        problems.append("%s 的字体名上下文仍含禁用名称 %r,原文为 %r"
                                        % (rel, needle, " ".join(context.split())))
    # 目录写错或扩展名与进包清单脱节时,不能让零份资源通过检查。
    if not scanned:
        problems.append("%s 下没有可核验的 CSS、JS 或 HTML 文本资源" % root)
    elif verbose and not problems:
        print("[PASS] %d 份文本资源的字体栈检查通过" % scanned)
    return problems


def check_dir(font_dir, verbose=True):
    """双向核对分发目录与登记表,防止漏发字体或新增字体绕过核验。"""
    problems = []
    present = {os.path.basename(path) for path in glob.glob(os.path.join(font_dir, "*.woff2"))}
    for extra in sorted(present - set(RESERVED)):
        problems.append("%s 未登记保留名,请核对 RESERVED 和 THIRD-PARTY-NOTICES.md" % extra)
    for fname in sorted(RESERVED):
        path = os.path.join(font_dir, fname)
        if fname not in present:
            problems.append("%s 已登记,但在 %s 中找不到" % (fname, font_dir))
            continue
        try:
            rfn_hits = scan_font(path, RESERVED[fname])
        except ValueError as exc:
            problems.append(str(exc))
            continue
        for name_id, platform, encoding, language, value in rfn_hits:
            problems.append("%s 的 nameID %d(平台 %d/编码 %d/语言 %d)仍含保留名 %r,原文为 %r"
                            % (fname, name_id, platform, encoding, language, RESERVED[fname], value))
        if fname in UPSTREAM_FAMILY:
            for name_id, value in upstream_family_hits(path, UPSTREAM_FAMILY[fname]):
                problems.append("%s 的 nameID %d 仍含上游族名,原文为 %r" % (fname, name_id, value))
        problems.extend(expected_name_problems(path, fname))
        if verbose and not any(problem.startswith(fname) for problem in problems):
            print("[PASS] %-20s 字体名称检查通过" % fname)
    return problems


def self_test():
    """验证每条扫描路径都能拦住坏样例,同时不误伤署名、普通标识符和外部库。

    只跑正式检查无法发现断言失效。例如把子串匹配误改成全等,干净的字体仍能通过。
    每次从仓内字体复制一份临时样本,只改一条记录或删一个 nameID,再检查对应的报错。
    """
    fonts = os.path.join(HERE, "..", "web", "fonts")
    sans = os.path.join(fonts, "ScvbSans.woff2")
    mono = os.path.join(fonts, "ScvbMono.woff2")
    if not os.path.isfile(sans) or not os.path.isfile(mono):
        sys.exit("!! 自检缺少样本字体,请检查 %s 和 %s" % (sans, mono))
    failures = []
    with tempfile.TemporaryDirectory() as tmp:
        def sample(source, name_id, value):
            path = os.path.join(tmp, "fixture.woff2")
            shutil.copyfile(source, path)
            font = TTFont(path)
            if value is None:
                font["name"].removeNames(nameID=name_id)
            else:
                font["name"].setName(value, name_id, 3, 1, 1033)
            font.recalcTimestamp = False
            font.save(path)
            return path

        # 除家族名外,逐项验证版本、设计者、描述、可变字体前缀和实例名没有被误列为署名。
        for name_id, value in ((1, "Source Sans 3"), (5, "Source Sans 3"), (9, "Source Sans 3"), (10, "Source Sans 3"), (25, "SourceSans3Upright"), (308, "SourceSans3VF-Semibold")):
            if not scan_font(sample(sans, name_id, value), "Source"):
                failures.append("漏报 nameID %d 中的保留名 Source" % name_id)
        if not scan_font(sample(sans, 1, "SOURCE sans 3"), "Source"):
            failures.append("漏报保留名 Source 的大小写变体")
        if scan_font(sample(sans, 0, "Copyright, with Reserved Font Name 'Source'"), "Source"):
            failures.append("误报版权声明中的 Source")
        if scan_font(sample(sans, 7, "Source is a trademark of Adobe"), "Source"):
            failures.append("误报商标声明中的 Source")
        for name_id, value in ((6, "DMMono-Medium"), (3, "1.000;CF;DMMono-Medium"), (16, "DM Mono")):
            if not upstream_family_hits(sample(mono, name_id, value), "DM Mono"):
                failures.append("漏报 nameID %d 中的上游族名 DM Mono" % name_id)
        if not expected_name_problems(sample(mono, 17, "Regular"), "ScvbMono.woff2"):
            failures.append("漏报 SCVB Mono 的 nameID 17 子族名错误")
        for name_id in (16, 17):
            problems = expected_name_problems(sample(mono, name_id, None), "ScvbMono.woff2")
            if "ScvbMono.woff2 缺少必需的 nameID %d" % name_id not in problems:
                failures.append("漏报 SCVB Mono 缺少 nameID %d" % name_id)
        if upstream_family_hits(sample(mono, 0, "Copyright DM Mono"), "DM Mono"):
            failures.append("误报版权声明中的 DM Mono")

        fixture_fonts = os.path.join(tmp, "fonts")
        os.mkdir(fixture_fonts)
        for name in RESERVED:
            shutil.copyfile(os.path.join(fonts, name), os.path.join(fixture_fonts, name))
        shutil.copyfile(mono, os.path.join(fixture_fonts, "Unregistered.woff2"))
        if not any("Unregistered.woff2" in problem for problem in check_dir(fixture_fonts, verbose=False)):
            failures.append("漏报未登记的字体")

        assets = os.path.join(tmp, "assets")
        os.makedirs(os.path.join(assets, "js", "juce"))
        # 每种写法一个文件,逐文件断言。若只数命中总数,同一行被声明和字符串重复命中,
        # 就可能掩盖另一条扫描路径失效。针对特定语法的样例要让它只有一条路能被认出。
        # 例如模板串和转义引号样例没有声明名,驼峰属性和简写没有通用族,local() 两者都没有。
        samples = {
            "mono.css": '@font-face { font-family: "DM Mono"; }',
            "mono.js": 'const stack = "DMMono, monospace";',
            "retired.css": ':root { --ff-mono: "IBM Plex Mono", monospace; }',
            "retired_sans.css": ':root { --ff-sans: "IBM Plex Sans", sans-serif; }',
            "bad.css": '@font-face { font-family: "Source Sans 3"; }',
            "bad.js": "const F = { mono: '\"Source Sans 3\", ui-monospace, monospace' };",
            "bad_tpl.js": 'const F = { mono: `"Source Sans 3", ui-monospace, monospace` };',
            "bad_camel.js": 'el.style.fontFamily = "Source Sans 3";',
            "bad_escape.js": 'const s = "\\\"Source Sans 3\\\", ui-monospace, monospace";',
            "bad_shorthand.css": '.x { font: 600 12px "Source Sans 3"; }',
            "bad_local.css": '@font-face { src: local("Source Sans 3"); }',
        }
        for name, content in samples.items():
            with open(os.path.join(assets, name), "w", encoding="utf-8") as handle:
                handle.write(content)
        with open(os.path.join(assets, "js", "juce", "vendored.css"), "w", encoding="utf-8") as handle:
            handle.write('a { font-family: "Source Sans 3", sans-serif; }')
        hits = check_text_assets(assets, verbose=False)
        for name in samples:
            if not any(name in hit for hit in hits):
                failures.append("漏报 %s 中的禁用字体名" % name)
        if any("vendored" in hit for hit in hits):
            failures.append("误扫原样引入的 js/juce 资源")
        with open(os.path.join(assets, "ok.js"), "w", encoding="utf-8") as handle:
            handle.write('const sourceKind = cfg.source_channels;')
        if any("ok.js" in hit for hit in check_text_assets(assets, verbose=False)):
            failures.append("误报普通标识符中的 source")
        # 坏字节放在 Source 词中,验证解码失败本身就会判红。
        broken = os.path.join(tmp, "broken")
        os.mkdir(broken)
        with open(os.path.join(broken, "broken.css"), "wb") as handle:
            handle.write(b'a { font-family: "Sou\xffrce Sans 3"; }')
        if not any("broken.css" in hit and "UTF-8" in hit for hit in check_text_assets(broken, verbose=False)):
            failures.append("漏报非 UTF-8 文本资源")
    if failures:
        for failure in failures:
            print("!! " + failure)
        sys.exit("[FAIL] 字体保留名门禁自检失败(%d 项)" % len(failures))
    print("[PASS] 字体保留名门禁自检通过")


def main():
    args = sys.argv[1:]
    usage = "用法: python -I scripts/check-font-names.py [--self-test] [目录]"
    # 先拒绝拼错的开关,避免把它当作目录后误报字体缺失。
    unknown = [arg for arg in args if arg.startswith("-") and arg != "--self-test"]
    if unknown:
        sys.exit("!! 无法识别的参数 %s\n%s" % (unknown, usage))
    roots = [arg for arg in args if arg != "--self-test"]
    if len(roots) > 1:
        sys.exit("!! 最多接受一个目录参数\n%s" % usage)
    if "--self-test" in args:
        self_test()
        if not roots:
            return
    # 指定目录时仍要同时检查字体和文本,任何一侧没有检查对象都会判红。
    web_root = os.path.abspath(roots[0] if roots else os.path.join(HERE, "..", "web"))
    font_dir = web_root if roots else os.path.join(web_root, "fonts")
    problems = check_dir(font_dir) + check_text_assets(web_root)
    if problems:
        for problem in problems:
            print("!! " + problem)
        sys.exit("[FAIL] 字体保留名门禁发现 %d 项问题,改名和重新生成方法见 web/fonts/README.md" % len(problems))
    print("[PASS] %s 的字体名称与字体栈检查全部通过" % web_root)


if __name__ == "__main__":
    main()
