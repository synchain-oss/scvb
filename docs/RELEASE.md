# RELEASE —— SCVB 发布流程与发布说明模板

> 状态:演进中
> 最后更新:2026-12-25
> 真源:12 §4.1–§4.5(版本号 / tag / CHANGELOG / release note / 分发渠道)

本文件是**维护者**发版时照着走的清单,以及发布说明的模板。用户侧的安装说明在 [README](../README.zh-CN.md),使用说明在[用户手册](USER_GUIDE.zh-CN.md)。

**发版门禁**:每个版本在 `docs/validation/` 下建一份 `release-checklist-vX.Y.Z.md`(10 §6),逐项打勾,**任何一项未勾不得发布**;当前一份是 [v0.11.0-beta.1](validation/release-checklist-v0.11.0-beta.1.md)。

## 版本号的唯一真源

SCVB 的版本号真源是顶层 `CMakeLists.txt` 的 `project(SCVB VERSION X.Y.Z)`。运行时经 JUCE 的 `ProjectInfo::versionString` / `JucePlugin_VersionString` 读出。

**铁律:除真源外,任何地方都不得硬编码版本号** —— README、docs、UI HTML、脚本、workflow 一律不写死。README 里的版本靠 badge 动态显示(shields.io 读 GitHub Release,带 `include_prereleases`,所以 rc 发布后显示的是 rc 的版本号;徽章链到 Releases 列表页而不是 `releases/latest`,后者只认正式版)。

README 的配图(`docs/images/readme/`)同样不带版本号:它们是用官网复刻界面加演示数据渲染的示意图,不是插件实机截图,版本号变了不用重出;**界面有看得见的改动**(tab、表格列、页脚文案之类)时才要重出,由维护者用官网的复刻界面出图后整组替换。

下游镜像(发版时必须同步):`CHANGELOG.md`、Release tag、官网下载页(版本号与 SHA-256)。官网怎么改不在本仓:步骤在 `synchain-oss/release-kit` 的 `release-scvb` 手册里(私有仓库),Release 发布之后照着做。

**三个插件(Input / Output / Monitor)共用同一个版本号、同一次发布、同一个 zip。** Input 与 Output 必须配对,分开编号的直接后果是用户装出不匹配的组合:IPC 协议版本不同的两侧会拒绝互连;协议相同时虽然连得上,混装也不受支持 —— 新 Output 配旧 Input 做离线渲染,人声可能被双路叠加(SL-260,发布说明模板「升级须知」第一条就是它)。Monitor 是可选的只读观察窗,可以不装,但版本号与另两个相同、在同一个 zip 里发布。

## Tag 规则

- 格式 **`vX.Y.Z`**,纯 semver 无前缀;预发布 `vX.Y.Z-rc.N` 或 `vX.Y.Z-beta.N`(流水线建的草稿都自动勾 pre-release)。**预发布不改 `CMakeLists.txt`**:`v1.2.3-beta.1`、`v1.2.3-rc.1` 与 `v1.2.3` 对应的都是 `project(SCVB VERSION 1.2.3)`。首个公开版本按 J123 走的是另一种形态:`v0.9.0-rc.N`(CMake `0.9.0`)测过之后发的是 `v1.0.0` 而不是 `v0.9.0`,所以发 `v1.0.0` 之前还要再改一次 CMake 版本(`0.9.0` → `1.0.0`)。另外 rc / beta 构建在插件设置页里显示的版本号不带 `-rc.N` / `-beta.N`(它来自 CMake 版本),区分是第几个预发布要看 zip 文件名或 Release 页。
- **`-beta.N` 与 `-rc.N` 走同一条判据**(B 线 M15 起):X.Y.Z 必须等于 CMake 版本,`N` 是一段数字(按 semver 不带前导零,写 `beta.1` 不写 `beta.01`;判据与 rc 一样不拦前导零,打 tag 时自己注意);`-beta`(不带序号)、`-beta.1.2`、大写的 `-BETA.1` 都拒,`v0.0.0-beta.N` 也不享受演练 tag 的「不比对版本」。按 semver,同一个 X.Y.Z 的先后是 `-beta.N` < `-rc.N` < 正式版。beta 与 rc 同属预发布,发版走同一条链(J184):下面发版清单第 6 步、第 9 步与「`staging` 与 `prod` 两个分支」里对 rc 的规定同样适用于 beta,tag 同样打在 `prod` 上那个 `staging` → `prod` 的合并提交上。
- 演练专用 **`v0.0.0-test`**(可加 `.N`):只用来走通「构建 → 打包 → 草稿 Release」全程,不比对 CMake 版本;限死 `0.0.0` 是为了让它不可能冒充真版本。用完删掉 tag 与草稿(见下方发版清单第 0 步)。
- 其他形态(`v1.2.3-alpha.1`、`v1.2.3-beta`、`v1.2` 等)一律被拒。
- tag 只由维护者打在 **`prod`** 上,**不在 `dev` / `staging` / feature 分支上打 tag**(唯一例外是演练 tag,见发版清单第 0 步)。每次发布(含 rc)都走同一条链:主支线 `feature/<名字>` →(里程碑 squash)`dev` →(PR)`staging` →(PR)`prod`,tag 打在 `prod` 上那个 `staging` → `prod` 的合并提交上(J184;取代 J170 的「tag 打在 `dev` 上」,里程碑合并那一半不变)。步骤见下方发版清单第 6 步与「`staging` 与 `prod` 两个分支」。
- tag push 时,`.github/workflows/release.yml` 的 `verify-tag` job 先比对 tag 与 `CMakeLists.txt` 的 `project(SCVB VERSION X.Y.Z)`(判据 `scripts/check-release-tag.ps1`,带自测),不一致即 fail,不会进入 20 分钟的构建。

semver 语义(音频插件特化):

| 变更 | 版本位 |
|---|---|
| state abi 升级(需迁移函数) | **MINOR**,且 CHANGELOG 顶部醒目标注 |
| IPC abi 升级(段名升 v2,新旧不互认) | **MAJOR**,用户必须同时升级两个插件 |
| ParamID / index / skew 变更 | **MAJOR**(理论上永不发生 —— 冻结生效点 = 首个公开 rc 起,params-v0 [J21]) |
| 参数默认值变更 | MINOR |
| 新增 state 字段(带默认值,旧 state 可读) | MINOR |
| DSP 结果可闻变化(同一工程渲染结果不同) | MINOR,且 CHANGELOG 醒目标注 |
| 纯修复 / 文档 / 构建 | PATCH |

## CHANGELOG 约定

标准 = Keep a Changelog 1.1 + SemVer。**SCVB 用中文小节标题**(`### 新增` / `### 变更` / `### 修复` / `### 弃用` / `### 移除` / `### 安全`)—— 与仓库的中文文档策略一致。CLI 仓用英文小节,那是按受众分档的例外,不要照搬过来。

- 固定小节 **`### ⚠️ 契约变更`** 置于所有小节之前,记录 state abi 升级、IPC abi 升级、参数默认值变更、DSP 可闻变化、协议不变量变更。**没有内容时整节省略**,所以它一出现就是醒目的。
- 每条末尾带 PR 链接 `(#123)`;涉及冻结契约的条目额外带变更文档链接 `(见 docs/contract-changes/20260901-state-abi-2.md)`。
- `## [Unreleased]` 常驻顶部;发版时把 Unreleased 的内容整体下移为新版本节并填日期。
- 底部维护 tag 对比链接。
- **写入时机:每个 PR 自己改 CHANGELOG**,不留到发版时补写。

## 发版流水线现状

推一个 `v*` tag,`.github/workflows/release.yml` 跑五个 job:Windows 三个依次跑,mac 两个(B 线 M16)与之并行。mac 部分的核对与演练见下方「macOS 包」一节,本地编译与打包见 [build-macos.md](build-macos.md)。

| job | 做什么 | 失败时 |
|---|---|---|
| `verify-tag` | 先跑判据自测,再比对 tag 与 `CMakeLists.txt` 的 `project(SCVB VERSION X.Y.Z)`(`scripts/check-release-tag.ps1`,规则见上方「Tag 规则」);再跑 `package.ps1 -Preflight`(许可证全文覆盖、`THIRD-PARTY-NOTICES.md` 点名的声明文件都在、INSTALL.txt 的规则提取) | 立刻红,不进构建(Windows 与 mac 都不跑) |
| `build` | **调用 `build-vst3.yml`**(同一份配方):构建(/W4 零 warning)→ ctest → 三个 bundle 的 pluginval(CI 无桌面,`--skip-gui-tests`)→ 按 tag 名上传 `.vst3` artifact。那份配方里的两个 mac caller(`macos-build` / `macos-oop`)在 tag 上一律 skipped | 红,不打包 |
| `release` | 取回 artifact → `scripts/package.ps1` 打 zip / `.sha256` / `package-summary.md` 并解包断言 → `gh release create --draft` 建**草稿** Release(rc、beta 与演练 tag 自动勾 pre-release),标题「… (Windows x64)」;summary 同时写进 job summary | 红,不建 Release |
| `build-mac` | needs `verify-tag`;**调用 `build-macos.yml` 的 release 档**(与 PR / dispatch 同一份 mac 配方:构建、零警告、ctest、auval、pluginval、打包冒烟;ctest 固定是**全档**,十二条全跑 —— 不传 `host-tests` 取默认 `true`,release 档传 `false` 在第一步就红。PR 上默认的快档只少执行 host 四片与 `scvb_host_sched_tests`),全部绿之后用 `scripts/package-macos.sh` 按 tag 的版本号打 `SCVB-v<版本>-macos-arm64.zip` / `.sha256` / `package-summary-macos.md`,传成 artifact `SCVB-macos-arm64-release-<tag>` | 红,不影响 Windows 草稿 |
| `release-macos` | needs `verify-tag`、`build-mac`、`release`:取回 mac 三件,`shasum -a 256 -c` 并与 `build-mac` 报的 sha256 对拍 → 只往 Windows 已建好的**草稿**上传(`--clobber`),读回逐字节比对 → 标题从「… (Windows x64)」补成「… (Windows x64 · macOS arm64 beta)」 | 红,草稿里只有 Windows 三件、标题保持「(Windows x64)」 |

- 权限:workflow 级只读;只有 `release` 与 `release-macos` 两个 job 拿 `contents: write`(`release-macos` 不 checkout、不执行仓库里的脚本)。所有 action 都 pin 到 40 位 SHA。
- **mac 失败不挡 Windows**:Windows 的 `build` / `release` 不 needs 任何 mac job。mac 那两 job 红在偶发原因(runner、网络)上时,对同一个 run 点「Re-run failed jobs」按设计只重跑 mac 两 job、把三件补传到已有的草稿上(Windows 已成功的 job 不重跑;这条路径还没实跑过,第一次用时核一下)。草稿没建成(Windows 红)时 `release-macos` 跟着跳过,不会单独建一个只有 mac 包的 Release。
- 同一个 tag 重跑:已有草稿就覆盖资产,并把正文重置为新的 `package-summary.md`(手改过的正文会丢,改正文放在最后一次重跑之后);mac 资产同样 `--clobber` 覆盖,标题只在仍是流水线原样标题时才改(手改过的标题不覆盖,只出 warning)。重跑时 mac 红了,草稿上会留着**上一次**的 mac 三件和合并标题(Windows 那一路只覆盖自己的三件、不改标题);`release-macos` 上传成功但读回那一步红了,草稿上会有 mac 三件而标题仍是「(Windows x64)」—— 所以发布前按 `package-summary.md` / `package-summary-macos.md` 的 `sourceCommit` 与 sha256 逐件核一遍,不要只看标题;**已发布的 Release 流水线一律不碰**(两个写权限 job 都按「已发布 ⇒ 判红」处理)。
- 许可证全文:`THIRD-PARTY-NOTICES.md`「随二进制分发」表点名的每个许可证(加本项目的 GPL-3.0-or-later)都必须在 `LICENSES/` 里有全文,缺一个 `package.ps1` 就红;只有演练 tag 降为警告并在 `package-summary.md` 的 `missingLicenseTexts` 行写明。反过来,`LICENSES/` 里的每份全文也都必须有这张表的一行(或本项目的 GPL-3.0-or-later)点名它 —— 删了表里一行却留着全文、或只放全文不登记组件,都红,演练 tag 也不放行。这两项检查在 `verify-tag` 的 preflight 里先跑一次(构建之前),打包时再判一次。
- 声明原文:`THIRD-PARTY-NOTICES.md` 全文里点名的每个 `third_party/notices/<文件>` / `LICENSES/<文件>` 路径都必须在仓库里存在(preflight 与打包各判一次,**演练 tag 也不放行**),打包后再逐个核对它在 zip 里。`third_party/notices/` 整个目录按原相对路径进 zip,所以 NOTICES 里的这些路径在解压目录里原样可查。
- 草稿 Release 的正文是 `package-summary.md`(版本 / 文件名 / 大小 / SHA-256 / 发布日期 / 源码提交 / 逐条目哈希),发布前按下方模板改写。
- **「tag 触发 → 调用构建 → 建草稿」这一段只有推 tag 才会执行**:PR 上的 CI 只跑 `build-vst3`,不跑 `release.yml`;`scripts/package.ps1` 可以拿 `build-vst3` 的产物在本地试打包(`-BuildDir <artifact 目录> -Version 0.0.0-dryrun`;`LICENSES/` 缺许可证全文时会红在许可证检查上,加 `-AllowMissingLicenseTexts` 可降为警告,这个开关只用于本地试打包与演练 tag),但覆盖不到 workflow 本身。所以首次发版、以及改过第 0 步列的那几处文件之后,先做下面第 0 步。

## macOS 包(B 线,beta)

mac 这一路(`build-mac` / `release-macos`,表格见上)和 Windows 平行、互不依赖。本节只写 mac 独有的部分;tag 打在哪个提交上、`dev` / `staging` / `prod` 怎么前移,都按下方「发版清单」第 6 步与对应小节,mac 一路只认「被打 tag 的那个提交」。本地怎么编、怎么跑 mac 的测试与打包见 [build-macos.md](build-macos.md)。

- **没有 Apple 开发者签名、未公证。** mac 包不用开发者证书签名,也不做公证(与 Windows 同为 U13);6 个 bundle 只有 ad-hoc 签名,作用是让 bundle 的封条完整(`scripts/macos-sign.sh`,打包前与解压 zip 后都验,没封好不出包)。它不能让 Gatekeeper 放行,用户装完要执行 `xattr` 清掉隔离标记,步骤在 zip 里的 `INSTALL.txt` 与 README。只有 Apple Silicon(arm64),没有 Intel 与 Universal。发布说明里要把这一点写明,别让 mac 用户以为是漏了签名。
- **草稿里恰好 6 件**:Windows 3 件 + mac 3 件,缺一件、多一件都不能发:

  | 平台 | 资产 |
  |---|---|
  | Windows | `SCVB-v<版本>-win64.zip`、`SCVB-v<版本>-win64.zip.sha256`、`package-summary.md` |
  | mac | `SCVB-v<版本>-macos-arm64.zip`、`SCVB-v<版本>-macos-arm64.zip.sha256`、`package-summary-macos.md` |

  草稿标题在 mac 三件上传并读回成功之后才从「… (Windows x64)」补成「… (Windows x64 · macOS arm64 beta)」。**只有 Windows 三件、标题仍是「(Windows x64)」是 mac 那一路红了**(见上方「mac 失败不挡 Windows」),不是正常形态;此时先查 `build-mac` / `release-macos`,不要把它当成 Windows 单平台版本发出去,除非维护者有意只发 Windows。
- **核对 6 件与各自的 `.sha256`**(发版清单第 7 步时做;命令在装有 `gh` 的 clone 里执行,`<tag>` 换成实际 tag):

  ```bash
  gh release view <tag> --repo synchain-oss/scvb --json isDraft,isPrerelease,name,assets \
    --jq '.isDraft, .isPrerelease, .name, ([.assets[].name] | sort | .[])'    # 恰好 6 个资产名;标题含「macOS arm64 beta」
  D=$(mktemp -d) && gh release download <tag> --repo synchain-oss/scvb -D "$D" && cd "$D"
  sha256sum -c SCVB-v*-win64.zip.sha256 SCVB-v*-macos-arm64.zip.sha256    # 两行都是 OK(macOS 上用 shasum -a 256 -c)
  grep -h '^| sha256 |' package-summary.md package-summary-macos.md     # 与两个 .sha256 里的哈希逐字相同
  grep -h '^| sourceCommit |' package-summary.md package-summary-macos.md  # 两份一致,都是被打 tag 的那个提交
  unzip -Z1 SCVB-v*-macos-arm64.zip | grep -cE '^SCVB (Input|Output|Monitor)\.(vst3|component)/$'   # 6
  unzip -p SCVB-v*-macos-arm64.zip INSTALL.txt | grep -c 'tree/<tag>'    # >= 1:源码声明指向本 tag
  cd - >/dev/null    # 回到 clone 目录(后面的清理要在 clone 里跑)
  ```

  `sha256sum -c` 对两个文件一起核,任何一行不是 `OK` 就停在草稿。重跑过的 tag(见上「同一个 tag 重跑」)尤其要核 `sourceCommit`,因为草稿上可能留着上一次的 mac 三件。
- **mac 演练 tag**:改过 `build-macos.yml` / `macos-oop.yml` 的调用面 / `release.yml` / `scripts/package-macos.sh` / `scripts/macos-sign.sh` 之后,按发版清单第 0 步推一次演练 tag(`v0.0.0-test` 或 `v0.0.0-test.N`)。演练 tag 的 kind 是 `test`,mac 打包会带 `--allow-missing-license-texts`;草稿带 `[pipeline test - delete me]` 前缀。期望:`verify-tag` / `build` / `release` / `build-mac` / `release-macos` 全绿,`build-mac` 的 job summary 里 `mac CI tier` 一行是 full、ctest 十二条全跑,`build` 里的 `macos-build` / `macos-oop` 两个 caller 因 tag 守卫显示 skipped(一次 tag push 里 `build-macos.yml` 只由 `build-mac` 跑一次),草稿恰好 6 件、标题已补成合并标题,上面的核对命令全过。
  - 演练 tag 的创建与删除都受 ruleset `protect-release-tags-v` 管(它管 `refs/tags/v*` 的创建与删除),需要仓库管理员的 bypass 才能推与删。
  - **清理顺序**(先草稿后 tag,与第 0 步一致):

    ```bash
    gh release delete v0.0.0-test.N --repo synchain-oss/scvb --yes
    git push origin :refs/tags/v0.0.0-test.N && git tag -d v0.0.0-test.N
    gh release view v0.0.0-test.N --repo synchain-oss/scvb          # 应报 release not found
    git ls-remote --tags origin v0.0.0-test.N                        # 应为空
    ```
  - 参照:PR #377 的演练记录。第一次演练(`v0.0.0-test.1`)里 `build-mac` 红在 ctest 的一个计时敏感用例上,Windows 三件草稿照常生成、标题保持「(Windows x64)」、`release-macos` 跳过 —— 顺带实证了「mac 失败不挡 Windows」;修好用例后重做,全部 job 绿、草稿恰好 6 件、两个 `.sha256` 核对通过且与各自 summary 一致、两份 summary 的 `sourceCommit` 相同。因此「mac 打包步故意失败」那一次(原方案的演练 #2)没有单独再做,这一点是被第一次的红间接证明的,不是单独演练出来的结论。
- **发布前的 mac 额外检查**:`build-mac` 绿、`release-macos` 绿(job summary 的资产表列出草稿上全部资产与字节数),并且发版前对目标 ref dispatch 的 `build-vst3` 里,`macos-build` 与 `macos-oop` 也看过一眼(它们不挡 Windows 出包,但红了要记进发版验证清单,见 `CLAUDE.md` §4「出包流程硬规」下的「全绿管到哪几个 job」)。

## 发版清单

**上线前必做:界面字体换成 Source Sans 3 + DM Mono(#454、#455)**:发版前确认界面字体已改用 Source Sans 3(词语)+ DM Mono(数值),即这两个 issue 的改动已在本次要发布的内容里;**未完成不得发版**。怎么查:CHANGELOG 里有「界面字体换成 Source Sans 3 与 DM Mono」那一条且已带 PR 号;`web/fonts/README.md` 开头的表里 `ScvbSans.woff2` 来源是 Source Sans 3、`ScvbMono.woff2` 来源是 DM Mono;第 4 步的全量门禁里 3h(字体覆盖与度量)、3k(字体保留名)全绿。这一条不编号,免得挪动下面各步在 `CLAUDE.md` 与其他文档里的「第 N 步」引用。

0. **(首次,或改过 `release.yml` / `build-vst3.yml` / `build-macos.yml` / `scripts/package.ps1` / `scripts/package-macos.sh` / `scripts/macos-sign.sh` 之后)演练一次**:`git tag v0.0.0-test <要验的提交> && git push origin v0.0.0-test`。tag push 跑的是**被打 tag 那个提交里**的 `release.yml`,所以要验的提交必须已含 T40(T40 早已进 `dev`,现在的 `dev` 与从它开出的分支都满足;演练 tag 是「不在 feature 分支打 tag」的唯一例外,用完即删)。等 Release workflow 全绿,在 Releases 页打开标着 `[pipeline test - delete me]` 的草稿,下载 zip 与 `.sha256`,核对第 7 步那几项。演练完**删草稿再删 tag**:`gh release delete v0.0.0-test --yes` 然后 `git push origin :refs/tags/v0.0.0-test && git tag -d v0.0.0-test`。要再演练一次就用 `v0.0.0-test.2` 之类的新名字,或先删干净再推。
1. **确认 CHANGELOG**:`## [Unreleased]` 的内容完整(每条带 PR 号),契约变更条目齐全且各自有 `docs/contract-changes/` 文档。同时查未关闭的阻塞项,**后两条命令任一列出 issue 就暂停发版**,关掉再继续。前两条只确认标签在线上存在(各打印一个标签名);标签不存在时它们报 404,而后两条只会返回空,看起来像没有阻塞项。命令报错不算通过:

   ```bash
   gh api repos/synchain-oss/scvb/labels/flag%2Frelease-blocker --jq .name
   gh api repos/synchain-oss/scvb/labels/prio%2FP0 --jq .name
   gh issue list -R synchain-oss/scvb --search "is:issue is:open label:flag/release-blocker"
   gh issue list -R synchain-oss/scvb --search "is:issue is:open label:prio/P0"
   ```

2. **下移版本节**:把 Unreleased 内容改写成 `## [X.Y.Z] - YYYY-MM-DD`,补底部对比链接,留一个空的 Unreleased。新的对比链接指向第 6 步才推的 tag,推之前 GitHub 回 404,CI 的死链检查会红 —— 同一个 PR 在 `.markdown-link-check.json` 里给这两个确切地址加一条临时放行,tag 推上去之后删掉。
3. **改版本号**:改 `CMakeLists.txt` 的 `project(SCVB VERSION X.Y.Z)`。这是唯一一处(rc、beta 与正式版用同一个 X.Y.Z)。
4. **跑全量门禁**:`pwsh scripts/gates.ps1`(含真机 GUI pluginval),必须全绿;并按 `CLAUDE.md` 的出包硬规对目标 ref dispatch 一次 `build-vst3` 并全绿。v1 这一次按 J142(2026-09-28):维护者本机长期可用内存不够跑整套 `gates.ps1`,本地全量门禁由 PR head 上 CI 的 `build-and-validate`(构建 + ctest + pluginval)全绿代替;CI 的 pluginval 带 `--skip-gui-tests`,GUI pluginval 那一半由出包前在本机的自测补(见发版验证清单 B6)。
5. **红字真源自检**:`node scripts/gen-hard-rules.mjs --check` 退出码 0;`docs/hard-rules.i18n.json` 的 `frReview.status` 必须是 `reviewed` —— **fr 红字未经审校不得发版**(05 §5:未经审校的机翻安全警告发到公开产品是明确禁止项)。审校可以是人工,也可以是经用户授权的 AI 三语交叉核对(以中文为准核 en 与 fr 的意思):v1 这一次按 J127(2026-09-28)由后者代替人工抽检。zh 真源或 en/fr 译文此后再改,`frReview.status` 要改回 `pending` 并重新审校。
6. **合进 `dev` → `staging` → `prod`,在 `prod` 上打 tag 并推送**:先按下方「里程碑合并:`feature/<名字>` → `dev`」把第 1–5 步所在的主支线提交压成一个提交合进 `dev`(J170 / J171),等 push→`dev` 触发的那次 `build-vst3` 全绿;再按下方「`staging` 与 `prod` 两个分支」里的「每次发布的顺序」:开 `dev` → `staging` 的 PR 并合并,对 `staging` dispatch 一次 `build-vst3` 全绿,开 `staging` → `prod` 的 PR 并合并,回读之后在 `prod` 的这个合并提交上打 tag(预发布用 `vX.Y.Z-rc.N` 或 `vX.Y.Z-beta.N`)。`release.yml` 随之触发,`verify-tag` 先卡版本号。**rc 与正式版走同一条链**(J184:`v0.9.0-rc.1` 那一次按 J180 先前移 `staging` / `prod` 再打 tag 的顺序,从此是常规;不同的是两个分支都改为经 PR 前移)。
7. **核对产物**(草稿 Release 的资产):zip 里两个必装 bundle `SCVB Input.vst3` / `SCVB Output.vst3` 加可选的 `SCVB Monitor.vst3`,三个完整 bundle 都要在 —— Monitor 对用户是可选安装,但 zip 里少了它同样不能发(`package.ps1` 断言恰好三个);合规文件组齐全(见下),`INSTALL.txt` 里的源码链接指向本 tag;`.sha256` 与 zip 实际哈希一致(`sha256sum -c` 或 `Get-FileHash`)。
8. **填发布说明**:用下面的模板改写草稿正文,SHA-256 **直接从 `package-summary.md`(草稿正文 / 资产 / job summary 三处同一份)复制,不要手抄**。核对无误后在网页上点发布。
9. **发布后**:**不再前移任何分支** —— `staging` 与 `prod` 在推 tag 之前就已经到位(J184),发布后只按「每次发布的顺序」第 6 步再回读一次:`prod` 等于 tag 指向的提交,`staging` 是它的祖先且树相同。插件里的文档链接都指向 `prod`(见下「文档链接」),所以本版(rc 也一样)一发布,用户在插件里打开的就是本版的手册。然后:若本次含契约变更,确认 KNOWN_ISSUES 与 DAW_COMPATIBILITY 的相关条目已同步。再更新官网下载页(见下「分发渠道」):它必须发布**同一份** zip 与 `.sha256`,并与 Release 正文里的 SHA-256 逐字一致。

## 里程碑合并:`feature/<名字>` → `dev`(J170 / J171)

每个功能的改动先逐张合进它自己的主支线 `feature/<名字>`(J190),再整体合进 `dev`(J170);tag 不打在 `dev` 上,而是打在 `prod` 的合并提交上(J184,见下「`staging` 与 `prod` 两个分支」)。做法是:**把 `feature/<名字>` 压成一个带 `Signed-off-by` 的提交合进 `dev`,完整历史留在 `feature/<名字>`**;不改写历史,不 force-push(J171)。

为什么不把 `feature/<名字>` 直接开 PR 合进 `dev`:主支线可能累积几百个提交(以前的 `feature/v1` 就是),`branch-gate` 的 DCO 步读 PR 提交列表的接口最多返回 250 条,所以到 250 条就直接判红(见 `branch-gate.yml` 里的注释);历史里也可能有提交缺 `Signed-off-by`,不改写历史补不上。压成一个提交之后,DCO 只看这一个提交。

本节的 `<名字>` 换成这条主支线的名字。一次发版含几条主支线时,逐条合进 `dev`,每合一条,下一条都要重新过下面的前置检查;发版清单第 1–5 步放在最后合的那一条上。

- **功能进 `dev` 但不随即发版**:同样照这一节做,分支名与提交说明里的版本号省去,本版内容指向 CHANGELOG 的 `[Unreleased]`。
- **发版时各功能都已在 `dev`、没有主支线可压**:从最新的 `dev` 拉 `feat/release-<版本>` 做发版清单第 1–5 步,PR 直接进 `dev`,合并后的 `dev` 提交就是下面「每次发布的顺序」里的 `$M`。

**前置:`dev` 必须是 `feature/<名字>` 的祖先。** `dev` 上可能有主支线没有的提交(dependabot 的依赖升级、直接修在 `dev` 上的 CI 配置)。不是祖先时,下面第 1 步的 `git merge --squash` 就得当场解冲突,而那一步没有 PR 复审。所以先查:

```bash
git fetch origin
git merge-base --is-ancestor origin/dev origin/feature/<名字>; echo "ancestor-exit=$?"   # 必须是 0
```

不是 0 就先开一个 PR 把 `dev` 合进 `feature/<名字>`:从 `feature/<名字>` 拉分支,用下面的命令合并 `origin/dev`,逐个文件解冲突并在提交说明里写清取舍(原则:本主支线的功能以它自己为准;`dev` 上已有的都保留,包括别的主支线带进来的功能、钉版与依赖升级),**用「Create a merge commit」合并(`gh pr merge --merge`),不要 squash** —— squash 不会把 `dev` 记成祖先,上面的检查仍然过不了。

这次合并的提交说明要带 `dev` 的 `Landed-PRs` 尾注:直接进 `dev` 的 PR 号会随 CHANGELOG 合进来,而主支线的历史里还没有它们的落地记录,不带尾注时 docs-truth 可能对这些号判红。

```bash
{ cat <提交说明文件>; printf '\n\n'; node scripts/check-changelog-drafts.mjs --landed-trailer origin/dev; } > <带尾注的说明文件>
git merge --signoff -F <带尾注的说明文件> origin/dev       # 有冲突时,解完用 git commit -s -F <带尾注的说明文件> 收尾
git log -1 --format='%(trailers:key=Landed-PRs)'           # 必须非空
```

前置满足后,由维护者执行:

1. 记下这次要压的 `feature/<名字>` 提交,从 `dev` 拉一条临时分支,把它压进来(前置满足时是快进形态,没有冲突),提交说明末段带上 `Landed-PRs` 尾注:

   ```bash
   git fetch origin
   FB=$(git rev-parse origin/feature/<名字>)
   git switch -c feat/<名字>-milestone-<版本> origin/dev
   git merge --squash "$FB"
   { cat <提交说明文件>; printf '\n\n'; node scripts/check-changelog-drafts.mjs --landed-trailer "$FB"; } > <带尾注的说明文件>
   git commit -s -F <带尾注的说明文件>
   ```

   提交说明写:本次版本号、压的是 `feature/<名字>` 的哪个提交(完整 sha)、完整历史见 `feature/<名字>`、本版内容见 CHANGELOG 对应版本节。说明文件里**不要**自己写 `Signed-off-by`:`-s` 会把它加在尾注下面,与尾注同在最后一段。

   为什么要尾注:docs-truth 的「Changelog drafts not stranded」一步要求 CHANGELOG 里每个 `(#N)` 都在 base 分支上落过地,它原本只认提交标题尾部的 `(#N)`。压成一个提交之后,`dev` 的历史里没有 `feature/<名字>` 上那几百个合并提交的标题,这一步会对正文里几乎每个号判红。上面第五行生成一行 `Landed-PRs: #… #…`,列的是 `$FB` 历史里提交标题上的全部落地 PR 号(与机检同一套抽取,只读本地 git 历史,不联网;`$FB` 历史里已有的尾注不转手,只在尾注里出现的号会在屏幕上点名);它进了 `dev` 的历史之后,机检把它列出的号也算已落地,与 `feature/<名字>` 这个分支还在不在无关。git 只把正文**最后一段**当尾注读,所以它必须与 `Signed-off-by` 同在最后一段,中间不空行。
2. 推之前核五件事 —— 树与 `$FB` 逐字相同、恰好一个提交、带签名、尾注被 git 认出且与生成的一致、CHANGELOG 机检在 `dev` 上是绿的:

   ```bash
   git diff --quiet "$FB" HEAD; echo "diff-exit=$?"          # 必须是 0
   git rev-list --count origin/dev..HEAD                      # 必须是 1
   git log -1 --format=%B | grep -c '^Signed-off-by:'         # 必须 >= 1
   test "$(git log -1 --format='%(trailers:key=Landed-PRs)')" = "$(node scripts/check-changelog-drafts.mjs --landed-trailer "$FB")"; echo "trailer-exit=$?"   # 必须是 0
   node scripts/check-changelog-drafts.mjs --base origin/dev; echo "drafts-exit=$?"   # 必须是 0
   ```

   最后一条读的是 `origin/dev..HEAD` 上的尾注(这时它还只在本地这个提交上),输出里有一行 `[BASE] Landed-PRs 尾注 <sha>(只在 HEAD 上)`。
3. 推这条临时分支,开 PR 到 `dev`(`dev` 要求走 PR,不能直推;分支名要符合 `branch-gate` 的 `feat/*` / `feature/*`)。这个 PR 只有一个提交,DCO 与冻结契约守卫照常判。它会碰到冻结契约文件(`feature/<名字>` 期间对它们的改动),按 `CLAUDE.md` §5 挂 `flag/frozen-contract` 标签;对应的变更文档已随 `feature/<名字>` 一起进来,不另写。
4. CI 绿了、PR 上的讨论全部解决(`dev` 开着 `required_conversation_resolution`)之后,用 squash 合并,**标题与正文显式给出**(不显式给时,正文由 GitHub 按仓库设置生成,不保证带签名)。正文用第 1 步那个提交的正文原样带过去 —— 末段就是 `Landed-PRs` 尾注加 `Signed-off-by`,不要手抄:

   ```bash
   git log -1 --format=%b HEAD > <正文文件>                   # HEAD = 第 1 步那个提交
   gh pr merge <PR 号> --squash -t "<标题> (#<PR 号>)" -F <正文文件>
   ```

   正文里漏了尾注,这个 PR 上的 CI 看不出来(它读的是 PR 自己那个提交上的尾注),要到合进 `dev` 之后 docs-truth 才成片判红 —— 所以第 5 步要在 `dev` 上再跑一次。
5. 合后回读:`dev` 上的新提交与 `$FB` 的树逐字相同、带签名、CHANGELOG 机检在 `dev` 上是绿的:

   ```bash
   git fetch origin
   git diff --quiet "$FB" origin/dev; echo "diff-exit=$?"     # 必须是 0
   git log -1 --format=%B origin/dev | grep -c '^Signed-off-by:'   # 必须 >= 1
   git switch --detach origin/dev
   node scripts/check-changelog-drafts.mjs --base origin/dev; echo "drafts-exit=$?"   # 必须是 0
   ```

   `switch --detach` 是为了让 HEAD 就是 `origin/dev`:留在第 1 步的分支上跑,读到的是本地那个提交上的尾注,`dev` 上漏了尾注也照样绿。`drafts-exit` 不是 0 就先别打 tag,看 `git log -1 --format=%B origin/dev` 的末段有没有那行尾注;机检认 `dev` 历史里**任何一个**提交末段的尾注,不限于里程碑这个,所以补救是再合一个提交进 `dev`,并在合并时给出的正文末段带上同一行尾注(同第 4 步,用 `-F` 给正文)—— 只写在 PR 分支的提交里,squash 之后留不进 `dev`。

   push→`dev` 会自动跑一次全量 `build-vst3`;它绿了才进发版清单第 6 步的后半(开 `dev` → `staging` 的 PR)。

**这条主支线进 `dev` 之后就不再用的,到这里为止,不用合回。** 还要继续用的:`dev` 上的这个提交不在 `feature/<名字>` 的历史里,下次里程碑的前置检查会不过。所以**里程碑 PR 一合完就**把它以 `-s ours` 合回 `feature/<名字>` —— 它的内容 `feature/<名字>` 全有,这一步只记一笔「已合并」,不改任何文件:

```bash
git fetch origin
git rev-list --count <里程碑提交>..origin/dev                   # 必须是 0:dev 上还没有别的新提交
git switch -c feat/<名字>-milestone-<版本>-backmerge origin/feature/<名字>
git merge -s ours --signoff -m "<说明>" origin/dev
git diff --quiet origin/feature/<名字> HEAD; echo "diff-exit=$?"   # 必须是 0:一个文件都不改
```

然后开 PR 到 `feature/<名字>`,它的 Files changed 应当是 0(不是 0 就停下),用「Create a merge commit」合并(`gh pr merge --merge`)。第二条命令不是 0(`dev` 上已经有了别的新提交)就**不要**用 `-s ours` —— 它会把那些提交的改动一起丢掉;改走上面「前置」那条正常合并。那时 `dev` 上的里程碑提交会与 `$FB` 之后 `feature/<名字>` 改过的每一处冲突,要逐个文件对照 `$FB` 解,量可能很大 —— 这正是要「一合完就做」的原因。

## `staging` 与 `prod` 两个分支(J184)

所有者 2026-10-09 裁定(J184,覆盖 J163;`staging` 保留):**每次发布(含 rc)都是 `feature/<名字>` →(里程碑 squash)`dev` →(PR)`staging` →(PR)`prod` → 在 `prod` 的合并提交上打 tag → CI 建草稿 → 发布**。两个分支都**只经 PR 前移**:不直推快进,也不临时放开分支保护。

| 分支 | 指向 | 什么时候前移 |
|---|---|---|
| `staging` | `prod` 之前的预演一级:即将发布的那一版,全量 CI 在这里再跑一遍。发布之后与 `prod` 的内容相同 | 每次发布(含 rc),里程碑进 `dev` 之后,经 `dev` → `staging` 的 PR |
| `prod` | 最新一个**已发布**的版本,**含预发布**(rc) | 每次发布(含 rc),`staging` 的全量 CI 绿了之后、打 tag 之前,经 `staging` → `prod` 的 PR |

- 两个 PR 都用「Create a merge commit」合并(`gh pr merge --merge`),**不要 squash / rebase**:squash 之后 `staging` / `prod` 的历史里没有 `dev` 上的那些提交,下一次晋升会把已经发布过的改动再带一遍。合并提交只在 `staging` / `prod` 上,不在 `dev` 的历史里,这是有意的,`dev` 不回收它们(里程碑的前置检查只看 `dev` 与 `feature/<名字>`,不受影响)。所以 `prod` 与 tag 指向的是合并提交:sha 与里程碑提交不同,树逐字相同。
- `branch-gate` 管这两个 PR 的来源:base = `staging` 只收本仓的 `dev`,base = `prod` 只收本仓的 `staging`;别的分支、fork、机器人开到这两个分支的 PR 一律红。DCO 与冻结契约守卫照常跑:DCO 跳过合并提交(上一次晋升留下的合并提交也会出现在提交列表里),其余提交逐个查签名;这批改动碰了冻结契约文件时,对应的变更文档已随 `feature/<名字>` 一起进来,守卫在 PR 的文件列表里看得到它(与里程碑 PR 同理),PR 照样挂 `flag/frozen-contract`。
- 这两个 PR 上**不跑** `build-vst3` / `format` / `compliance`(它们的 PR 触发面只有 `dev` 与 `feature/**`):同一棵树进 `dev` 时都跑过,`staging` 上的全量构建由下面第 3 步的 dispatch 补,打 tag 之后 `release.yml` 还会完整构建一次。这两个 PR 上也不跑任何 AI review:中央 `claude-review`、`pr-agent-claude` 与 `deepseek-review` 跳过晋升 PR(`dev` → `staging`、`staging` → `prod`),`pr-agent` 只在 PR → `dev` 时运行;内容已在子 PR 与里程碑 PR 上审过。`staging` / `prod` 都开着「合并前必须解决所有讨论」(`required_conversation_resolution`),PR 上若有人留了讨论,要逐条处理、解决之后才能合。
- `staging` / `prod` 的分支保护(要求走 PR、0 个审批、`enforce_admins`、禁止 force push 与删除、合并前解决讨论)**原样不动**。两个分支目前都没有必需检查,`branch-gate` 红了 GitHub 也不会拦下合并,所以合并之前自己确认它是绿的。

### 每次发布的顺序

前置:里程碑已按上方「里程碑合并」进了 `dev`,主支线还要继续用的,已以 `-s ours` 合回;push→`dev` 的那次 `build-vst3` 全绿(发版清单第 6 步前半)。下面的命令在 synchain-oss/scvb 的 clone 里执行,每一步做完都回读;版本号以 rc 为例,正式版把 `vX.Y.Z-rc.N` 换成 `vX.Y.Z`。

1. **记下里程碑提交**,确认 `dev` 上没有别的新提交,而且它的 `build-vst3` 是绿的:

   ```bash
   git fetch origin
   M=$(git rev-parse origin/dev)    # 里程碑提交;核对它就是「里程碑合并」第 5 步回读过的那个
   gh run list --repo synchain-oss/scvb --workflow build-vst3.yml --branch dev --event push -L 1 --json headSha,status,conclusion
   # 期望 headSha == $M、completed / success;不是就停
   ```

2. **`dev` → `staging`**:开 PR,等 `branch-gate` 绿、讨论全部解决,再用 merge commit 合并:

   ```bash
   gh pr create --repo synchain-oss/scvb --base staging --head dev \
     --title "release: vX.Y.Z-rc.N 晋升 staging" --body "<版本号、里程碑提交 $M、CHANGELOG 版本节>"
   gh pr merge <PR 号> --repo synchain-oss/scvb --merge --match-head-commit "$M"
   ```

   `--match-head-commit` 保证合进 `staging` 的正是 `$M`:这期间 `dev` 若又进了提交,PR 的 head 会跟着变,合并就会被拒 —— 停下来,先弄清那个提交该不该随本版发布。

3. **对 `staging` 跑一次全量 CI**:

   ```bash
   git fetch origin
   S=$(git rev-parse origin/staging)                  # 第 2 步的合并提交
   git diff --quiet "$M" "$S"; echo "diff-exit=$?"     # 必须是 0:树与里程碑提交逐字相同
   gh workflow run build-vst3.yml --repo synchain-oss/scvb --ref staging -f ref=staging
   gh run list --repo synchain-oss/scvb --workflow build-vst3.yml --branch staging --event workflow_dispatch -L 1 --json databaseId,headSha,status,conclusion
   # 等它 completed / success,且 headSha == $S
   ```

   push→`staging` 不触发任何 workflow,这一次 dispatch 就是 `staging` 上的全量 CI(`--ref` 与 `-f ref=` 同值,理由见 `CLAUDE.md` §4)。不绿就停:修复是新的提交,先进 `dev` 再到 `staging` 走一遍,不在 `staging` 上直接改。原主支线没有以 `-s ours` 合回过的,不要回到它上面改,从最新的 `dev` 新开分支(`feat/<slug>` 直接进 `dev`,或新的 `feature/<名字>`)。

   第 1 步与这一步的「completed / success」都按 `CLAUDE.md` §4「全绿管到哪几个 job」的口径读:`build-vst3` 的 run 里还有两路 mac job(`macos-build` / `macos-oop`,dispatch 时 `scvb-auhost` 另加 macos-26),mac 一红,run 级的 `conclusion` 就是 `failure`。这时改看 job 级:`gh run view <databaseId> --repo synchain-oss/scvb --json jobs --jq '.jobs[] | select(.name == "detect-native" or .name == "build-and-validate") | "\(.name) \(.conclusion)"'`(第 1 步的 `--json` 里加上 `databaseId` 就能取到 run 号),Windows 的这两个 job 都是 `success` 就算绿。按名字**完全相等**筛:mac 那一路在 `--json jobs` 里显示为 `macos-build / build-and-validate-macos`,名字里也带 `build-and-validate`,用子串匹配会把它一起筛进来。要看 mac 的结论,用不带 `select` 的同一条命令(否则「mac 红要记进清单」照命令看不到)。mac 红不挡 Windows 发版,但要记进发版验证清单(见上「macOS 包」一节的「发布前的 mac 额外检查」)。

4. **`staging` → `prod`**:同样开 PR、等 `branch-gate` 绿、讨论全部解决,用 merge commit 合并:

   ```bash
   gh pr create --repo synchain-oss/scvb --base prod --head staging \
     --title "release: vX.Y.Z-rc.N 晋升 prod" --body "<同上,附第 3 步那次 run 的链接>"
   gh pr merge <PR 号> --repo synchain-oss/scvb --merge --match-head-commit "$S"
   ```

   **从这次合并起,`prod` 只能往前走。** 插件里的文档链接指向 `prod`(J149),合并之后,已经发出去的各版插件打开的就是这一版的手册。后面任何一步失败(草稿出不来、核对不过),修复都是新的提交,按同一条链再走一遍;**绝不回退 `prod`**。

5. **回读,然后在 `prod` 的合并提交上打 tag**:

   ```bash
   git fetch origin
   P=$(git rev-parse origin/prod)                                   # 第 4 步的合并提交
   test "$(git rev-parse "$P^2")" = "$S"; echo "parent-exit=$?"     # 必须是 0:第二个父提交就是 staging 的那个合并提交
   git diff --quiet "$M" "$P"; echo "diff-exit=$?"                  # 必须是 0:树与里程碑提交逐字相同
   git tag vX.Y.Z-rc.N "$P" && git push origin vX.Y.Z-rc.N
   ```

   `release.yml` 随之触发,接发版清单第 7、8 步。草稿的 `package-summary.md` 里记的源码提交是 `$P`(被打 tag 的提交),不是 `$M`:两者树相同、提交不同。

6. **点发布之前回读一次,发布之后再回读一次**:

   ```bash
   git fetch origin
   test "$(git rev-parse origin/prod)" = "$(git rev-parse 'vX.Y.Z-rc.N^{commit}')"; echo "prod-exit=$?"   # 必须是 0
   git merge-base --is-ancestor origin/staging vX.Y.Z-rc.N; echo "staging-exit=$?"                       # 必须是 0
   git diff --quiet origin/staging vX.Y.Z-rc.N; echo "staging-tree-exit=$?"                             # 必须是 0
   ```

   任何一项不是 0 就停在草稿,先查第 2–5 步。

- 演练 tag(`v0.0.0-test*`)不走这条链,从不发布,两个分支都不动。
- 预发布分支用仓库里**已有的** `staging`,不另建新分支(J163a);所有者 2026-10-09 确认保留这一级(J184)。

### 历史:`v0.9.0-rc.1` 及以前(已废止的做法)

本小节取代原先的「`v0.9.0-rc.1` 这一次的顺序(J180)」一节;`docs/validation/release-checklist-v0.9.0-rc.1.md` 是历史记录,仍按那个旧节名引用,说的就是这里。那一节当时的全文(含临时关 `enforce_admins` 的命令组)留在 tag `v0.9.0-rc.1` 上的本文件里,只作查证用。

J163 原定 `staging` 跟每个已发布版本、`prod` 只跟正式版,两者都在发布之后由仓库管理员临时关掉 `enforce_admins`、直推快进、推完恢复(J172)。`v0.9.0-rc.1` 按 J180 改成发布之前先后快进 `staging` 与 `prod`,所以 rc.1 的 tag、`dev`、`staging`、`prod` 是同一个提交 `d5ff014c`。这两种做法都已由 J184 取代:**不要再临时放开分支保护,不要再直推快进**。从下一版起,`prod` 与 tag 指向的是合并提交,与 `dev` 上的里程碑提交 sha 不同、树相同。

## 文档链接:插件里指向 `prod`,发布说明指向 tag

- **插件里的文档链接一律指向 `prod` 分支上的固定路径**(用户裁定 J149:`prod` 是稳定正式版分支,`dev` 是研发分支;J184 起 `prod` 跟最新一个已发布版本,含 rc,链接指向 `prod` 这一条不变)。设置页「使用说明」一栏的「文档」按钮打开 `https://github.com/synchain-oss/scvb/blob/prod/docs/USER_GUIDE.zh-CN.md`(中文界面)或 `https://github.com/synchain-oss/scvb/blob/prod/docs/USER_GUIDE.md`(英文、法文界面);九条使用规则里 DAW 兼容表的地址是 `https://github.com/synchain-oss/scvb/blob/prod/docs/DAW_COMPATIBILITY.md`。这些地址**不随插件版本号变,也不 pin 到 tag** —— 此前「按插件版本号 pin 到同号 tag」的做法(SL-220 / #298)已由 J149 取代,不要改回去。代价照实写:旧版插件打开的是最新一个已发布版本(含 rc)的手册,不是它自己那一版的。
- **每一版(含 rc)一发布,插件里这些链接打开的就是这一版的手册与兼容表。** `prod` 在打 tag 之前就经 PR 前移到这一版(J184,见上「`staging` 与 `prod` 两个分支」),rc 也不例外,所以 rc 构建里的链接打开的就是 rc 自己那一版;之后再发新版,它们跟着变成新版的(上一条的代价)。发布说明因此不再需要「rc 里插件链接打开的不是本版手册」那一条。J163 当初接受的「rc 里这些链接是 404 / 打开的是上一个正式版的手册」不会再出现;[KNOWN_ISSUES](KNOWN_ISSUES.md) 原先登记它的 KI-7 已于 `v0.9.0-rc.1` 删除(那一次按 J180 先前移了 `prod`)。
- 地址写在 `web/output/tab-settings.js` 的 `docsUrl()` 与红字真源 `docs/USER_GUIDE.zh-CN.md#硬约束` 里(后者经 `scripts/gen-hard-rules.mjs` 生成到插件词条);`web-preview/tests/smoke-tab4-settings.mjs` 扫 `web/` 下的仓库 `blob/` 链接,指向 `prod` 以外的分支或 tag 即红。
- **插件一旦发出去,里面的地址就改不了了。** 所以 `docs/USER_GUIDE.md`、`docs/USER_GUIDE.zh-CN.md`、`docs/DAW_COMPATIBILITY.md` 在 `prod` 上不要改名、不要挪位置 —— 改了,已经发出去的每一版插件里的这几个链接都会一起失效。
- **发布说明(GitHub Release 正文)里的链接仍固定在本次的 tag 上**(见下方模板与模板后的说明):那是这一版自己的记录,不跟着 `prod` 走。

## zip 内必须携带的合规文件组

GPLv3 §4/§5 要求分发时保留法律声明,§6 要求目标码分发伴随源码获取途径,OFL 要求许可证随字体分发。**用户拿到的只有这个 zip,他们没有义务访问仓库** —— 把合规主张寄托在「仓库里有 LICENSE」是不成立的。

```
SCVB-vX.Y.Z-win64.zip
├── SCVB Input.vst3/            完整 bundle 目录层级(必装)
├── SCVB Output.vst3/           (必装)
├── SCVB Monitor.vst3/          (可选的只读观察窗)
├── LICENSE.txt                 GPLv3 全文(= 仓库根 LICENSE)
├── THIRD-PARTY-NOTICES.md      第三方依赖与各自许可证
├── LICENSES/                   仓库 LICENSES/ 下的全部许可证全文(应有哪些由 THIRD-PARTY-NOTICES.md 的「随二进制分发」表决定)
├── third_party/notices/        仓库同名目录的全部文件:JUCE 内置库与 WebView2 loader 的上游版权 / 许可声明原文
│                               (NOTICES 对 HarfBuzz 只写了首行版权,其余各行见这里的 harfbuzz.COPYING;
│                               JUCE 里由 Unicode 数据生成的查找表,声明原文是这里的 unicode.license.txt)
└── INSTALL.txt                 安装步骤 + 未签名插件的「解除锁定」与 SmartScreen 说明 + 九条规则前 3 条
                                + 精确到 tag 的源码获取地址(GPLv3 §6 的书面声明)
```

U2 裁定**不附** `LICENSE-EXCEPTION.md`(依赖 GPLv3 系统库例外的默认解释,见 `THIRD-PARTY-NOTICES.md`),所以 zip 里没有它。
以上每一项都由 `scripts/package.ps1` 在打包后重新打开 zip 断言(三个 bundle 的 DLL 条目、每个合规文件、`THIRD-PARTY-NOTICES.md` 点名的每个声明文件路径、`INSTALL.txt` 的源码声明行、逐条目与源文件字节一致、根目录无清单外条目且 `third_party/` 下只有 `notices/`);`INSTALL.txt` 里的九条规则原文从用户手册的生成区读取,不另存副本。

## 发布说明模板

维护者发版时复制下面这段填写(12 §4.4)。没有内容的整节删掉,不要留空标题。

```markdown
# Synchain Vocal Balancer v{X.Y.Z} (Windows x64)

> SCVB 是一对配套插件(Input + Output),**必须同时安装、成对使用**;zip 里的第三个插件 SCVB Monitor 是**可选**的只读旁观窗口。

## ⚠️ 升级须知
<!-- 「三个插件一起升级」与「文档链接」两条每次都留(rc 与正式版同一句);其余有则填,无则删 -->
- **Input、Output、Monitor 三个一起升级,不要混装。** IPC 协议版本不同的两侧会拒绝互连;协议相同时虽然能连上,但新 Output 配旧 Input 做离线渲染,两侧的交接方式不同,人声可能被**双路叠加**(不升 IPC abi 的有意取舍,见 `docs/contract-changes/` 相应变更文档)—— 所以升级一律三个一起换。
- state abi:{旧}→{新},旧工程{可自动迁移 / 需手动重新分析}。**用本版保存的工程,拿到 state abi 更低的旧版本(含此前的内部测试包)里打开时会被拒载**:Output 显示「工程来自较新版本」横幅,Input 以默认值运行(没有横幅)。建议不要在旧版本里打开并保存这类工程。
  <!-- 首个公开版本填写时:当前 state abi = 6(abi 5→6 来自 SL-472 的 channels 配置落盘,J114 批准,变更文档 docs/contract-changes/20260927-sl472-channel-config-persist.md);发版前以 src/core/state/StateCodec.h 的 kCurrentAbi 为准 -->
- IPC abi:{旧}→{新},**必须同时升级 Input 与 Output**,混装会互不识别
- DSP 可闻变化:{有/无};有则说明旧工程重渲染会有什么差异
- 本说明里的文档链接固定在 `v{X.Y.Z}` 这个 tag 上,是这一版的手册。插件里的文档链接(设置页「文档」按钮、九条使用规则里的 DAW 兼容表地址)固定指向 `prod` 分支,`prod` 随每次发布(含预发布)更新:本版发布时它就是本版,所以现在打开的就是本版的手册;以后发了新版,这些链接打开的会是新版的手册,要看本版的请用本说明里的链接,或 zip 里 `INSTALL.txt` 的手册链接(同样固定在 `v{X.Y.Z}` 上)。

## 如遇问题如何回退
<!-- 每次都留。首个公开版本之前没有公开版本可回:第 2 步改成「装回你之前在用的版本(例如内部测试包)」,或只留第 1、3 步 -->
1. 关掉 DAW,删除 `C:\Program Files\Common Files\VST3\` 下的 `SCVB Input.vst3`、`SCVB Output.vst3` 与 `SCVB Monitor.vst3` 三个文件夹;
2. 到 [Releases 页](https://github.com/synchain-oss/scvb/releases) 下载上一版的 zip,核对 SHA-256 后照同样的步骤装回三个插件(三个一起换,不要混装);
3. **工程兼容性**:用本版保存过的工程,拿到 state abi 更低的旧版本里打开会被拒载(见上「升级须知」)。回退前先确认手上有一份用旧版保存的工程副本;建议不要在旧版本里打开并保存用本版保存过的工程。

## 本次更新
### ⚠️ 契约变更
### 新增
### 变更
### 修复
<!-- 直接从 CHANGELOG 对应版本节复制 -->

## 下载与安装
| 资产 | 说明 |
|---|---|
| `SCVB-v{X.Y.Z}-win64.zip` | 含 `SCVB Input.vst3`、`SCVB Output.vst3`(必装)与 `SCVB Monitor.vst3`(可选),都是完整 bundle 目录;解压前先解除锁定(见下),解压后把整个 `.vst3` 文件夹复制到 `C:\Program Files\Common Files\VST3\`;zip 根目录另含 `LICENSE.txt`、`THIRD-PARTY-NOTICES.md`、`LICENSES/`、`third_party/notices/`、`INSTALL.txt` |
| `SCVB-v{X.Y.Z}-win64.zip.sha256` | 独立校验文件(`sha256sum -c` 可直接用) |
| `package-summary.md` | 版本 / 文件名 / 大小 / SHA-256 / 发布日期 / 源码提交 / zip 内逐条目哈希 |

SHA-256(直接从 `package-summary.md` 复制,不要手抄):

    <zip 的哈希>

系统要求:Windows 10 1809+ / WebView2 Evergreen Runtime(通常已随 Windows 预装)

源码(GPL-3.0-or-later):本版对应的完整源码在 https://github.com/synchain-oss/scvb/tree/v{X.Y.Z}(Release 页下方 GitHub 自动附带的「Source code」压缩包是同一份),构建方法见 [README「从源码构建」](https://github.com/synchain-oss/scvb/blob/v{X.Y.Z}/README.zh-CN.md#从源码构建)。

<!-- 未签名时必填 -->
> 本项目未做代码签名(U13),浏览器或 Windows 可能提示「未知发布者」。先核对 SHA-256;**解压前**右键 zip → 属性 → 常规 → 勾选「解除锁定」→ 确定(或 PowerShell `Unblock-File .\SCVB-v{X.Y.Z}-win64.zip`);SmartScreen 拦下时点「更多信息 → 仍要运行」(浏览器里选「保留」)。zip 里的 `INSTALL.txt` 有同样的中英文步骤,分步说明也见[用户手册 · 安装](https://github.com/synchain-oss/scvb/blob/v{X.Y.Z}/docs/USER_GUIDE.zh-CN.md#安装)。你也可以自行从源码构建校验(见 [CONTRIBUTOR_ONBOARDING.md](https://github.com/synchain-oss/scvb/blob/v{X.Y.Z}/docs/CONTRIBUTOR_ONBOARDING.md))。

## 首次使用?
先读 **[九条使用规则](https://github.com/synchain-oss/scvb/blob/v{X.Y.Z}/docs/USER_GUIDE.zh-CN.md#硬约束)** —— 路由摆错会直接出静音。

## 验证
- pluginval strictness 5(CI,`--skip-gui-tests`):✅
- pluginval strictness 5 全量含 GUI(本地 Windows 11):✅
- Catch2 单测:{N} passed
- DAW 实测矩阵:见 [DAW_COMPATIBILITY.md](https://github.com/synchain-oss/scvb/blob/v{X.Y.Z}/docs/DAW_COMPATIBILITY.md)

## 完整变更
**Full Changelog**: https://github.com/synchain-oss/scvb/compare/v{上一版}...v{X.Y.Z}
```

> 模板里的链接文案统一写「**九条**」。这是唯一一处会同时出现在插件 UI、README、发布说明与官网的文案,写错一次就是四个面一起错。

> **模板里的链接必须是 pin 到 tag 的绝对 URL,别用仓库相对路径。** 这段文本的落地面是 **GitHub Release 正文**,那里没有「当前文件所在目录」这个上下文,`docs/USER_GUIDE.zh-CN.md#硬约束` 之类的相对链接不会解析到仓内文件;而且它们落在 ```markdown 围栏里,`markdown-link-check` 不提取围栏内的链接,**没有任何机检会替你发现**。即便相对链接能解析,它指的也是 HEAD 而不是这次发的 tag —— 用户下了 `v1.2.0` 却读到 dev 上已经改过的手册,是这套「唯一真源」链条里最后一处会漂的地方。`{X.Y.Z}` 本来就是模板里已有的占位符,填的时候顺手带上即可。这与第 8 步「SHA-256 不要手抄」是同一类要求:模板里就该填对。

## 分发渠道

- **权威产物来源**:GitHub Releases —— 单个 zip(三个 `.vst3`:Input / Output / 可选的 Monitor + `INSTALL.txt` + 合规文件组)+ 独立 `.sha256` + `package-summary.md`。三者都由 CI 产出,**Release 正文里的那个哈希是唯一权威值**。README 与用户手册目前只把用户指向 GitHub Releases。
- **官网下载页**:是用户入口之一。官网必须发布**同一份** zip 与 `.sha256`,并与 Release 正文的哈希逐字一致 —— 否则用户会被引到一条只验传输、不验来源的弱路径上。更新步骤见 `synchain-oss/release-kit` 的 `release-scvb` 手册。README 的安装小节目前只指向 GitHub Release,要不要加官网另议。

**为什么合并成一个 zip**:Input 与 Output 本来就配对使用,分开下载最常见的用户故障就是「只装了一个」;Monitor 跟它们同版本同一次发布,放进同一个 zip 也免得版本对不上。
