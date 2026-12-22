# web/fonts — 离线子集字体

WebView UI 用的字体,**离线打包**进 VST3(DAW 联网敏感,运行期绝不拉 Google Fonts;
`web/` 与 `web-preview/` 全域禁止出现 Google Fonts 域名,CI 用 grep 断言零命中)。
每个 `.woff2` 都是**子集**:只含 UI 实际用到的字形(三条取字体的路线见下文「重新生成」)。

| 文件                 | 分发家族名(`@font-face`) | 来源家族与版本                      | 字重                    | 用途(tokens.css 变量)                                                                 |
| -------------------- | ------------------------- | ----------------------------------- | ----------------------- | -------------------------------------------------------------------------------------- |
| `SpaceGrotesk.woff2` | `Space Grotesk`           | Space Grotesk 2.000                 | 600(静态)             | `--ff-grotesk`:品牌名;中文界面里原有的标题 / CTA 用法不变,拉丁界面的标题与按钮已改 `SCVB Sans`(#454) |
| `ScvbSans.woff2`     | `SCVB Sans`               | Source Sans 3 3.052R(VF Upright)    | 可变 400–700,默认 400 | `--ff-sans`:词语和句子(正文、标签、小标、状态词、按钮、说明、标题)                    |
| `ScvbMono.woff2`     | `SCVB Mono`               | DM Mono Medium 1.000                | 500(静态)             | `--ff-mono`:数值和紧跟的单位(−6.0 dBFS、48 kHz、25%、刻度、版本号);拉丁界面里的词不用它(#455) |
| `NotoSansSC.woff2`   | `Noto Sans SC`            | Noto Sans SC 2.004-H2               | 可变(见下)            | 全部 CJK(经三条字体栈的逐字回退命中);字重跟随元素                                    |

中间两行「分发家族名」与「来源家族」不同,是 OFL-1.1 §3 的改名结果,见下文「保留字体名(RFN)」。

许可证 OFL-1.1(`REUSE.toml` 里四个 `.woff2` 各有一个特例块声明,版权行 = 各文件 `name` 表 nameID 0 原文)。
`THIRD-PARTY-NOTICES.md` 登记了四款的家族 / 版本 / 来源(Source Sans 3 的 release tag、commit 与 SHA-256,
DM Mono 的 google/fonts commit 与 SHA-256)/ 上游 URL,其「版权行」一节有同样的四条版权行。
**换了字体文件就要重读 nameID 0**,两处一起改。

## 子集怎么定的

**不手写汉字常量。** `scripts/fetch_fonts.py` 扫描 **`web/` 下全部 `.js` 的字符串字面量**
(跳过注释与正则字面量,只取真正可能上屏的文本)与全部 `.html` 的可见文本,
再并上兜底集:可打印 ASCII + 法语重音(`À Â Ä Ç È É Ê Ë Î Ï Ô Œ Ù Û Ü` 及小写)+ 符号 `· — … ± ° ⚠`。
扫描结果按「是否只有 Noto 有该字形」拆两路:CJK(含 `、。「」` 等 CJK 标点与全角形式)进 Noto 子集,
其余进拉丁三款;Noto 子集额外含全部拉丁字符,作最后一道回退。

`SCVB Sans` 与 `SCVB Mono` 两个本地子集另**强制包含 U+00A0(不换行空格)与 U+202F(窄不换行空格)**:
法语数值排版要用,但词条里没有它们的字面量,`build_charsets()` 也会把空白滤掉。它们**不进共享拉丁集**——
共享集同时是 gates 3h 的「所需字符」,Noto 子集没有这两个字(本次不重生成 Noto),放进去 Noto 兜底断言当场红。
Source Sans 3 自带 U+202F 的字形(比 U+00A0 窄);DM Mono 上游没有 U+202F,生成时把它**映射到 U+00A0 的字形**
(等宽字体里两者同宽)。

> 扫描面不是只有 `i18n.js`。词条真源确实是 `i18n.js`(其上游是 `05-ui-spec.md` §5),
> 但**上屏的字不止来自词条**:各页 `app.js` / `tab-*.js` / `viz.js` 里有直接拼进 DOM 的
> 单位、分隔符、兜底文案与 monitor 侧未走 `data-t` 的标签。只扫 `i18n.js` 就会漏掉它们。

**#454 / #455(2026-12)换字体**:`ScvbSans.woff2` 与 `ScvbMono.woff2` 整个重做,改用 Source Sans 3 与
DM Mono Medium 的本地子集(来源与哈希见 `THIRD-PARTY-NOTICES.md`)。现行读数用
`python -I scripts/check-font-coverage.py --verbose` 与读 woff2 的 cmap 得到,不靠重跑 `fetch_fonts.py` 数:

| 文件                 | 字节数 | cmap 码位数 | 备注                                                              |
| -------------------- | ------ | ----------- | ----------------------------------------------------------------- |
| `SpaceGrotesk.woff2` | 12848  | 238         | 本次未动,与改前逐字节相同                                        |
| `ScvbSans.woff2`     | 19612  | 148         | 改前 20652 字节,减少 1040 字节                                    |
| `ScvbMono.woff2`     | 11464  | 144         | 改前 12232 字节,减少 768 字节                                     |
| `NotoSansSC.woff2`   | 258392 | 918         | 本次未动,与改前逐字节相同                                        |

所需字符集 **916**(拉丁 **153** + CJK **763**),四款并集有字形 **1013**。
`ScvbSans` 的 148 = 153 + 2(U+00A0、U+202F)− 7(上游本来就缺:`⇕ ① ② ④ ⓘ ⚠ ✕`);
`ScvbMono` 的 144 = 153 + 2 − 11(上游本来就缺:`← → ↔ ⇒ ⇕ ① ② ④ ⓘ ⚠ ✕`)。
改前(基线)实测就已经是 153 / 763 / 916;下面历史记录里的 767 / 920 是 2026-09 当时的读数,
本文件只记当次实跑,**以每次 gate 3h 为准**。

> **以下 2026-09 的几段是字体换成 Source Sans 3 / DM Mono 之前的历史记录**:其中的字节数、版本号与「本次」
> 都指当时那一批(拉丁两款当时是另外的上游字体),不是现行值;留着是因为它们记下了「怎么对拍字符集的
> 增删」「怎么核上游版本没漂移」这些做法。

本次生成(2026-09-02,[SL-276] 的「稍后」按钮带进「稍」、[SL-273] 的响度换档影响面文案
更正再带进「材 派 素」,共 4 个新汉字)的规模:拉丁 **153** 字符,CJK **772** 字符,合计 925。
三语文案上千条,靠手抄字表必然漏字,故文案一改就重跑脚本,不再维护第二份字符清单。

> **[SL-396] 2026-09-11 原地重跑**(#256:v5.6.13 收口新增的两条 analyze 拒回执词条带进了
> 原子集没有的字形 —— gate 3h 当场报缺 `跑` U+8DD1):`python scripts/fetch_fonts.py` 重生成
> `ScvbSans.woff2` **20624** / `ScvbMono.woff2` **12236** / `NotoSansSC.woff2` **258452** 字节
> (`SpaceGrotesk.woff2` 未变,**没有手改 woff2**)。
>
> 与上一段那组数(772 / 925)为什么不同,先看脚本动没动
> (`git log --oneline --since=2026-09-02 -- scripts/fetch_fonts.py scripts/check-font-coverage.py`):
>
> ```
> 3639bce 2026-09-06 fix(ui): [SL-371/SL-373] 「稍后」改成「撤销更改」(写回基线);
>                          建议类横幅加可关闭的 ✕ (#244)
>          scripts/check-font-coverage.py | 4 +++-   (3 insertions, 1 deletion)
> ```
>
> ⇒ **尺子没动。** `git show 3639bce -- scripts/check-font-coverage.py` 实得:那一次只改了
> `KNOWN_ABSENT_UPSTREAM` 里 `✕` 那一条的**说明文字**(把逐条出处改成指路,外加一句注释),
> 计数逻辑一个字没动(该 commit 也没碰 `fetch_fonts.py`)。所以 772→767 / 925→920 这个差值
> 只来自**被量的 `web/`**(两次扫描之间文案的增删),不是量具换了刻度。
>
> 本次实跑 **拉丁 153 / CJK 767 / 合计 920**;2026-09-02 那段记的是**当次读数** 772 / 925,
> 差值来自两次扫描之间 `web/` 文案的增删。**本文件只记当次实跑,以每次 gate 3h 为准。**

> **[SL-414] 2026-09-15 原地重跑**(#261 第 3 推:`wave.tipMinSeg` 的 zh 词条补「时间相接的
> 相邻段」并把全称句收窄成带条件那句,带进原子集没有的字形 —— gate 3h 当场报缺 `孤` U+5B64):
> `python scripts/fetch_fonts.py` 重生成 **`NotoSansSC.woff2` 258392** / **`ScvbSans.woff2`
> 20652** / **`ScvbMono.woff2` 12232** 字节(`SpaceGrotesk.woff2` 未变,**没有手改 woff2**);
> 本次实跑 **拉丁 153 / CJK 767 / 合计 920**。
>
> **added / removed 逐字比对**(照下面 SL-396 那段的先例;本次读数与 SL-396 那次**总数逐字相同**,
> 而 `孤` 确实是**新**带进来的 ⇒ 必然挤掉了一个字,故必须列出):拿**同一份** `scripts/fetch_fonts.py`
> 的 `build_charsets()` 对 **base(`76ffb04`)的 `web/`** 与**当前 `web/`** 各跑一次。导出 base 用
>
> ```bash
> git archive --format=tar 76ffb04 web web-preview scripts/fetch_fonts.py | tar -x -C <临时树>
> ```
>
> —— ⚠ **`scripts/fetch_fonts.py` 必须一起导**:`build_charsets()` 的 `ROOT` 由**脚本自身路径**推出
> (上一级),只导 `web`/`web-preview` 的话 base 那棵树**没有量具**,下面片段的 `base = load(...)`
> 会直接 `FileNotFoundError`(PR #261 第 5 轮复审实测)。本 PR 未改该脚本,两棵树的量具逐字节相同
> ⇒ 这正是「同一把尺子量两次」。**不写 .git、不联网**。⇒
> **拉丁侧 added / removed 双向皆空**;**CJK 侧 added = `孤`(U+5B64)一个、removed = `弃`(U+5F03)一个**
> —— 进的是新口径句的「孤段 / 孤立短段」,出的是 zh 词条里被改写掉的那个词:base 的值是
> 「短于此长度的段会被直接**丢弃**(在前后留白之前判定)…」,本版改成「短于它的自动段会被**丢掉**…」,
> `弃` 只活在词条字面量里(`web/` 其余处的 `弃` 全在注释里,`scan_sources` 不取注释)⇒ 一进一出,
> 总数不变。**复现命令**(两处 `ROOT` 指各自那棵树):
>
> ```python
> import importlib.util
> def load(tag, path):
>     s = importlib.util.spec_from_file_location(tag, path); m = importlib.util.module_from_spec(s)
>     s.loader.exec_module(m); return m
> cur  = load('cur',  r'<本仓>\scripts\fetch_fonts.py')
> base = load('base', r'<base 临时树>\scripts\fetch_fonts.py')   # 临时树里要有这份量具(见上)
> lc, cc, _ = cur.build_charsets();  lb, cb, _ = base.build_charsets()
> print('LATIN added/removed:', sorted(set(lc)-set(lb)), sorted(set(lb)-set(lc)))
> print('CJK   added/removed:', sorted(set(cc)-set(cb)), sorted(set(cb)-set(cc)))
> ```
>
> **字节走向与所需字符集的增量看着对不上**(zh 只增字,`NotoSansSC` 反而小 60 B;拉丁所需集
> 一字未变,`ScvbMono` −4 B / `ScvbSans` +28 B)—— 所以逐款读了 `name` 表的版本段,与**重生成前
> 那一版**对拍。**读数出处**:当次实跑用的是一次性脚本(不在仓内,`build-*/` 被 `.gitignore` 挡着);
> 复现请照下面这段内联片段 —— ⚠ 旧版字节**不能**用 `git show HEAD:`,那三个 woff2 是在 **`2a7dfec`**
> 落地的,`HEAD` 读到的已经是**新**字节,拿它当「旧版」这段就退化成恒真句(PR #261 第 5 轮复审实测);
> 钉**重生成前那个 commit**(`2a7dfec^`,`git cat-file -s` 可验:`ScvbSans` 20624 / `ScvbMono` 12236 /
> `NotoSansSC` 258452 / `SpaceGrotesk` 12848):
>
> ```python
> import io, subprocess
> from fontTools.ttLib import TTFont
> OLD = '2a7dfec^'   # 重生成前那一版;别用 HEAD(见上)
> for rel in ('web/fonts/SpaceGrotesk.woff2', 'web/fonts/ScvbSans.woff2',
>             'web/fonts/ScvbMono.woff2', 'web/fonts/NotoSansSC.woff2'):
>     new = TTFont(rel, lazy=True)['name'].getDebugName(5)
>     old = TTFont(io.BytesIO(subprocess.run(['git', 'show', OLD + ':' + rel],
>                                            capture_output=True, check=True).stdout),
>                  lazy=True)['name'].getDebugName(5)
>     print(rel, '|', old, '->', new, '|', '未动' if old == new else '**变了**')
> ```
>
> (这段的「未动」是**有信息量**的:两侧字节确实不同,版本段却逐字相同 —— 这正是「字节差不是上游
> 版本漂移」那句话的证据。)
>
> | 文件 | nameID 5(版本)旧 → 新 | nameID 3(唯一 ID) |
> | --- | --- | --- |
> | `SpaceGrotesk.woff2` | `Version 2.000` → `Version 2.000` **未动** | `2.000;FK;SpaceGrotesk-SemiBold` **未动** |
> | `ScvbSans.woff2` | `Version 3.201` → `Version 3.201` **未动** | `3.201;Synchain;ScvbSans-Regular` **未动** |
> | `ScvbMono.woff2` | `Version 2.3` → `Version 2.3` **未动** | `2.3;Synchain;ScvbMono-Regular` **未动** |
> | `NotoSansSC.woff2` | `Version 2.004-H2;hotconv 1.0.118;makeotfexe 2.5.65603` → 同串 **未动** | `2.004;ADBO;NotoSansSC-Thin;ADOBE` **未动** |
>
> ⇒ **四款的版本段逐条未动**,字节差**不是上游版本漂移**:CJK 侧是「所需集一进一出、产物 −60 B」
> 的子集重压缩浮动,拉丁两侧 ±几字节同源(两条路线每次都会重新拉一遍上游字节,产物非逐位可复现)。
> 上游版本**不该**靠这一次字节差去推 —— 要问版本请读上表(它现在是本目录的当次记录)。
> **`fetch_fonts.py` 该不该钉上游版本不在本卡**,统筹已另立 **SL-418** 封存;本推未动该脚本。

> **拉丁那一栏的 152 → 153 不是本批新增的字**,是把上一版写岔的计数补正回来。
> 上一版正文写「拉丁 152 / 合计 920」,而拿同一份 `fetch_fonts.py`(本批未改动它)
> 对上一版的 `web/` 实跑 `build_charsets()`,拉丁集**当时就已经是 153**(合计 921)。
> 这也解释了为什么本批三款拉丁 WOFF2 的字节数一个没动:拉丁侧的所需字符集根本没变。
> 逐字比对上一版与本版的两个子集:拉丁侧 added / removed 双向皆空,CJK 侧 added 恰为
> 「稍 材 派 素」四个 —— 与上面那句话对得上。

> **这份 README 从前那句「不重跑就会上屏方块,而 CI 查不出」在 2026-08 被兑现了。**
> 2026-08-17 之后 i18n.js 连改四批词条,子集一次没重跑,`feature/v1` 主线带着 200 多个
> 无字形字符(含「卡箍」这种正经词条)一路合入,八道门禁没有一道看得见 —— 因为当时
> 根本没有任何一道门禁在看字体。现在有了:`scripts/check-font-coverage.py`(gates **3h**)
> 逐字比对「重算出的所需字符集」与「四个 woff2 的 cmap」,缺一个字就红并列出缺字。
> 改完文案忘了重跑,提 PR 前的 gates 就会拦下。

### 各家上游本来就缺、由字体栈回退的字形

三款拉丁字体各有几个字形上游本来就没有(在钉死的上游文件上实测),子集里自然也没有,由字体栈回退到
`Noto Sans SC`(它有):

| 文件                 | 缺的字形(另加下一节的 `⇕ ✕`,四款都缺)  |
| -------------------- | ------------------------------------------ |
| `SpaceGrotesk.woff2` | `⇒ ① ② ④ ⓘ ⚠`                              |
| `ScvbSans.woff2`     | `① ② ④ ⓘ ⚠`(Source Sans 3 有 `⇒`)       |
| `ScvbMono.woff2`     | `← → ↔ ⇒ ① ② ④ ⓘ ⚠`(DM Mono 另缺箭头)  |

这正是三条栈都必须把 `'Noto Sans SC'` 排在拉丁字体之后、系统字体之前的原因——回退目标是内嵌字体,
不依赖宿主系统字体。回退字形由 Noto 画,字面与宽度都不是 DM Mono 的,它出现在读数旁时要留意对齐。
gates 3h 的 `[INFO]` 只列「三款拉丁字体全缺、由 Noto 兜」的那几个(`① ② ④ ⓘ ⚠`),不判红;逐家族的缺字表
登记在 `check-font-coverage.py` 的 `PER_FAMILY`,**两个方向都会保鲜**:某字有了字形、或词条不再用到它,
门禁立刻判红要求删条目,不会烂成「加进去就永远绿」。

### 四款上游都没有的两个字形

`⇕`(U+21D5,Wave 纵向缩放读数)与 `✕`(U+2715,选区 chip / 面板标题栏关闭键)在
**Space Grotesk 2.000 / Source Sans 3 3.052R / DM Mono 1.000 / Noto Sans SC 2.004
四款全量字体的 cmap 里都不存在**,重跑 `fetch_fonts.py` 也补不上。它们现在靠宿主系统字体
上屏(Windows/WebView2 = Segoe UI Symbol,画得出,但不是我们的字面)。

真正的修法是改词条的字形,属 UI 侧改动,未在 #454 / #455 里做:
`✕` → `×`(U+00D7)最省事,四款现有子集都有 `×`,换了立即生效。
`⇕` → `↕`(U+2195)没那么省事:Source Sans 3 上游有 `↕`,但 DM Mono 与 Space Grotesk 上游没有,
现有 Noto 子集也没有(它不在所需字符集里),而「⇕ 34」是读数、按 #455 属 DM Mono 的地盘 ——
换成 `↕` 之后字形仍会落到系统字体,除非同时把它收进所需集并重生成 Noto,或把这枚图标挪到 sans。
在那之前,这两个字记在 `check-font-coverage.py` 的 `KNOWN_ABSENT_UPSTREAM` 白名单里,gates 3h 打 `[INFO]` 放行。**这张白名单会自己保鲜**:
条目一旦真有了字形、或已不再被任何文案使用,门禁立刻判红要求删条目 —— 它不会烂成
「加进去就永远绿」。

## 字重纪律

内嵌的字重范围:Space Grotesk 600(静态)、`SCVB Sans` 可变 400–700、`SCVB Mono` 500(静态)、
Noto Sans SC 可变。`tokens.css` 里每条 `@font-face` 的 `font-weight` 描述符区间照此声明
(`Space Grotesk` `400 700`、`SCVB Sans` `400 700`、`SCVB Mono` `400 500`、`Noto Sans SC` `300 700`),
配 `base.css` 里 body 的 `font-synthesis: none`——请求的字重超出内嵌范围时宁可整字回退到系统字体,
也不合成伪粗/伪斜(小字会发糊)。`SCVB Mono` 只有 Medium 一个文件,元素请求 400 或 600 都落在它上面,不合成。

> **`SCVB Sans` 的 `font-weight: 400 700` 描述符不得删除或改成单值。**
> 上游 Source Sans 3 VF 的 `fvar` 轴是 `wght 200..900`,**默认实例是 ExtraLight(200)**
> (name ID 1 = 「SourceSans3VF」、默认实例名 ExtraLight)——与下面 Noto 是同一类陷阱。
> `fetch_fonts.py` 用 fontTools 的 instancer 把轴**收窄到 400–700 并把默认实例改成 400**,
> 命名实例只剩 Regular / Medium / Semibold / Bold,不再有 200 的发丝体。
> 即便如此,`@font-face` 的描述符区间仍不能丢:它把元素计算出的字重打到 wght 轴并夹在 400–700;
> 改成单值(如 `font-weight: 400`),拉丁界面所有 600 的小标、标题、按钮都会被夹回 400 而不报错。
> 字体侧由 gates 3h 断言轴范围恰为 400 / 400 / 700;CSS 描述符目前没有门禁读它,删了不会红,靠这条纪律。

> **NotoSansSC.woff2 的 `font-weight: 300 700` 描述符不得删除或改成单值。**
> 上游 Noto Sans SC 可变字体的 `fvar` 轴是 `wght 100..900`,**默认实例是 Thin(100)**
> (name ID 1 = 「Noto Sans SC Thin」);本地子集化保留整条 wght 轴,这一点与旧的
> `text=` 产物完全一致。
> 现在中文能正常显示,靠的正是 `tokens.css` 那条 `font-weight: 300 700` 描述符把计算出的
> 字重打到 wght 轴并夹在 300–700;删掉或改成单值,默认 Thin 实例会接管,全部中文变成发丝细体,
> 而三道门禁一条都查不出来。

## 纵向度量归一

`SCVB Sans` 与 `SCVB Mono` 的纵向度量**写进字体文件**,而不是只靠 CSS:`hhea` 的 ascent / descent / lineGap
与 `OS/2` 的 sTypoAscender / sTypoDescender / sTypoLineGap 都写成 **1025 / −275 / 0**(upm 1000),
`fsSelection` 的 `USE_TYPO_METRICS`(第 7 位)置位,`usWinAscent` / `usWinDescent` 取不小于 1025 / 275 且盖住
子集字形包络(实测 `ScvbSans` 1025 / 295,`ScvbMono` 1025 / 277,防裁切)。可变字体的 `MVAR` 里若有纵向度量项
(`hasc` / `hdsc` / `hlgp` / `hcla` / `hcld` 等)会让各字重度量不一致,生成时一律去掉(Source Sans 3 的 `MVAR`
本来只有 `stro`、`xhgt`)。上游原值:Source Sans 3 为 1000 / −326 / 0,DM Mono 为 992 / −310 / 0,都没开 `USE_TYPO_METRICS`。

**为什么**:`body` 没设 `line-height`,行盒高度由首选字体(拉丁字体)的度量决定。1025 / −275 / 0 是这两个文件
**换字体之前**(IBM Plex)的值;不归一的话,中文界面每行的行盒会比以前多约 1px(12px 字号实测),而
「中文界面只允许拉丁字母与数字的字形变化、版式不变」是验收项。**为什么不只用 CSS**:`tokens.css` 里另写了
`ascent-override: 102.5%` / `descent-override: 27.5%` / `line-gap-override: 0%`,但这组描述符在 macOS WKWebView
(Safari < 27.3)与较旧的 WebView2 上不生效,所以它只是双保险,主手段是字体文件里的度量。

**守门**:gates 3h(`check-font-coverage.py`)断言 hhea / typo 为 1025 / −275 / 0、`USE_TYPO_METRICS` 置位、
Win 度量盖住子集字形包络、`MVAR` 无纵向项、`wght` 轴为 400 / 400 / 700、两款都含 U+00A0 与 U+202F、
`ScvbMono` 的 U+202F 与 U+00A0 是同一个字形;`--self-test` 逐条把字体改坏,每条都必须判红。

## 保留字体名(RFN)

OFL-1.1 **§3** 规定:Modified Version **不得使用**上游声明的 Reserved Font Name(RFN)。
**子集化就是修改**,所以本目录四款全部受这一条约束,逐款核验结论(登记在
`scripts/check-font-names.py` 的 `RESERVED`,与 `THIRD-PARTY-NOTICES.md` 的字体一节同源):

| 文件                 | 上游 RFN | 处置                                          |
| -------------------- | -------- | --------------------------------------------- |
| `SpaceGrotesk.woff2` | 无       | 上游版权行没有 RFN 声明,原样分发              |
| `ScvbSans.woff2`     | `Source` | 已改名:`SCVB Sans` / `ScvbSans-Regular`(含 nameID 25 与命名实例的 PostScript 名 `ScvbSansVF-*`) |
| `ScvbMono.woff2`     | 无       | 无 RFN,改名只为 CSS 族名不随上游变:`SCVB Mono` / `ScvbMono-Medium`;样式名保留 Medium,`name` 表不得残留 `DM Mono` / `DMMono`(署名记录除外) |
| `NotoSansSC.woff2`   | `Source` | 分发名本就不含它,不必改名;登记在册守住不回归 |

> **改名改的是字体 `name` 表,不是文件名。** §3 管的是「呈现给用户的字体名」——它存在
> woff2 的 `name` 表里(nameID 1 家族 / 3 唯一 ID / 4 全名 / 6 PostScript 名 / 16·17 排版家族;
> Source Sans 3 另有 nameID 25 与 `fvar` 命名实例的 PostScript 名,同样要改,而被 `fvar` 引用的记录不能删)。
> 文件改叫 `ScvbSans.woff2`、CSS 里也写了 `'SCVB Sans'`,但 `name` 表仍是上游名字的话,
> 装进系统字体册、被 DevTools 字体面板或 PDF 导出读到的**依然是上游名**,违规照旧,
> 而 diff 看着已经改完了。改名由 `fetch_fonts.py` 的 `rename_font()` 在生成期做,
> `cmap` 与字形一字未动 —— **视觉零变化**。

版权(nameID 0)、商标(7)、许可证声明与 URL(13/14)四条署名**永不改写**,随分发逐字保留
(OFL-1.1 §2 的随附义务),因此也不参与 RFN 断言 —— OFL 惯例的版权行本身就写着
"with Reserved Font Name 'X'",`ScvbSans.woff2` 与 `NotoSansSC.woff2` 的 nameID 7 逐字是
"Source is a trademark of Adobe…",`ScvbMono.woff2` 的版权行里有 "The DM Mono Project Authors";
把它们算进断言只会制造恒红。

回归由 `scripts/check-font-names.py` 守住(gates **3k** + `.github/workflows/compliance.yml` 两步),
两个面都扫:

1. **每款 woff2 的 `name` 表**逐条比对 —— **woff2 是 brotli 压缩的,grep 二进制不命中
   不等于名字已清除**,只有解表才算证据。目录里出现未登记的 `.woff2` 同样判红:新增家族
   必须先核 RFN 再进包,没有默认放行。
2. **随分发进包的文本资源**(`web/` 下的 `.css`/`.js`/`.html`,vendored 的 `web/js/juce/` 除外)
   里的字体名。违规面共三处 —— 文件名、`@font-face` family 与字体栈字面量、`name` 表 ——
   只守两头的话,把 family 改回上游字体名而 woff2 一字不动,解表照样全绿,而进了
   `.vst3` 的 CSS 又在向用户呈现 RFN。判据**只落在字体名上下文**:字体声明值
   (`font-family:` / `font:` 简写 / 驼峰 `fontFamily` 的赋值)、`--ff-*` 字体栈变量、
   含 CSS 通用族关键字的字符串字面量(含反引号模板串,canvas 的 `ctx.font` 已在用)、
   以及 `src: local(…)` 里的家族名(它指的是装在用户机器上的那款上游字体)。
   不做整文件 grep:RFN "Source" 是个常用词,整文件扫会在 `source_channels` 这类标识符上
   刷出几十条假红,而假红的结局通常是整道扫描被关掉。非 UTF-8 的文件判红,不替换坏字节
   接着扫 —— 坏字节可能正落在 RFN 中间,那就成了「扫过了但没扫到」。

门禁自身另有 `--self-test`(与隐私门禁 3j 同款,排在扫描之前),用仓内真字体与临时样例
就地合成坏样例,验证:Source Sans 3 的非署名 `name` 记录(nameID 1 / 5 / 9 / 10 / 25 与命名实例的
PostScript 名)里写回上游名必红,大小写变体必红,署名记录(nameID 0 / 7)不误伤;DM Mono 的 nameID 3 / 6 / 16
写回上游名必红,样式名被改回 Regular 必红,版权行里的 "DM Mono" 不误伤;未登记字体必红;
文本资源里每一类字体名上下文各一个样例、各一条断言(`font-family:` 声明、字符串字面量、模板串、
驼峰 `fontFamily`、转义引号、`font:` 简写、`src: local(…)`;合成一个文件数条数是没牙的:同一行
常被两条路重复命中,删掉一类支持后条数仍够)必红;常用词 `source_channels` 与 vendored 目录不误伤;
非 UTF-8 必红。

## 重新生成

新增/改动 UI 文案或语言后必须重跑(否则新字上屏是方块):

```bash
python -I scripts/fetch_fonts.py                  # 重生成四个文件(联网;Source Sans 3 / DM Mono 也可读本地副本,见下)
python -I scripts/fetch_fonts.py --only ScvbSans.woff2,ScvbMono.woff2                    # 只重生成列出的文件,其余不打开、不写
python -I scripts/fetch_fonts.py --only ScvbSans.woff2,ScvbMono.woff2 --source-dir <目录> # 同上,但两款上游从本地副本读,不联网
python -I scripts/fetch_fonts.py --print-charset  # 只看扫出来的两个子集(拉丁 + CJK),不联网
python -I scripts/fetch_fonts.py --help           # 用法
python -I scripts/check-font-coverage.py          # 校验产物覆盖与度量(gates 3h 跑的就是它,不联网);--verbose 看逐字亏空,--self-test 自检
python -I scripts/check-font-names.py             # 校验保留字体名(gates 3k 跑的就是它,不联网);--self-test 自检
```

`--only` 没列出的输出文件不打开、不写,脚本末尾对它们打印 `UNCHANGED <文件> <sha256>`(文件不存在则硬失败)。
换 Source Sans 3 / DM Mono 或改字符集时只重做这两个,**`SpaceGrotesk.woff2` 与 `NotoSansSC.woff2` 必须逐字节不变**
(重跑后看 `git status`,或对比 SHA-256)。`--source-dir <目录>` 里放 `VF-source-sans-3.052R.zip`
(或已解出的 `SourceSans3VF-Upright.ttf`,放在目录根或 `ss3/` 子目录)与 `DMMono-Medium.ttf`;
**不论从网上还是本地读,都先按脚本里钉死的 SHA-256 校验,不符即硬失败**。
需要 `fontTools` + `brotli`(`pip install fonttools==4.60.1 Brotli==1.2.0`,与 CI 的 `compliance.yml` / `format.yml`
同版本:子集与 `name` 表读写的细节随 fontTools 版本变);`--print-charset` / `--help` 不碰这两个包。

法语重音是否真被扫进来,只能看 `--print-charset` 打印的 **LATIN** 那一行(CJK 行看不出)。
**只有 `fetch_fonts.py` 的网络路线联网,产物是离线资产。** 输出文件名的真源是 `fetch_fonts.py` 的
`LATIN_OUTPUTS` / `CJK_OUTPUT`:`check-font-coverage.py` 的 `LATIN_FONTS` 从它派生,
`check-font-names.py` 的 `RESERVED`(逐款人工核过的 RFN 结论,不可派生)在导入期与它对拍键集,
所以换文件名改真源那一处即可,漏登记会直接判红。另需手工同步的只剩 web 侧两处引用:
`web/shared/tokens.css` 的四条 `@font-face`(family 与 `url()`)与 `web/shared/trajectory-chart.js`
的 `STYLE_FALLBACK.mono` —— 这两处若把上游名写回去,由上文第 2 条的文本资源扫描判红。
改**家族名**还要同步 `fetch_fonts.py` 的 `RENAME`(它与 `RESERVED` 同样在导入期对拍)。
`cmake/ScvbWebAssets.cmake` 用 `file(GLOB)` 扫 `web/fonts/*.woff2`,不绑文件名。

### 三条取字体路线(按家族分工)

| 家族                       | 路线                                                                                        | 为什么                                                                                                   |
| -------------------------- | ------------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------- |
| `Space Grotesk`            | Google Fonts CSS2 `text=`,Google 直接返回子集 WOFF2                                         | 拉丁集有上界(约 150 字符),URL 恒在 1KB 内;且 `text=` 返回**所请求字重(600)的静态实例**              |
| `Source Sans 3`、`DM Mono` | 取**钉死**的上游文件(release 包 / google/fonts 固定 commit),校验 SHA-256,本地 `fontTools` 子集化 + 改名 + 度量归一;`--source-dir` 可离线读本地副本 | 要钉死版本与哈希、收窄字重轴并改默认实例、强制带 U+00A0 / U+202F、映射 U+202F、写度量,`text=` 接口一样都做不到 |
| `Noto Sans SC`             | 下载 google/fonts 上游全量可变字体,本地 `fontTools` 子集化                                  | CJK 集当前 763 字(随文案增删,有增有减),`text=` 的 GET URL 会撞上限                                    |

两款钉死的上游:Source Sans 3 = adobe-fonts/source-sans release `3.052R`(commit `ed1808970eb3c7301c9a523bee26473ba0bb62fa`)
的 `VF-source-sans-3.052R.zip` 里的 `VF/SourceSans3VF-Upright.ttf`;DM Mono = google/fonts commit
`bd8f81ddb5c74d5c8897b36ad88b440266245103` 的 `ofl/dmmono/DMMono-Medium.ttf`。URL 与 SHA-256 以
`fetch_fonts.py` 的 `SOURCE_URL` / `SOURCE_SHA256` / `SOURCE_TTF_SHA256` / `DM_URL` / `DM_SHA256` 为准,
`THIRD-PARTY-NOTICES.md` 同步登记,换版本时三处一起改。

**为什么 CJK 侧必须离开 `text=`:**`text=` 走 GET,实测 URL 约 7.1KB 尚可,7.5KB 起
Google **不报 414,而是静默忽略 `text=`**,改返回 101 段 `unicode-range` 分片 CSS。老脚本的正则
只取第一段 `src:`,于是下载到一个 **12 字形的碎片**当成完整子集写进仓库,全程退出码 0。
这次重跑第一遍就踩中了这个坑(920 字符 → URL 7561 字节),是 gates 3h 当场拦下的。
现在 `fetch_fonts.py` 对 `text=` 这条路(现在只剩 Space Grotesk)加了两道硬失败:URL 超 7000 字节直接退出;
返回的 `@font-face` 不止一段直接退出;并且每款下载完都用 `fontTools` 回读 cmap 断言覆盖率。

## 离线回退(当前未启用)

`SCVB Sans` / `SCVB Mono` 的离线路径就是 `--source-dir` 读钉死的上游副本(见上),是正常路径,不算回退。
真正的回退只剩 `Space Grotesk` / `Noto Sans SC` 在构建/开发机取不到上游时的应急口径:把 Bridge 仓
`web/fonts/` 里**同名**的 `SpaceGrotesk.woff2` / `NotoSansSC.woff2` 复制过来占位,并在本节顶部醒目注明
「占位子集,字形不全」。占位子集只含 Bridge 那 40 个汉字,SCVB 的 763 个 CJK 字会大面积缺字 ——
走回退期间 **gates 3h 会一直红**,这是刻意的:占位子集就是缺字状态,不该看起来像正常态。
**不要**把 Bridge 的 `BridgeSans.woff2` / `BridgeMono.woff2` 拷过来顶替这两款拉丁字体:它们不是
Source Sans 3 / DM Mono,拷回来就是换回旧字体,而且是未登记文件,gates 3k 会判红。

当前四款均为**实跑生成的 SCVB 真子集**,未走回退(Source Sans 3 与 DM Mono 来自钉死的上游字节)。
`check-font-coverage.py` 实测:所需 **916** 个字符(拉丁 153 + CJK 763)全部有字形 —— 白名单那 2 个除外
(`⇕` `✕`:四款上游家族本身就没有,由宿主系统字体上屏,见上文那一节)。
三款拉丁字体按设计各缺几个字形(逐家族见上文「各家上游本来就缺」一节),逐字回退到 Noto,`[INFO]` 不判红。
