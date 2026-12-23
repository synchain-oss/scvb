# CLAUDE.md —— SCVB 协作规范

> 本文件是协作 agent 与外部贡献者的常驻法条。§0 安全铁律五条三仓逐字相同(真源 = 12 §2.1 / 06 §8.4)。

## 0. 基本约定

- 项目一句话:JUCE 8 + WebView2 的一对 VST3 插件(SCVB Input 装在人声轨、SCVB Output 装在人声总线),经共享内存做多轨人声的自动声像与电平平衡。
- 沟通语言:内部沟通用中文;**面向外部贡献者的 issue/PR 回复用对方使用的语言**。
- Git 提交身份:统一用 `DLsnows`,提交邮箱一律用 noreply / `synchain.ca` 域,**不得用个人邮箱**(U17)。对外联络邮箱只有一个:`contact@synchain.ca`。
- 签名证书 / 公证凭据:v1 **不做代码签名**(U13)。若将来引入,证书与凭据必须走 secret,绝不落盘明文、绝不进仓库(与 §0 安全铁律第 1 条同等强度)。

### §0 安全铁律

1. 任何 key/token 绝不明文入库,包括测试用的假 key(secret scanning push protection 会直接拒推)。
2. workflow 里引用 secret 只能用 `${{ secrets.X }}`;禁止 echo 到日志、禁止写进 artifact。
3. 新增第三方 action 必须 pin 到 40 位 commit SHA(注释写版本号便于 dependabot 升级);`@v2` / `@main` 这类可变 ref 一律不接受,org 白名单里的 `owner/repo@*` 通配不构成防护。
4. 【J20 安全禁令,ADR-011 v1 新增安全条款】任何 workflow 一律不得使用 `pull_request_target`。这不是"不推荐"、不是"审计过就能用"——本项目不接受逐版本审计作为豁免理由。fork PR 的 AI 审查只走方案 D(维护者 `/review` 显式触发,实现 = `.github/workflows/review-dispatch.yml`)或方案 C(workflow_run 两阶段,全程不 checkout PR 代码);其余情况 fork PR 只跑无 secrets 的构建/测试(J31)。机器检查:`grep -r pull_request_target .github/workflows` 零命中。
5. 所有消费仓库外部文本的自动化(review bot、release notes 生成等)的 prompt 末尾必须带「不可信数据声明」(06 §3.4 固定结尾)。

### 编码规范

- **新建的 `.cpp` / `.h` / `.js` 一律首行加 SPDX 头**(标识 `GPL-3.0-or-later`,U1 已定案;`web/js/juce/**` 为 JUCE 官方 helper 除外,由 `REUSE.toml` 声明 AGPL-3.0-or-later)。`scripts/check-spdx.ps1` 逐文件把关,缺头即 gate 红(06 §5.1 gate 3c)。

## 1. 分支模型与工作流程

- 默认主干 = `dev`。每个功能从最新的 `dev` 新开一条主支线 `feature/<名字>`,几个功能可以同时各有一条,不设唯一的长期主支线(ADR-013 v2.5 / J190)。子支线 `feat/<slug>` 从所属的主支线拉出(slug 可带任务编号,如 `feat/T03-ipc-ring`),PR 合回同一条;一张卡一条子支线一个 PR。
- `feature/v1` 是改规则之前的主支线,用到手上的工作合进 `dev` 为止,之后停用;新功能不从它开。脚本与 workflow 里写死的 `feature/v1` 到停用时再改,在那之前,跑本地门禁(`gates.ps1` / `check-changelog-drafts.mjs`)要设环境变量 `SCVB_CHANGELOG_BASE=origin/<PR 的 base 分支>`(子 PR 是所属的 `feature/<名字>`,直接进 `dev` 的是 `dev`),否则比的是 `origin/feature/v1`。
- 合并:子 PR 见 §3;主支线 → `dev`、`dev` → `staging` → `prod`、打 tag、改仓库设置只由维护者做。
- same-repo 只收 `feat/*` / `feature/*`(以及 `dependabot/*`)到 `dev`;子 PR(base=`feature/<名字>`)跑 review bot + **轻档 CI**(2026-09-02 [J96] 起默认不跑 `build-vst3`;**[SL-283] 起碰了 native 路径的子 PR 照跑全量**,纯文档 / 脚本 PR 才真的跳过,见 §4)。
- `branch-gate` 除分支命名外还承担两条断言:**DCO**(每个 commit 必须有 `Signed-off-by:`,内联 `gh api` 实现,不引第三方 action)与**冻结契约 path guard**(见 §5)。
- **fork PR 门禁政策(J31/J41,唯一政策)**:
  - fork → **任意分支名**(不要用 `dev`/`stage`/`staging`/`prod`/`feature/v1`/`feature/extraction`)→ PR 到 `dev`;开到 `staging` / `prod` 的 PR 不论来源一律红(这两个分支只收发版晋升 `dev` → `staging` → `prod`,J184,见 `docs/RELEASE.md`);
  - `branch-gate` 对开到 `dev` 的 fork PR **不 exit 1**,只校验 head 分支名不在上述长期分支名集合(防同名伪装晋升),**不强制 `feat/*` 命名**;换句话说 branch-gate 的命名规则**仅约束 same-repo 分支**;
  - fork PR 只跑**无 secrets** 的构建/测试(`build-vst3` / `format` / `branch-gate` / `compliance`),且需维护者批准 workflow run 后才开始跑;
  - 四个 review bot(`claude-review` / `deepseek-review` / `pr-agent` / `pr-agent-claude`)都带 `head.repo.full_name == base.repo.full_name` 条件(该条件现在写在中央 workflow `Synchain-oss/ci-workflows` 里),**仅 same-repo PR** 会自动跑,fork PR 一律不自动跑;
  - `source/external` label 由**维护者手工添加**(fork PR 的 `GITHUB_TOKEN` 只读,workflow 内加不了标签;**不要用 `pull_request_target` 绕**,见 §0 铁律第 4 条);
  - fork PR 的 AI 审查只走 §0 铁律第 4 条允许的两条路:**方案 D**(维护者评论 `/review` 显式触发 —— 本仓的默认实现,`.github/workflows/review-dispatch.yml`)或**方案 C**(workflow_run 两阶段,全程不 checkout PR 代码 —— 本仓未实现,保留为合规替代)。没有第三条路。
- commit 规范:`type(scope): 中文描述`,type ∈ {fix, feat, docs, chore, refactor, test, ci, style, perf, revert, harden};全部 `git commit -s`(Signed-off-by)。

## 2. 提 PR 前的本地 Gates

- 一律经 `pwsh scripts/gates.ps1`(06 §5.1 的 gate 1–8,另含十个子档:`3b` gitleaks、`3c` reuse lint + `check-spdx.ps1`、`3d` 设计盒真源、`3e` web smoke、`3f` 文档真源、`3g` IPC 契约文档对拍、`3h` 字体子集覆盖、`3i` 桥面/曲线/设计盒/native 路径/冒烟写法/预写条目对拍、`3j` 隐私、`3k` 字体保留名)。子档只增不减,以 `gates.ps1` 的 `Set-Gate` 为准。
- 三个档位:`gates.ps1` 全量(含 gate 8 真机 GUI pluginval)/ `-PluginOnly` 跑 gate 1–7 / `-Quick` 跳过 pluginval(gate 7/8)做快速回环。JUCE 路径经 `-JucePath` 传入(或环境变量 `JUCE_PATH`)。
- **本地 gates 与 CI 的生成器不同,不是等价关系**([J96] 起):CI 是 `Ninja Multi-Config` + sccache,本地 gate 4 默认用 CMake 在 Windows 上的默认生成器(Visual Studio)。两者会在不同的地方红 —— `add_custom_command` 漏声明的隐式依赖(MSBuild 靠工程内顺序兜住、Ninja 并行到炸)、生成物时序、PCH 行为。以前无所谓,因为 push→`feature/**` 每次都在 CI 上编一遍;那条触发撤掉之后,**Ninja 侧的错第一次被看见就是出包前那次 dispatch**。所以:改到 `CMakeLists.txt` / 构建脚本 / 依赖的 PR,**[SL-283] 起会自动照编**(这些路径都在 `NATIVE_RE` 里,不用再打 `ci/full`);想在本地先对一遍,就在 Developer Command Prompt 里跑 `pwsh scripts/gates.ps1 -Generator "Ninja Multi-Config"`(该参数默认空 = 保持旧行为;**不做自动探测**,`ninja` 在 PATH 上但 shell 里没有 vcvars 时会把所有人的 gate 4 一起变红)。
- 子 PR 至少 `-PluginOnly`;feature→dev 收口 PR 必须全量。**[J96] 之后这条从「建议」变成第一道编译门**:子 PR 默认不跑 `build-vst3`。**[SL-283] 起收窄**:碰了 native 路径的子 PR 在 CI 上照跑全量,所以「没有任何机器会看见」现在**只对纯文档 / 脚本子 PR 成立**(而那类 PR 本来也不该有编译错)。即便如此本地 gates 仍是第一道也是最快的一道 —— CI 那道要等十几分钟(2026-11 实测 Windows 约 17 分钟),而且它只在你碰了 native 路径时才醒。
- 并行 agent 必须各用独立 git worktree 与 `-BuildDir`;GUI pluginval 全局串行。
- **`gates.ps1` 是 Windows 专属。** macOS 侧没有本地一键门禁:每一道门都是 `build-macos.yml` 里的独立步骤,在 Mac 上的等价手动做法(编译、零警告、ctest、auval、pluginval、打包、`scvb_auhost`)见 [docs/build-macos.md](docs/build-macos.md)。
- **锁纪律([SL-277]/[J96] 拆锁,2026-09-02)**:`gates.ps1` 自己用一把命名互斥体 `Local\SCVB-ipc-tests` 串行**两段**:**gate 3e**([SL-301] 纳入——它起 6 个无头 Chrome,实测会把同机别人的 gate 6 拖红)与 **gate 6/7/8**;**两段分别持、之间放开**,所以 `3f..5`(含 configure/build)**不持锁**、可与别的 agent 并行。
  - 拆锁的理由:要互斥的是**跨进程共享内存段**(段名前缀 `SynchainSCVB.v1.` 全机唯一,ctest 的 ipc 套件与 pluginval 都会开同名段),而 configure/build 只动各自的 `-BuildDir`。旧做法把整条 gates 包进一把外部目录锁,连 20 分钟的编译一起串行,四个 agent 排队等一个人编译。
  - **调用方不要再在 `gates.ps1` 外面套目录锁** —— 那会把刚拆开的编译重新串起来。手跑 `ctest` / `pluginval`(不经 gates.ps1)时才需要自备互斥。
  - 互斥体是内核对象,进程被 kill 或崩溃时**必然**释放:没有 owner 文件、没有孤儿判定、也没有「等超时后覆写别人的锁」这条路径。
  - **只用 `Local\`,不设 `Global\` 降级**:`Global\` 创建失败的现实原因是已存在的同名对象 DACL 拒绝当前 token(提权终端先建、普通终端拿不到),一旦降级就变成两个进程各持一把不同的锁 —— 「以为有锁,其实没有」,正是本卡要根除的那类。同一用户登录会话下的多个 agent 终端用 `Local\` 就够。建不出来时**判负**(汇总表里多一行 FAIL),绝不静默继续。gate 8 的 GUI 互斥体同档。
  - **等锁 30 分钟封顶,拿不到就判负并跳过 6/7/8**:GUI pluginval 的 `--timeout-ms` 只管单个测试项,进程本身卡在模态框上时不受它约束,无上界的等待会让别的 agent 在「等待 Local\…」那一行之后零输出地挂几小时。超时或建不出互斥体时,6/7/8 **一概不执行**(该跑的记 FAIL、本档位本来就跳过的仍记 SKIP),整条 gates 以 1 退出 —— 无锁硬跑等于去抢隔壁持锁 agent 的共享内存段,让那一侧收到自己日志里查不到原因的假红。
  - 逃生口 `-NoIpcLock` 只在确认本机没有第二个 agent 时用;关掉它并行跑出来的红大概率是抢段,不是回归。

## 3. 评审规则

- 处理完所有 comment,不止 bot 的(D2);**子 PR(base 为主支线)在评论全部处理完、review 干净后由统筹合并,统筹可以是 AI agent(J190);进 `dev` 的 PR 由用户人工审核并亲自执行**。squash 合并时正文要带 `Signed-off-by:`,GitHub 不会自动加。分支保护按精确分支名配置,主支线里目前只有 `feature/v1` 有(`dev` / `staging` / `prod` 另有各自的保护);新开的 `feature/<名字>` 没有必需检查,有红叉或未解决的讨论 GitHub 也不拦,合并的人要自己确认两个 review bot 与 CI 都绿、讨论全部解决,碰了冻结契约的另按 §5 核。实施 agent 把 PR 做到「可以合」就汇报,不自己合并、不推主支线或别人的分支。

## 4. CI 三档与各 Workflow 触发范围

**CI 三档([SL-277]/[J96],2026-09-02 用户裁定;推翻 2026-08-19「所有 PR 跑完整 CI」)**

| 档  | 触发                                                  | 跑什么                                                                                                      |
| --- | ----------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| 轻  | 子 PR(base=`feature/**`)**且没碰 native 路径**        | `format`(clang-format / web-smoke / docs-truth)+ `compliance` + `claude-review` + `pr-agent-claude`(`pr-agent` 只在 PR → `dev` 运行;`deepseek-review` 只能手动触发)。**不跑 `build-vst3`。** |
| 轻+ | 子 PR **碰了 native 路径**([SL-283])                  | 上面全部 + `build-vst3`(2026-11 实测 Windows 约 17 分钟,缓存热时编译不到 1 分钟、大头是 ctest;mac 快档估计相近)。判定见 `detect-native` job                                        |
| 中  | 里程碑 PR(base=`dev`)、push→`dev`                    | 上面全部 + `build-vst3` + `branch-gate`(**不看路径**,里程碑 PR 的 Windows 一律全量;mac 两个 job 在 PR 上默认只在碰了 native 时跑**快档**,PR 带着 `ci/mac-full` 时不看路径、跑全档;push→`dev` 是 mac 全档,见下面「mac 两档」);PR → `dev` 另跑 `pr-agent`       |
| 重  | `workflow_dispatch`(input `ref`,要显式填;不填时仍是 `feature/v1`)  | `build-vst3` 全量 —— **出包前硬门**                                                                           |

> **成本口径**:`src/` `tests/` `cmake/` `web/` 覆盖了本仓绝大多数子 PR,所以**预计多数子 PR 会落在「轻+」而不是「轻」** —— [J96] 省下来的那笔,实际只剩纯文档 / 脚本 / `web-preview/` 那一档。这是 [SL-283] 有意换回来的:用一次 `build-vst3`(当时口径 7 分钟,2026-11 实测 Windows 约 17 分钟)买「动了 C++ 就一定编过」。看账单前先读这一句,别又翻一轮案。

- **出包流程硬规:出包(打 tag / 发 `release`)之前必须对目标 ref 手动 dispatch 一次 `build-vst3` 并全绿。** 命令:`gh workflow run build-vst3.yml --repo synchain-oss/scvb --ref <分支> -f ref=<分支>`(`<分支>` = 要出包的那条,两处都要显式填),然后 `gh run list --workflow build-vst3.yml -L 1` 看结果。没有这一次绿,不允许出包 —— push→`feature/**` 触发已撤,主支线上再没有别的机器编译证据。要取包也走这一次:preview artifact(`SCVB-VST3-win64-preview-<slug>-<sha>`)就由这次 run 产出,`<sha>` 是**真正被 checkout 的那个 commit**(`git rev-parse HEAD`),不是 `github.sha`。
  - **「全绿」管到哪几个 job**([B 线 M01] 起):这次 run 里还会有 `macos-build` / `macos-oop` 两路 mac job(dispatch 时 `macos-oop` 另加 macos-26)。Windows 出包看的是 `detect-native` 与 `build-and-validate` 两个 job 都绿:`gh run view <id> --json jobs --jq '.jobs[] | "\(.name) \(.conclusion)"'`。mac job 红按裁定「mac 失败不挡 Windows 发版」**不挡 Windows 出包**,但要记进发版清单,mac 包另走自己的门。`docs/RELEASE.md` 里凡说 `build-vst3` 全绿,都按这一条读。
  - **`--ref` 与 `-f ref=` 是两件事**:前者决定用哪份 workflow 定义,后者决定构建哪棵源码树。两者指向不同分支时,workflow 会读不到只存在于其中一边的钉版文件(`.juce-version` / `.pluginval-version` / `.sccache-version` / `.sccache-sha256`),第一步就带着这句解释报错退出(本卡实测踩过一次)。正常出包两者都填要出包的那条分支。
- **逃生口**:**子 PR** 打上 `ci/full` 标签即照跑 `build-vst3` 全量(job 的 `if:` 判标签,`on.pull_request.types` 含 `labeled`/`unlabeled`)。**[SL-283] 之后它的真实用途收窄了**:碰了 native 路径的子 PR 已经自动照编,所以这个标签剩下的用处是「**没碰** native 路径(纯文档 / 脚本 / `web-preview/`)但仍想手动编一次」。base=`dev` 的 PR **不吃**这个标签 —— 它每次 synchronize 本来就跑全量,标签再起一次只是在同一个 concurrency group 里排队重编;dev PR 想临时再编一次用 `workflow_dispatch`。**mac 另有自己的逃生口 `ci/mac-full`**,与 `ci/full` 互不相干(`ci/full` 不起 mac,`ci/mac-full` 不起 Windows),见下面 macOS 一条的「mac 两档」。
- **编译缓存**:`build-vst3` 用 `Ninja Multi-Config` + sccache(磁盘缓存 + `actions/cache` 跨 run 搬运)。换生成器不是审美选择 —— `CMAKE_<LANG>_COMPILER_LAUNCHER` 对 Visual Studio(MSBuild)生成器**无效**,不换就没有编译缓存。sccache 二进制**手动钉版下载**(`.sccache-version` + `.sccache-sha256` 两个单一真源),不走 marketplace action:org 的 action 白名单本来就不放行它,而且与 gitleaks 手动下载同一条纪律。每次 run 末尾打印 `sccache --show-stats`:缓存失效的形态是静默零命中(CI 照样绿,只是慢回改造前),不打印没人会发现。
- **org action 白名单**:本 org 只放行 GitHub 自家 action、`synchain-oss/*`,以及 `anthropics/claude-code-action@*` / `oven-sh/setup-bun@*` / `qodo-ai/pr-agent@*` / `softprops/action-gh-release@*`。**加任何别的第三方 action 都会让整个 run 直接 `startup_failure`** —— 没有 job、没有 check、没有日志,只有一句「workflow file issue」,很容易被误判成语法错。先考虑用 `run:` 步骤自己实现;确实需要新 action 时,由用户在 org 设置里放行后再用。
- **native 路径清单([SL-283],单一真源 = `build-vst3.yml` 的 `detect-native` 步里那条 `NATIVE_RE`)**:`src/` / `tests/` / `cmake/` / `CMakeLists.txt` / **`web/`** / `third_party/` / 四个钉版文件 / `build-vst3.yml` 自身 / 它调用的两个 mac reusable 配方 `build-macos.yml`、`macos-oop.yml`(B 线 M01)/ `scripts/package-macos.sh`(M01 预登记,M10 落地)/ 它调用的 `scripts/package.ps1` 与后者 dot-source 的 `scripts/lib/release-version.ps1`(B 线 M16:合规判据与版本解析的唯一真源,只改它们也要跑一遍 mac 打包冒烟;`scripts/` 其余仍是 non-native)。子 PR 碰到其中任一就照跑全量。
  - **`web/` 必须在清单里**,它不是纯前端:`cmake/ScvbWebAssets.cmake` 经 `juce_add_binary_data` 把 `web/` 编进插件二进制。文件名唯一性与 `EXTRA_DIRS` 是 **configure 期 `FATAL_ERROR`**,「页面真会去取的每个文件都进了包」由 **ctest 的 `test_web_assets_embedded`** 兜(第四层门禁)—— 这两道**都只在编译时才跑**。把 `web/` 判成「纯前端可跳过」,等于让这两道一次都不跑,而「资源没进包 = 空白窗口」这一类本仓已经栽过三次。`web-preview/`(浏览器预览)才是真的不参与构建。
  - 清单**只加不减**要谨慎:漏一条 = 改了它却没编,且是静默的。这条正则**有自己的门禁**:`scripts/check-native-paths.mjs`(docs-truth 里跑),做正反例断言 + **删除式验证**(逐个删掉正则的一个分支,都必须有正例变红)+ **两个引擎命中集合对拍**(CI 侧是 `grep -E`,门禁自己是 JS RegExp)。改 `NATIVE_RE` 时同步改那里的正反例清单 —— 只改正则不改用例,门禁会直接红给你看。
  - **新增顶层目录会当场红([SL-286])**:上面那几档保的都是「这条正则别被改坏」,保不住**另一个方向** —— 构建面长出一个正则没覆盖的新目录。比如将来加 `res/` 并让 CMake 消费它,**加它的那个 PR 自己一定会编**(它必然动 `CMakeLists.txt`),当场看不出问题;而此后**只碰 `res/` 的子 PR 静默判 native=false**。所以门禁还会穷举 `git ls-files` 的顶层条目,要求每一个都落进**三个归宿之一**:`NATIVE_RE` 的命中面、`check-native-paths.mjs` 里那张**显式** non-native 清单、或(天生混合的目录,如 `.github/`)`MIXED_TOP` + `MIXED_EXPECT`(混合条目连**命中集合**也逐条钉死,否则它就是个豁免口)。三处都不沾即判红,报错直接给出路。**加任何新的顶层目录/文件,都要在这三处之一登记一笔** —— 清单**不留通配兜底**,写成「其余都算 non-native」这道门当场退化成恒真。**边界要说清:这一档只兜顶层**,已在 non-native 清单里的目录**内部**长出构建边不在它能力内(典型形态:哪天 CMake `add_custom_command` 消费 `scripts/foo.py`,此后只改 `foo.py` 的子 PR 依旧静默 `native=false`)—— 别把它读成「不再静默漏编」的全称保证。
- **子 PR(base=`feature/**`)上还剩哪些机器门禁**:`format` 三个 job + `compliance` + `claude-review` 与 `pr-agent-claude` 两个 review bot(`pr-agent` 只在 PR → `dev` 运行;`deepseek-review` 只能手动触发),`build-vst3` **仅在碰了 native 路径或带 `ci/full` 时**跑(mac 两个 job 另认 `ci/mac-full`,见下面 macOS 一条),且**没有** `branch-gate` —— 后者只挂 pull_request→`dev` / `staging` / `prod`,不挂 `feature/**`,所以 **DCO(每个 commit 的 `Signed-off-by:`)与冻结契约 path guard 在子 PR 上一次都不跑**,要到 feature→dev 收口 PR 才第一次生效。改冻结契约的子 PR 别指望机器拦你。
  - 清单里还会多出一行 `detect-native`([SL-283]):它是 `build-and-validate` 的 **`needs` 前置**,不是新增的一道判据 —— 只回答「这个 PR 碰没碰 native 路径」,自己不断言任何东西;**判定逻辑**从不判红(算不出来就倒向「照编」)—— 但 job 本身仍可能因 checkout / runner / 超时而红,那时 `!cancelled()` 让 build 照跑。每个 PR 上都跑,十几秒(实测 6–8 秒)。**别把它读成多了一道门禁**,它只决定后面那道跑不跑。
- `build-vst3`(job `detect-native` → `build-and-validate`):pull_request→`dev` + `feature/**`(feature 侧留触发面有两个理由:**主要**是让 `detect-native` 有机会在子 PR 上做路径判定 [SL-283],**其次**才是 `ci/full` / `ci/mac-full` 两个逃生口有事件可挂;跑不跑由 job `if:` 决定)、push→`dev`、`workflow_dispatch`。`detect-native` 在这四条通道上**都跑**(非 pull_request 事件直接输出 `native=true` 直通),`build-and-validate` 靠 `needs` 接它的输出。[B 线 M01] 起另有两个 caller job `macos-build` / `macos-oop`(同样 `needs: detect-native`,分别调 reusable 的 `build-macos.yml` / `macos-oop.yml`):标签事件只认打上 `ci/mac-full` 那一次(起一次 mac 全档,不看 `detect-native`、不起 Windows),**tag 上一律跳过**(被 `release.yml` 调起时 mac 失败不挡 Windows 发版),都不是 required check。完整的 mac 流程说明由后续卡补进本节。`format` / `compliance`:pull_request→dev + `feature/**`,push→dev + `feature/**`(轻档照跑)。`branch-gate`(命名 + DCO + 冻结契约 path guard):pull_request→dev,以及发版晋升的 pull_request→`staging`(只收 `dev`)/ `prod`(只收 `staging`)(J184)。
- `compliance`(gitleaks + reuse lint + check-privacy + 设计盒真源):无 secrets,fork PR 同样跑。
- **四个 review bot 现在都是薄调用方**:`claude-review.yml` / `deepseek-review.yml` / `pr-agent.yml` / `pr-agent-claude.yml` 只保留本仓专属部分(前两者的 `focus` + `extra_prompt`,`claude-review.yml` 的 `model`,后两者的 `ignore_globs`(两份保持一致)与 `persistent_comments: false`(两路都每次推送发新评论)),真正的 workflow 在 `Synchain-oss/ci-workflows`(中央可复用 workflow),按 **commit SHA** 引用(行尾注释 `# v2.2.0`;§0 第 3 条与 docs-truth 的 SHA 钉住门禁不放行 `@v1` 这类可变 ref),升级中央版本 = 四处一起改 SHA。除 `claude-review` 的模型由调用方的 `model` 指定(现为 Opus 5.6)外,模型、工具边界、符号链接拒审、diff 预取、draft / fork / dependabot 与晋升 PR(`dev` / `staging` → `staging` / `prod`)跳过、并发组与超时都在中央,不在本仓。secret 由调用方逐个显式传入,只传该 workflow 用到的那一个(最小权限,不用 `secrets: inherit`)。
- `claude-review`:所有 base 分支(`dev` → `staging`、`staging` → `prod` 的晋升 PR 除外)、**仅 same-repo**(J31);`deepseek-review` **只剩 `workflow_dispatch` 手动触发**,不会自动跑,且保持 disable;应急时 `gh workflow enable "DeepSeek PR Review"` → Actions → DeepSeek PR Review → Run workflow → 填 PR 号(审查结论发成一条 PR 评论,问题写 `文件:行号`)→ 用完 `gh workflow disable "DeepSeek PR Review"`;`pr-agent` 只在 PR → `dev` 时运行:调用方触发器**不写 `on.pull_request.branches`**,base 过滤交给中央 workflow 的 job 级 `if`(`base_branches` 默认 `["dev"]`),子 PR 与 `staging` / `prod` 晋升 PR 上该 job 报 skipped —— 不用触发器过滤,因为 `feature/v1` 的分支保护把 pr-agent 列为必需检查,被触发过滤掉就不会产生 check run,PR 会一直等待。**检查名变了**:调用方 job id + ` / ` + 中央 job id,即 `pr-agent / pr-agent`、`pr-agent-claude / pr-agent`、`claude-pr-review / review`、`deepseek-pr-review / review`;`feature/v1` 的必需检查要对应改成 `pr-agent / pr-agent` 与 `claude-pr-review / review`。PR 若含被 git 跟踪的符号链接,`claude-review` / `deepseek-review` 拒审并判红(安全策略,理由见中央 `claude-review.yml` 前置步骤的注释);`claude-pr-review / review` 是 `feature/v1` 的必需检查,这类 PR 需要维护者本地人工审后处理。
- `pr-agent-claude`:维护者决定加的第二路 pr-agent,与 `pr-agent` 的 DeepSeek 交叉验证。调用同一个中央 `pr-agent.yml`,`provider: anthropic`(Claude Haiku 5.5)、`reasoning_effort: xhigh`,走 org 级 secret `CLAUDE_API_KEY_FOR_PR_REVIEW`,按量计费。**所有 base 都跑**(`base_branches: ["*"]`,子 PR 也跑)、**仅 same-repo**,`dev` → `staging`、`staging` → `prod` 的晋升 PR 由中央跳过。`secondary_on_bases: ["dev"]`、`describe: false`、`review_labels: false`、`persistent_comments: false`:它不改 PR 正文、不打标签、每次推送发新评论;`pr-agent.yml` 也设了 `persistent_comments: false`(持久模式会改最新一条带 pr-agent 标记的评论,不管是哪一路写的),所以两路在 `dev` 上互不覆盖。触发器同样**不写 `on.pull_request.branches`**。检查名 `pr-agent-claude / pr-agent`,与 `pr-agent / pr-agent` 不同名,**不是必需检查**,也不要加进 `feature/v1` 的必需检查。
- `review-dispatch`:维护者评论 `/review` 显式触发 —— 这是 §0 铁律第 4 条**方案 D** 的实现,也是本仓目前给 fork PR 做 AI 审查的**默认通道**(铁律允许的另一条是方案 C 的 workflow_run 两阶段,本仓未实现)。它**没有**迁到中央(中央 workflow 只接 `pull_request`,不接 `issue_comment`),因此自带一份 prompt 与 `claude_args`(放在 `Assemble prompt and claude_args` 步的 env 里),不再用 yq 从 `claude-review.yml` 里读;改 `claude-review.yml` 的 `focus` / `extra_prompt` 时要手动同步它。
- `release`:push tags `v*` 触发:`verify-tag`(tag ↔ `project(SCVB VERSION)` 一致性门禁,`-rc.N` / `-beta.N` 对应同一个 X.Y.Z、草稿都勾 pre-release;`v0.0.0-test` 仅作演练)→ 调用 `build-vst3`(构建 / ctest / pluginval)→ `scripts/package.ps1` 把三个 bundle 与合规文件打成 zip + `.sha256` + `package-summary.md` → **草稿** Release(发布由维护者手动)。[B 线 M16] 起并行一路 mac:`build-mac`(调 `build-macos.yml` 的 release 档,全部 mac 门禁绿后用 `scripts/package-macos.sh` 按 tag 版本打包)→ `release-macos`(needs Windows 的 `release`,把 mac 的 zip / `.sha256` / `package-summary-macos.md` 补传到同一个草稿,并把标题补成「(Windows x64 · macOS arm64 beta)」);Windows 的 `build` / `release` 不 needs 任何 mac job,mac 红了草稿照样只有 Windows 三件、标题保持「(Windows x64)」。流程见 `docs/RELEASE.md`。
- **macOS job(B 线;`build-vst3` 一条末尾的「完整的 mac 流程说明由后续卡补进本节」指的就是本条)**:
  - **两个 reusable 配方**:`.github/workflows/build-macos.yml`(`build-and-validate-macos`,`macos-15` arm64:构建三个插件的 VST3 + AU、first-party 零警告、ctest 十二条(PR 上默认的快档只执行其中七条,见下面「mac 两档」)、auval、pluginval、残段门、打包冒烟;超时 75 分钟,两档共用)与 `.github/workflows/macos-oop.yml`(`scvb-auhost`:测同一个 run 里 `macos-build` 上传的 bundle)。二者**只有 `on: workflow_call`**,不新增任何事件触发。
  - **三个 caller**:`build-vst3.yml` 的 `macos-build`(调 `build-macos.yml`)与 `macos-oop`(`needs` `macos-build`,调 `macos-oop.yml`),以及 `release.yml` 的 `build-mac`(调 `build-macos.yml` 的 release 档,见上面 `release` 一条)。前两个在非标签事件上认 `detect-native` 的路径判定(`native != 'false'`)**或** PR 带着 `ci/mac-full`,标签事件只认打上 `ci/mac-full` 那一次,tag 上跳过(`macos-oop` 不重抄这些判据,只看 `macos-build` 跑没跑);**不继承** Windows `build-and-validate` 的「base=`dev` 的 PR 一律全量」与 `ci/full` 逃生口,所以 dev 收口 PR 上若 `detect-native` 判 non-native,Windows 照编而 mac 两个 job 显示 skipped,打 `ci/full` 也拉不起 mac —— 要跑 mac 就打 `ci/mac-full`(或用 `workflow_dispatch`)。
  - **mac 两档(快档 / 全档)**:`build-macos.yml` 的输入 `host-tests`(布尔,默认 `true`)只决定 ctest **执行**哪几条,别的步骤两档一样。**全档**十二条全跑,整个 job 实测 45–50 分钟,其中 host 四片 + `scvb_host_sched_tests` 约 32.5 分钟;**快档**这五条照样核「恰好登记一次」与用例数下限,登记的命令行也原样加 `--list-tests` 空跑一遍,只是不执行,其余七条与 pageZoom 探针 / auval / pluginval / 原生缩放接线门 / 残段门 / 打包冒烟 / 上传 / `macos-oop` 一样不少,整个 job 估计约 12.5–17.5 分钟,加上 `macos-oop` 约 14–19 分钟,与 Windows 持平(全档加上 `macos-oop` 约 46–51 分钟)。pull_request 默认快档;push→`dev`、`workflow_dispatch`、`release.yml` 的 `build-mac`(不传 = 默认 `true`,步骤 0 另核 release 档必须是 `true`)以及带 `ci/mac-full` 的 PR 是全档。哪一档写在 job summary 的工具链表、ctest 那一步的步骤名与日志的 `::notice::` 里(两档各出一条,title 是 `mac CI full tier` / `mac CI fast tier`)。Windows 的 ctest 不带 `-R`,跑 `build-and-validate` 的 PR 上照跑不分片的 `scvb_host_tests` 与 `scvb_host_sched_tests`,快档省掉的只是 mac 那一份 —— mac 专属的问题(主要是计时类)要到全档才看得见。push→`feature/**` 不触发 `build-vst3`,所以子 PR 合进 `feature/<名字>` 之后,mac 上的 host 套件下一次执行是出包前那次 dispatch、里程碑 push→`dev`、tag,或某个打了 `ci/mac-full` 的 PR;想在合并前就看到 mac 全档,给 PR 打这个标签。
  - **`ci/mac-full` 标签**:打上即起一次 mac 全档(`macos-build` + `macos-oop`),**不看** `detect-native`、**不起** Windows,base 是 `dev` 还是 `feature/**` 都认(dev PR 也吃,它们平时同样只有快档;到 `staging` / `prod` 的晋升 PR 不触发 `build-vst3`,那里要 mac 全档用 dispatch);之后 PR 带着它的每次 synchronize 都是 mac 全档(纯文档改动也跑);摘掉不起任何 job,之后回到快档;别的标签(bot 的 `Review effort N/5` 等)永远不起 mac。**打上与摘掉它的 run 单独占一个 concurrency 组**(组名多一段 `-mac-full`,见 `build-vst3.yml` 的 concurrency 注释),与 PR 的 run 并行、互不取消、互不顶替:PR 正有 run 在跑时打上它,mac 全档立刻起,不用等,也不会被别的标签事件顶掉;推完提交马上打上或摘掉,也不会顶掉推提交那个还在排队的 run;之后推提交、摘掉标签都不取消已经起了的标签 run(摘掉只顶掉 `-mac-full` 组里还在排队的那个;起了的跑完起跑时的那个 commit,旧 commit 的结果不要了就 `gh run cancel` 手动取消)。标签事件的 `cancel-in-progress` 仍是 `false`,重打一次就多跑一遍 mac 全档:前一个标签 run 还在跑时,后一个在 `-mac-full` 组里排队,再来一个就顶掉排着的那个(顶上来的同样是全档)。别靠反复打标签「刷新」。建 PR 时就带上它(`gh pr create --label`)也不丢全档:opened 与 labeled 不在一组,谁也不取消谁,标签 run 一定是 mac 全档;只是 opened 的 run 也照自己的规则跑 mac(gh 建完 PR 才另调接口加标签,opened 的 payload 多半没有它,native PR 就多跑一份快档;payload 已带上则多跑一份全档)—— 想省这一份就 PR 开好之后再打,并看 job summary 的 `mac CI tier` 一行是不是 full。**dev PR** 上还有一层:任何标签事件(含 bot 的 `Review effort N/5`,也含它)的 run 都会在同一个 head SHA 上多留一条 skipped 的 `build-and-validate`,而它是 dev 的 required check、GitHub 把 skipped 当作通过,可能盖住 Windows 的红(按 GitHub 的规则推断,本仓尚未实测到;打上、摘掉 `ci/mac-full` 的 run 不等 PR 组里在跑的 run 跑完,这条 skipped 可能在 Windows 还没跑完时就出现)—— 合并 dev PR 前看最近一次跑过的 Windows 结论;Windows 红着时要 mac 全档,用 dispatch 而不是打标签。
  - **tag 守卫**:`macos-build` / `macos-oop` 的 `if:` 带 `!startsWith(github.ref, 'refs/tags/')`,所以被 `release.yml` 经 `build-vst3.yml` 调起时它们一律 skipped;一次 tag push 里 `build-macos.yml` 只由 `build-mac` 跑一次。
  - **`macos-26` 只在 `workflow_dispatch` 时加入** `scvb-auhost` 的矩阵(同一份 bundle,`macos-build` 只在 `macos-15` 上编);PR 与 push 只跑 `macos-15`。
  - **`scvb_auhost`**(`tests/macos/auhost/`,独立 CMake 工程,不链 JUCE)是二进制级调度宿主,真 component × 进程内 / 进程外 × LS-1 / LS-4;它取代了 M01 的 `auhost-spike` job。
  - mac job **都不是 required check,红了不挡 Windows 出包**(见上「出包流程硬规」);但 mac 红要记进发版清单。本地怎么跑见 [docs/build-macos.md](docs/build-macos.md),发版里的 mac 部分见 `docs/RELEASE.md`。
- 成本纪律:runner 就低不就高;按量计费的 review bot 克制使用,不设为 required。

## 5. 冻结契约变更规范

**四份**冻结文档(`docs/PARAMETERS.md` / `docs/IPC_CONTRACT.md` / `docs/STATE_SCHEMA.md` / `docs/SCVB_CONTRACT.md`)与 `tests/golden/` 的任何改动都必须:① 先获用户明确批准;② 用 `docs/contract-changes/TEMPLATE.md` 写一份变更文档到 `docs/contract-changes/<YYYYMMDD>-<slug>.md`,**与改动放在同一个 PR 里**;③ 挂 `flag/frozen-contract` 标签。机器强制 = `branch-gate` 的「冻结契约 path guard」——它逐字检这五个路径,缺变更文档即 exit 1(`.github/workflows/branch-gate.yml`)。

`docs/constitution/` 下三份宪法原文是**只读副本**,只能随 `masterPlan/constitution/` 同步,不得就地编辑;`pwsh scripts/check-constitution-sync.ps1` 比对 sha256。

## 6. 环境与依赖

- JUCE(版本见 `.juce-version`)、CMake ≥3.22、MSVC 2022(静态 CRT `/MT`)、WebView2 SDK(NuGet,版本常量在 `CMakeLists.txt` 的 `WEBVIEW2_VERSION`)+ WebView2 Evergreen Runtime、pluginval(版本见 `.pluginval-version`)、Catch2(仅测试目标,由 `tests/CMakeLists.txt` 的 FetchContent 钉版拉取)、clang-format 18.1.8(J38 钉死)、gitleaks(版本见 `.gitleaks-version`)、`reuse`(pipx)。
- **macOS 侧依赖(B 线)**:runner `macos-15`(Apple Silicon)+ 镜像自带的 Xcode(Apple clang / libc++;`macos-oop` 的 `scvb-auhost` 另在 dispatch 时加 `macos-26`)、CMake ≥3.22、Ninja(镜像自带,缺了 `brew install ninja`)、JUCE(同一个 `.juce-version`,浅克隆锁 tag)、pluginval 的 macOS 版(`pluginval_macOS.zip`,版本同一个 `.pluginval-version`,下载后做版本身份断言)、系统自带的 `auval` / `ditto` / `xattr` / `lipo`、`pwsh`(`scripts/package-macos.sh` 的合规预检与 ctest 上界检查需要)。构建目标固定 `arm64` + `CMAKE_OSX_DEPLOYMENT_TARGET=11.0`,唯一真源是根 `CMakeLists.txt`,**不要在命令行或 workflow 里另传**。mac 构建**没有** sccache(无编译缓存)。不需要 WebView2:mac 界面走系统的 WKWebView。逐条命令见 [docs/build-macos.md](docs/build-macos.md)。
- **仅 CI 侧的构建依赖**([J96] 起):Ninja(runner 镜像自带,缺了回退 choco)与 sccache(版本见 `.sccache-version`,校验和见 `.sccache-sha256`)。本地 gates **不需要**这两个 —— 默认仍走 CMake 的默认生成器;只有显式跑 `-Generator "Ninja Multi-Config"` 复现 CI 时才要,且要在 Developer Command Prompt 里(见 §2)。
- **可选依赖:无头 Chrome / Edge**(T46 起)。`web-preview/tests/smoke-*-page.mjs` 这几套(经 CDP 驱动真页面:Monitor 投影面、Output 过期提示面、Output 分布图补间面)用得到,**没装不算失败** —— 该套回退出码 **2**,`scripts/gates.ps1` 的 Gate 3e 与 CI 的 web-smoke job 都把 2 记成 SKIP / `::warning::` 而不判红(理由写在那两处的注释里:web-smoke 是 required check,为一个可选依赖判红会卡住仓库里每一个 PR)。**[SL-297] 另有退出码 3 = 「浏览器在,但这一次没起来 / 没连上」**(spawn 失败或 CDP 端口没在预算内开出来)——**同样不判红**,但 gates 打的是 `[FLAKY-SKIP]` 并**单独计数进汇总标签**、CI 出的是措辞不同的 `::warning::`。两档必须分开读:把「装着浏览器、这一次没跑成」当成「没装浏览器」,会让一次瞬时超时**无声地**抹掉整套判据而汇总照写全 PASS(SL-293 多轮 gates 实测撞到三次)。装了才跑得到「页面真的执行起来」那一层断言 —— node 侧的其余各套都不执行页面 JS,建议装。
- **版本单一真源纪律**:`.juce-version` / `.pluginval-version` / `.gitleaks-version` / `.sccache-version` / `.sccache-sha256` **五个**文件是各自版本(与校验和)的唯一真源,workflow 与 `scripts/*.ps1` **一律从文件读**,不得写版本号字面量。这条纪律的价值在于清单是穷举的 —— 漏记一个,就等于给「再写一个版本号字面量」开了口子;新增钉版依赖时**必须**同时加到这里。这份清单在 `build-vst3.yml` 的 "Resolve pinned versions" 步里有一份**副本**(那里四个,不含 build 侧用不到的 `.gitleaks-version`),用于 dispatch 时前置校验;两处要一起改,只改这里会让 dispatch 旧 ref 退回裸 `Cannot find path`。
- 构建流水线不需要任何 secret(06 §3.1);review bot 用 secret(`CLAUDE_CODE_OAUTH_TOKEN` / `OPENCODE_GO_API_KEY_FOR_REVIEW` / `CLAUDE_API_KEY_FOR_PR_REVIEW`)。`OPENCODE_GO_API_KEY_FOR_REVIEW` 是**仓库级** secret(不是 org secret):2026-10-18 起**原先走 DeepSeek 直连的两个 bot**(`deepseek-review` / `pr-agent`)改经 OpenCode Go 网关(`https://opencode.ai/zen/go`),key 由 OpenCode 控制台签发,旧的 `DEEPSEEK_KEY` 停用。`claude-review` 仍用 `CLAUDE_CODE_OAUTH_TOKEN`(订阅 OAuth,非按量 key),不经网关。`pr-agent-claude` 用 **org 级** secret `CLAUDE_API_KEY_FOR_PR_REVIEW`(Claude API 按量 key),直连 `api.anthropic.com`,不经网关。四个 bot 的 secret 都由调用方 workflow 显式传给 `Synchain-oss/ci-workflows`(见各文件 `secrets:` 段)。

## 7. 冻结契约铁律

1. `docs/PARAMETERS.md` —— **123 个**自动化参数(我方声明数;宿主可见 **124**,JUCE VST3 wrapper 会自动合成一个 bypass —— 一切余量计算按 124 口径,Ableton Live 的 128 上限只剩 4,**预算封顶**)的 ParamID / index / 顺序 / skew 永久冻结。禁止:增删参数、改 ParamID 字符串、改 index 顺序、改 versionHint。允许:改显示名、改默认值(需变更文档 + CHANGELOG 醒目标注)。新需求一律走 state(非自动化)。
2. `docs/IPC_CONTRACT.md` —— 段名前缀 `SynchainSCVB.v1.` 与每个 header 前两字段(magic/abi)永久冻结。布局改动 → `abi+1` 且段名升 v2,新旧不互认。所有跨进程字段 `std::atomic` + `static_assert(is_always_lock_free)` + offsetof 布局校验;缓存行 64B 对齐。
3. `docs/STATE_SCHEMA.md` —— state chunk 带 `abi` 字段。读到高版本 → 拒载并提示升级(不得静默丢数据);读到低版本 → 走迁移函数升格。任何 schema 变更必须同时提供迁移函数与其单测。`setStateInformation` 处理不可信字节:长度/范围字段必须先校验再用于分配或索引。
4. `docs/SCVB_CONTRACT.md` —— JS↔C++ 桥契约(v1.0 已冻结)。函数名 / 签名形态 / 事件名 / 载荷字段只增不改:新增走 §9 的变更流程,**不得改名、不得改既有字段语义、不得删**。机器门禁 = `node scripts/check-bridge-parity.mjs`(比对 C++ 常量表 / mock 后端 / 契约文档三者的名字集合);桥函数不得由实施卡单方发明,必须先进契约。

## 8. 实时线程规则

`processBlock` / 音频回调内禁止:堆分配/释放、任何锁、文件/网络/日志 I-O、抛/捕获异常、调用 MessageManager / beginChangeGesture 系列、任何阻塞等待。允许:预分配缓冲上的定长运算、`juce::ScopedNoDenormals`、无锁 SPSC 环(acquire/release)、`std::atomic`(必须 `is_always_lock_free`)。gesture 三段式只在消息线程(25Hz Timer);音频线程只发布 playhead 快照(SPSC)。段间过渡走 ramp(默认 80ms,ADR-010);失准语义:缺口→该轨该块静音+警告计数,绝不静默出错。

## 9. 双 target 共享代码规范

- 任何被 Input 与 Output 同时使用的代码,必须落在 `src/core/`(scvb_core 静态库)。
- `src/input/` 与 `src/output/` 之间禁止互相 `#include`。
- scvb_core 不得链接 `juce_audio_plugin_client`,不得引用 `AudioProcessor`;必须能离线 Catch2 单测。
- 配置类数据的唯一真源在 Output state(ADR-004);Input 端不得自建副本作为真源。

## 10. UI / WebView 规范

web 资源经 `juce_add_binary_data` 嵌入;JS↔C++ 契约真源 = `docs/SCVB_CONTRACT.md` + `src/input/InputBridgeApi.h` / `src/output/OutputBridgeApi.h`(**不存在** `WEB_UI_CONTRACT.md` 或 `ScvbApi.h`,见到这两个名字一律按笔误处理,不要据此再造第二份桥契约);缩放走「web 固定设计盒 + CSS zoom + setSize 同步 + 10 秒确认防呆」;`web-preview/` 的 mock 桥必须与真桥同契约,契约改动要同时改两侧。
**同契约不够 —— 时序也要同形**(SL-357):mock 的**状态回声默认异步**,写的回执先到、`scvb.state` 后到一拍(250ms = 4Hz 一帧),并按 `staleFullEchoEvery` 每 N 次写插一帧**过期的全量帧**(默认 4,可用 URL `?staleFullEvery=` 覆写:`1` = 每次都插,判据格用它取确定性;`0` = 关掉)。同步与否**只由 `caps.syncStateEcho` 一个开关决定** —— 别再引入第二个「看起来在控时序」的 cap:SL-357 里 `slowStateEcho` 就是这么变成死开关的,翻它一格都不红,靠反向删除式才照出来。理由:同步 mock 会让「写完立刻读 store」的产品代码永远绿,到真桥才炸 —— 用户 v5.6.7 报的「第一下只出横幅、第二下才弹窗」就活在那个差里,而当时没有任何一套冒烟拦得住。
写冒烟时:**写完要等那一帧再断言**(轮询到条件成立,见 `web-preview/tests/lib/await-state.mjs`),**不要写死 `sleep(N)`**(把判据钉在 mock 当前的延迟常数上,常数一改或机器一慢就偶发红),**也不要拿 `scenario=sync-state-echo` 把红的用例弄绿** —— 那等于把这一套退回「preview 看不见真桥时序」的老状态。逃生口只给「那一格测的就是同步语义本身」的极少数用（今天只有 `applied-echo-drop` 一例，格旁写明理由）。

**用户可见硬约束文案的单一真源**:九条硬约束要落到 markdown ×4(`docs/USER_GUIDE.md` / `docs/USER_GUIDE.zh-CN.md` / 两份 README 的 Quick start)+ i18n ×3(`web/shared/i18n.js` 的 `guide.rule1..9`,zh/en/fr)共 **7 处**。唯一真源 = `docs/USER_GUIDE.zh-CN.md` 的 `#硬约束` 小节,另外 6 处由 `node scripts/gen-hard-rules.mjs` **生成**。**禁止在任何位置手抄**;提交前跑 `node scripts/gen-hard-rules.mjs --check`(哈希比对,不一致即非零退出)与 `node scripts/check-i18n.mjs`(三语 key 全等)。UI 引导页只负责展示与「不再显示」持久化,不得自己写条目文本。

## 11. 标签

词表的唯一真源是 [.github/labels.json](./.github/labels.json),各标签的判据见[组织标签标准](https://github.com/synchain-oss/ci-workflows/blob/main/labels/README.md)。不要在 GitHub 上临时新建词表外的标签。

- agent 开 issue:恰好一个 `type/` 加一个 `prio/`,不打 `status/needs-triage`(它只用于还没分拣的外来 issue)。评审里留到以后做的意见,开 issue 时另加 `source/review`。
- PR 同样恰好一个 `type/` 加一个 `prio/`,有关联 issue 时沿用它的。给 dev PR 打任何标签(建 PR 时带上也算)都会多出一条 skipped 的 `build-and-validate`(§4),所以合并前看最近一次**真正跑过**的那条结论;推提交后十秒内不要打标签。
- `flag/frozen-contract` 只表示触及冻结契约(§5),不代表已批准,批准后也不摘;等维护者批准期间另加 `status/needs-decision`,批准后摘掉后者。`branch-gate` 不读标签,只认变更文档。
- `docs/contract-changes/` 与 `docs/validation/` 里带日期或版本号的旧文档、已冻结的 `docs/SCVB_CONTRACT.md` 仍写改名前的 `status/frozen-contract`,不改。
