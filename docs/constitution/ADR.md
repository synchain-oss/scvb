> 本文件是 masterPlan/constitution 的仓内只读副本，改动须走修宪流程（sha256 同步由 scripts/check-constitution-sync.ps1 断言）。
# SCVB 架构决策记录(ADR)——P1 宪法,起草文档不得与之矛盾

状态:**v2.5**(2026-12-22,J190 修宪:ADR-013 的分支条改写 —— 每个功能各开一条 `feature/<名字>`,不再写死 `feature/v1` / `feature/extraction`,并写明子支线由谁合;其余条款一字未动,见文末 v2.5 修订节;v2.4 = 2026-10-16,J186 修宪:新增发布平台 macOS arm64(Apple Silicon,最低 macOS 11)与 Audio Unit(AU)格式,首批 macOS 产物为 beta;ADR-001 增「发布格式与平台」条、ADR-011 增 macOS 工具链与质量门,三插件目标 / PLUGIN_CODE / BUNDLE_ID / 123 参数面 / ADR-001a 三铁律一字未动,见文末 v2.4 修订节;v2.3 = 2026-09-30,J183 修宪:ADR-001a 表「0 自动化参数」一格的 bypass 一句订正 —— JUCE wrapper 合成的 bypass 宿主可以自动化,它不占的是 123 的预算、不是「自动化位」;三条铁律与断言一字未动,见文末 v2.3 修订节;v2.2 = 2026-08-31,J95 修宪:ADR-009 澄清「上报段响度」与「平衡归一化基准」是两件事,正文一字未动、只追加修订节;**本状态行当时漏升,2026-09-28 补升**,见文末 v2.2 修订节后的补记;v2.1 = 2026-08-25,J81 修宪:ADR-001 两插件 → 三插件,新增只读监视目标 SCVB Monitor;正文已就地改写;历史修订节见文末;裁决依据 plan/adjudications.md)。起草 agent 如认为某条有误,在自己文档末尾「对宪法的异议」一节提出,**不得**silently 偏离。GitHub org = `synchain-oss`。

依据:masterPlan/decisions.md(D1-D8)+ research/01~10 报告。

---

## ADR-001 插件形态:三个插件目标 + 共享核心库(CMake 四主目标)(v2.1/J81 改写;v2.4/J186 增补发布格式与平台)
一个仓库,CMake **四个主目标**:`scvb_core`(静态库:DSP/分析/IPC/状态/版本引擎,可离线单测)、`SCVB Input`(VST3)、`SCVB Output`(VST3)、**`SCVB Monitor`(VST3,[J75]/J81 新增:纯只读监视器)**。JUCE 一个 target 一个插件,不做单插件双模式(用户会同时开十几个实例,双模式易误操作)。
- PLUGIN_CODE:Input=`Scvi`,Output=`Scvo`,**Monitor=`Scvm`**(Snb1 已被 Bridge 占用;厂商码统一 `Snch`)
- BUNDLE_ID:`com.synchain.scvb.{input,output,monitor}`
- PRODUCT_NAME:"SCVB Input" / "SCVB Output" / **"SCVB Monitor"**(显示名带 Synchain 由厂商列免)…最终名在 05/UI 文档定,插件码/bundle id 冻结
- 打包产物由 2 个 `.vst3` 变 **3 个**(`build.ps1 -Target` / `gates.ps1` gate 7/8 的 bundle 允许表与计数 / `build-vst3.yml` 计数同步 2 → 3)
- **发布格式与平台(v2.4/J186)**:Windows x64 发布 **VST3**(三个插件,与上同)。**macOS arm64(Apple Silicon,最低 macOS 11)新增 VST3 + Audio Unit(AU),首批 macOS 产物为 beta**:同一 CMake 目标加 `AU` 格式(`FORMATS VST3 AU`),**不新增主目标**,三插件目标 / PLUGIN_CODE / BUNDLE_ID 不变,AU 沿用同一 PLUGIN_CODE 与厂商码。macOS 产物未签名、未公证(用户自行 xattr);不支持 Intel / Rosetta / GarageBand;**Logic 未实测、不作支持承诺**;**不做 AAX**。**AU 三元组冻结**:`aufx Scvi Snch`(Input)/ `aufx Scvo Snch`(Output)/ `aufx Scvm Snch`(Monitor),首个含 AU 的公开发布后不可改;**AU 参数 ID 与 VST3 同源**:由 ParamID 字符串散列派生(`JUCE_FORCE_USE_LEGACY_PARAM_IDS=0`、`JUCE_USE_STUDIO_ONE_COMPATIBLE_PARAMETERS=1`,两宏由根 CMakeLists 一处给出),与 123 参数面同一冻结点;回归判据 `tests/core/test_au_param_ids.cpp`。

### ADR-001a Monitor 三铁律(v2.1/J81 入宪正文)

**SCVB Monitor 是纯只读监视器**,以下三条为**宪法级**约束,实施不得以任何理由偏离;违反即回退。

| 铁律 | 落实 | 断言 |
|---|---|---|
| **0 自动化参数** | 无 `AudioProcessorValueTreeState`,不调 `createParameterLayout`;宿主自带 bypass 由 JUCE wrapper 合成,不占 123 的预算(它在 VST3 里带 `kCanAutomate` 与 `kIsBypass` 两个标志,宿主照样能自动化它;v2.3 / [J183] 订正原句「不占自动化位」) | `getParameters().isEmpty()` + `getBypassParameter()==nullptr` |
| **音频直通(逐样本按位相等)** | `processBlock` 对 buffer **什么都不做**;`isBusesLayoutSupported` 只接受进出一致的 mono/stereo,故无需补清尾声道 | `memcmp` **按位**比对(非近似):mono/stereo × {1,64,512} 块长 × 含 0/−0/非规格化/极值的样本,外加连续 200 块无累积 |
| **对任何共享段零写入** | registry 只经 `openExistingReadOnly` 探测;viz 只经 `VizPlane::attachReadOnly()`;**不 claim InputSlot/OutputSlot、不碰 ctrl 段** | 段不存在时 Monitor 跑完一轮**段仍不存在**(只读方绝不建段);写方发布一帧后 Monitor 跑 50 块音频 + 12 拍 [M],段内容 `memcmp` 一字未变,写方 `foreignThreadWrites()` 恒 0 |

推论(不另立条款,但实施须知):Monitor **不注册 InputSlot/OutputSlot、不 claim 任何组**,对既有注册表/心跳/接管/看门狗机制**零改动**;其 state 与 Input state **完全同形**(`group_id` / `ui.scale` / `ui.language`,`channel_id` 恒 0 且不参与语义),复用既有 `InputState` 的 CFGS payload 布局,**无新 chunk、无新字段、无新 abi**。组切换走**只读专用**路径(释放旧句柄 + 换组,**不 attach、不创建**)—— 复用写方的 `changeGroup()` 会让「新组还没有写方」变成「我来建一个空段」,正好破坏第三条铁律。

## ADR-002 路由架构(=D5,细则)
- Input 插在人声轨最后一个推子后插槽:捕获 → 写共享内存 → 向下游输出**静音**(保住 DAW 依赖图排序)
- Output 插在总线第一格:按自身 block 的时间线区间从各 channel 环形缓冲读取 → 每轨 gain/pan → 求和 → 替换总线输入
- 人声轨必须保持 DAW 路由指向该总线(用户手册红字;Output 检测不到对应时间线数据时 UI 警告)
- Output 不向 host 报告额外 latency(对齐靠时间线寻址,不靠 PDC);Input 报告 latency=0
- 多 Output 实例:registry 里 channel 归属唯一,第二个实例抢占同一 channel 时 UI 警告并只读
- 失准语义:缺口→该轨该块静音+警告计数;重叠→取时间线正确者

## ADR-003 声道语义:v1 支持 mono 与 stereo 源(v2.0/J57 改写)
- Input 检测轨道布局:mono 轨捕获单通道;**stereo 轨捕获/转发双通道**(IPC 环 interleaved,channels=1|2)
- Output 总线固定 stereo;mono 源经 equal-power pan 摆入 L/R;**stereo 源用 dual-pan+width 模型**(L/R 各自 equal-power pan:pan 参数=弧中心,每轨 width 参数=张开度,width=0 收成 mono;**不用 M/S 拉宽**,避极性反转)
- 特征提取按 BS.1770 多通道求和;stereo 轨参与音量平衡按 J64 近似(求和能量+摆位理论分布)

## ADR-004 参数布局:自动化参数全部在 Output(冻结顺序;v2.0/J59 改写)
- 自动化参数共 **123 个**:全局 3(width/ms_balance/lead_select)+ 15 轨 × 2 版本 × (Pan+Vol+Width+Freeze)= 120。详见 params-v0.md v2.1,ID/顺序冻结点=首个公开 rc(J21),全部 versionHint=1
- 宿主可见 124(+bypass,J02);Ableton Live 128 上限余 **4(J65 后预算封顶)**;**绝对禁止再加自动化参数**,新需求一律走 state
- 引擎 write 仅打印 30 条(15 轨×pan/vol,J63);width/ms_balance/lead_select 可被用户自动化但引擎不打印(host 恒权威)
- Input 无自动化参数;channel id / 输入端配置全在 state
- 曲线编辑器、阈值、分段灵敏度、优先级、主唱锁、配对、每轨 auto 开关、采集/输出开关、version 选择:全部 state(非自动化)
- 配置类数据的唯一真源在 **Output state**(大脑);Input state 只存 channel id + UI 偏好。优先级等即使在 Input UI 上显示/可调,实际读写的是 Output 的值(经控制面 IPC)

## ADR-005 版本系统:内部曲线是真身,参数是打印头
- 分析结果 = 每版本每轨的时间线分段曲线(pan/vol),存 Output state
- 90 个轨道参数是可自动化面;其中 30 条(pan/vol)兼为"打印头"(J63),width 类 host 恒权威:输出开关 ON 时引擎按播放位置把当前版本曲线值经 gesture 写到参数(供 DAW write 录制);OFF 时参数忠实跟随 host(读 DAW 自动化)
- version 复制 = state 内曲线+配置复制,零 gesture、零自动化污染
- `version_active` 为非自动化 state(否则会被 write pass 自录进自动化)
- DSP 取值仲裁:输出开关 ON → 引擎值直接进 DSP(参数只是对外打印);OFF → host 参数值进 DSP

## ADR-006 自动化写入
- gesture 三段式(beginChangeGesture/setValueNotifyingHost/endChangeGesture),**只在消息线程**(**25Hz** Timer——2026-08-26 由 50Hz 减负:冻结车道去冗余重写+值未变不写,宿主同步往返减 ~90%,P0-A 卡死缓解;gesture 重开必写首点保平直线落点);音频线程只发布 playhead 快照(SPSC)
- 推荐用户用 DAW 的 Write/Latch;文档标注各 DAW 已知坑(Cubase 车道位置、REAPER 关 GUI 不写、Pro Tools 循环只录第一遍等,见 research/08)
- host echo 防回环:写入期间忽略参数回调对引擎的影响(引擎为源);写入结束后参数回归 follow 语义

## ADR-007 采集:存特征不存音频
- 特征流(per-hop,hop=10ms@48k):K-weighted mean-square + peak;VAD 存连续后验(阈值离线可调,无需重采集)
- 采集开关 ON 且 transport 播放时才写入;按时间线寻址合并(重播覆盖同区间,新数据优先)
- 持久化分层:分段/区间/2 版曲线+配置(≈几百 KB)进 state;特征流压缩后默认内嵌 state,超 8MB 转 sidecar 文件(sessionGUID 自生成,存于 state;sidecar 放系统应用数据目录)
- 局部重采集/重分析:按(轨道 × 时间区间)为单位失效与重算,**绝不触碰其他区间已有结果**;分析结果数据结构按轨道独立分段列表组织

## ADR-008 VAD 与分段
- v1:K-weighted 能量域双阈值 + 滞回 + hangover + 前后 padding,默认宁多勿少,阈值/灵敏度用户可调可实时预览(因为存的是连续特征)
- 分段:能量谷检测 + 最小段长 + 换气容忍;用户手动改边界后该段标记 manual,自动重分析不覆盖 manual 边界(除非用户显式要求重识别)
- v2 升级路径:Silero VAD(ONNX,MIT)作精确模式,不进 v1

## ADR-009 响度度量
- 段响度 = 段内 ungated K-weighted 积分响度(EBU Tech 3341:M/S 本身不 gating)
- K-weighting 自研(两个 biquad,系数来自 BS.1770),libebur128(MIT)作为测试对拍参考,不进运行时依赖
- 所有平衡计算在线性能量域做(O(N) 算术)

## ADR-010 Pan 数学
- equal-power pan(sin/cos),Output 内部实现,与宿主 pan law 无关(前提:人声轨与总线的宿主 pan 保持居中,文档写明)
- 期望宽度 = 几何角度缩放(把分配角乘以 width 系数),**不用 M/S 拉宽**(width>1 会对幅度声像源造成极性反转,见 research/07)
- pan 角度域增益曲线:x=pan 角[-100,+100],y=gain dB;点类型 bell/shelf/cut 三种,带 Q;实现按 EQ 曲线插值同构
- 自动分配:规则槽位生成(主唱锁中、成对对称、优先级高→角度大、中心可分配)+ 匈牙利指派;L/R 平衡用 ρ=cos(2θ) 杠杆闭式解迭代 3-5 次(research/07)
- 段间过渡:在段边界(停顿/换气)切换,默认 ramp 80ms(可调),避免可闻跳变

## ADR-011 技术栈与质量门
- JUCE 8.0.8 / CMake ≥3.22 / C++17 / **Windows:MSVC 静态 CRT(对齐 Bridge);macOS:Apple clang,arm64,`CMAKE_OSX_DEPLOYMENT_TARGET=11.0`(v2.4/J186)**
- UI:JUCE WebView(**Windows:WebView2 静态 loader;macOS:系统 WKWebView**),纯 HTML/CSS/JS,复用 Bridge 的资源嵌入+resource provider+native function 桥模式与缩放机制(web 固定设计盒 + CSS zoom + setSize 同步 + 10 秒确认防呆)
- 浏览器预览:复刻 web-contract 模式(mock 桥后端),axe-core 可跑无障碍检查
- 单测:Catch2 测 scvb_core(VAD/分段/响度/分配/曲线插值全部离线可测);pluginval strictness 5(--skip-gui-tests)进 CI;macOS 同强度:pluginval strictness 5 对三插件 × VST3 / AU 两格式共 6 次(v2.4/J186;具体清单以 `build-macos.yml` 为准)
- clang-format(仓库带 .clang-format,风格对齐 Bridge 现状);/W4(MSVC)+ -Wall -Wextra -Wpedantic;**macOS 同用 -Wall -Wextra -Wpedantic,Apple clang 一方源码零警告**(v2.4/J186)
- IPC 结构体:static_assert 布局与 lock-free;所有跨线程原子 std::atomic
- **macOS 质量门(v2.4/J186)**:mac CI job 跑 clang 一方零警告构建、ctest(12 条)、`auval -v aufx <Scvi|Scvo|Scvm> Snch` ×3(判负)、`auval -strict -v` ×3(单列,**只记录、不判负**;注:pluginval strictness 5 对 `.component` 自带的 auval 子项跑的正是 `-strict`,所以 `-strict` 实际已随 pluginval 入门)、pluginval strictness 5 共 6 次(3 插件 × VST3 / AU,判负)、Output GUI pluginval 一次(**只记录、不判负**)、`scvb-auhost` 验证(进程内 / 进程外两种)、打包冒烟;门禁清单以 `build-macos.yml` 为准。**mac job 失败只提示、不阻塞 Windows 出包**(发布流程中 macOS 产物为 beta 附件,Windows 产物按原门禁出)。Windows 现有门禁(gate 1-8)口径不变。

## ADR-012 SCVB 仓库结构(骨架)
```
scvb/
├── CMakeLists.txt          # 顶层:core + input + output 三 target
├── src/core/               # scvb_core:dsp/ analysis/ ipc/ state/ engine/
├── src/input/              # Input 插件(Processor/Editor)
├── src/output/             # Output 插件(Processor/Editor)
├── web/                    # WebView UI(input/ output/ shared/ fonts/)
├── web-preview/            # 浏览器 mock 预览(复刻 web-contract 模式)
├── tests/                  # Catch2
├── scripts/                # build.ps1 一键构建等
├── docs/                   # 架构/契约/DAW 指南/发布
└── .github/workflows/      # build-vst3 / review bots / branch-gate
```

## ADR-013 分支与任务命名(三仓库)(v2.5/J190 改写分支条)
- **主支线(v2.5/J190)**:每个功能从最新的 `dev` 新开一条 `feature/<名字>`,几个功能可以同时各有一条;不设唯一的长期主支线(`feature/v1`、`feature/extraction` 不再是固定名称)
- **子支线(v2.5/J190)**:`feat/<slug>`,从所属的 `feature/<名字>` 拉出,做完提 PR 合回同一条;slug 可以带任务编号(如 `feat/T03-ipc-ring`)
- **谁来合(v2.5/J190)**:子支线的 PR 处理完所有评论、review 干净后,可以合进所属的 `feature/<名字>`,AI agent 也可以合;`feature/<名字>` → `dev` 与之后的各级晋升只由维护者合并。仓库现在允许 `feat/*` 直接提 PR 到 `dev` 的,照旧允许。打 tag、改仓库设置只由维护者做
- 任务编号 `T01…`,由 07-execution-plan 统一分配;Bridge 抽取仓任务 `B01…`,CLI 仓 `C01…`,主仓善后 `M01…`
- commit 规范沿用 `type(scope): 中文描述`

## ADR-014 前置 spike(实施最前,fail-fast,全部在 feature/v1 下)
- S1 路由可靠性:最小 Input/Output 对,Reaper/Cubase/Live/Studio One × 实时/离线渲染,验证时间线对齐与静音通路排序假设
- S2 自动化写入:123 参数骨架 + gesture 写入,同矩阵验证 write/latch 录制与回读
- S3 WebView 承载力:一页 30+ 控件 + 曲线画布 + 波形渲染的帧率/内存
- S4 状态体量:满配 state(2 版曲线+特征内嵌)save/load 完整性与速度
任一 spike 失败 → 停下修正架构再继续(S1 失败的备选:预选 F2「仅分析+建议表 CSV 导出+Input 就地 gain」,详见 11-risks §4 与裁决 J25)

---

# v1 修订(2026-08-10,统稿裁决,编号对应 plan/adjudications.md)

- **[J12→ADR-002 实质修订]** Input 检测不到健康 Output 时输出**直通**(80ms ramp + 5s 滞回防抖),仅在连接健康时静音。消除「无 Output=全轨静音」事故面;S1 增加该切换的验证项。
- **[J14→ADR-011/014]** 增补:pluginval 双插件对偶场景「对端缺席时不阻塞不崩溃」为 S1 测项与常规 CI 关注点。
- **[J15→ADR-014]** 停线粒度:S1 失败=停 T 线并 48h 内完成兜底选型;S2 失败=按 DAW 分 Tier 降级(Cubase 单独决策);S3/S4 失败=局部停(UI/state 域)。
- **[J16→D2 补充]** spike 产物:报告 merge 进 docs/spikes/;验证代码放 spikes/ 目录,对应正式任务完成时删除。
- **[J17→ADR-013]** 任务命名空间增 **O**(org/共享基建);编号分配权在 07-execution-plan(已行使,其映射表为准)。
- **[J13→ADR-013]** feature 主支线命名按仓库语义:SCVB=`feature/v1`,Bridge/CLI=`feature/extraction`。
- **[J18→ADR-009]** libebur128 对拍口径:M(400ms)+ungated,禁用 global gated。
- **[J19→ADR-011]** 测试层增补 L1:双进程 IPC 契约测试(用例见 10-validation §2)。
- **[J20→ADR-011/新安全条款]** 禁止使用 `pull_request_target` 向 fork PR 暴露 secrets;此为三仓库 CI 安全禁令。
- **[J22→ADR-001 澄清]** 「三目标」指三主目标;juce_add_binary_data 资源目标与 scvb_tests 等辅助目标不违宪。
- **[J28→D2 澄清]** branch-gate:v1 即启用 dev 来源规则(仅接受 feature/*),prod/stage 规则待发版引入。
- **[J08→ADR-005/006 观察项]** S2 显式观察「输出开关 ON + 宿主 Read 模式」行为;异常则增补非 gesture 试听档(纯 state 字段,不动 81 参数)。
- **[J25→ADR-014 清理]** 删除 v0 中「要求用户手动对齐」备选表述(无可操作含义)。

## v1.1 补充(2026-08-10,R1 补裁,编号见 adjudications.md R1 补充裁决)

- **[J32→ADR-002]** J12 切换协议:5s 滞回仅作用于 静音→直通 方向;直通→静音在确认健康后立即 80ms ramp;Output 置 mask 位后延迟 ≥200ms 再注入(或等 Input muted 确认位);S1 增双路叠加验证项。
  - **[J95①→ADR-002 补:非实时(离线渲染)分支]**(2026-08-31 用户批准)上述**时间窗与 ramp 全部只对实时路径有效**。宿主经 `setNonRealtime(true)` 宣告离线渲染时,两侧改为**同块交接**:Output 一经判定该轨 `online` 即**当块**置 `injectMask`(不等 muted 确认位、不计 200ms),Input **逐块**读 `connected_mask` 同块静音(无 80ms ramp、无滞回)。理由:200ms 与 5s 都是**墙钟**量,而离线渲染的音频时间线跑在墙钟前面 N 倍,同一窗口会吃掉 N 倍样本 —— 实测折合墙钟恒为一拍 [M] ≈40ms,而时间线静音 5x→0.128s / 48x→2.13s / 122x→4.69s(SL-254,用户离线导出前约 10 秒全静音 ≈250x;1.7x 近实时那档为 0,故实时反相可完美抵消)。**⛔ 不得只把 Output 侧闸门改成样本计**:Input 的静音时刻同样由 [M] 驱动、同样随倍速变晚(实测 48x 下第 264 块才静音),单改一侧会让注入远早于静音 ⇒ 数百块**双路叠加**,对 null test 与静音同样致命且更隐蔽(它是响的,不是哑的)。离线渲染是确定性的、且不存在「双路进录音」的实时风险,故同块交接不违反本条原始意图;**S1 的双路叠加验证项仍只约束实时路径**。**非实时分支豁免的仅是时间窗与 ramp,不豁免健康前提**:`isHealthy()` 的全部条件(claim 存活、slot 为 kSlotActive、心跳不陈旧、mask 位)在非实时下同样必须整体满足——mask 位可能在 Output 释放后残留(释放路径不清 mask),只读 mask 一位会把「无 Output」渲染成整条静音,正是 [J12] 立条要消除的事故面。
- **[J31/J41→ADR-011 安全条款扩展]** fork PR 统一门禁:review bot 仅 same-repo PR;fork PR 只跑无 secrets 构建/测试;branch-gate 仅约束 same-repo 分支命名。
- **[J37→ADR-012]** 仓库骨架补开源必备文件:LICENSE、.clang-format、.gitignore、.gitattributes、CLAUDE.md、CONTRIBUTING.md、CODE_OF_CONDUCT.md、SECURITY.md、.github/ISSUE_TEMPLATE(12 §1.1 八件套为准)。
- **[J38→ADR-011]** clang-format 版本钉 **18.1.8**,CI 与本地同版本。
- **[J39→ADR-013 附注]** required checks 宪法化:dev required=构建+测试+人审;bot 非 required(U8 可改)。
  **[J49 口径限定(2026-08-11)]**:「人审」指 D2 的用户人工审核与 merge 动作(由 `required_conversation_resolution: true` + 用户亲自 merge 承载),**不得**配置 `required_approving_review_count`——GitHub 不允许 PR 作者 approve 自己的 PR,单人 org 下会令所有 PR 永久无法合并(06 §7.2 的「关键坑」)。将来有第二位维护者时再开启 approval 强制。
- **[J42→ADR-013]** B/C 线主支线 `feature/extraction` 在各线首任务(仓库脚手架)创建,后续任务 base 于它。
- **[J34→ADR-008]** segments 语义字段改 origin+locked(见 params v1.1)。

## v1.2 补充(2026-08-10,收口后裁决)

- **[J45→ADR-002]** 「人声轨最后一个推子后插槽」措辞修订为「**人声轨插件链最后一格**」(多数宿主无推子后插槽概念);「推子 0 dB」仅为 null test 可比性前提(10 文档),非产品要求;逐宿主插槽位置指南归 DAW_COMPATIBILITY 文档。
- **[J47→交互真源确认]** 分段微调的松手档语义以 05 §1.4/§2.3 为唯一真源(300ms 防抖自动应用,仅 origin=auto 未 locked;PRINT/分析中抑制)。

---

# 修宪流程(P4 成文,G7;此前 P1-P4 实际运转的机制归拢)

1. **提案入口**:实施 agent 发现宪法有误 → 在 PR 描述单列「对宪法的异议」(代码仍按现行宪法写,不等修宪——07 §5.4 既有约定);调度者(Fable)收敛异议。
2. **裁决人**:技术类由 Fable 裁决;涉及用户既定决策(decisions.md D 系)或产品形态的转用户(进 user-decisions)。
3. **编号**:裁决续接 J57 起,记入 plan/adjudications.md(编号+来源+事项+A/N/C/U+说明)。
4. **落地清单**(一次修宪必须全做):①改 constitution/ 原文并升版本号(修订节追加,不改历史);②同步三仓 `docs/constitution/` 只读副本(sha256 随之更新,`check-constitution-sync.ps1` 才能过);③更新 plan/INDEX.md 口径行;④受影响的计划文档/任务卡同步(修订记录留痕);⑤通知在跑的 agent(经 progress.md 阻塞原因列或直接消息)。
5. **版本历史**:masterPlan 已本地 git 化(P4/G14),每次修宪一个 commit,message 带 J 编号。

---

# v2.0 修订(2026-08-11,用户审阅后变更,J57-J61;首次按「修宪流程」执行)

- **[J57→ADR-003 改写]** v1 **支持立体声源**:Input 检测 stereo 轨→捕获/转发双通道(IPC 环 channels=1|2);Output 对 stereo 源用 **dual-pan+width** 模型(L/R 各自 equal-power pan,pan 参数=弧中心,每轨 width 参数=张开度,width=0 收成 mono;**不用 M/S 拉宽**,避极性反转);特征提取按 BS.1770 多通道求和。「真立体声延后 v2」的原限制作废。
- **[J59→ADR-004 改写]** 参数布局 v2.0:**2 版本 × 15 轨 × (Pan/Vol/Width) + 全局 width/ms_balance/lead_select = 93 声明/94 宿主可见**(Live 余 34);versions 4→2(ADR-005 的曲线真身/打印头/复制语义不变,仅版本数减半);轨道数 10→15(IPC registry 15 slots、UI、槽位算法同步)。
- **[J58→新增语义]** `lead_select` 全局自动化参数(0=遵循分析,1-15=强制该轨实时居中,其余轨不重分布);与分析期 `lead_lock`(逐段)双层;`lead_vol_exempt` 为**独立**每轨选项,不与任何 lead 机制强制关联(用户澄清)。
- **[J60→ADR-010 补充]** 自动分配:每轨 `participate_in_auto_pan` 开关(stereo 默认 false/mono 默认 true);参与的 stereo 轨以**中心点**入槽位分配(不区间化);全部轨参与 L/R 音量平衡(stereo 按实际双通道能量)。**[J83 修订,2026-08-26]** 默认档改「未显式设置一律参与」:检测值 source_channels 来自宿主总线布局而非素材声道(mono 素材放 stereo 轨即报 2),J60 前提不成立;是否排除由用户逐轨显式开关决定。
- **[J61]** 连锁修订:ipc 升 v1.4(15 slots/stereo 环);01/02/03/04/05/07/10/11+HANDOFF 按 J57-J60 修订。

# v2.1 修订(2026-08-25,J81 修宪并批)

- **[J81h→ADR-001 改写]** 主目标 2 插件 → **3 插件**:新增 `SCVB Monitor`(VST3,`PLUGIN_CODE=Scvm`,`com.synchain.scvb.monitor`),纯只读监视器。授权来源已齐备(J75 用户裁决「新增同仓第三 VST3 target SCVB Monitor」+ 01 文末 J75 注记 + 05 文末 J75 节 C),缺的只是落到 ADR 本体 —— **J22 的豁免管不到它**:J22 只把 `juce_add_binary_data` 资源目标与 `scvb_tests` 等**辅助**目标排除在外,第三个 `.vst3` 是**主**目标。标题措辞取「三个插件目标 + 共享核心库(CMake 四主目标)」以保 J22「三目标 = 三主目标」的原语义不被推翻。来源:PR #94 `docs/contract-changes/20260825-monitor-target.md`。
- **[J81i→ADR-001a 新立]** Monitor **三铁律**(0 自动化参数 / 音频直通逐样本按位相等 / 对任何共享段零写入)入 ADR 正文,连同各自的落实方式与断言口径。理由:三条都是「一旦破了就再也发现不了」的性质(直通用近似比对会漏掉非规格化差异;零写入用注释承诺等于没有承诺),写进宪法才有回退依据。
- **[J81 连带]** ADR-004 的「参数布局:自动化参数全部在 Output」**不受影响** —— Monitor 0 参数,123 参数面逐字不动(params-v0 v2.3 §一 有显式零变动声明);ADR-002 的注册表/心跳/接管语义**不受影响** —— Monitor 不参与其中任何一项。
- **[J81 连带]** ADR-011 的质量门:pluginval strictness 5 与 CI 构建计数由 2 目标扩到 3 目标;`build.ps1 -Target` 增 `Monitor`。
- **[J81 记录]** 本次修宪同批升 `ipc-contract-v0.md` v1.5 → **v1.6**(ctrl 广播区正式布局 + viz 段)与 `params-v0.md` v2.2 → **v2.3**(state ui/analysis 组增补 + state 容器 abi 1→2 + 123 零变动声明)。三件同一个 commit、同一个 J 编号,依「修宪流程」第 4 条落地清单五项执行。`setVersionName` 的撤销归属另立 **J82**。

# v2.2 修订(2026-08-31,J95 修宪并批)

- **[J95②→ADR-009 澄清]** 区分**上报段响度**与**平衡归一化基准**两件事:
  ① 正文第一条「段响度 = 段内 ungated K-weighted 积分响度」界定的是**上报口径 L_seg**,
     不随 `analysis.loudness_mode` 变化(J18 对拍口径同样不变);
  ② **平衡归一化基准** z 由 `analysis.loudness_mode` 选择 —— `kw_integrated`(默认)
     = `mean(kw)`,与本次修订前逐位相同;`rms` = `(mean(√kw))²`;`peak_dbfs` = `max(peak)²`。
     三档**均为线性能量量**,故正文第三条「所有平衡计算在线性能量域做(O(N) 算术)」
     **不受影响、继续完整适用**。
  依据:SL-252 定谳 —— 设计稿「第二响度指标」条注明本设置「影响分析时的段间响度归一化
  基准;改后需重分析」,而实现从未把它接进引擎(`PipelineConfig` 无该字段),三档结果恒等。
  用户 2026-08-31 拍板走 A 案(切档→重分析→pan/volDb 真变;默认档逐位不变)。

> **状态行补记(2026-09-28)**:J95 修宪([J95②a] 定为「只加不改」)时追加了上面这一节,文首状态行却仍停在 v2.1,与「修宪流程」第 4 条 ①「改原文并升版本号」不符。本次只把状态行补升为 v2.2 并补上 J95 的摘要(v2.1 的原描述整句保留);**各 ADR 正文与各修订节一字未动**,不另升版本号。仓内变更文档 `docs/contract-changes/20260928-adr-status-line-v2.2.md`。

# v2.3 修订(2026-09-30,J183 修宪)

- **[J183→ADR-001a 措辞订正]** 三铁律表「0 自动化参数」一格的「落实」列原写「宿主自带 bypass 由 JUCE wrapper 提供,不占自动化位」,
  改为「由 JUCE wrapper 合成,不占 123 的预算」,并注明宿主照样能自动化它。依据 JUCE 8.0.8(仓内 `.juce-version`)的 VST3 wrapper 源码
  `modules/juce_audio_plugin_client/juce_audio_plugin_client_VST3.cpp`:插件的 `getBypassParameter()` 为 `nullptr` 时,wrapper 自建一个
  `AudioParameterBool`(ID `byps`)并追加到导出的参数表末尾(VST3 要求 bypass 必须导出);它的参数信息带 `kCanAutomate`
  (`AudioParameterBool` 默认可自动化)与 `kIsBypass`。所以宿主能自动化它,「不占自动化位」不对;它不占的是插件自己声明的参数的预算
  (Output 的 123 个 —— params-v0 §一「宿主可见 124」本来就把它算在内)。
- **零变动面**:本文件在本节之外只改两处 —— 状态行、ADR-001a 表这一格的「落实」列;三条铁律本身、这一格「落实」列的其余内容、
  「断言」列(`getParameters().isEmpty()` + `getBypassParameter()==nullptr`)、其余两格、表后推论与各历史修订节一字未动;Monitor 实现零改动。
- **[J183 记录]** 同批升 `params-v0.md` v2.5 → **v2.6**(state 登记向实现对齐;其 §一 [J81] 块 Monitor 一条是同一句,同批订正)。
  仓内 `tests/core/test_monitor_processor.cpp`「Monitor:0 自动化参数」用例的注释是同一说法,rc tag 前 `tests/` 不动,留给 tag 之后的注释订正卡。
  仓内变更文档 `docs/contract-changes/20260930-j183-params-v0-v2.6-state-register.md`。

# v2.4 修订(2026-10-16,J186 修宪)

- **[J186→ADR-001 增补]** 新增「发布格式与平台」一条:Windows x64 VST3 不变;**macOS arm64(Apple Silicon,最低 macOS 11)新增 VST3 + AU,首批 macOS 产物为 beta**。
  同一 CMake 目标加 `AU` 格式,不新增主目标;三插件目标 / PLUGIN_CODE / BUNDLE_ID 不变;macOS 产物不签名不公证,不支持 Intel / Rosetta / GarageBand,
  Logic 未实测、不作支持承诺,不做 AAX。同条冻结 AU 三元组(`aufx Scvi|Scvo|Scvm Snch`)与 AU 参数 ID 的派生方式(与 VST3 同源,两宏由根 CMakeLists 一处给出)。
  理由:与 J81 同类 —— 新增平台与新增插件格式,J22 的豁免只管辅助目标,管不到;按 J183 先例在 tag 前写进正文,免得代码、CI 与宪法互相矛盾。
  「beta」只描述首批 macOS 产物的发布属性,**不把 beta 固化为永久状态**。
- **[J186→ADR-011 增补]** 工具链:macOS = Apple clang / arm64 / `CMAKE_OSX_DEPLOYMENT_TARGET=11.0`,UI = 系统 WKWebView;质量门:macOS 同强度的 pluginval 与零警告口径,
  并新增「macOS 质量门」一条(clang 一方零警告构建、ctest、auval ×3 判负、`auval -strict` ×3 单列只记录(其效力已随 pluginval 的 auval 子项入门)、pluginval ×6 判负、Output GUI pluginval 一次只记录、`scvb-auhost` 进程内 / 进程外、打包冒烟;
  **mac job 失败只提示、不挡 Windows 出包**)。数字取自 mac CI 实况(run 38708566079 日志),清单以 `build-macos.yml` 为准,免得每改一个 CI 步骤就再修一次宪。
- **[J186 记录]** 同批升 `ipc-contract-v0.md` v1.6 → **v1.7**:§0 总则「macOS 后续用 POSIX shm 同布局」改成现行表述(macOS 线已实现 POSIX shm,同布局),
  **布局 / 段名 / abi 零变化**。仓内变更文档 `docs/contract-changes/20261016-j186-adr-macos-au-v2.4.md`。
- **[J186 记录]** 同批同步 scvb `docs/constitution/ADR.md` 副本(sha256),并订正陈旧的 `docs/adr/0001-plugin-form.md`、`0011-tech-stack-quality-gates.md`
  (补齐 v2.1/J81 的 Monitor 与三插件、v2.3 的 bypass 订正,再加 v2.4 增补)与 `docs/adr/README.md` 表;用户 2026-10-12 批准文本与上述顺带订正。
- **零变动面**:ADR-001a Monitor 三铁律及其「落实」「断言」两列、ADR-002 … ADR-010 全文、ADR-004 / params-v0 的 123 参数面(ParamID / index / skew 冻结,J21)、
  PLUGIN_CODE(`Scvi` / `Scvo` / `Scvm`,厂商码 `Snch`)、BUNDLE_ID、ADR-012 … ADR-014、既有各历史修订节一字未动;ADR-011 的 Windows 门禁(gate 1-8)口径不变。
  `params-v0.md` 不升版。AU 形态下 Monitor 的 bypass 行为(AU 的 bypass 是 `kAudioUnitProperty_BypassEffect`,不一定合成参数)**不在本次预判**:
  ADR-001a 的断言原样保留,若 AU 形态的 Monitor 测试需放宽或拆断言,另起修宪。

# v2.5 修订(2026-12-22,J190 修宪)

- **[J190→ADR-013 改写]** 分支条由「feature 主支线:`feature/v1`;子支线:`feat/<TASK-ID>-<slug>`」一条改为「主支线 / 子支线 / 谁来合」三条:
  每个功能从最新的 `dev` 各开一条 `feature/<名字>`,可以几条并行;子支线 `feat/<slug>` 从所属主支线拉出、PR 合回同一条,review 干净后可以合,AI agent 也可以合;
  `feature/<名字>` → `dev` 与之后的晋升、打 tag、改仓库设置只由维护者做。标题追加「v2.5/J190 改写分支条」。
- **[J190 取代 J13、J42]** 上文 v1 修订节的 [J13→ADR-013] 一条(SCVB=`feature/v1`,Bridge/CLI=`feature/extraction`)与 v1.1 补充的 [J42→ADR-013] 一条(B/C 线后续任务都 base 于 `feature/extraction`)
  不再是现行规则;两条原文按「不改历史」保留。ADR-014 标题里的「全部在 feature/v1 下」说的是当时的 spike,同样保留。
- **过渡**:scvb 现有的 `feature/v1` 继续用到手上的工作合进 `dev` 为止,之后停用;新功能不再从它拉分支。
- **零变动面**:ADR-013 的任务编号与 commit 规范两条、[J17] 命名空间、[J39] / [J49] 的 required checks 与人审口径、ADR-001 … ADR-012、ADR-014 与既有各历史修订节一字未动;
  `params-v0.md`、`ipc-contract-v0.md` 不升版。
- **[J190 记录]** 同批同步 scvb `docs/constitution/ADR.md` 副本(sha256)与 `docs/adr/0013-branch-task-naming.md`;仓内变更文档 `docs/contract-changes/20261222-j190-adr-013-branches-v2.5.md`。
