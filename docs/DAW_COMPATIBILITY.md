> 状态: 演进中
> 最后更新: 2026-12-25(REAPER 车道写入有时更晚、靠车道回放的差别);2026-11-07(LUNA 只在系统目录找 VST3);2026-11-03(REAPER 成品实测,两层 SCVB);2026-10-11(macOS beta 文档:新增 LUNA、Logic 两节;首个公开发布前;版本号以 `CMakeLists.txt` 的 `project(SCVB VERSION …)` 为准,本文不写死)
> 真源: 本文件

# SCVB DAW 兼容矩阵与支持等级表

本文是 SCVB 的 DAW 兼容性唯一文档(真源 = masterPlan 12 §3.3)。结构 = 一张总矩阵 + 每 DAW 一节 + 通用坑清单;末尾附「README 支持等级表(供 T39b 转贴)」小节,与总矩阵严格一致。

> **口径说明(务必先读)**:
> - 证据分两层。**spike 层**:**S1 路由可靠性 spike(T02)** 2026-08-16/17 的真机实测(Cubase 14 / 15,REAPER 7 兜底;证据见 [S1-daw-checklist.md](spikes/S1-daw-checklist.md) 完成列与 [S1-routing.md](spikes/S1-routing.md) §6 收口报告)。**成品层**:**T37 成品测试包**(Input / Output / Monitor 成品插件)在 **Cubase 15 Pro** 上的多轮真机实测,2026-08 下旬的 v5.6 测试包起,到 2026-09-28 的 v5.6.19 测试包(测试包编号是内部轮次号,不是发布版本号)。
> - **自动化 Write 录制**列:**S2 自动化写入 spike(T03)** 的逐宿主落点回填**没有做**([S2-automation.md](spikes/S2-automation.md) §6、[S2-daw-checklist.md](spikes/S2-daw-checklist.md) §4 汇总格仍空);**Cubase 这一格的证据来自成品测试包**(见矩阵脚注 7),**REAPER 这一格来自成品矩阵**(见矩阵脚注 9),其余宿主仍为「未验证」,并标注已知风险(RD-04/RD-02)。
> - **成品层只覆盖 Cubase 15 和 REAPER 7.82。** REAPER 那一轮是 2026-11-03 的自动化矩阵(见矩阵脚注 9);Ableton Live 与 Studio One 两层都没有(U27)。spike 结论是架构级验证,不替代成品复测。
> - **macOS(Apple Silicon,beta)的两个宿主 LUNA、Logic Pro 都还没有上机**,下面 §2.5、§2.6 里每一条宿主说法都是「设计上预期 / 未实测」,不是实测结论(唯一的例外是 §2.5 里「LUNA 只在系统目录找 VST3」那一条,见该条);验收之后由统筹逐条回填。
> - 状态图例:✅ 已验证 / ⚠️ 未验证或部分验证(原因见单元格)/ ➖ 不适用。

## 1. 总矩阵

| DAW | 版本 | 路由(实时) | 路由(离线渲染) | 自动化 Write 录制 | state 往返 | 验证日期/SCVB 版本 |
|---|---|---|---|---|---|---|
| **Cubase(主测)** | 14 / 15 | ✅ 已验证 | ✅ 已验证 | ✅ 已验证(Cubase 15 成品;见脚注 7) | ✅ 已验证 | 2026-08-16/17(S1 spike v8/v10);2026-08 下旬 – 2026-09-28(Cubase 15 Pro 成品测试包 v5.6 – v5.6.19) |
| **REAPER** | 7 | ✅ 已验证(anticipative 三档 + dedicated process;成品见脚注 9;开 anticipative FX 循环播放偶尔少一块,见脚注 3) | ✅ 已验证(成品见脚注 9) | ⚠️ 部分验证(成品插件窗口开着时写入通过,见脚注 9;关 GUI 的 RD-04 未复验) | ✅ 已验证(成品见脚注 9) | 2026-08-16(S1 spike v8);2026-11-03(REAPER 7.82,0.11.0 候选构建) |
| **Ableton Live** | 12 | ⚠️ 未验证(U27:S1 跳过) | ⚠️ 未验证(U27:S1 跳过) | ⚠️ 未验证(S2 可选未做;RD-02 已知风险) | ⚠️ 未验证(未上机) | — |
| **Studio One** | 6 | ⚠️ 未验证(U27:仅作可选对照,未做) | ⚠️ 未验证(U27:仅作可选对照,未做) | ⚠️ 未验证(S2 可选未做) | ⚠️ 未验证(未上机) | — |
| **LUNA**(macOS,Apple Silicon) | — | ⚠️ 未验证(真机验收待做) | ⚠️ 未验证(同左) | ⚠️ 未验证(LUNA 没有 Write,见 §2.5) | ⚠️ 未验证(未上机) | — |
| **Logic Pro**(macOS,Apple Silicon) | — | ⚠️ 未验证(beta / 未在 Logic 实测) | ⚠️ 未验证(同左) | ⚠️ 未验证(未上机) | ⚠️ 未验证(未上机) | — |

**矩阵脚注**:

1. **Cubase「路由(实时/离线)」** :S1 的 C-3(Real-Time / Export Mixdown 双 null)、C-4(ASIO-Guard)、C-5(实时全曲)、C-6(loop×100)、C-7(定位×20)、C-8(buffer 四档)、C-9(采样率切换)、C-10(solo/mute)全部 ✅;上游高延迟插件(PDC)下 rt/offline 零错位(offset 0)。
2. **Cubase「state 往返」** :C-12(强杀宿主重开工程自动重连)+ G-3(存工程关 DAW 重开时间线锚定恒等)实测通过;成品层:v5.6.19 测试包 A1–A7(各项设置存工程、完全关掉 Cubase 重开后保留)通过。
3. **REAPER「路由(实时)」** :R-2/R-3/R-4(anticipative FX 开/最大/关)+ R-12(插件 Run as dedicated process)实测通过;基础实时播放当时并入 Cubase C-5 口径,未在 REAPER 单独重跑;成品层见脚注 9。之后测试者在 REAPER 7 上开着 anticipative FX 实时循环播放,135 圈里有 13 圈在循环回跳处有一条轨断声约 1 秒,关掉 anticipative FX 时 0/135(#459)。按源码推断,起因是读方偶尔读不到一块。修复之后在测试台架上只少读不到的那一块(512 / 48 kHz 约 10 毫秒)、约 5 毫秒淡入接回,「路由失准」仍亮约 1 秒。修复之后测试者在 REAPER 7 上开着 anticipative FX 再循环 135 圈、播放中跳转 10 次,没有一条轨断声约 1 秒(KNOWN_ISSUES KI-11 第 8 条)。
4. **REAPER「路由(离线渲染)」** :R-5(File→Render 1× 与 Full-speed Offline 各一次,与 ref_A null)实测通过;成品层见脚注 9。
5. **版本口径** :Studio One 6 为 U9(用户 2026-08-11 决定)的权威版本;S1/S2 的 spike 清单曾把 Studio One 标为「7(可选对照)」且未执行,以 U9 的「6」为准。
6. **Live / Studio One 的「未验证」原因** :U27(用户 2026-08-14 决定)S1 跳过 Live、Studio One 仅作可选对照;此后的成品测试包也只在 Cubase 15 上跑。Live 的设备停用行为(L-5)是按设计推出来的,没有在 Live 上实测过。
7. **Cubase「自动化 Write 录制」** :成品层证据,Cubase 15 Pro。① 2026-08 下旬 v5.6 测试包的完整功能测试清单第 32–34 条通过(宿主自动化 Read 档优先;开 Write → 播放 → 车道真被写入、冻结维度写成平直线;打印密度/平滑合理、关掉 write 后手绘车道可覆盖),此后各版全量清单把这三条归入「已过存档」;② v5.6.19 测试包 B51(写自动化中停用 Output、再启用后照常写自动化)通过。**RD-01**(Cubase 录不进插件自发的参数变化)在 Cubase 15 上**没有复现**;Cubase 14 没有用成品复测过。
8. **Cubase「路由(离线渲染)」成品层** :v5.6.19 测试包 B53,同一工程的实时导出与离线导出逐样本对齐(互相关最小在 lag 0),两份都没有断音;差异只在开头与段切换处的过渡段。
9. **REAPER 成品层** :2026-11-03,REAPER 7.82(Windows),0.11.0 候选构建,配置与生成器在 `tests/reaper/nested/`,148 行全部通过(3 行第一次被授权提醒等挡住,重跑通过)。覆盖:一层和两层工程的离线、1×、实时渲染;块大小 32–2048,44.1 / 48 kHz;anticipative FX 关(开着时实时循环偶尔少一块,见脚注 3);从窗口和命令行导出;选区和 region;推子、静音、独奏、旁路;接错的后果;报告延迟的插件。**state 往返**:三次存盘重开,FX state 不变。**自动化写入**:插件窗口开着,Write 模式跑一遍,三个 Output 都写进车道;写过和没写过的工程导出逐位相同。没测:关 GUI 时写不写(RD-04),三层以上。结果见 §2.2「两层 SCVB」。

## 2. 每 DAW 一节

### 2.1 Cubase(主测宿主)

#### 建总线

1. Project → Add Track → Group Channel,建一条 **stereo 总线**(命名如 VOX BUS)。
2. 把每条人声轨的输出(Output Routing)全部指向 VOX BUS,总线输出保持送主输出。

#### 放 Input

每条人声轨插件链(**Insert** 架)的**最后一格**放 **SCVB Input**(J45 措辞:「人声轨插件链的最后一格」)。

#### 本宿主该位置的叫法 / 是否推子前后

Cubase 的 Insert 架有**可移动的 pre/post 分隔线**——「最后一格」可能落在 **post-fader 区**。**必须确认 Input 位于 pre-fader 区的最后一格**;若误置于 post 区,轨道推子会进入采集通路,破坏「总线集中处理」的假设(J45 特别提示)。

#### 放 Output

在 VOX BUS 的 Insert **第一格**放 **SCVB Output**。

#### 确认宿主 pan 居中

所有人声轨与 VOX BUS 的 pan 居中;stereo 轨的宿主平衡器居中、源宽度不被塌成 mono。

#### 录自动化

推荐 **Write / Latch**(不要 Touch)。打印的自动化**默认不在可见车道**:位于 Show/Hide Automation → More → Ins → 插槽号 → 参数名 的隐藏车道之下(R3,所有第三方插件统一行为)。

#### 离线渲染注意事项

- Export → Audio Mixdown 是正确导出路径(S1 C-3 已验)。
- Render in Place / Freeze 对含 Input 的单条轨会得到**静音**产物(Direct Offline Processing 处理的是音频事件本身、不经过轨道的 Insert 链,不在此列);若渲染结果替换原素材,原素材就被静音替换了(⚠ 用户数据,见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-4)。请对**总线整体导出**。

#### 已知坑

- **RD-01 · 插件自发参数变化录不进**(Cubase 15 成品实测未复现,见 §1 脚注 7;Cubase 14 未用成品复测):有 JUCE 开发者报告 Cubase 12+ 下 setValueNotifyingHost 发起的自动化录不进,**无公开确定解**。万一在你的环境里遇到,兜底 = 建议表 + CSV 导出(T41)。出处:masterPlan 11-risks RD-01、[S2-automation.md](spikes/S2-automation.md)。
- **Ins 隐藏车道**(R3):自动化写进隐藏车道,用户误以为没写成功。见上文「录自动化」。
- **pre/post 分隔线**(J45):Input 误入 post 区会把推子带进采集通路。
- **Render in Place + Ctrl-Z 复制体卡死**:已修复(v7)。见 [S1-routing.md](spikes/S1-routing.md) §6.1 与本文 §3.1。
- **「无信号时挂起 VST3 处理」/ 没有 region 的段落**(挂起 ≠ 掉线):走带在跑时宿主可能暂停调用 SCVB Input。暂停超过约 0.5 秒时,Output 面板该轨显示「暂无数据(挂起)」,但该轨**保持在线**(Input 面板仍显示「已连接」),宿主恢复调用的同一块就读到数据,下一句开头不再被吃掉。停止播放时照旧按约 0.5 秒断开。例外与残余见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-11 的第 3 条(总线上另有没装 Input 的声源)。
- **ASIO-Guard 提前处理**:ASIO-Guard 这类机制可能让部分人声轨比 Output 提前被算好。读方按「代」认环里的数据,循环与回跳后不再整圈无声;代价是被提前处理的轨从静音段恢复时句首可能少约 21 毫秒,以及人声轨没送进装 Output 的总线时「路由失准」亮得更晚。见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-11 的第 1、4 条。

### 2.2 REAPER

#### 建总线

新建一条 **stereo track** 作总线(建议用 folder track / 手动 send),把所有人声轨的输出 send 到该总线。

#### 放 Input

每条人声轨 **FX chain 的最后一格**放 **SCVB Input**(J45:REAPER 无 post-fader slot 概念,「插件链最后一格」即最后插入的 FX)。

#### 本宿主该位置的叫法 / 是否推子前后

REAPER 的 FX chain 无 pre/post 分隔线概念;「最后一格」= FX chain 末尾,推子位于 FX 链之后,天然满足「Input 在推子前」。

#### 放 Output

总线轨 FX chain 的**第一格**放 **SCVB Output**。

#### 确认宿主 pan 居中

所有人声轨与总线轨 pan 居中;stereo 轨平衡器居中。

#### 录自动化

推荐 **Write / Latch**。REAPER 有「**关闭插件 GUI 后不写自动化**」的历史坑(RD-04,VST 时代确认,VST3 待复验);若打印落点为空,先做:Preferences → Plug-ins → VST → VST compatibility → Parameter automation notifications = process all notifications,并**打印期间保持 SCVB Output 窗口打开**。

**插件界面会提示这两件事**([J150];不再只写在文档里):SCVB Output 识别出宿主是 REAPER 时,① 输出开关打开(写入自动化)期间,界面顶部常显一条横幅「写入自动化期间请保持本插件窗口打开」;② 本次打开插件窗口后**第一次**进入写入时,再出一条一次性提示,写明上面那条首选项的路径。两条都可以点 ✕ 关掉:① 关掉后要到输出开关关掉再打开才会再出;② 关掉后本次窗口里不再出(关掉插件窗口再打开算新的一次)。其他宿主上这两条不出。

#### 离线渲染注意事项

File → Render 正确;S1 R-5 已验 1× 与 **Full-speed Offline** 两档 null 通过。单轨 Freeze / Render in Place 会得到静音文件。

成品插件实测(REAPER 7.82,脚注 9):

- **离线导出**(Full-speed Offline 和 1×):主输出从第一个样本起就和不插插件的混音一致(差别在 -150 dB),两次导出逐位相同,重开工程也相同。44.1 / 48 kHz 都一样。块大小 32、128、512、2048 在两层矩阵里测过;64、1024 是另一轮一层工程单独测的,结果相同,不在 `tests/reaper/` 里。
- **从窗口离线导出**:68 次里有 1 次整个文件无声,原因没查清;不插任何插件的工程也出现过,120 次里有 1 次(KI-27)。导出之后看一眼波形。
- **从窗口实时渲染**:开头约 0.4 秒和离线不同,之后逐位相同(KI-21)。
- **Input 轨的 stem、接在 Input 之后的发送**:开头有 1–6 块原声,之后是静音,两次导出的这几块可能不同(KI-23)。
- **报告延迟的插件**排在 Input 或 Output 之前时,离线导出开头不足一块是原声(KI-24)。
- **选中一条人声轨用 Selected tracks via master 导出**,得到的是整条总线,不是这一条。没有 SCVB 的工程同样操作只有这一条。

#### 已知坑

- **RD-04 · 关 GUI 不写自动化**:见上文「录自动化」的宿主端解法与界面提示。出处:masterPlan 11-risks RD-04、[S2-daw-checklist.md](spikes/S2-daw-checklist.md) R-1..R-4。
- **anticipative FX**:S1 R-2/R-3/R-4 三档(开/最大/关)当时均 gapCount 0;render-ahead 实测上限 5000ms 下环有余量。**但开着 anticipative FX 实时循环播放、或播放中跳转时会偶尔少一块**:测试者在 REAPER 7 上 135 圈里有 13 圈在循环回跳处有一条轨断声约 1 秒,关掉 anticipative FX 时 0/135(#459)。按源码推断,起因是读方偶尔读不到一块。修复之后在测试台架上只少读不到的那一块(512 / 48 kHz 约 10 毫秒),读回来约 5 毫秒淡入,「路由失准」仍亮约 1 秒后自行撤下,不用改路由,离线导出不受影响。修复之后测试者在 REAPER 7 上开着 anticipative FX 再循环 135 圈、播放中跳转 10 次,没有一条轨断声约 1 秒,「路由失准」亮了至少 5 次。工程里有的轨被预先处理、有的轨(例如开着录音预备或输入监听的)按实时处理时,被预先处理的轨可能出现:从静音段恢复时句首少约 21 毫秒、「路由失准」亮得更晚(提前量越大越晚,约为提前量的 2 倍)、循环每圈回到起点之前少约一个写方块(约 21 毫秒)。这几条数字来自模拟宿主,REAPER 上没有逐项实测;见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-11。
- **播放中宿主暂停调用 Input**(静音段、没有 region):走带在跑时该轨保持在线,面板显示「暂无数据(挂起)」,不再当成掉线(挂起 ≠ 掉线);这一行为的验证同样只在模拟宿主上。
- **静音和独奏**:静音这条轨会从输出里消失;独奏实时不起作用,导出时生效(KI-8)。**导出之前看一眼有没有开着独奏。**
- **Write 写出的车道**:开头约 0.3 秒不准;有时更久(测到过约 1.7 秒),中途也可能缺点,多半和电脑忙有关。不影响输出开着时的声音(KI-26)。
- **靠车道回放**(写完车道、关掉输出开关):稳定处和引擎值最多差约 0.4 dB,过渡处最多约 0.8 dB,因为 REAPER 默认会精简录下的包络点。要一致就让输出开着,或者写之前关掉 `Reduce envelope point data when recording or drawing automation`(KI-28)。
- **Run as dedicated process**:R-12 已验跨进程共享内存仍工作。
- **同机双工程/双 tab 抢 channel**:v1 明示同机同时只支持一个使用 SCVB 的工程。

#### 两层 SCVB(嵌套)

每组先在自己的总线上平衡,上一层再把每条组总线当成一条轨来平衡。接法和分析顺序见[用户手册](USER_GUIDE.zh-CN.md)「嵌套:两层 SCVB」。只测过 REAPER 7.82,只测过两层。下面的「一层」是同样位置、不嵌套的工程。

| 项 | 结果 |
|---|---|
| 离线导出 vs 一层 | 逐位相同:Full-speed Offline、1×、窗口和命令行、块大小 32 / 2048、44.1 kHz、选区、多个 region |
| 改渲染采样率 | 差别在 -132 dB 以下 |
| 实时渲染 vs 离线 | 开头约 0.5–0.6 秒不同,之后逐位相同。一层约 0.4 秒;上层 Output 放主轨约 0.8 秒 |
| 上层 Output 放主轨 | 导出逐位相同 |
| 组总线的推子、宿主 pan | 不起作用 |
| 上层总线的推子 | 起作用 |
| 静音组总线、人声轨 | 这组、这条没了 |
| 独奏组总线、人声轨 | 导出只剩这组、这条;实时不起作用 |
| 旁路某一层的 Output | 这一层的声像和电平不再生效,声音还在;旁路后几秒内就播放或实时渲染,开头可能有一段无声(KI-30) |
| 旁路组总线、人声轨上的 Input | 这组、这条没了 |
| 组总线上的 send | 导出只有第一块有声;实时约 0.4 秒有声,之后收不到这组(KI-23) |
| 报告延迟的插件 | 排在 Input 或上层 Output 之前时,导出开头不足一块是原声,一层也一样(KI-24) |
| 存盘重开 | 三次,FX state 不变 |
| 接错 | 大多不报错;自环不啸叫,没有爆音或非法值(KI-25) |

没测:三层以上、其他 DAW、macOS、关 GUI 时写自动化。

### 2.3 Ableton Live

#### 建总线

建一条 **Audio Track** 作总线(或使用 Return Track),把所有人声轨的输出 send 到该总线。

#### 放 Input

每条人声轨 **device chain 的最后一格**放 **SCVB Input**(J45:Live 无 post-fader slot 概念)。

#### 本宿主该位置的叫法 / 是否推子前后

Live 的 device chain 无 pre/post 分隔线;「最后一格」= 设备链末尾,推子在设备链之后。

#### 放 Output

总线轨 device chain 的**第一格**放 **SCVB Output**。

#### 确认宿主 pan 居中

所有人声轨与总线轨 pan 居中。

#### 录自动化

推荐 **Write / Latch**。**128 参数上限(RD-02)**:SCVB 声明 123 + wrapper 合成 bypass = **124 宿主可见,Live 128 上限余 4**(封顶,不得再加自动化参数)。打印过程中 **Re-Enable Automation** 按钮亮起属正常现象,打印完点击它(或重新播放)即可恢复读取。

**插件界面会提示这件事**([J150];不再只写在文档里):SCVB Output 识别出宿主是 Ableton Live 时,写入结束且停走(或关掉输出开关)后,界面顶部会出一条提示「点击 Re-Enable Automation 即可恢复读取自动化」;循环播放时播放头每一圈出入写入范围不算结束,不出这条(下一圈还会接着写)。可点 ✕ 关掉,下一次写入结束会再出。其他宿主上这条不出。

#### 离线渲染注意事项

Export Audio/Video 正确;**Freeze & Flatten** 对含 Input 的轨道会得到静音产物。**设备停用**(J52):Live 设备停用不经 bypass、直接停止调用 processBlock,Output 的看门狗判定停摆后(自己的处理计数停住 ≥0.5 秒)断开各轨并在整个停调期间保持断开,各 Input 按 5 秒滞回转直通,人声先**无声约 5.5 秒**、之后转为未经平衡的原始声像;宿主重新调用后,长停调的轨按通道号逐条(约每隔 0.2 秒)接回,未轮到的轨暂时无声,短停调当即接回,恢复后最初约 80 毫秒是停调前混音的淡出(详见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-6)。做 A/B 请不要停用设备,改在 SCVB 面板里比:输出开关开 / 关比的是引擎曲线与宿主参数值,Output 轨道页的「ON」开关是把该轨从 SCVB 输出里拿掉,两者都不是听原声(详见 KI-6 的缓解与 KI-8)。

#### 已知坑

- **RD-02 · 128 参数上限**(124 口径,余 4)。出处:masterPlan 11-risks RD-02。
- **Re-Enable Automation 频繁亮起**(R4/R9):写入结束时界面会提示点它(见上文「录自动化」)。出处:masterPlan 03 §4.4。
- **设备停用 ~5.5s 无声后转直通兜底**(L-5/J52;逐轨接回的口径见 KI-6)。
- **S1/S2 均未上机**:U27(2026-08-14)决定 S1 跳过 Live,L-5 已挂 T24。

### 2.4 Studio One 6

#### 建总线

建一条 **Bus** track,把所有人声轨的输出 send 到该总线。

#### 放 Input

每条人声轨 **插件链的最后一格**放 **SCVB Input**(J45)。

#### 本宿主该位置的叫法 / 是否推子前后

Studio One 的插入链无 post-fader slot 概念;「最后一格」= 插件链末尾。

#### 放 Output

总线轨插件链的**第一格**放 **SCVB Output**。

#### 确认宿主 pan 居中

所有人声轨与总线轨 pan 居中。

#### 录自动化

**自动化模式必须在插件窗口内设 Write/Latch**(仅在轨道上开不够)。这是 Studio One 的已知行为,落点由 S2-S1 验证(待上机)。

#### 离线渲染注意事项

Song → Export Mixdown 正确;**Dropout Protection** 是唯一已知会出现**异 block size** 的宿主,值得在四档各跑一轮确认 gapCount 全 0(S1-S1 待上机)。

#### 已知坑

- **插件窗口内设 Write/Latch**(S2-S1)。出处:[S2-daw-checklist.md](spikes/S2-daw-checklist.md) S-1。
- **Dropout Protection 异 block size**。出处:[S1-daw-checklist.md](spikes/S1-daw-checklist.md) §6。
- **S1/S2 均未上机**:U27(2026-08-14)决定 Studio One 仅作可选对照,未执行。

### 2.5 LUNA(macOS,Apple Silicon;beta,未上机)

> **本节每一条都是「设计上预期 / 未实测」**:LUNA 的真机验收([validation/luna-acceptance.md](validation/luna-acceptance.md))还没做,下面写的是按插件设计和 LUNA 的已知行为推出来的预期,不是实测结论。验收后由统筹回填;回填之前不要把它们当成保证。例外有两条:「LUNA 只在系统目录找 VST3」是用户用 Synchain 的另一个插件实测的;「Export Mixdown 要勾选 Real-Time」是测试者用 SCVB 实测的。

#### 装与扫描

- LUNA 默认启用 Audio Unit,macOS 上默认**不**启用 VST3。用 AU:装好后在 Plug-In Manager 里 Scan New(或 Rescan All),三个 SCVB 的状态应是 scanned,不是 rejected;用 VST3:要先装到系统目录(见下一条),再在 Plug-In Manager 里启用 VST3、重新扫描。安装步骤见 macOS zip 里的 `INSTALL.txt`。
- LUNA 只在系统目录 `/Library/Audio/Plug-Ins/VST3` 里找 VST3,装在 `~/Library/Audio/Plug-Ins/VST3`(`INSTALL.txt` 第 3–5 步的默认位置)的扫不出来;AU 装在 `~/Library/Audio/Plug-Ins/Components` 能用。这一条是实测:用户 2026-11-07 在 LUNA 上用 Synchain 的另一个插件测出,`~/Library` 下的 Synchain VST3 都扫不出,系统目录里的能扫出;SCVB 本身还没在 LUNA 上测过。所以在 LUNA 里用 AU;一定要用 VST3,按 `INSTALL.txt` 的「给这台 Mac 的所有用户安装」装到系统目录。
- 用 Apollo 接口时,设计上预期要把 Apollo 切到 Core Audio 模式,或关掉 ARM(见 [validation/luna-acceptance.md](validation/luna-acceptance.md) 的「工程设置」);未实测。

#### 放 Input / Output

- Input 放在人声轨 insert 区已用槽位里的**最后一个**(硬约束第 2 条);**不要放进 Record FX**(设计上预期 Record FX 在录音路径上、不在播放路径上,Input 在那里不会按预期工作;未实测)。
- Output 放在一条 **Stereo Bus** 的 Insert 1;**不要把 Output 放在 Folder 轨上**(设计上预期 Folder 轨不是普通的求和总线,Output 收不到预期的路由;未实测)。人声轨的输出都送到这条 Bus。

#### 录自动化

- 设计上预期用 **Latch**:LUNA 没有 Write 模式。全曲打印一次;只打印局部区间时,区间外是否被平线覆盖要在验收里看(T5)。未实测。

#### 导出与渲染

- **Export Mixdown 要勾选 Real-Time**(实测,2026-12-30,LUNA 3.1.4,AU):不勾选时文件开头约 0.8 秒是没处理过的原声;勾选时没有这一段。写了自动化也一样,见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-29。
- Export Mixdown 与 Bounce:对单条人声轨做 Bounce 时选 **Keep**(保留源轨)。设计上预期单条人声轨的 Bounce 会得到静音文件(KI-4),选 Keep 是为了不把原轨换成静音;未实测(验收 T8)。
- 含尾音(tail)的导出长度是否被拉长,验收时只记录现象(T4);AU tail 策略本版没做。

#### 已知坑

- **Power 硬停用 Output = KI-6**:设计上预期 LUNA 的 Power(插件电源)按钮会让宿主停止调用该插件,和 Live 的设备停用同类,人声先无声约 5.5 秒再转直通(详见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-6)。验收只记录是否出现。要做 A/B 对比,不要用 Power,见 KI-6 的缓解。
- **IN(软旁路)** 设计上预期是直通、没有咔哒声;未实测(验收 T7)。
- **键盘焦点、缩放、白闪**:见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-12 起;LUNA 里是否出现,验收 UI 一项只记录现象。

### 2.6 Logic Pro(macOS,Apple Silicon;beta / 未在 Logic 实测,Tier 3)

> **本节每一条都是「设计上预期 / 未实测」**:没有人在 Logic 里跑过 SCVB。Logic 只加载 Audio Unit(`.component`),不加载 VST3;GarageBand 不支持。等级 Tier 3 的含义见 [validation/daw-support-tiers.md](validation/daw-support-tiers.md)。

- **打印自动化**:设计上预期用 **Latch** 把整首歌打印一遍。
- **只打印局部区间**:设计上预期区间之外可能被一条平线覆盖(未实测,也不知道 Logic 在停止写入后怎样处理区间外);要局部修改,先备份自动化。
- **Aux 总线**:设计上预期要先在 Mixer 里对 Aux 用 **Create Track**(把它建成一条真正的轨),再放 Output。
- **旁路即停调**:Output 被宿主旁路时走 Output 自己的旁路路径:总线按 unity 求和、不再应用平衡(这是代码里的行为,不是在 Logic 里测的);把 Output 旁路等于停止调音,不是听「原声」。
- **冻结**:设计上预期用 **Source Only**;其它冻结方式会经过轨道的插件链,按 KI-4 得到静音文件。
- **AU 可见参数数**:以代码为准。VST3 是 123 个声明参数加 wrapper 合成的 bypass,共 124 个;AU 是否同数没有核对,本文不写死。参数 ID 由 `tests/core/test_au_param_ids.cpp` 钉住的 123 个 ID 决定,自动化在工程里按这些 ID 记。
- **没有验证过的东西**:Logic 的路由、离线 Bounce、自动化写入、存工程重开、进程外 AUHostingService 下的共享内存。进程外那一项只有一个模拟宿主的 CI 近似(`scvb_auhost`),不是 Logic。

## 3. 通用坑清单

### 3.1 已修复(S1 修复链 v1..v10,按「已修复(vX)」归类)

1. **同 pid 重认领 → connected_mask 锁 0 永久静音**(已修复 v2/v10):旧 claimInput 把「同 pid 重认领」误判为认领成功,导致每个新实例都把已占 slot 判「认领成功」,自动选槽永远停在最小号 slot;切采样率/导出后 connected_mask 锁 0,整条通路永久静音。v2(PR #23)先修同 pid 重认领与心跳跨宿主挂起存活;v10 最终把「复制体同 pid 抢槽」改为冲突语义(claimInput 废除同 pid 刷新,强制认领改冲突)。出处:[S1-routing.md](spikes/S1-routing.md) §6.1、[S1-daw-checklist.md](spikes/S1-daw-checklist.md) §0d。
2. **导出纯零**(已修复 v2):即上述问题的用户可见表现——C-3(Export Audio Mixdown)导出全零/静音,与「connected_mask 锁 0」同源;C-12 强杀进程自愈反证是重认领逻辑而非 DSP 问题。出处:[S1-daw-checklist.md](spikes/S1-daw-checklist.md) §0d。
3. **channel 塌缩(15 实例全挤 ch1)**(已修复 v8):v2 的同 pid 重认领让自动选槽永远停在 ch1,15 个 Input 全部挤进同一 channel(导出只剩单轨内容)。v8 新增 claimInputAuto(自动认领专用,不抢已占 slot),15 实例各占一 channel(multiclaim 压测 mask=32767)。出处:[S1-routing.md](spikes/S1-routing.md) §6.1。
4. **Cubase 渲染轨道复制实例 Ctrl-Z 卡死(RIP/undo 后「Input 直通 + Output 静音」)**(已修复 v7):Render in Place(dry)后 Ctrl-Z(undo),宿主复制出 Input 实例,复制体同 pid 重认领接管 slot、析构置 Free,原实例不再 prepareToPlay → 永久卡死。v7 加 Input 25Hz timer:发现 claimed 但 slot 非 Active 即 doClaim() 自愈(≤40ms)。出处:[S1-routing.md](spikes/S1-routing.md) §6.1。
5. **mono/stereo 段几何越界崩溃**(已修复 v5/v6):宿主 freeze/RIP/导出时 mono⇄stereo 重建,环几何视图与数据视图不一致导致越界写(转储同址实锤)。根因:命名段已存在时 CreateFileMapping 忽略请求大小、map() 把请求大小当实际大小 →「小视图 + 大几何」。v5 先做 AudioRing 几何+视图不可分快照单点发布;v6 根治:段恒按 stereo 容量创建 + 真实段大小回填(GetFileSizeEx)+ Input 降级/Output 拒绝 + journal 日志。出处:[S1-routing.md](spikes/S1-routing.md) §6.2、[S1-daw-checklist.md](spikes/S1-daw-checklist.md) §0d。
6. **宿主异步销毁实例 → 写环 AV(进程寿命泄漏)**(已修复 v3/v4):宿主异步销毁插件实例导致已解映射视图被写(转储锁定同指令);v3 退休视图保活 + isOpen 三条件 + 缓冲构造定容;v4 视图/环/registry 进程寿命泄漏池根治。出处:[S1-routing.md](spikes/S1-routing.md) §6.1。

> A 线(宿主调度加固,与 S1 修复链无关,所以不编号)又修了三类宿主调度问题,口径以 CHANGELOG 为准:① 看门狗判定停摆后整个停调期间保持断开(#379,KI-6);② 部分轨被宿主提前处理时,循环与回跳后不再整圈无声、恢复时不再混进旧音频(#386);③ 走带在跑时宿主暂停调用 Input 不再当成掉线(#387),已连接但一直读不到数据的轨会亮「路由失准」(#388)。数字来自模拟宿主,不是真机实测。

### 3.2 宿主侧已知开放问题(未修复,按操作/兜底)

7. **RD-01 · Cubase 录不进插件自发参数变化**(宿主侧开放问题;**Cubase 15 成品实测未复现**,见 §1 脚注 7):Cubase 12+ 下 setValueNotifyingHost 发起的自动化可能录不进,无公开确定解。万一遇到,**兜底 = 建议表 + CSV 导出(T41)**。出处:masterPlan 11-risks RD-01。
8. **RD-04 · REAPER 关 GUI 不写自动化**(未修复,宿主端设置兜底;插件界面在 REAPER 上会提示,见 §2.2):打印期间保持插件窗口打开,或把 Parameter automation notifications 设为 process all notifications。出处:masterPlan 11-risks RD-04。
9. **RD-02 · Live 128 参数上限**(未修复,预算封顶):123 声明 + bypass = 124 宿主可见,余 4;任何加自动化参数的 PR 必须先改宪法。出处:masterPlan 11-risks RD-02。
10. **设备停用 / smart disable 停调插件**(未修复,设计内兜底):Live 设备停用 / FL smart disable 不经 bypass 直接停调 processBlock;Output 停摆后人声先无声约 5.5s、再转直通(未经平衡),并在整个停调期间保持直通;宿主重新调用后长停调的轨逐条(约每隔 0.2s)接回、未轮到的轨暂时无声,短停调当即接回,恢复后最初约 80ms 是停调前混音的淡出。FL 用户请对总线关 smart disable。详见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-6。
11. **同机双工程限制**(未修复,v1 明示限制):共享内存段名只按组号区分、不带工程标识,同机同时只支持一个使用 SCVB 的工程(双工程/双 DAW 用同一个组时后开者抢 channel)。v2 走 documentToken 隔离。详见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-5。

A 线(宿主调度加固)留下的残余(提前处理的轨恢复时句首少约 21 毫秒、旁路超过约 5.5 秒再解除旁路、总线上另有没装 Input 的声源、「路由失准」亮得晚、一代开始就冻着的轨无提示、提前处理的轨循环时每圈结尾少约 21 毫秒、循环中途改了内容且宿主停调 Input 时可能听到上一圈的旧音频)不在上面的编号里,统一见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-11,宿主触发条件都只是「可能」。

### 3.3 环境依赖与通用路由坑

12. **WebView2 运行时依赖**:Windows 上编辑器 UI 依赖 **WebView2 Evergreen Runtime**([README](../README.md) Requirements 已列)。插件侧经 GetAvailableCoreWebView2BrowserVersionString 探测;缺运行时时走 **FallbackPanel 原生兜底面板**(含「下载 WebView2 Runtime」引导),5s 看门狗超时亦可切兜底。WebView2 user-data 目录必须可写(DAW 安装目录只读会致初始化失败,插件已改指临时目录)。macOS(WKWebView)/ Linux(WebKitGTK)恒可用。出处:[S3-webview.md](spikes/S3-webview.md)。
13. **采样率切换**(已修复 v2):切换采样率后同 pid 重认领曾致永久静音,v2 已修(心跳跨宿主挂起存活)。语义:SR 不符时该轨禁用(CH_SR_MISMATCH),**v1 不做重采样**。出处:[S1-routing.md](spikes/S1-routing.md) §6.1、masterPlan 01 §4.3-f。
14. **#68 冻结平直线 write 语义**(已修复 #68):冻结(PAN/VOL)维度在 write 时以**平直线(冻结时的手动静态值)写入自动化**,不再停写该车道;优先级链 = 宿主自动化 > 冻结手动值 > 手动微调 > 引擎曲线。出处:masterPlan 03 §J78、T37 旅程文档 §3.3。
15. **通用路由坑(12 §3.3 六条)**:①改人声轨路由 → Output 报时间线缺口;②宿主 pan 不居中 → equal-power pan 结果偏移;③依赖 PDC 对齐 → SCVB 不报告额外延迟,不要用 PDC「修正」;④同一 channel id 被两个 Input 抢占(后到者冲突不生效);⑤第二个 Output 实例进只读;⑥采样率不一致 → 该轨禁用。
16. **单轨 Freeze / 部分 stem 导出得静音文件(⚠ 用户数据)**:替换式渲染会覆盖原素材;请对总线整体导出。详见 [KNOWN_ISSUES.md](KNOWN_ISSUES.md) KI-4。

## 4. README 支持等级表(供 T39b 转贴)

> 本节与 §1 总矩阵严格一致,可直接复制进 README 的「Supported DAWs」小节。Tier 定义(masterPlan 10 §3.4):Tier 1 = 完全支持 / Tier 2 = 有限制(有可执行的用户侧规避)/ Tier 3 = 未验证或不支持。

| DAW | 版本 | 支持等级 | 状态与已知限制 |
|---|---|---|---|
| Cubase | 14 / 15 | **Tier 1(主测)** | 路由(实时/离线)、存工程重开、自动化写入已用成品插件真机实测通过(Cubase 15 Pro);Cubase 14 在路由 spike 阶段验过路由;自动化藏 Ins 隐藏车道;Input 须在 pre-fader 区最后一格 |
| REAPER | 7 | **Tier 2(部分验证)** | 成品插件在 REAPER 7.82 上实测过路由(实时/离线)、存工程重开,窗口开着时写入自动化通过;只有这一轮,没有长期真机使用;关 GUI 可能不写自动化(需 process all notifications;插件界面会提示保持窗口打开);同机单工程限制 |
| Ableton Live | 12 | **Tier 3(未验证)** | 尚未真机测试。设计上已知:128 参数上限(本插件占 124,余 4);Re-Enable Automation 需点击(写入结束时插件界面会提示);停用 Output 设备后约 5.5 秒无声,之后人声转直通(重新调用后逐轨接回,见 KI-6) |
| Studio One | 6 | **Tier 3(未验证)** | 尚未真机测试。设计上已知:自动化模式须在插件窗口内设 Write/Latch;Dropout Protection 会改变 block size |
| LUNA(macOS,Apple Silicon) | — | **Tier 3(beta,待验证)** | 尚未真机测试;首个 macOS beta 发布前计划做一次真机验收。设计上预期(未实测):自动化用 Latch,LUNA 没有 Write;Output 不能放在 Folder 轨上;Input 不能放进 Record FX 槽;用 Apollo 时请切到 Core Audio 模式或关闭 ARM;用 Power 硬停用 Output 会无声约 5.5 秒(KI-6) |
| Logic Pro(macOS,Apple Silicon) | — | **Tier 3(beta / 未在 Logic 实测)** | 未在 Logic 实测。只有 Audio Unit(Logic 不加载 VST3)。设计上预期(未实测):用 Latch 全曲打印;只打印局部区间可能被平线覆盖;先 Create Track 建好 Aux 轨;旁路 Output 即停止调音;冻结用 Source Only。不支持 GarageBand |

> **支持等级说明**:未验证的宿主不代表不能用(插件是标准 VST3 / Audio Unit),只是还没有人在真机上确认过;等级只在真机实测之后才上调。FL Studio(03 §4.7)不在 v1 支持矩阵内。macOS 的两行是 beta:macOS 上还没有任何宿主经过真机验证。
