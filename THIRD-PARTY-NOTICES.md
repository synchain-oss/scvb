# Third-Party Notices

本文件列出 SCVB 分发产物中随附的第三方依赖的许可证信息(依赖 / 版本 / 许可证 / 平台 / URL 五列;
「平台」写这一项进了哪个平台的发布包 —— Windows 包是三个 `.vst3`,macOS 包是三个 `.vst3` 加三个 AU `.component`)。
版本号一律来自仓内的版本真源文件或 vendored 源码本身,不手写字面量:JUCE 见 `.juce-version`,
pluginval 见 `.pluginval-version`,WebView2 SDK 见 `CMakeLists.txt` 的 `WEBVIEW2_VERSION`,
Catch2 / libebur128 见 `tests/CMakeLists.txt` 的 `FetchContent_Declare(... GIT_TAG ...)`;
随 JUCE 编进来的库(VST3 SDK、zlib、libpng、libjpeg、HarfBuzz、SheenBidi)见 JUCE 源码里各自的版本宏
(AudioUnitSDK 没有版本宏,见它那一行),
Unicode 数据派生表见生成表自己的文件头,表中「当前」值是在 JUCE 8.0.8 源码里读出来的。

## 随二进制分发(进 `.vst3` / `.component`)

| 依赖 | 版本 | 许可证(SPDX) | 平台 | URL |
| --- | --- | --- | --- | --- |
| JUCE Framework(静态链接) | 见 `.juce-version`(当前 8.0.8) | AGPL-3.0-or-later(双授权:AGPLv3 / 商业;本项目取 AGPLv3) | Windows · macOS | https://github.com/juce-framework/JUCE |
| VST3 SDK(随 JUCE 分发,`juce_audio_processors/format_types/VST3_SDK/`) | 随 JUCE(当前 3.7.12,`pluginterfaces/vst/vsttypes.h` 的 `kVstVersionString`) | GPL-3.0-only(双授权:Steinberg VST3 License / GPLv3;本项目取 GPLv3) | Windows · macOS | https://github.com/steinbergmedia/vst3sdk |
| AudioUnitSDK(Apple,随 JUCE 分发,`juce_audio_plugin_client/AU/AudioUnitSDK/`;只编进 AU 封装,声明原文 `third_party/notices/audiounitsdk.LICENSE.txt`) | 随 JUCE(JUCE 8.0.8 内置副本,上游未随附版本号;文件头版权年份 2000-2021) | Apache-2.0 | macOS(只在 `.component`) | https://github.com/apple/AudioUnitSDK |
| JUCE JS helper(`web/js/juce/*.js`) | 随 JUCE,原样副本 | AGPL-3.0-or-later(双授权) | Windows · macOS | https://github.com/juce-framework/JUCE |
| Microsoft WebView2 SDK(静态 loader) | 见 `CMakeLists.txt` 的 `WEBVIEW2_VERSION`(当前 1.0.2957.106) | BSD-3-Clause(Microsoft) | Windows(macOS 用系统自带的 WKWebView,不随包分发) | https://www.nuget.org/packages/Microsoft.Web.WebView2 |
| miniz(vendored,`third_party/miniz/`) | 2.2.0 | MIT | Windows · macOS | https://github.com/richgel999/miniz |
| zlib(随 JUCE `juce_core` 静态编入) | 随 JUCE(当前 1.3.1,`zlib.h` 的 `ZLIB_VERSION`) | Zlib | Windows · macOS | https://zlib.net |
| libpng(随 JUCE `juce_graphics` 静态编入) | 随 JUCE(当前 1.6.37,`png.h` 的 `PNG_LIBPNG_VER_STRING`) | libpng-2.0 | Windows · macOS | http://www.libpng.org/pub/png/libpng.html |
| libjpeg(IJG,随 JUCE `juce_graphics` 静态编入) | 随 JUCE(当前 6b,`jversion.h` 的 `JVERSION`) | IJG | Windows · macOS | https://ijg.org |
| HarfBuzz(随 JUCE `juce_graphics` 静态编入) | 随 JUCE(当前 10.1.0,`hb-version.h` 的 `HB_VERSION_STRING`) | MIT-Modern-Variant(HarfBuzz 自称 "Old MIT") | Windows · macOS | https://github.com/harfbuzz/harfbuzz |
| SheenBidi(随 JUCE `juce_graphics` 静态编入) | 随 JUCE(JUCE 8.0.8 内置副本,上游未随附版本号) | Apache-2.0 | Windows · macOS | https://github.com/Tehreer/SheenBidi |
| Unicode 数据派生表(HarfBuzz、SheenBidi 与 JUCE 自己由 Unicode 数据生成的查找表,随 JUCE `juce_graphics` 静态编入;文件清单见下「说明」) | 随 JUCE(HarfBuzz 那 7 个表的文件头所记为 Unicode 16.0.0,emoji 表为 Emoji 16.0;SheenBidi 与 JUCE 那 5 个表未随附版本号) | Unicode-3.0 | Windows · macOS | https://www.unicode.org/ucd/ |
| Space Grotesk(子集 `web/fonts/SpaceGrotesk.woff2`) | 2.000(`text=` 子集) | OFL-1.1 | Windows · macOS | https://github.com/floriankarsten/space-grotesk |
| Source Sans 3(VF Upright 本地子集,wght 轴收窄到 400–700,并按 OFL-1.1 §3 改名,分发为 `web/fonts/ScvbSans.woff2` / `SCVB Sans`) | 3.052R(adobe-fonts/source-sans release tag `3.052R`,commit `ed1808970eb3c7301c9a523bee26473ba0bb62fa`;发布包 `VF-source-sans-3.052R.zip` SHA-256 `d8e2ac355e06e6a0f0e0a0b1ac0c2451afa707584d7bb9d6b11ef9e4b749904c`,取其中 `VF/SourceSans3VF-Upright.ttf`,SHA-256 `1147db9a3f0edd4956068de77930148acce2742dd76d57f7239b2b1c687ac63f`) | OFL-1.1 | Windows · macOS | https://github.com/adobe-fonts/source-sans/releases/tag/3.052R |
| DM Mono Medium(本地子集并改名,分发为 `web/fonts/ScvbMono.woff2` / `SCVB Mono`) | 1.000(google/fonts commit `bd8f81ddb5c74d5c8897b36ad88b440266245103` 的 `ofl/dmmono/DMMono-Medium.ttf`,SHA-256 `fd327daf461db87b44a87def475d251bf03b997f7c07d9680592d75dbbfaad0b`;上游项目 googlefonts/dm-mono) | OFL-1.1 | Windows · macOS | https://github.com/google/fonts/tree/bd8f81ddb5c74d5c8897b36ad88b440266245103/ofl/dmmono |
| Noto Sans SC(子集 `web/fonts/NotoSansSC.woff2`) | 2.004-H2(上游全量可变字体本地子集) | OFL-1.1 | Windows · macOS | https://github.com/google/fonts/tree/main/ofl/notosanssc |

## 仅构建 / 测试 / CI 使用(不链接进 `.vst3` / `.component`,不随产物分发)

| 依赖 | 版本 | 许可证(SPDX) | URL |
| --- | --- | --- | --- |
| Catch2(仅测试目标) | 见 `tests/CMakeLists.txt`(当前 v3.5.4) | BSL-1.0 | https://github.com/catchorg/Catch2 |
| libebur128(可选参考测试,`SCVB_TESTS_WITH_EBUR128=ON` 时才拉) | 见 `tests/CMakeLists.txt`(当前 v1.2.6) | MIT | https://github.com/jiixyj/libebur128 |
| pluginval(仅 CI / 本地 gate 下载执行) | 见 `.pluginval-version`(当前 v1.0.4) | GPL-3.0-or-later | https://github.com/Tracktion/pluginval |

## 版权行

上表各组件的版权行,逐字取自各自的上游声明文件(原文副本在 `LICENSES/` 与 `third_party/notices/`);原文有多行的,逐行各占一个代码段、用分号隔开。

| 组件 | 版权行 |
| --- | --- |
| JUCE Framework / JUCE JS helper | `Copyright (c) Raw Material Software Limited` |
| VST3 SDK | `(c) 2024, Steinberg Media Technologies GmbH, All Rights Reserved` |
| AudioUnitSDK | `© 2000-2021 Apple Inc. All rights reserved.`(取自源文件头的 `@copyright` 行,27 个文件一致;`LICENSE.txt` 本身是不带版权行的 Apache-2.0 正文) |
| Microsoft WebView2 SDK(静态 loader) | `Copyright (C) Microsoft Corporation. All rights reserved.` |
| miniz | `Copyright 2013-2014 RAD Game Tools and Valve Software`;`Copyright 2010-2014 Rich Geldreich and Tenacious Software LLC` |
| zlib | `(C) 1995-2022 Jean-loup Gailly and Mark Adler` |
| libpng | `Copyright (c) 1995-2019 The PNG Reference Library Authors.`;`Copyright (c) 2018-2019 Cosmin Truta.`;`Copyright (c) 2000-2002, 2004, 2006-2018 Glenn Randers-Pehrson.`;`Copyright (c) 1996-1997 Andreas Dilger.`;`Copyright (c) 1995-1996 Guy Eric Schalnat, Group 42, Inc.` |
| libjpeg | `This software is copyright (C) 1991-1998, Thomas G. Lane.` |
| HarfBuzz | 共 17 行,见 `third_party/notices/harfbuzz.COPYING` 开头(首行 Copyright © 2010-2022 Google, Inc.) |
| SheenBidi | `Copyright (C) 2014-2022 Muhammad Tayyab Akram`(取自源文件头;各文件年份不一,这里取最早到最晚;`LICENSE` 本身是不带版权行的 Apache-2.0 正文) |
| Unicode 数据派生表 | `Copyright © 1991-2026 Unicode, Inc.`(取自 `third_party/notices/unicode.license.txt`);HarfBuzz 在 `hb-unicode-emoji-table.hh` 文件头里逐字转载的 `emoji-data.txt` 版权行是 `© 2024 Unicode®, Inc.`(原样留在 JUCE 源码里) |

**libjpeg(IJG)要求的声明**:this software is based in part on the work of the Independent JPEG Group.

**字体版权行**:每个 `.woff2` 的 `name` 表 nameID 0 原文(用 fontTools 读出,Windows 平台 / 英语 0x409 记录),
`REUSE.toml` 的四个字体块与此逐字相同。

| 分发文件 | 上游家族 | 版权行(nameID 0 原文) |
| --- | --- | --- |
| `web/fonts/SpaceGrotesk.woff2` | Space Grotesk | `Copyright 2020 The Space Grotesk Project Authors (https://github.com/floriankarsten/space-grotesk)` |
| `web/fonts/ScvbSans.woff2` | Source Sans 3 | `© 2023 Adobe (http://www.adobe.com/), with Reserved Font Name ‘Source’` |
| `web/fonts/ScvbMono.woff2` | DM Mono Medium | `Copyright 2020 The DM Mono Project Authors (https://www.github.com/googlefonts/dm-mono)` |
| `web/fonts/NotoSansSC.woff2` | Noto Sans SC | `(c) 2014-2021 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'.` |

## 说明

- **JUCE 与 GPLv3 的关系**:本仓自研源码以 GPL-3.0-or-later 发布(发布的二进制整体按 GPLv3 分发,见下面 VST3 SDK 一条),取 JUCE 的 AGPLv3 授权分支。
  按 JUCE 官方口径,分发自己的 GPLv3 代码时只需附本项目的 GPLv3 全文(`LICENSE`),不必附 JUCE 许可证本体。
  每个已发布二进制的完整对应源码在本仓库公开可得(AGPLv3 §13 的保守合规做法)。
- **VST3 SDK 的许可证**:JUCE 8.0.8 内置的是 VST3 SDK **3.7.12**,其 `LICENSE.txt`(原文见
  `third_party/notices/vst3sdk.LICENSE.txt`)写的是「Steinberg VST3 License,**或** GPL Version 3」二选一。
  本项目按 **GPLv3** 使用它,不签 Steinberg 的专有许可协议(JUCE 自己的 `LICENSE.md` 对这一版也写
  「Proprietary Steinberg VST3 License/GPLv3」)。本行此前写的「MIT」不是这一版 SDK 的许可证,已订正;
  将来 JUCE 升级换了内置 SDK,以新 SDK 自带的 `LICENSE.txt` 为准改本行。
  **由此带来的分发口径**:本仓自己写的源码仍是 GPL-3.0-or-later;但发布的 `.vst3` 里同时编进了按 GPLv3
  (only)使用的 VST3 SDK 与按 AGPLv3 使用的 JUCE,所以**二进制整体按 GPLv3 分发**(连同 JUCE 那部分的
  AGPLv3 条款,见上一条),不能按「GPLv3 或更高版本」再授权。
- **JUCE 实际编进 `.vst3` / `.component` 的第三方库**:三个插件用到的 JUCE 模块只有 `juce_audio_basics` / `juce_audio_processors` /
  `juce_core` / `juce_data_structures` / `juce_events` / `juce_graphics` / `juce_gui_basics` / `juce_gui_extra`,
  外加 `juce_add_plugin` 自动带上的插件封装 `juce_audio_plugin_client`(直接链接的只有
  `src/plugin-common/CMakeLists.txt` 里的 `juce_audio_processors` 与 `juce_gui_extra`,其余是它们依赖的模块;
  生成的 `.vcxproj` 里的 JUCE 编译单元也只有这些,macOS 构建日志里的同样只有这些),模块开关都取 JUCE 默认。由此编进来的是:`juce_core` 里的 zlib
  (`JUCE_INCLUDE_ZLIB_CODE` 默认 1)、`juce_graphics` 里的 libpng / libjpeg(`JUCE_INCLUDE_PNGLIB_CODE` /
  `JUCE_INCLUDE_JPEGLIB_CODE` 默认 1)、HarfBuzz(`juce_graphics_Harfbuzz.cpp`)与 SheenBidi
  (`juce_graphics_Sheenbidi.c`),以及 `juce_audio_processors` 里的 VST3 SDK。macOS 上三个插件另出 AU
  (`.component`):AU 封装 `juce_audio_plugin_client_AU_1.mm` / `_AU_2.mm` 只在 AU 目标里编进 Apple 的
  AudioUnitSDK(JUCE 8.0.8 内置副本 `juce_audio_plugin_client/AU/AudioUnitSDK/`;JUCE 改过其中两个文件,
  见同目录 `JUCE CHANGES.txt`),`.vst3` 与 Windows 包里都没有它。JUCE `LICENSE.md` 列出的
  其余依赖**没有**进本项目的二进制:FLAC / Ogg Vorbis 在 `juce_audio_formats`,GLEW 在 `juce_opengl`,
  CHOC / QuickJS 在 `juce_javascript`,Box2D 在 `juce_box2d`(这四个模块都没链);AAX /
  Oboe 属于没构建的格式或平台;LV2 / ARA 宿主代码只在开启插件宿主功能时编译,本项目没开。
  `pslextensions` 头文件随 VST3 封装一起被包含,属公有领域(public domain),无随附义务。
  HarfBuzz 的 `COPYING` 说子目录里另有 `COPYING` 的部分按各自许可证;已核对 JUCE 8.0.8 内置副本
  (`juce_graphics/fonts/harfbuzz/`):全树只有顶层这一份 `COPYING`,没有另行授权的子目录。
  HarfBuzz、SheenBidi 与 JUCE 自己还各带几个由 Unicode 数据生成的查找表,单列为上表「Unicode 数据派生表」一行,见下一条。
- **Unicode 数据派生表(Unicode-3.0)**:下列 12 个文件是由 Unicode 数据生成的查找表,都在 JUCE 8.0.8 源码里,
  随 `juce_graphics` 的编译单元编进 `.vst3`。收录依据:HarfBuzz 那 7 个的文件头写明了生成时读的 Unicode 数据文件;
  SheenBidi 与 JUCE 那 5 个的文件头只写了生成工具,内容是按码位查的 Unicode 字符属性表。
  - HarfBuzz(`juce_graphics/fonts/harfbuzz/`)7 个:`hb-ucd-table.hh`、`hb-unicode-emoji-table.hh`、
    `hb-ot-shaper-arabic-table.hh`、`hb-ot-shaper-arabic-joining-list.hh`、`hb-ot-shaper-indic-table.cc`、
    `hb-ot-shaper-use-table.hh`、`hb-ot-shaper-vowel-constraints.cc`(读的数据文件有 `ucd.nounihan.grouped.xml`、
    `emoji-data.txt`、`ArabicShaping.txt`、`Scripts.txt`、`Blocks.txt`、`IndicSyllabicCategory.txt` 等)。
  - SheenBidi(`juce_graphics/unicode/sheenbidi/Source/`)4 个,文件头写「Automatically generated by
    SheenBidiGenerator tool」:`BidiTypeLookup.c`、`GeneralCategoryLookup.c`、`PairingLookup.c`、`ScriptLookup.c`
    (双向类别 / 通用类别 / 镜像字符与括号配对 / 文字)。
  - JUCE 自己的 `juce_graphics/unicode/juce_UnicodeGenerated.cpp` 1 个(文件内注明由 `generate_unicode_blob.py`
    生成;换行类别 / 东亚宽度 / 竖排方向 / Emoji 属性)。

  **许可口径**:unicode.org 的使用条款(<https://www.unicode.org/terms_of_use.html>)写明 Unicode 数据文件与软件
  都按 Unicode License v3(SPDX `Unicode-3.0`)授权(另有标注的除外)。这份许可要求版权与许可声明随副本或随附文档一起出现;
  由数据文件生成的查找表算不算数据文件的副本属于解读,本项目按保守一侧处理(用户裁定 J173),随发布物附上
  全文 `LICENSES/Unicode-3.0.txt`(SPDX 标准文本)与 unicode.org 发布的声明原文
  `third_party/notices/unicode.license.txt`(2026-09-29 逐字取自 <https://www.unicode.org/license.txt>,
  与 SPDX 文本只差版权年份)。这 12 个文件作为代码仍按 HarfBuzz / SheenBidi / JUCE 各自那一行的许可证使用,
  这一行登记的是其中来自 Unicode 的数据,不替代那三行。
- **WebView2 Runtime(Evergreen)不随本仓库分发。** 插件通过上表的静态 loader 加载宿主机器上已安装的
  WebView2 Runtime(Windows 平台组件,由微软 Evergreen 引导器安装),故 Runtime 本身不进第三方声明闭包。
  这与 U2「不附 `LICENSE-EXCEPTION.md`,依赖 GPLv3 系统库例外的默认解释」一致。macOS 版的插件界面用
  系统自带的 WKWebView(WebKit.framework,随系统更新),同样不随包分发、不进声明闭包,上表 WebView2 SDK 一行只属于 Windows 包。
- **`web/js/juce/*.js` 不加 Synchain 版权头**:它是 JUCE 官方 helper 的原样副本(仅行尾按本仓
  `.gitattributes` 取 LF),版权归 Raw Material Software Limited,由 `REUSE.toml` 的 `web/js/juce/**`
  特例块声明 AGPL-3.0-or-later;`.gitattributes` 另标 `linguist-vendored`。
- **字体是被 `juce_add_binary_data` 编进 `.vst3` 分发的**,不是仓库里躺着的素材,所以 OFL-1.1 的
  随附义务在本仓成立:`LICENSES/OFL-1.1.txt` 存全文,上表存来源,「版权行」一节存各家族版权行,发布 zip 内同样携带。
- **字体子集化 = 对字体的修改**(OFL-1.1 §3),四款子集都由 `scripts/fetch_fonts.py` 生成,取源分三路:
  - Space Grotesk 走 Google Fonts CSS2 `text=` 接口(Google 侧子集化);
  - **Source Sans 3 与 DM Mono 从钉死的上游字节本地子集化**:来源(release tag / commit)、URL 与 SHA-256 写在
    上面的「随二进制分发」表里,脚本下载后逐字节校验,不符即硬失败;也可用 `--source-dir` 指向同一份本地副本
    离线生成(同样校验);
  - `Noto Sans SC` 下载上游全量可变字体后本地子集化(CJK 字符数已超出 `text=` 的 GET URL 上限,理由与实测数据见
    `web/fonts/README.md`)。

  所有子集保留上游 `name` 表里的署名记录:版权(nameID 0)、商标(nameID 7,上游有才有)、许可证声明与 URL
  (nameID 13/14)原样不改(nameID 0 在上面「版权行」一节逐字登记,生成时也逐字断言);厂商、设计者与其 URL
  (nameID 8/9/11/12)同样未动。OFL-1.1 §2 的随附署名随产物分发。
  Reserved Font Name(RFN)逐家族核验:
  - **Space Grotesk**:无 RFN,子集命名不受限。
  - **Source Sans 3**:RFN 为 **"Source"**。子集 = Modified Version,按 OFL-1.1 §3 不得使用 RFN,故已改名分发:
    `ScvbSans.woff2` / family `'SCVB Sans'` / 全名 `SCVB Sans Regular` / PostScript 名 `ScvbSans-Regular`。
    改的是**文件名 + `@font-face` family + 字体 `name` 表**三者:只改前两项不够,§3 管的是呈现给用户的字体名,
    而那存在 `name` 表里(nameID 1/3/4/6/16/17,另有 nameID 25 与 `fvar` 命名实例的 PostScript 名
    `ScvbSansVF-*`,也一并改写、不留 `Source` / `SourceSans3`)——文件改了名而 `name` 表仍写上游字体名的话,
    装进系统字体册或被 PDF 导出读到的依然是上游名。署名记录里逐字出现的 "Source"(nameID 0 的 Reserved Font
    Name 声明、nameID 7 的 "Source is a trademark of Adobe in the United States and/or other countries.")是
    §2 要求保留的版权与商标署名,不参与断言。
  - **DM Mono**:无 RFN。改名只为让 CSS 族名不随上游变:`ScvbMono.woff2` / family `'SCVB Mono'` / 全名
    `SCVB Mono Medium` / PostScript 名 `ScvbMono-Medium`(样式名 `Medium`,字重 500 如实保留,不写成 Regular);
    署名记录之外的 `name` 记录不残留 `DM Mono` / `DMMono`(nameID 0 版权行里的 "The DM Mono Project Authors"
    是要求保留的署名)。
  - **对上游所做的改动**(OFL-1.1 §3 要求写明):
    - 两款:子集到界面实际用到的字符,另加 U+00A0 与 U+202F(法语数值排版要用);改名如上;纵向度量(`hhea`
      与 `OS/2` 的 typo 值)统一写成 1025 / −275 / 0 并置 `USE_TYPO_METRICS`,`usWinAscent` / `usWinDescent`
      取不小于该值且盖住子集字形包络,使行盒高度与此前内嵌的字体一致(`body` 没有设 `line-height`,
      度量不齐会让中文界面每行多出约 1px);字形轮廓不动。
    - Source Sans 3:`wght` 轴由上游的 200–900(默认实例 200)收窄到 **400–700,默认实例改为 400**;
      命名实例只剩 400 / 500 / 600 / 700。
    - DM Mono:只用 Medium(500)一个字重;**U+202F 映射到不换行空格(U+00A0)的字形**。
    回归由 `scripts/check-font-names.py`(gates **3k** + `compliance.yml` 两步)与
    `scripts/check-font-coverage.py`(gates **3h**)守住:前者既解 woff2 的 `name` 表断言,也扫进包的
    `.css`/`.js`/`.html` 里的字体栈字面量;后者断言各家族覆盖、纵向度量、`wght` 轴范围与 U+202F 映射。
    署名(nameID 0 / 7 / 13 / 14)原样保留,故本表仍以上游家族名登记来源 —— §3 限制的是分发名,不是溯源署名。
  - **Noto Sans SC**:RFN 为 **"Source"**。子集名 `NotoSansSC.woff2` / family `'Noto Sans SC'` 不含
    "Source",不触发 RFN 限制(注:"Noto" 是 Google 商标,不是 RFN)。它同样登记进上述断言表,
    守住不回归;其 nameID 0/7 里逐字出现的 "Source" 是 §2 要求保留的版权与商标署名,不参与断言。
- **许可证全文**存放在 `LICENSES/`,文件名 = SPDX 标识:`GPL-3.0-or-later.txt`(本仓主许可证)、
  `AGPL-3.0-or-later.txt`(JUCE 与 `web/js/juce/**`)、`GPL-3.0-only.txt`(VST3 SDK 取的 GPLv3 分支;
  正文与 `GPL-3.0-or-later.txt` 同为 GPLv3 全文,「only / or-later」的区别在授权声明,不在正文)、
  `OFL-1.1.txt`(字体)、`MIT.txt`(miniz)、`BSD-3-Clause.txt`(WebView2 loader,**逐字取自**
  `Microsoft.Web.WebView2` 1.0.2957.106 nupkg 的 `LICENSE.txt`,含微软版权行)、`libpng-2.0.txt`
  (逐字取自 JUCE 8.0.8 的 `pnglib/LICENSE`,含 libpng 作者版权行)、`Apache-2.0.txt`(SheenBidi 与 AudioUnitSDK,
  逐字取自 JUCE 8.0.8 的 `sheenbidi/LICENSE`;`AU/AudioUnitSDK/LICENSE.txt` 与它只差 CRLF 行尾)、`Zlib.txt` / `IJG.txt` / `MIT-Modern-Variant.txt` /
  `Unicode-3.0.txt`(SPDX 标准文本;各自的版权行见上「版权行」一节)。用了标识就必须有全文,有全文就必须有文件引用它,
  否则 `reuse lint` 恒非零。
- **`third_party/notices/`** 存上表各 JUCE 内置库与 WebView2 loader 的**上游版权/许可声明原文**
  (逐字副本,文件名 = `<组件>.<上游文件名>`,来源同上,行尾按本仓 `.gitattributes` 存成 LF;唯一例外是 `unicode.license.txt`,JUCE 里没有这份文件,
  取自 unicode.org,见上「Unicode 数据派生表」一条)。这些库的源码不在本仓(JUCE 与 nupkg 都在构建期取),
  这一目录让每份声明都能在仓内查到原文,也是 `REUSE.toml` 给这些许可证挂引用的落点。
  发布 zip 按同一相对路径携带整个目录,解压后本文件里写的这些路径原样可查。
- 新增任何运行时依赖,必须在同一个 PR 里补本表一行并在 `REUSE.toml` / `LICENSES/` 落对应声明。
