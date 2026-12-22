# ADR-013 · 分支与任务命名(三仓库)

> 状态: 冻结
> 最后更新: 2026-12-22(对应 constitution/ADR.md v2.5)
> 真源: 镜像自 docs/constitution/ADR.md(ADR-013 拆分)

> 本文件由 `docs/constitution/ADR.md`(仓内只读副本,sha256 由 `scripts/check-constitution-sync.ps1` 断言)逐条拆分;改动须走修宪流程,不得单独改本文件。

- **主支线(v2.5/J190)**:每个功能从最新的 `dev` 新开一条 `feature/<名字>`,几个功能可以同时各有一条;不设唯一的长期主支线(`feature/v1`、`feature/extraction` 不再是固定名称)
- **子支线(v2.5/J190)**:`feat/<slug>`,从所属的 `feature/<名字>` 拉出,做完提 PR 合回同一条;slug 可以带任务编号(如 `feat/T03-ipc-ring`)
- **谁来合(v2.5/J190)**:子支线的 PR 处理完所有评论、review 干净后,可以合进所属的 `feature/<名字>`,AI agent 也可以合;`feature/<名字>` → `dev` 与之后的各级晋升只由维护者合并。仓库现在允许 `feat/*` 直接提 PR 到 `dev` 的,照旧允许。打 tag、改仓库设置只由维护者做
- 任务编号 `T01…`,由 07-execution-plan 统一分配;Bridge 抽取仓任务 `B01…`,CLI 仓 `C01…`,主仓善后 `M01…`
- commit 规范沿用 `type(scope): 中文描述`

## 修订历史(摘自 constitution/ADR.md)

- **[J17→ADR-013]** 任务命名空间增 **O**(org/共享基建);编号分配权在 07-execution-plan(已行使,其映射表为准)。
- **[J13→ADR-013]** feature 主支线命名按仓库语义:SCVB=`feature/v1`,Bridge/CLI=`feature/extraction`。
- **[J39→ADR-013 附注]** required checks 宪法化:dev required=构建+测试+人审;bot 非 required(U8 可改)。**[J49 口径限定(2026-08-11)]**:「人审」指 D2 的用户人工审核与 merge 动作(由 `required_conversation_resolution: true` + 用户亲自 merge 承载),**不得**配置 `required_approving_review_count`——GitHub 不允许 PR 作者 approve 自己的 PR,单人 org 下会令所有 PR 永久无法合并(06 §7.2 的「关键坑」)。将来有第二位维护者时再开启 approval 强制。
- **[J42→ADR-013]** B/C 线主支线 `feature/extraction` 在各线首任务(仓库脚手架)创建,后续任务 base 于它。
- **[J190→ADR-013 改写]** 分支条由「feature 主支线:`feature/v1`;子支线:`feat/<TASK-ID>-<slug>`」一条改为「主支线 / 子支线 / 谁来合」三条:
  每个功能从最新的 `dev` 各开一条 `feature/<名字>`,可以几条并行;子支线 `feat/<slug>` 从所属主支线拉出、PR 合回同一条,review 干净后可以合,AI agent 也可以合;
  `feature/<名字>` → `dev` 与之后的晋升、打 tag、改仓库设置只由维护者做。标题追加「v2.5/J190 改写分支条」。
- **[J190 取代 J13、J42]** 上文 v1 修订节的 [J13→ADR-013] 一条(SCVB=`feature/v1`,Bridge/CLI=`feature/extraction`)与 v1.1 补充的 [J42→ADR-013] 一条(B/C 线后续任务都 base 于 `feature/extraction`)
  不再是现行规则;两条原文按「不改历史」保留。ADR-014 标题里的「全部在 feature/v1 下」说的是当时的 spike,同样保留。
- **过渡**:scvb 现有的 `feature/v1` 继续用到手上的工作合进 `dev` 为止,之后停用;新功能不再从它拉分支。
