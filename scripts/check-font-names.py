# SPDX-License-Identifier: GPL-3.0-or-later
# -*- coding: utf-8 -*-
"""Check distributed font names, upstream-name removal, and font-stack literals.

This is gate 3k.  Modified Source Sans 3 must not expose its Reserved Font
Name ``Source``.  DM Mono has no RFN, but its upstream family name must still
not leak from the renamed SCVB Mono distribution font.  Copyright, trademark,
and licence records are OFL attribution and are deliberately exempt.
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
    import brotli  # noqa: F401
except ImportError as exc:
    sys.exit("!! missing dependency (%s): pip install fonttools brotli" % exc)

import fetch_fonts as ff

RESERVED = {
    "SpaceGrotesk.woff2": None,
    "ScvbSans.woff2": "Source",
    "ScvbMono.woff2": None,
    "NotoSansSC.woff2": "Source",
}
UPSTREAM_FAMILY = {
    "ScvbSans.woff2": "Source Sans",
    "ScvbMono.woff2": "DM Mono",
}
EXPECTED_NAMES = {
    "ScvbSans.woff2": {1: "SCVB Sans", 4: "SCVB Sans Regular", 6: "ScvbSans-Regular", 16: "SCVB Sans", 17: "Regular"},
    "ScvbMono.woff2": {1: "SCVB Mono", 4: "SCVB Mono Medium", 6: "ScvbMono-Medium", 16: "SCVB Mono", 17: "Medium"},
}
ATTRIBUTION_IDS = (0, 7, 13, 14)
REQUIRED_IDS = (1, 4, 6)
TEXT_ASSET_EXTS = (".css", ".js", ".html")
TEXT_ASSET_SKIP_DIRS = (os.path.join("js", "juce"),)
GENERIC_FAMILIES = (
    "sans-serif", "serif", "monospace", "ui-monospace", "ui-sans-serif",
    "system-ui", "cursive", "fantasy",
)
_DECL_RE = re.compile(r"(?:font-family|fontFamily|--ff-[\w-]*|font)\s*[:=]\s*([^;{}]{0,400})", re.S)
_STRING_RE = re.compile(r"""(['\"`])((?:\\.|(?!\1)[^\n]){0,400})\1""")
_LOCAL_RE = re.compile(r"""local\(\s*(?:(['\"])(.{0,200}?)\1|([^)]{0,200}?))\s*\)""", re.S)


def squash(value):
    """Compare family strings without case or whitespace escape hatches."""
    return "".join(value.split()).casefold()


def _assert_configuration():
    produced = {name for name, _family in ff.LATIN_OUTPUTS} | {ff.CJK_OUTPUT}
    if set(RESERVED) != produced:
        sys.exit("!! RESERVED keys differ from fetch_fonts outputs")
    if set(UPSTREAM_FAMILY) != set(ff.RENAME):
        sys.exit("!! UPSTREAM_FAMILY keys differ from fetch_fonts rename outputs")
    if set(EXPECTED_NAMES) != set(ff.RENAME):
        sys.exit("!! EXPECTED_NAMES keys differ from fetch_fonts rename outputs")
    for fname, (family, ps_name, reserved) in ff.RENAME.items():
        if RESERVED[fname] != reserved:
            sys.exit("!! %s RESERVED differs from fetch_fonts.RENAME" % fname)
        names = EXPECTED_NAMES[fname]
        if (names[1], names[6]) != (family, ps_name):
            sys.exit("!! %s nameID 1/6 differ from fetch_fonts.RENAME" % fname)
    if ATTRIBUTION_IDS != ff.NAME_IDS_ATTRIBUTION:
        sys.exit("!! attribution name IDs differ from fetch_fonts")


_assert_configuration()


def scan_font(path, reserved):
    """Return non-attribution name records which retain a Reserved Font Name."""
    records = TTFont(path)["name"].names
    missing = [name_id for name_id in (1, 6) if not any(r.nameID == name_id for r in records)]
    if missing:
        raise ValueError("%s lacks name IDs %s" % (os.path.basename(path), missing))
    if reserved is None:
        return []
    needle = reserved.casefold()
    return [
        (r.nameID, r.platformID, r.platEncID, r.langID, r.toUnicode())
        for r in records
        if r.nameID not in ATTRIBUTION_IDS and needle in r.toUnicode().casefold()
    ]


def upstream_family_hits(path, family):
    needle = squash(family)
    return [
        (r.nameID, r.toUnicode())
        for r in TTFont(path)["name"].names
        if r.nameID not in ATTRIBUTION_IDS and needle in squash(r.toUnicode())
    ]


def expected_name_problems(path, fname):
    if fname not in EXPECTED_NAMES:
        return []
    records = TTFont(path)["name"].names
    problems = []
    names = EXPECTED_NAMES[fname]
    required = REQUIRED_IDS if names[17] == "Regular" else REQUIRED_IDS + (16, 17)
    for name_id, expected in names.items():
        values = [record.toUnicode() for record in records if record.nameID == name_id]
        if not values and name_id in required:
            problems.append("%s lacks required nameID %d" % (fname, name_id))
        elif any(value != expected for value in values):
            problems.append("%s nameID %d is not %r: %r" % (fname, name_id, expected, values))
    return problems


def font_contexts(text):
    out = [match.group(1) for match in _DECL_RE.finditer(text)]
    out.extend(
        match.group(2) for match in _STRING_RE.finditer(text)
        if any(generic in match.group(2) for generic in GENERIC_FAMILIES)
    )
    out.extend(match.group(2) or match.group(3) or "" for match in _LOCAL_RE.finditer(text))
    return out


def check_text_assets(root, verbose=True):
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
                problems.append("%s is not UTF-8 (%s)" % (rel, exc))
                continue
            scanned += 1
            for context in font_contexts(text):
                normalized = squash(context)
                for needle in needles:
                    if needle in normalized:
                        problems.append("%s font context retains %r: %r" % (rel, needle, " ".join(context.split())))
    if not scanned:
        problems.append("%s contains no css/js/html text assets" % root)
    elif verbose and not problems:
        print("OK   text font stacks (%d assets)" % scanned)
    return problems


def check_dir(font_dir, verbose=True):
    problems = []
    present = {os.path.basename(path) for path in glob.glob(os.path.join(font_dir, "*.woff2"))}
    for extra in sorted(present - set(RESERVED)):
        problems.append("%s has no RFN registration" % extra)
    for fname in sorted(RESERVED):
        path = os.path.join(font_dir, fname)
        if fname not in present:
            problems.append("%s is missing from %s" % (fname, font_dir))
            continue
        try:
            rfn_hits = scan_font(path, RESERVED[fname])
        except ValueError as exc:
            problems.append(str(exc))
            continue
        for name_id, platform, encoding, language, value in rfn_hits:
            problems.append("%s nameID %d (%d/%d/%d) retains RFN %r" % (fname, name_id, platform, encoding, language, value))
        if fname in UPSTREAM_FAMILY:
            for name_id, value in upstream_family_hits(path, UPSTREAM_FAMILY[fname]):
                problems.append("%s nameID %d retains upstream family %r" % (fname, name_id, value))
        problems.extend(expected_name_problems(path, fname))
        if verbose and not any(problem.startswith(fname) for problem in problems):
            print("OK   %-20s names and upstream-family removal" % fname)
    return problems


def self_test():
    """Make every scanner route reject a deliberately bad in-memory fixture."""
    fonts = os.path.join(HERE, "..", "web", "fonts")
    sans = os.path.join(fonts, "ScvbSans.woff2")
    mono = os.path.join(fonts, "ScvbMono.woff2")
    if not os.path.isfile(sans) or not os.path.isfile(mono):
        sys.exit("!! self-test sample fonts are missing")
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

        for name_id, value in ((1, "Source Sans 3"), (5, "Source Sans 3"), (9, "Source Sans 3"), (10, "Source Sans 3"), (25, "SourceSans3Upright"), (308, "SourceSans3VF-Semibold")):
            if not scan_font(sample(sans, name_id, value), "Source"):
                failures.append("Source bad nameID %d was not rejected" % name_id)
        if not scan_font(sample(sans, 1, "SOURCE sans 3"), "Source"):
            failures.append("Source case-fold sample was not rejected")
        if scan_font(sample(sans, 0, "Copyright, with Reserved Font Name 'Source'"), "Source"):
            failures.append("Source copyright attribution was rejected")
        if scan_font(sample(sans, 7, "Source is a trademark of Adobe"), "Source"):
            failures.append("Source trademark attribution was rejected")
        for name_id, value in ((6, "DMMono-Medium"), (3, "1.000;CF;DMMono-Medium"), (16, "DM Mono")):
            if not upstream_family_hits(sample(mono, name_id, value), "DM Mono"):
                failures.append("DM Mono bad nameID %d was not rejected" % name_id)
        if not expected_name_problems(sample(mono, 17, "Regular"), "ScvbMono.woff2"):
            failures.append("SCVB Mono nameID 17 mismatch was not rejected")
        for name_id in (16, 17):
            problems = expected_name_problems(sample(mono, name_id, None), "ScvbMono.woff2")
            if "ScvbMono.woff2 lacks required nameID %d" % name_id not in problems:
                failures.append("SCVB Mono missing nameID %d was not rejected" % name_id)
        if upstream_family_hits(sample(mono, 0, "Copyright DM Mono"), "DM Mono"):
            failures.append("DM Mono copyright attribution was rejected")

        fixture_fonts = os.path.join(tmp, "fonts")
        os.mkdir(fixture_fonts)
        for name in RESERVED:
            shutil.copyfile(os.path.join(fonts, name), os.path.join(fixture_fonts, name))
        shutil.copyfile(mono, os.path.join(fixture_fonts, "Unregistered.woff2"))
        if not any("Unregistered.woff2" in problem for problem in check_dir(fixture_fonts, verbose=False)):
            failures.append("unregistered font was not rejected")

        assets = os.path.join(tmp, "assets")
        os.makedirs(os.path.join(assets, "js", "juce"))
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
                failures.append("%s was not rejected" % name)
        if any("vendored" in hit for hit in hits):
            failures.append("vendored asset was incorrectly scanned")
        with open(os.path.join(assets, "ok.js"), "w", encoding="utf-8") as handle:
            handle.write('const sourceKind = cfg.source_channels;')
        if any("ok.js" in hit for hit in check_text_assets(assets, verbose=False)):
            failures.append("ordinary source identifier was incorrectly rejected")
        broken = os.path.join(tmp, "broken")
        os.mkdir(broken)
        with open(os.path.join(broken, "broken.css"), "wb") as handle:
            handle.write(b'a { font-family: "Sou\xffrce Sans 3"; }')
        if not any("broken.css" in hit and "UTF-8" in hit for hit in check_text_assets(broken, verbose=False)):
            failures.append("invalid UTF-8 was not rejected")
    if failures:
        for failure in failures:
            print("!! " + failure)
        sys.exit("font-name gate self-test failed (%d cases)" % len(failures))
    print("-> font-name gate self-test passed")


def main():
    args = sys.argv[1:]
    unknown = [arg for arg in args if arg.startswith("-") and arg != "--self-test"]
    if unknown:
        sys.exit("!! unrecognized arguments: %s" % unknown)
    roots = [arg for arg in args if arg != "--self-test"]
    if len(roots) > 1:
        sys.exit("!! at most one root directory is accepted")
    if "--self-test" in args:
        self_test()
        if not roots:
            return
    web_root = os.path.abspath(roots[0] if roots else os.path.join(HERE, "..", "web"))
    font_dir = web_root if roots else os.path.join(web_root, "fonts")
    problems = check_dir(font_dir) + check_text_assets(web_root)
    if problems:
        for problem in problems:
            print("!! " + problem)
        sys.exit("font-name gate failed (%d problems)" % len(problems))
    print("-> %s: font names and stacks passed" % web_root)


if __name__ == "__main__":
    main()
