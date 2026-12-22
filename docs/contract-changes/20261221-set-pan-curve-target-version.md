# 契约变更说明 —— 20261221-set-pan-curve-target-version

> **状态:维护者 2026-12-21 批准(issue #272 的追加项 / SL-451),随 PR 挂 `status/frozen-contract`。**
> 批准内容:给 `setPanCurve` 加一个目标版本号参数;与当前激活版本不符时,引擎返回 `staleVersion`、什么都不写。

## 变更了哪个冻结契约

- [ ] docs/PARAMETERS.md(自动化参数)—— 不动。
- [ ] docs/IPC_CONTRACT.md(共享内存段名/布局)—— 不动。
- [ ] docs/STATE_SCHEMA.md(state schema)—— 不动。
- [x] docs/SCVB_CONTRACT.md(桥面契约:函数名 / 签名形态 / 事件名 / **载荷字段**)—— §1.17 `setPanCurve(points)` →
      `setPanCurve(points, v?)`;§5.6 `staleVersion` 的说明补一句来源;§7 manifest 的 `params` / `returns` 与 §8.1 的签名随之同步。
- [ ] tests/golden/(golden 快照)—— 不动。

## 变更内容

**缺陷**:`setPanCurve` 写「当前激活版本」,却不知道送来的点表属于哪一版。引擎切版本是同步的,界面要等 `scvb.state`
回声才知道。「切版本已发出、回声未到」时落地的提交,会把 V1 的曲线整表写进 V2。界面自己的版本号此刻也是旧的,
所以界面侧怎么比都比不出来。

**改法**:

- 参数:尾部加可选的 `v?: 1..2`,即点表**捕获时**的激活版本,与 §1.37 `previewPanCurve` 的 `v` 同义。
- 返回:传了 `v` 且与当前激活版本不符 → `{ok:false, reason:"staleVersion"}`;两版的 `pan_curve`、撤销栈、拖动预览都不动。
  `reason` 闭集不变(`staleVersion` 在 §1.37 已有)。
- `v` 传了但不合法(非整数 / 越界 / `null`)→ `badArg`,不退回「写当前版本」。
- 引擎的比对与写入在同一次持锁内完成。
- 界面(`curve-editor.js` 唯一的提交点)一律带上 `v`。

**为什么放在尾部、而不是照 `previewPanCurve(v, points)` 放在最前**:契约 §0.1 第 3 条禁止改既有函数的参数顺序,
那样要升 `contractVersion` 主版本。尾部可选参数按 J166a(`setOutputEnabled(on, opts?)`)算「只增」,
`contractVersion` 保持 `1.0`。

## 兼容性影响

- 既有工程、宿主自动化、新旧版本互通:无影响(state、参数、IPC 都没动;web 资源随插件二进制一起编译)。
- 不传 `v` 的旧调用形态行为不变。
- 用户可感知的变化:落在上述窗口里的那一次曲线编辑会被丢掉,界面回到已提交的曲线;以前是写进另一个版本。

## 验证

- C++:`tests/core/test_bridge_args.cpp`「parseSetPanCurveArgs」、`tests/host/test_host_harness.cpp`「HOST SL-451」。
- Web:`smoke-curve-editor.mjs` ⑥⑦、`smoke-pancurve-live-page.mjs` ⑤b、`smoke-undo-redo.mjs` ②b。

## 审批

- 维护者 2026-12-21 批准。
- PR 挂 `status/frozen-contract`。
