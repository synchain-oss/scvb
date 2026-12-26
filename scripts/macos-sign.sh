#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# scripts/macos-sign.sh —— macOS 插件 bundle 的签名与封条检查,候选构建与发版共用这一份(issue #457)。
#
# 为什么需要:构建出来的六个 bundle 封条都不成立,`codesign --verify` 全部报错,原因分两种(JUCE 8.0.8):
#   · VST3:JUCE 链接后先给整个 bundle 做 ad-hoc 签名,再由 juce_vst3_helper 写入 Contents/Resources/moduleinfo.json,
#     封条当场失效;
#   · AU:JUCE 不签,只有链接器给可执行文件盖的 ad-hoc 签名(linker-signed),没有 Contents/_CodeSignature。
# 所以全部文件就位之后要对**整个 bundle** 再签一次。
#
# 签一次、处处只验:build-macos.yml 在构建树里签(auval / pluginval 验的就是签过的那一份),之后的打包
# (artifact zip 与 scripts/package-macos.sh)只验不签 —— 打包前验一次,从做好的 zip 解压出来再验一次。
#
# 默认 ad-hoc(身份是 `-`),不需要任何证书。以后换正式证书:设环境变量 SCVB_CODESIGN_IDENTITY 为钥匙串里的身份名,
# 届时自动加上公证要求的 hardened runtime 与安全时间戳(这条路径还没有实跑过)。ad-hoc 签名不代表开发者身份,
# Gatekeeper 照样拦带隔离属性的文件,用户仍要执行 xattr。
#
# 签名不用 --deep:它会给嵌套代码套上同样的选项,Apple 不建议用来签名。现在每个 bundle 只有一个 Mach-O,没有嵌套代码;
# 哪天有了,sign 当场红,要先在这里写明由内到外的签名顺序。验证用 --deep 是对的(连嵌套代码一起查)。
# 只用 macOS 自带的 bash 3.2 与系统工具。
#
# 用法:
#   bash scripts/macos-sign.sh sign   <bundle>...     签名,然后逐个验证
#   bash scripts/macos-sign.sh verify <bundle>...     只验证;任何一个没封好就退出码 1
#   bash scripts/macos-sign.sh self-test <bundle>...  拿已签 bundle 的副本故意弄坏,确认 verify 每次都红

set -euo pipefail

IDENTITY="${SCVB_CODESIGN_IDENTITY:--}"
# 与 package-macos.sh 同一个换桩变量,只给本机脚本自测用。
PLISTBUDDY="${SCVB_PLISTBUDDY:-/usr/libexec/PlistBuddy}"

die() {
    echo "macos-sign: $*" >&2
    exit 1
}

main_exe() {
    local n
    n="$("$PLISTBUDDY" -c 'Print :CFBundleExecutable' "$1/Contents/Info.plist")" || return 1
    printf '%s/Contents/MacOS/%s' "$1" "$n"
}

sign_one() {
    local b="${1%/}" exe f
    [ -f "$b/Contents/Info.plist" ] || die "'$b' is not a bundle (no Contents/Info.plist)"
    exe="$(main_exe "$b")" || die "cannot read CFBundleExecutable of '$b'"
    while IFS= read -r -d '' f; do
        [ "$f" = "$exe" ] && continue
        case "$(file -b "$f")" in
            *Mach-O*) die "'$f' is nested code: sign it before the bundle (add the inside-out order here)" ;;
        esac
    done < <(find "$b" -type f -print0)

    # 签名之前的状态留在日志里(只记录,不判)。
    echo "before signing: $(codesign --verify --deep --strict "$b" 2>&1 || true)"
    set -- --force --sign "$IDENTITY"
    if [ "$IDENTITY" != "-" ]; then set -- "$@" --options runtime --timestamp; fi
    codesign "$@" "$b" || die "codesign failed on '$b'"
}

# 除了 codesign 自己的验证,再核:封条文件在、签名绑定了资源、不是链接器那种签名、标识等于 bundle id。逐架构都核
# (现在只有 arm64;将来出 Universal,每个 slice 都要签好)。
verify_one() {
    local b="${1%/}" exe id archs a info rc=0
    if ! codesign --verify --deep --strict --all-architectures --verbose=2 "$b"; then
        echo "macos-sign: FAIL '$b': codesign --verify rejected it" >&2
        return 1
    fi
    if [ ! -f "$b/Contents/_CodeSignature/CodeResources" ]; then
        echo "macos-sign: FAIL '$b': no Contents/_CodeSignature/CodeResources" >&2
        return 1
    fi
    if ! exe="$(main_exe "$b")" || ! archs="$(lipo -archs "$exe")" || [ -z "$archs" ] ||
        ! id="$("$PLISTBUDDY" -c 'Print :CFBundleIdentifier' "$b/Contents/Info.plist")"; then
        echo "macos-sign: FAIL '$b': cannot read its executable, architectures or bundle id" >&2
        return 1
    fi
    for a in $archs; do
        if ! info="$(codesign --display --verbose=4 --architecture "$a" "$b" 2>&1)"; then
            echo "macos-sign: FAIL '$b' ($a): $info" >&2
            rc=1
            continue
        fi
        case "$info" in *linker-signed*) echo "macos-sign: FAIL '$b' ($a): only the linker's signature" >&2; rc=1 ;; esac
        case "$info" in *"Sealed Resources version="*) ;; *) echo "macos-sign: FAIL '$b' ($a): resources are not sealed" >&2; rc=1 ;; esac
        if ! grep -Fqx -- "Identifier=$id" <<< "$info"; then
            echo "macos-sign: FAIL '$b' ($a): signature identifier is not the bundle id '$id'" >&2
            rc=1
        fi
    done
    [ "$rc" = "0" ] || return 1
    echo "sealed: $(basename "$b") ($archs, $id)"
}

verify_all() {
    local b bad=0 n=0
    for b in "$@"; do
        verify_one "$b" || bad=$((bad + 1))
        n=$((n + 1))
    done
    [ "$bad" = "0" ] || die "$bad of $n bundle(s) are not sealed correctly"
    echo "macos-sign: $n bundle(s) sealed correctly"
}

self_test() {
    local work b c how rc out
    work="$(mktemp -d "${TMPDIR:-/tmp}/scvb-macos-sign.XXXXXX")"
    # shellcheck disable=SC2064
    trap "rm -rf '$work'" EXIT
    for b in "$@"; do
        for how in extra-resource no-seal edited-plist no-signature wrong-identifier; do
            c="$work/$how/$(basename "$b")"
            rm -rf "$c"
            mkdir -p "$work/$how"
            ditto "$b" "$c"
            # 副本弄坏之前必须是绿的,否则后面的红说明不了什么。
            bash "$0" verify "$c" >/dev/null 2>&1 || die "self-test: the untouched copy of '$b' does not verify"
            case "$how" in
                extra-resource) mkdir -p "$c/Contents/Resources"; echo '{}' > "$c/Contents/Resources/added-after-signing.json" ;;
                no-seal)        rm -rf "$c/Contents/_CodeSignature" ;;
                edited-plist)   echo >> "$c/Contents/Info.plist" ;;
                no-signature)   codesign --remove-signature "$c" ;;
                # codesign 自己认这一份,只有 verify 的附加判据拦得住。
                wrong-identifier) codesign --force --sign - --identifier not.the.bundle.id "$c" ;;
            esac
            echo "--- self-test: $(basename "$b"), $how"
            rc=0
            out="$(bash "$0" verify "$c" 2>&1)" || rc=$?
            printf '%s\n' "$out"
            [ "$rc" = "1" ] || die "self-test: verify exited $rc on a bundle broken by '$how', expected 1"
            if [ "$how" = "wrong-identifier" ]; then
                case "$out" in
                    *"signature identifier is not the bundle id"*) ;;
                    *) die "self-test: '$how' went red, but not on the identifier check" ;;
                esac
            fi
            echo "--- red as expected"
        done
    done
    echo "macos-sign: self-test OK"
}

[ $# -ge 2 ] || die "usage: macos-sign.sh sign|verify|self-test <bundle>..."
mode="$1"
shift
case "$mode" in
    sign)
        for bundle in "$@"; do sign_one "$bundle"; done
        verify_all "$@"
        ;;
    verify) verify_all "$@" ;;
    self-test) self_test "$@" ;;
    *) die "unknown mode '$mode'" ;;
esac
