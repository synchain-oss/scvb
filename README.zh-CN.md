[English](README.md) | **简体中文**

[![License](https://img.shields.io/github/license/synchain-oss/scvb?style=flat-square)](LICENSE)
[![Build](https://img.shields.io/github/actions/workflow/status/synchain-oss/scvb/build-vst3.yml?branch=dev&style=flat-square&label=build)](https://github.com/synchain-oss/scvb/actions)
[![pluginval](https://img.shields.io/badge/pluginval-strictness%205-brightgreen?style=flat-square)](https://github.com/Tracktion/pluginval)
[![Release](https://img.shields.io/github/v/release/synchain-oss/scvb?include_prereleases&style=flat-square)](https://github.com/synchain-oss/scvb/releases)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64%20%C2%B7%20macOS%20arm64%20beta-blue?style=flat-square)](#系统要求)

# SCVB — Synchain Vocal Balancer

> 把多轨人声的声像和音量放在一起算好,再写成 DAW 里普通的自动化。

<p align="center"><img src="docs/images/readme/hero-zh.webp" alt="SCVB 把所有人声轨放在一起分析,给每一轨算出声像和音量曲线,直接写成 DAW 自动化" width="100%"></p>
<p align="center"><sub>示意图。两个窗口是 SCVB Output 与 SCVB Monitor,使用演示数据。</sub></p>

多人合唱或和声声部很多的歌,每条人声轨都要画声像和音量自动化,手工画要花上几个小时,而且全是重复劳动。SCVB 替你做第一遍:把所有人声轨放在一起分析,给每一轨算出一条声像曲线和一条音量曲线。

[官网](https://www.synchain.cn/zh/scvb) · [下载](https://github.com/synchain-oss/scvb/releases) · [快速上手](#快速上手) · [看介绍片(1:56)](https://www.bilibili.com/video/BV1fPJQ6FEkZ/)

> **状态:预发布(beta)阶段。** 现在能下载的是 Windows 版(VST3),在 [Releases 页](https://github.com/synchain-oss/scvb/releases)。Apple Silicon 的 macOS 版(VST3 与 Audio Unit)还是测试中的 beta,Releases 上暂时没有 Mac 的安装包。本页已经按下一个 beta 来写,个别细节比现在能下载的版本新。正式版发布之前,功能与界面仍可能调整;已知限制见 [KNOWN_ISSUES](docs/KNOWN_ISSUES.md)。

## 为什么用 SCVB

- **每个声部都有自己的位置。** 所有人声轨放在一起分析,各声部彼此错开,段落之间的响度接近一致。
- **整首歌只要三步。** 播一遍,点一下,DAW 开 Latch 或 Write 再播一遍,每条人声轨的声像和音量就都成了自动化。
- **最后怎么定,由你说了算。** 写进 DAW 的是普通的自动化,最多 30 条(15 轨,每轨声像、音量各一条)。之后照常手工微调,做法和 Waves 的 Vocal Rider 那种「先打印、再微调」一样。
- **你改过的地方会留着。** 手工改过的分段,重新分析时不会被覆盖;锁定的分段,连「重新识别(含手动段)」也不会动它。
- **免费、开源、不联网。** 以 [GPL-3.0-or-later](LICENSE) 开源。没有账号、更新检查和使用统计;采集时只存响度特征,不存音频。
- **大编制也够用。** 每组最多 15 轨人声,8 个互相独立的组(A–H),2 个版本槽可以对比。

<p align="center"><img src="docs/images/readme/pan-spread-zh.gif" alt="15 个声部起初挤在正中,随后散开,在左右之间各占一个位置" width="720"></p>
<p align="center"><sub>交给 SCVB 前后:15 个声部从挤在一起到各有位置。示意动画,声像取自真实工程,音量为合成数据。</sub></p>

## 怎么用

在每条人声轨上插一个 **SCVB Input**,在人声总线上插一个 **SCVB Output**,然后分三步:

<p align="center"><img src="docs/images/readme/how-it-works-zh.jpg" alt="怎么用:01 采集,正常播放一遍;02 分析,点一下;03 写入,DAW 开 Latch 或 Write 再播一遍" width="100%"></p>
<p align="center"><sub>三步用法示意图。</sub></p>

1. **采集。** 打开采集开关,把歌正常播放一遍。
2. **分析。** 点一下**分析**。
3. **写入。** 把 DAW 的自动化模式设为 Latch 或 Write,打开输出开关并确认,再播一遍。

<p align="center"><img src="docs/images/readme/automation-write-zh.gif" alt="一个 Latch 模式的 DAW 自动化窗口:随着播放线前进,三条人声轨的声像和音量车道逐条画出" width="720"></p>
<p align="center"><sub>播放时,SCVB 为每一轨写出声像和音量两条自动化。示意动画,不是 DAW 录屏。</sub></p>

完整的摆放方法和必须遵守的规则见[快速上手](#快速上手)。

<p align="center"><a href="https://www.bilibili.com/video/BV1fPJQ6FEkZ/"><img src="docs/images/readme/video-thumb-zh.webp" alt="SCVB 介绍片封面,带播放按钮,写着「在 B 站观看 · 1:56」" width="560"></a></p>
<p align="center"><sub>在 B 站看 SCVB 介绍片(1:56)。片子是动画,不是录屏;片尾显示的是早先的版本号。</sub></p>

## 插件组成

**两个插件,一套系统。** **SCVB Input** 插在每条人声轨上负责采集;**SCVB Output** 插在人声总线上,负责分析、平衡、求和,并替换总线输入。另有一个可选的第三件 **SCVB Monitor**:只读窗口,用来看整组的声像与音量变化。界面逐 tab 的说明见[用户手册](docs/USER_GUIDE.zh-CN.md)。

<table>
  <tr>
    <td width="50%"><img src="docs/images/readme/shot-master-zh.jpg" alt="SCVB Output 整体调整页"><br><sub><b>Output · 整体调整</b> —— 采集、分析、写入;每一轨的声像和音量一眼看清</sub></td>
    <td width="50%"><img src="docs/images/readme/shot-tracks-zh.jpg" alt="SCVB Output 轨道页"><br><sub><b>Output · 轨道</b> —— 每一轨的主唱、配对、冻结和实时电平</sub></td>
  </tr>
  <tr>
    <td width="50%"><img src="docs/images/readme/shot-waveform-zh.jpg" alt="SCVB Output 波形与分段页"><br><sub><b>Output · 波形与分段</b> —— 按乐句分段,每一段都能单独改、单独锁</sub></td>
    <td width="50%"><img src="docs/images/readme/shot-monitor-zh.jpg" alt="SCVB Monitor"><br><sub><b>Monitor</b> —— 只读观察整组的声像分布与轨迹</sub></td>
  </tr>
</table>

<sub>界面为示意图,使用演示数据,画的是下一个 beta 的界面。</sub>

自动化参数面冻结在 123 个(宿主可见 124),其余一切走 state。

## 系统要求

**Windows**

- Windows 10 1809+ 或 Windows 11,x64
- 任一 VST3 宿主
- WebView2 Evergreen Runtime,用于编辑器 UI(Windows 通常已预装)

**macOS(beta)**

- Apple Silicon(M1 及以后)的 Mac,macOS 11 Big Sur 或更高版本。不支持 Intel Mac
- 宿主必须以 Apple Silicon 原生方式运行:插件只含 arm64 代码,在 Rosetta 下运行的宿主不会列出它们
- 支持 VST3 或 Audio Unit 的宿主。不支持 GarageBand。Logic Pro 只加载 Audio Unit
- 编辑器界面用系统 WebKit(Safari 15.4 或更高)。所有窗口缩放档位都可选,SCVB Output 默认 80%;缩放走 WebKit 原生页面缩放。在 LUNA 3.1.4(Audio Unit,测试包)的一次实测里,SCVB Output 的 65% 和 80%、SCVB Input 的 125% 都切换成功;SCVB Input 低于 100% 的档位和 SCVB Monitor 没有测(见 [KI-16](docs/KNOWN_ISSUES.md))。这只是测试包的一次实测,macOS 的验收还没有完成,所以下面的表里 LUNA 仍写「待验证」
- macOS 版是 **beta**,**没有 Apple 开发者签名、没有公证**:复制完插件后要用 `xattr` 去掉隔离属性(见「安装」)

## 支持的 DAW

<!-- 本表转贴自 docs/DAW_COMPATIBILITY.md §4(该节标题即「README 支持等级表(供 T39b 转贴)」)。
     真源在那一节:改等级只改那里,再同步回本表与 README.md 的对等表。 -->

转贴自 [docs/DAW_COMPATIBILITY.md](docs/DAW_COMPATIBILITY.md) §4,该节始终是本表的真源。Tier 1 = 完全支持 / Tier 2 = 有限制(有你自己能做的规避办法)/ Tier 3 = 未验证或不支持。

| DAW | 版本 | 支持等级 | 状态与已知限制 |
|---|---|---|---|
| Cubase | 14 / 15 | **Tier 1(主测)** | 路由(实时/离线)、存工程重开、自动化写入已用成品插件真机实测通过(Cubase 15 Pro);Cubase 14 在路由 spike 阶段验过路由;自动化藏 Ins 隐藏车道;Input 须在 pre-fader 区最后一格 |
| REAPER | 7 | **Tier 2(部分验证)** | 成品插件在 REAPER 7.82 上实测过路由(实时/离线)、存工程重开,窗口开着时写入自动化通过;只有这一轮,没有长期真机使用;关 GUI 可能不写自动化(需 process all notifications;插件界面会提示保持窗口打开);同机单工程限制 |
| Ableton Live | 12 | **Tier 3(未验证)** | 尚未真机测试。设计上已知:128 参数上限(本插件占 124,余 4);Re-Enable Automation 需点击(写入结束时插件界面会提示);停用 Output 设备后约 5.5 秒无声,之后人声转直通 |
| Studio One | 6 | **Tier 3(未验证)** | 尚未真机测试。设计上已知:自动化模式须在插件窗口内设 Write/Latch;Dropout Protection 会改变 block size |
| LUNA(macOS,Apple Silicon) | — | **Tier 3(beta,待验证)** | 尚未真机测试;首个 macOS beta 发布前计划做一次真机验收。设计上预期(未实测):自动化用 Latch,LUNA 没有 Write;Output 不能放在 Folder 轨上;Input 不能放进 Record FX 槽;用 Apollo 时请切到 Core Audio 模式或关闭 ARM;用 Power 硬停用 Output 会无声约 5.5 秒(KI-6) |
| Logic Pro(macOS,Apple Silicon) | — | **Tier 3(beta / 未在 Logic 实测)** | 未在 Logic 实测。只有 Audio Unit(Logic 不加载 VST3)。设计上预期(未实测):用 Latch 全曲打印;只打印局部区间可能被平线覆盖;先 Create Track 建好 Aux 轨;旁路 Output 即停止调音;冻结用 Source Only。不支持 GarageBand |

> **支持等级说明**:未验证的宿主不代表不能用(插件是标准 VST3 / Audio Unit),只是还没有人在真机上确认过;等级只在真机实测之后才上调。FL Studio 不在 v1 支持矩阵内。macOS 的两行是 beta:macOS 上还没有任何宿主经过真机验证。

## 安装

预发布版(beta)与之后的正式版都发布在本仓库的 [Releases 页](https://github.com/synchain-oss/scvb/releases);也可以从源码自行构建(见下)。

### Windows

1. 从 Releases 页下载 `SCVB-v<版本号>-win64.zip` 与对应的 `.sha256`;
2. 用 `.sha256` 校验下载到的 zip。**权威校验值以 GitHub Release 正文里的 SHA-256 为准**(它由 CI 在构建时产出),两处应当一致;**对不上就不要安装,并告诉我们**;
3. **SCVB 没有做代码签名。** 浏览器或 Windows 可能提示「未知发布者」;解压之前,右键 zip → **属性** → 勾选 **解除锁定** → **确定**。分步说明见[用户手册](docs/USER_GUIDE.zh-CN.md#安装);
4. 解压,把 `SCVB Input.vst3`、`SCVB Output.vst3` 与(可选的)`SCVB Monitor.vst3` **整个 bundle 文件夹**复制到 `C:\Program Files\Common Files\VST3\`;
5. 在 DAW 里重新扫描插件。

### macOS(Apple Silicon,beta)

> macOS beta 包在 LUNA 真机验收通过后才补传到 Release;在那之前 Releases 页上只有 Windows 包。

macOS 的 zip 叫 `SCVB-v<版本号>-macos-arm64.zip`(另有 `.sha256`),里面是三个插件的 VST3 与 Audio Unit(`.component`)bundle,以及 `INSTALL.txt`;下面的步骤以 `INSTALL.txt` 为准。这个版本**没有 Apple 开发者签名、没有公证**,所以安装步骤里要去掉隔离属性。在「终端」里执行:

```
cd ~/Downloads
shasum -a 256 -c SCVB-v<version>-macos-arm64.zip.sha256
ditto -x -k SCVB-v<version>-macos-arm64.zip SCVB-v<version>-macos-arm64 && cd SCVB-v<version>-macos-arm64
for b in SCVB\ *.vst3; do ditto "$b" ~/Library/Audio/Plug-Ins/VST3/"$b"; done
for b in SCVB\ *.component; do ditto "$b" ~/Library/Audio/Plug-Ins/Components/"$b"; done
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/VST3/SCVB\ *.vst3
xattr -dr com.apple.quarantine ~/Library/Audio/Plug-Ins/Components/SCVB\ *.component
killall -9 AudioComponentRegistrar
```

`shasum` 必须输出 `OK`。升级时先删掉旧的 `SCVB *.vst3` 与 `SCVB *.component` bundle(`INSTALL.txt` 里有完整的 `rm` 命令)。`killall` 提示 No matching processes 可以忽略。然后在宿主里重新扫描插件。LUNA 默认启用 Audio Unit:打开 Plug-In Manager,执行 Scan New(或 Rescan All),三个 SCVB Audio Unit 的状态必须是 scanned,不能是 rejected。LUNA 里请用 Audio Unit:macOS 上的 LUNA 默认不启用 VST3,而且只在 `/Library/Audio/Plug-Ins/VST3` 里找 VST3,不看上面命令装到的 `~/Library/Audio/Plug-Ins/VST3`。一定要在 LUNA 里用 `.vst3` 的话,按 `INSTALL.txt` 的说明给这台 Mac 的所有用户安装,再在 Plug-In Manager 里启用 VST3。复制 bundle 请用 `ditto`,不要用 `cp -r`。

**Input 与 Output 都要装。** 这两个插件是一对,共用同一个版本号。**升级时所有 SCVB 插件一起升**:两侧的共享内存协议版本不同时,它们会**拒绝连接**,这是刻意的;即便能连上,混装不同版本也不受支持(新 Output 配旧 Input 时,离线渲染的人声可能被叠加两次)。

**SCVB Monitor 是可选的。** 它是一个只读的旁观窗口,用来看整组的声像运动与分布。它原样直通音频,**没有任何自动化参数**,只读共享数据 —— 从不占用 slot、从不写任何共享段,所以装不装它都不会改变 Input 与 Output 的行为。

## 快速上手

新建一条立体声人声总线,把所有人声轨输出指向它。在每条人声轨插件链的**最后一格**放一个 SCVB Input,在总线的**第一格**放一个 SCVB Output。给每个 Input 选一个 channel id,然后依次采集、分析、打开输出。完整流程见[用户手册](docs/USER_GUIDE.zh-CN.md)的「5 分钟上手」。

动手之前先读这几条。违反其中任何一条,得到的不是「效果差一点」,而是直接坏掉:

<!-- BEGIN GENERATED hard-rules:zh -->
> ⚠️ **必读:SCVB 的九条使用规则,违反其中任何一条都会导致静音、声像位置错误或分析失效。**
>
> 1. **人声轨必须保持 DAW 原有路由,指向 SCVB Output 所在的总线。** 不要把人声轨改成直接送主输出,也不要绕开总线。(ADR-002)
> 2. **SCVB Input 必须插在人声轨插件链的最后一格;SCVB Output 必须插在总线的第一格。** 位置不对会破坏 DAW 的处理顺序假设;各宿主对这一格的具体叫法见 `https://github.com/synchain-oss/scvb/blob/prod/docs/DAW_COMPATIBILITY.md`。(ADR-002 / J45)
> 3. **只有在检测到健康的 SCVB Output 时,Input 才会向下游输出静音——这是设计行为,不是 bug。** 这条静音通路保住了 DAW 依赖图里"先人声轨、后总线"的排序,离线渲染与 REAPER 的预测性多线程下依然成立。**检测不到健康 Output 时(未装、未连上、对端已退出),Input 自动切回直通**,80ms ramp 过渡、5 秒滞回防抖(滞回只作用于"静音 → 直通"方向;"直通 → 静音"在确认健康后立即 80ms ramp),所以你不会因为只装了一个插件就得到一条没有声音的轨道。(ADR-002 / J12 + J32)
> 4. **人声轨与总线的宿主 pan 必须保持居中。** SCVB 内部用 equal-power pan,与宿主 pan law 无关;宿主 pan 不居中会叠加出错误声像。(ADR-010)
> 5. **每个 channel id 在同一个组内唯一,而同一条人声轨只能属于一个组。** 同组内两个 Input 抢同一个 channel 时,后来者会看到"channel 冲突"警告并且不会生效;不同组的同号 channel 是两条互不相干的通路。(ADR-002 / J66)
> 6. **同一个组同一时间只能有一个生效的 Output 实例。** 同组的第二个实例进入只读观察模式并显示警告;八个组(A–H)各自是独立的总线域,互不影响。(ADR-002 / J66)
> 7. **所有轨默认参与自动声像;立体声轨如需保留原有声像宽度与位置,请在轨道页关闭该轨的「参与自动声像」。** mono 源经 equal-power pan 摆位;stereo 源走 dual-pan + width 模型(pan = 弧中心,width = 张开度),关闭参与后保留你已有的声像宽度,不会被自动分配改写。(ADR-003 / J57 + J83)
> 8. **SCVB Output 不向 DAW 报告额外延迟。** 对齐靠时间线寻址完成,不要试图用 PDC(延迟补偿)去"修正"它。(ADR-002)
> 9. **看到"时间线缺口 / 重叠"警告时,不要继续导出。** 先按 `https://github.com/synchain-oss/scvb/blob/prod/docs/DAW_COMPATIBILITY.md` 的通用坑清单排查路由,警告计数不归零就说明有轨的音频没被正确接管。
<!-- END GENERATED hard-rules:zh -->

> ⚠️ **别单独渲染装了 SCVB Input 的人声轨。** Input 连上 SCVB Output 之后,对单条人声轨做就地渲染(Render in Place)、冻结(Freeze)或单轨导出,得到的是静音文件;如果选了「替换原音频」,原素材会被换成静音。请对人声总线整体导出;确实需要单轨素材,先旁路或移除该轨的 SCVB Input 再渲染。详见[用户手册「导出与渲染」](docs/USER_GUIDE.zh-CN.md#导出与渲染)。

## 隐私

SCVB 不联网:没有更新检查、没有使用统计、没有账号。它只会在你点击时,用默认浏览器打开说明文档和 WebView2 下载这两类网页。在 Windows 上,它在 `%APPDATA%\Synchain\SCVB` 下存几项跨工程的偏好,在 `%LOCALAPPDATA%\Synchain\SCVB` 下存界面的浏览器缓存;除了你自己导出的文件,其余都存在你的工程里。在 macOS(beta)上,跨工程的偏好在 `~/Library/Application Support/Synchain/SCVB`,插件为共享内存留一个很小的锁文件夹 `~/Library/Application Support/Synchain/SCVB/ipc`,每个插件还会往 `~/Library/Logs/Synchain/SCVB/` 写一份诊断日志(约 1 MB 轮转;`input.log`、`output.log`、`monitor.log`);这些内容不会发往任何地方,日志行里可能带有你的用户名,分享之前请先看一眼。完整清单见[用户手册「隐私与本机文件」](docs/USER_GUIDE.zh-CN.md)。

## 从源码构建

```powershell
git clone https://github.com/synchain-oss/scvb.git
cd scvb
pwsh scripts/build.ps1 -JucePath C:\path\to\JUCE
```

完整工具链见 [CLAUDE.md](CLAUDE.md) §6;本地质量门禁跑 `pwsh scripts/gates.ps1`。

macOS(Apple Silicon):本地编译、测试与打包见 [docs/build-macos.md](docs/build-macos.md);CI 用的步骤在 [.github/workflows/build-macos.yml](.github/workflows/build-macos.yml),`scripts/package-macos.sh` 用构建结果打 zip。

## 已知限制

下面几条是 v1 已裁定接受的限制;现象、原因与规避办法见 [KNOWN_ISSUES](docs/KNOWN_ISSUES.md) 里对应的条目。

- **别单独渲染装了 SCVB Input 的人声轨**:单轨就地渲染(Render in Place)、冻结(Freeze)或单轨导出得到的是静音文件,选了「替换原音频」会把原素材换成静音。请对人声总线整体导出(KI-4)。
- **DAW 的推子对 SCVB 的输出不起作用,静音和独奏因宿主而异**:Cubase 上都不起作用;REAPER 上静音会去掉这条轨,独奏实时不起作用、导出时生效。要把某一轨从 SCVB 的输出里去掉,关掉 Output 轨道页该轨的「ON」开关(KI-8)。
- **同一台电脑同一时间只开一个使用 SCVB 的工程**;确实要同时开,让两个工程用不同的组(KI-5)。
- **在 macOS 的 LUNA(beta)里离线导出,开头约 0.8 秒是没处理过的原声**;导出时勾选 **Real-Time**(KI-29)。
- **宿主停止调用 Output 时**(Ableton Live 停用设备、FL Studio 的 smart disable 等),人声约 5.5 秒无声,之后变成未平衡的原始声像,直到宿主重新调用 Output;之后各轨逐条接回,没轮到的轨暂时无声(KI-6)。
- **齐唱 / 加倍段落的平衡估算有偏差**:几条轨唱同一句、声音高度相似时,合起来往往比分析预想的更响(KI-9)。
- **SCVB Output 不向 DAW 报告延迟**,对齐靠时间线寻址;不要用延迟补偿(PDC)去「修正」它(九条规则第 8 条)。
- **Input 不调声像也不调音量**;这两件事都只在 Output 上做。
- **所有轨默认参与自动声像,立体声轨也一样**;要保留某条立体声轨原有的声像,在 Output 轨道页关掉它的「参与自动声像」(九条规则第 7 条)。

## 文档

- [用户手册](docs/USER_GUIDE.zh-CN.md) —— 安装、工作流、故障排查、FAQ
- [已知限制](docs/KNOWN_ISSUES.md) —— v1 已裁定接受的限制
- [发布流程](docs/RELEASE.md) —— 版本号、tag、发布说明
- 契约与架构在 `docs/` 下:`PARAMETERS.md`、`IPC_CONTRACT.md`、`STATE_SCHEMA.md`、`SCVB_CONTRACT.md`
- 逐宿主的说明在 [docs/DAW_COMPATIBILITY.md](docs/DAW_COMPATIBILITY.md)
- 宪法文档的只读副本在 `docs/constitution/`

## 贡献

见 [CONTRIBUTING.md](CONTRIBUTING.md) 与[行为准则](CODE_OF_CONDUCT.md)。所有 commit 必须签署(`git commit -s`)。安全问题请走 [SECURITY.md](SECURITY.md),不要开公开 issue。

九条硬约束有**唯一真源**:[docs/USER_GUIDE.zh-CN.md](docs/USER_GUIDE.zh-CN.md) 的 `## 硬约束` 小节,译文在 `docs/hard-rules.i18n.json`。**中文为语义权威**,翻译有歧义时以中文为准。任何其他位置都不要改红字 —— 改真源,跑 `node scripts/gen-hard-rules.mjs`,其余六处随生成物更新。

## 许可证

本仓源码采用 [GPL-3.0-or-later](LICENSE)。发布的 `.vst3` 二进制里还编进了只按 GPLv3 授权和按 AGPLv3 授权的组件,所以二进制整体按 GPLv3 分发(说明见 THIRD-PARTY-NOTICES.md)。编进插件的第三方组件(JUCE、VST3 SDK、JUCE 编进来的各个库、WebView2 loader、字体)及其许可证见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md),许可证全文在 `LICENSES/`。

## Synchain 的其他项目

SCVB 是由 [Synchain](https://www.synchain.cn/zh) 主导的开源插件项目。如果它帮你省下了时间,欢迎来看看我们的其他产品,也欢迎把它推荐给你的朋友和同事。

- [SCVB 的官网页面](https://www.synchain.cn/zh/scvb)
- [Synchain Bridge](https://github.com/synchain-oss/synchain-bridge):把 DAW 里的音频实时接进浏览器的插件
- [Miciri](https://github.com/synchain-oss/miciri):检查人声录音设置的插件(开发中)
