// SPDX-License-Identifier: GPL-3.0-or-later
// test_host_harness —— 免 DAW 的宿主 harness(T37 三轮验收升级)。
//
// 在一个进程里同时托管 ScvbOutputAudioProcessor 与 ScvbInputAudioProcessor,扮演宿主:
//   · FakePlayHead 提供 transport(播放/停止、时间线跳变、循环区开关、tempo);
//   · 手工推 processBlock(音频线程职责),手工跑消息循环让 25Hz Timer 真实触发([M] 职责);
//   · 两个插件经**真实的** Win32 共享内存段通信(registry / audio 环 / feat 段 / ctrl 段),
//     不是 in-process 模拟 —— 这一层正是真机上出问题的地方。
//
// 为什么必须有这个 harness:T37 三轮的四族 bug 全部是「数据面从未接线」,而每一条都能在这里
// 被机器发现 —— 液柱不动 = meterSnapshot 恒地板;循环区读不到 = playhead 无 loop 字段;
// 优先级不同步 = Input 侧广播区读不到;采集不落账 = coverage 恒 0;写回互冲 = 段表另一维被清。
// 用例名与用户 L 系列清单一一对应,见 SCVB-TestKits/v4-selftest-record.md。
//
// 组号纪律:一律用测试专用组(kTestGroup),避开开发机上可能正在跑的 DAW 活实例(g1/g2),
// 与 scvb_stress 的 v10 约定同口径。段随进程退出销毁。
// [SL-231] 另有一个**保留组** kNoWriterGroup:本文件恒不在该组建任何段,viz 的反向断言
// (「邻组没有写方 ⇒ 只读方拿空态」)靠它成立。给新用例分组号时**不要分它**,
// 否则那条反向会变成一次难解释的假红 —— 失败信息指向 viz 装配,真因却是组号撞车。

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>
#include <catch2/reporters/catch_reporter_registrars.hpp>

#include <juce_audio_processors/juce_audio_processors.h>

#include <array> // [SL-393] segTableOf 的逐字段快照
#include <atomic> // [加载守卫] HostWriteSpy 计数
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <memory>
#include <string>
#include <utility> // [SL-273] std::make_pair(pan/vol 两路快照)
#include <vector>

#include "support/exclusive_guard.h"

#include "BridgeArgs.h"
#include "analysis/HopMath.h" // [SL-263] 采样点→hop 的唯一换算口径(与实现同源)
#include "diag/VizRateSink.h" // 诊断行接线:用例期间接一个收行的 sink
#include "output/SegmentDiff.h" // [SL-279] segmentsIdentical(撤销「同一条步」那格比段表用)
#include "BridgeBase.h" // [SL-234] Min/MaxUiScale + clampUiScalePercent(档位边界真源)
#include "InputBridgeLogic.h"
#include "UiDefaultsStore.h" // [SL-208] 缩放档位全局默认
#include "InputProcessor.h"
#include "OutputProcessor.h"
#include "ipc/CtrlPlane.h" // [SL-463] CtrlHeader / kCtrlSegmentSize(坏 ctrl 段夹具)
#include "ipc/PlatformSegmentBackend.h" // [B 线 M12b] Windows = SegmentBackendWin32,mac = SegmentBackendPosix
#include "ipc/VizPlane.h"
#include "output/DistReadback.h" // [SL-363] 分布图读回链(与 Output 前端同源)
#include "output/MixMath.h" // pan 曲线播放叠加用例的解析期望
#include "state/FeaturesCodec.h" // [SL-215] isValidSessionGuid
#include "state/InputStateCodec.h" // [SL-234] Input 侧 CFGS 同一处夹取缺口
#include "state/OutputStateCodec.h"
#include "state/SidecarStore.h" // [SL-233] owner.lock 续租
#include "state/StateCodec.h"
#include "state/StateMigration.h"

#include <algorithm>
#include <filesystem>
#include <functional> // [J148] withPrmsRoot 的编辑回调
#include <initializer_list>
#include <limits>
#include <set> // [SL-231] GestureSpy 的配对校验

// createEditor 是虚函数,vtable 需要定义。真实定义在 *PluginEntry.cpp —— 那两个 TU 会把
// WebViewHost/WebView2 拖进来,harness 不编它们(见 OutputPluginEntry.cpp 头注)。
// 这里给一个无头实现补齐链接:本进程从不开编辑器,只跑 processBlock 与 [M] Timer。
juce::AudioProcessorEditor* ScvbOutputAudioProcessor::createEditor()
{
    return nullptr;
}

juce::AudioProcessorEditor* ScvbInputAudioProcessor::createEditor()
{
    return nullptr;
}

namespace
{

// 测试专用组:避开 DAW 活实例常用的 g1/g2。
constexpr int kTestGroup = 7;

// [SL-231] 保留组:**恒无写方**,只给 viz 反向断言用。本文件出现过的组号是 4/5/6/7/9,
// 8 空着 —— 勿分配给任何 rig(理由见文件头「组号纪律」)。
constexpr int kNoWriterGroup = 8;
constexpr int kTestChannel = 3;
constexpr double kSr = 48000.0;
constexpr int kBlock = 512;

// 宿主 playhead 替身。JUCE 只要求实现 getPosition();其余由 PositionInfo 承载。
class FakePlayHead final : public juce::AudioPlayHead
{
public:
    juce::Optional<PositionInfo> getPosition() const override
    {
        PositionInfo p;
        // [SL-478] haveTime=false 模拟「宿主不给时间线」(契约 §5.1 `noTimeline`:无 timeInSamples)。
        if (haveTime)
        {
            p.setTimeInSamples(timeSamples);
        }
        p.setTimeInSeconds(static_cast<double>(timeSamples) / kSr);
        p.setIsPlaying(playing);
        p.setIsLooping(looping);
        if (haveBpm)
        {
            p.setBpm(bpm);
        }
        // [J147] 拍号默认**不给**:既有用例的快照一个字段都不变,只有 J147 那几格显式打开。
        if (haveTimeSig)
        {
            p.setTimeSignature(TimeSignature{timeSigNum, timeSigDen});
        }
        p.setPpqPosition(static_cast<double>(timeSamples) / kSr * (bpm / 60.0) + ppqOffset);
        if (haveLoop)
        {
            LoopPoints lp;
            lp.ppqStart = loopStartPpq;
            lp.ppqEnd = loopEndPpq;
            p.setLoopPoints(lp);
        }
        return p;
    }

    std::int64_t timeSamples = 0;
    bool playing = false;
    bool looping = false;
    bool haveLoop = false;
    bool haveBpm = true;
    bool haveTime = true; // [SL-478] 见 getPosition
    double bpm = 120.0;
    double loopStartPpq = 0.0;
    double loopEndPpq = 0.0;
    bool haveTimeSig = false; // [J147] 见 getPosition
    int timeSigNum = 4;
    int timeSigDen = 4;
    double ppqOffset = 0.0; // [J147] 让 ppq 与「秒×bpm/60」错开,证明发出去的是宿主的 ppq 而不是自己算的
};

// 一台「机器」:两个插件 + 一个 playhead + 缓冲。
// [SL-324] 同机独占守卫已抽成四套共用的 `tests/support/exclusive_guard.h`
//(原 [SL-314] 的 host 专用版在那里,锁名由 `Local\SCVB-host-tests` 改为
// `Local\SCVB-tests-proc`)。改共用的理由:固定组号在四套之间大面积重叠,
// 每套一把锁挡得住同套并发、挡不住跨套件 —— 详见该头的头注。

struct Rig
{
    juce::ScopedJuceInitialiser_GUI juceInit; // MessageManager(Timer 要它)
    ScvbOutputAudioProcessor out;
    ScvbInputAudioProcessor in;
    FakePlayHead ph;
    juce::AudioBuffer<float> outBuf{2, kBlock};
    juce::AudioBuffer<float> inBuf{2, kBlock};
    juce::MidiBuffer midi;

    Rig()
    {
        out.setGroupId(kTestGroup);
        in.setGroupId(kTestGroup);
        REQUIRE(out.groupId() == kTestGroup); // [SL-324] 读回断言,见 MonoMultiRig::kGroup 的头注

        in.setChannelId(kTestChannel);
        out.setPlayHead(&ph);
        in.setPlayHead(&ph);
        out.prepareToPlay(kSr, kBlock);
        in.prepareToPlay(kSr, kBlock);
    }

    ~Rig()
    {
        out.releaseResources();
        in.releaseResources();
    }

    // 跑宿主消息循环 ms 毫秒:真实触发两侧的 25Hz Timer(心跳/attach/判定/广播/特征拉取)。
    static void pumpMessages(int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil(ms); }

    // 推 n 个音频块:Input 先于 Output(常见宿主顺序:源轨先算,总线后算)。
    // 每块之间穿插消息泵,让 [M] 侧有机会推进(与真实宿主的两线程并行等价)。
    // 宿主渲染顺序。默认 Input 先(源轨先算、总线后算);outputFirst_ 反过来 ——
    // 「宿主先渲染 Output 再渲染 Input」正是 A-3 primed 门的两大动机场景之一(N2)。
    bool outputFirst_ = false;

    void runBlocks(int blocks, float amplitude = 0.25f, int pumpEveryN = 4, int pumpMs = 8)
    {
        for (int b = 0; b < blocks; ++b)
        {
            fillSine(inBuf, amplitude, ph.timeSamples);
            outBuf.clear();

            if (outputFirst_)
            {
                out.processBlock(outBuf, midi);
                in.processBlock(inBuf, midi);
            }
            else
            {
                in.processBlock(inBuf, midi);
                out.processBlock(outBuf, midi);
            }

            if (ph.playing)
            {
                ph.timeSamples += kBlock;
            }
            if (pumpEveryN > 0 && (b % pumpEveryN) == pumpEveryN - 1)
            {
                pumpMessages(pumpMs);
            }
        }
    }

    static void fillSine(juce::AudioBuffer<float>& buf, float amp, std::int64_t t0)
    {
        for (int c = 0; c < buf.getNumChannels(); ++c)
        {
            float* d = buf.getWritePointer(c);
            for (int i = 0; i < buf.getNumSamples(); ++i)
            {
                const double t = static_cast<double>(t0 + i) / kSr;
                d[i] = amp * static_cast<float>(std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * t));
            }
        }
    }

    // 等到该轨真正进注入集(claim + 心跳 + [J32] 200ms 注入延迟);超时返回 false。
    bool waitUntilInjected(int maxMs = 3000)
    {
        for (int waited = 0; waited < maxMs; waited += 40)
        {
            runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
            if (injected())
            {
                return true;
            }
        }
        return false;
    }

    // 该轨已 claim 且心跳新鲜 —— [J32] 200ms 注入延迟由上面的循环用真实时间等过。
    bool injected()
    {
        const auto snap = out.connSnapshot();
        const auto& c = snap.channels[kTestChannel - 1];
        return c.slotState == scvb::kSlotActive && c.heartbeatAgeMs <= 2000;
    }

    // 等到 Output 真的读到了这一轨:outBuf 每块先清零,有电平只可能来自读环。
    //
    // `waitUntilInjected` 只管控制面,[J32] 的注入延迟走完之前 Output 还没开始读,定长跑块等不稳:
    // 本机少于 40 块就读不到,macOS runner 上这两条用例偶发红。读没读到过有后果:饿读只在读到过
    // 之后才记(ShmRingMixSource 的 primed_),没读到过就断流,挂起永远亮不起来。
    //
    // 只等不断言,调用方自己 REQUIRE。
    bool waitUntilOutputReads(float amplitude = 0.25f, int maxRounds = 200)
    {
        for (int i = 0; i < maxRounds; ++i)
        {
            runBlocks(4, amplitude);
            if (outBuf.getMagnitude(0, outBuf.getNumSamples()) > 0.0f)
            {
                return true;
            }
        }
        return false;
    }

    // 等到注入在、逐轨 fade 到 1、busXfade 稳在替换态:先等 Output 真读到这一轨,再走完两条 80ms 淡入。
    //
    // 用例要量 Output 的波形或幅度时用它。只写 `waitUntilInjected` + 定长跑块不够:注入要等 Input 的 muted
    // 确认位或 200ms(真实时间),而跑 40 块只泵 80ms 消息。定时器晚一两拍,注入就落在最后一次泵里,被测的那一块
    // 从两条淡入的 0 起混(SL-523 偶发红的 0.7669)。淡入按样本推进,读到之后 40 块(两条淡入各 7.5 块)是确定的。
    bool waitUntilMixSettled(float amplitude = 0.5f)
    {
        if (!waitUntilInjected() || !waitUntilOutputReads(amplitude))
        {
            return false;
        }
        runBlocks(40, amplitude);
        return true;
    }

    // [SL-222] 等到**音频真的在流**(本轨电平量得到东西)。
    //
    // `waitUntilInjected` 只保证**控制面**通了:slot claim + 心跳新鲜。它不保证
    // [J32] 的 200ms 注入延迟已经走完,更不保证首块音频已经进环、被 Output 量到 ——
    // 机器负载高时 `meterSnapshot()` 会间歇性地还停在地板上,L-2/L-3 于是以
    // `trackPeak == 0` 假红(既有假红,与代码无关)。写法照 SL-189 那条用例的 settle 循环。
    //
    // 判据用**本轨** trackPeak,而不是 busPeak:总线可能被别的轨先点亮,那对
    // 「这一轨的电平通了没有」不构成证据。
    //
    // ⚠ 它**只等,不断言** —— 等满预算仍是 0 时照样返回 false 让调用方的 CHECK 去红。
    // 真回归(电平恒地板)时判据必须还留在用例里,不能被这个 helper 悄悄搬走。
    bool waitUntilAudioFlowing(int maxRounds = 60)
    {
        for (int i = 0; i < maxRounds; ++i)
        {
            if (out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f)
            {
                return true;
            }
            runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/8);
        }
        return out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f;
    }

    // [SL-222] 反向的同一件事:喂静音,等本轨电平**落回地板**。
    //
    // 为什么也需要它:Input 量到的电平经 IPC 到 Output 有一段管线延迟,「喂 40 块静音」
    // 是个拍脑袋的定长,并不保证那段延迟已经走完。实测**单独跑** `[L2]` 时
    // `quiet.trackPeak` 会稳定停在 0.49999(上一段有声的值)而整套跑就是绿的 ——
    // 差别只是整套里前面那些用例顺带把管线预热了。这与有声那一向是同一族的时序耦合,
    // 一并按 settle 修掉,顺带让这一例**单独跑也成立**(此前只有整套跑才绿)。
    //
    // 同样**只等不断言**:落不回去(真回归 = 液柱冻在上一块的高度)时等满预算返回 false,
    // 判据仍留在用例的 CHECK 上。
    bool waitUntilAudioQuiet(int maxRounds = 60)
    {
        for (int i = 0; i < maxRounds; ++i)
        {
            if (out.meterSnapshot().trackPeak[kTestChannel - 1] == 0.0f)
            {
                return true;
            }
            runBlocks(4, 0.0f, /*pumpEveryN=*/2, /*pumpMs=*/8);
        }
        return out.meterSnapshot().trackPeak[kTestChannel - 1] == 0.0f;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// L-5 循环区(A 族):宿主给循环区 → playhead 快照带 cycle + tempo,秒换算可得。
// ---------------------------------------------------------------------------
TEST_CASE("HOST L-5:宿主循环区经 playhead 快照可见并可换算成秒", "[host][t37][L5]")
{
    Rig r;

    // ① 无循环区:kCycleValid 不置位 —— 桥面据此判「循环区读不到」。
    r.ph.haveLoop = false;
    r.ph.playing = true;
    r.runBlocks(4);
    auto pod = r.out.playheadSnapshot();
    CHECK((pod.flags & scvb::engine::kPlayheadCycleValid) == 0);

    // ② 划一个 4 拍循环区(120 BPM → 每拍 0.5s,4 拍 = 2.0s)。
    r.ph.haveLoop = true;
    r.ph.looping = true;
    r.ph.loopStartPpq = 4.0;
    r.ph.loopEndPpq = 8.0;
    r.runBlocks(4);
    pod = r.out.playheadSnapshot();
    REQUIRE((pod.flags & scvb::engine::kPlayheadCycleValid) != 0);
    REQUIRE((pod.flags & scvb::engine::kPlayheadTempoValid) != 0);
    REQUIRE(pod.bpm == 120.0);

    // 桥面 hostLoopSeconds 的换算口径:秒 = ppq × 60 / bpm。
    const double secPerBeat = 60.0 / pod.bpm;
    CHECK(pod.loopStartPpq * secPerBeat == 2.0);
    CHECK(pod.loopEndPpq * secPerBeat == 4.0);

    // ③ 取消循环区 → 回到「读不到」,提示才该出现(修复前提示恒亮)。
    r.ph.haveLoop = false;
    r.ph.looping = false;
    r.runBlocks(4);
    CHECK((r.out.playheadSnapshot().flags & scvb::engine::kPlayheadCycleValid) == 0);
}

// ---------------------------------------------------------------------------
// [J147] Tab1 手动范围按小节显示:宿主 AudioPlayHead 的 bpm / 拍号 / 拍位置 →
// processBlock 发布进 playhead 快照 → hostTempoOf 取成 `scvb.playhead` 的四个可选字段
// (契约 §2.6 `bpm` / `timeSigNum` / `timeSigDen` / `ppq`)。OutputEditor::emitPlayhead 只是把
// hostTempoOf 的结果逐项 put 出去(不在任何测试目标里;字段名与契约的对拍归
// check-bridge-parity 的载荷对拍一节)。
// 断言一律用 CHECK:同一格里几条互相独立,REQUIRE 一红会把后面「仍绿」的那几条一起藏掉。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J147:宿主 bpm/拍号/拍位置经 playhead 快照成为 scvb.playhead 的速度字段", "[host][j147]")
{
    Rig r;
    // 停在 8 s 处(停带时宿主照样给速度与位置 —— J147「停带时用最后一次读到的值」的来源)。
    r.ph.playing = false;
    r.ph.timeSamples = static_cast<std::int64_t>(8.0 * kSr);
    r.ph.bpm = 120.0;
    r.ph.haveTimeSig = true;
    r.ph.timeSigNum = 3;
    r.ph.timeSigDen = 4;
    // ppq 故意不等于「秒 × bpm / 60」:发出去的必须是宿主给的拍位置,不是插件自己推的。
    r.ph.ppqOffset = 0.5;

    SECTION("① bpm + 拍号 + 拍位置齐全 ⇒ 四个字段都在,且 ppq 与 timeS 出自同一块")
    {
        r.runBlocks(2);
        const auto pod = r.out.playheadSnapshot();
        CHECK((pod.flags & scvb::engine::kPlayheadTimeSigValid) != 0u);
        CHECK(pod.timeSigNum == 3);
        CHECK(pod.timeSigDen == 4);
        const scvb::engine::HostTempo t = scvb::engine::hostTempoOf(pod, r.out.sampleRate());
        CHECK(t.valid);
        CHECK(t.bpm == 120.0);
        CHECK(t.timeSigNum == 3);
        CHECK(t.timeSigDen == 4);
        CHECK(t.ppqValid);
        CHECK(pod.timeSamples == static_cast<std::int64_t>(8.0 * kSr));
        CHECK(t.ppq == Catch::Approx(16.5)); // 8 s × 2 拍/s + 0.5
    }

    SECTION("② 宿主只给 bpm、不给拍号 ⇒ 四个字段都不发(页面按秒显示)")
    {
        r.ph.haveTimeSig = false;
        r.runBlocks(2);
        const auto pod = r.out.playheadSnapshot();
        CHECK((pod.flags & scvb::engine::kPlayheadTimeSigValid) == 0u);
        CHECK((pod.flags & scvb::engine::kPlayheadTempoValid) != 0u); // 对照:bpm 本身是到了的
        CHECK_FALSE(scvb::engine::hostTempoOf(pod, r.out.sampleRate()).valid);
    }

    SECTION("③ 宿主只给拍号、不给 bpm ⇒ 四个字段都不发")
    {
        r.ph.haveBpm = false;
        r.runBlocks(2);
        const auto pod = r.out.playheadSnapshot();
        CHECK((pod.flags & scvb::engine::kPlayheadTimeSigValid) != 0u); // 对照:拍号本身是到了的
        CHECK_FALSE(scvb::engine::hostTempoOf(pod, r.out.sampleRate()).valid);
    }

    SECTION("④ 宿主不给时间线 ⇒ bpm/拍号照发,ppq 不发(timeS 此时是填的 0,不能当锚点)")
    {
        r.ph.haveTime = false;
        r.runBlocks(2);
        const auto pod = r.out.playheadSnapshot();
        CHECK(pod.timeSamples < 0);
        CHECK((pod.flags & scvb::engine::kPlayheadMusicValid) != 0u); // 对照:ppq 本身是到了的
        const scvb::engine::HostTempo t = scvb::engine::hostTempoOf(pod, r.out.sampleRate());
        CHECK(t.valid);
        CHECK_FALSE(t.ppqValid);
    }

    SECTION("⑤ 插件停用后 ⇒ bpm/拍号照发,ppq 不发(timeS 此时按采样率 0 换成了 0.0)")
    {
        // [PR #325 复审] releaseResources 补发一帧「只清 playing 位」的快照([SL-527]),
        // ppq 仍是停用前的真实位置,而处理器采样率已回 0 ⇒ emitPlayhead 算出的 timeS = 0.0。
        r.runBlocks(2);
        r.out.releaseResources();
        const auto pod = r.out.playheadSnapshot();
        CHECK(pod.timeSamples == static_cast<std::int64_t>(8.0 * kSr)); // 对照:位置还在
        CHECK(pod.sampleRate == kSr); // 对照:快照里记着发布时的采样率
        CHECK(r.out.sampleRate() == 0.0); // 对照:处理器这边已经回 0
        const scvb::engine::HostTempo t = scvb::engine::hostTempoOf(pod, r.out.sampleRate());
        CHECK(t.valid);
        CHECK_FALSE(t.ppqValid);
        r.out.prepareToPlay(kSr, kBlock); // 还给 Rig 的析构一个已 prepare 的处理器
    }
}

TEST_CASE("HOST J147:hostTempoOf 的取值域 —— 越界或非有限值按「宿主没给」处理", "[host][j147]")
{
    scvb::engine::PlayheadPod ok;
    ok.flags =
        scvb::engine::kPlayheadTempoValid | scvb::engine::kPlayheadTimeSigValid | scvb::engine::kPlayheadMusicValid;
    ok.bpm = 97.5;
    ok.timeSigNum = 6;
    ok.timeSigDen = 8;
    ok.timeSamples = 0;
    ok.ppq = 0.0;
    REQUIRE(scvb::engine::hostTempoOf(ok, ok.sampleRate).valid); // 对照格:下面每一格只改一个字段

    auto withBpm = [&](double v) {
        auto p = ok;
        p.bpm = v;
        return scvb::engine::hostTempoOf(p, p.sampleRate).valid;
    };
    CHECK_FALSE(withBpm(0.0));
    CHECK_FALSE(withBpm(-120.0));
    CHECK_FALSE(withBpm(std::numeric_limits<double>::quiet_NaN()));
    CHECK_FALSE(withBpm(std::numeric_limits<double>::infinity()));
    CHECK_FALSE(withBpm(scvb::engine::kHostTempoMaxBpm + 1.0));
    CHECK(withBpm(scvb::engine::kHostTempoMaxBpm));

    auto withSig = [&](int n, int d) {
        auto p = ok;
        p.timeSigNum = n;
        p.timeSigDen = d;
        return scvb::engine::hostTempoOf(p, p.sampleRate).valid;
    };
    CHECK_FALSE(withSig(0, 4));
    CHECK_FALSE(withSig(4, 0));
    CHECK_FALSE(withSig(-3, 4));
    CHECK_FALSE(withSig(scvb::engine::kHostTimeSigMax + 1, 4));
    CHECK_FALSE(withSig(4, scvb::engine::kHostTimeSigMax + 1));
    CHECK(withSig(scvb::engine::kHostTimeSigMax, scvb::engine::kHostTimeSigMax));

    auto nanPpq = ok;
    nanPpq.ppq = std::numeric_limits<double>::quiet_NaN();
    CHECK(scvb::engine::hostTempoOf(nanPpq, nanPpq.sampleRate).valid); // bpm/拍号照发
    CHECK_FALSE(scvb::engine::hostTempoOf(nanPpq, nanPpq.sampleRate).ppqValid); // ppq 不发

    // 换算 timeS 用的采样率与快照发布时的对不上 ⇒ ppq 不发(bpm/拍号照发)
    CHECK(scvb::engine::hostTempoOf(ok, ok.sampleRate).ppqValid); // 对照
    CHECK_FALSE(scvb::engine::hostTempoOf(ok, 0.0).ppqValid);
    CHECK_FALSE(scvb::engine::hostTempoOf(ok, ok.sampleRate / 2.0).ppqValid);
    CHECK(scvb::engine::hostTempoOf(ok, 0.0).valid);
}

// ---------------------------------------------------------------------------
// L-2 / L-3 电平(B 族):audio 环 → processBlock 测量 → SPSC → 消息线程可读。
// ---------------------------------------------------------------------------
TEST_CASE("HOST L-2/L-3:有声时电平快照非零,静音后落回地板", "[host][t37][L2][L3]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 有声:该轨与总线都应量到非零电平(修复前恒为 -60dB 地板 → 线性 0)。
    //
    // [SL-222] 先 settle 再取快照:claim + 心跳只说明控制面通了,不代表首块音频已经
    // 进环并被量到,机器负载高时下面的 trackPeak 会间歇性地还是 0(假红)。
    // settle 只等不断言,判据仍是下面那几条 CHECK —— 真回归时它等满预算,CHECK 照样红。
    const bool flowing = r.waitUntilAudioFlowing();
    INFO("waitUntilAudioFlowing=" << flowing); // 假红与真回归在失败输出里一眼可分
    r.runBlocks(40, /*amplitude=*/0.5f);
    const auto loud = r.out.meterSnapshot();
    const std::size_t idx = kTestChannel - 1;
    CHECK(loud.trackPeak[idx] > 0.0f);
    CHECK(loud.trackRms[idx] > 0.0f);
    CHECK(loud.busPeak[0] > 0.0f);
    CHECK(loud.trackPeak[idx] >= loud.trackRms[idx]); // 峰值不小于 RMS

    // 静音输入:测量随之回零(液柱落底,而不是冻在上一块的高度)。
    // [SL-222] 同样先 settle:定长的 40 块并不保证 Input→IPC→Output 这段管线延迟走完。
    //
    // ⚠ 先 REQUIRE(flowing):`waitUntilAudioQuiet` 有一条**平凡通过**路径 —— 这一轨若从来
    // 就没通过(电平恒 0),它第一轮即 return true,下面两条 CHECK 也随之平凡为真。
    // 上半段虽然会先红、INFO 也能分辨,但把前提显式钉住,静音这半边才真的有判据
    // (#156 复审【建议】5)。
    REQUIRE(flowing);
    r.runBlocks(40, /*amplitude=*/0.0f);
    const bool quieted = r.waitUntilAudioQuiet();
    INFO("waitUntilAudioQuiet=" << quieted);
    const auto quiet = r.out.meterSnapshot();
    CHECK(quiet.trackPeak[idx] == 0.0f);
    CHECK(quiet.trackRms[idx] == 0.0f);
}

// ---------------------------------------------------------------------------
// L-6 失准(A 族):起播不误报;bypass 断流 → 报警;恢复 → 警告自行清除。
// ---------------------------------------------------------------------------
TEST_CASE("HOST L-6a:起播不误报失准", "[host][t37][L6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(60);

    // 冷启动 + 起播期间不得产生失准(修复前所有注入轨会在同一块同时 +1)。
    for (int ch = 1; ch <= 15; ++ch)
    {
        CHECK(r.out.misalignCount(ch) == 0);
    }
}

TEST_CASE("HOST L-6b:bypass 断流 → 失准报警;恢复 → 警告自行清除", "[host][t37][L6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(40);
    REQUIRE(r.out.misalignCount(kTestChannel) == 0);

    // 模拟「误 bypass 一个 Input」:Input 不再 processBlock(写头停滞),Output 照常读。
    // 断言面 = **suspended**(统筹裁定丙案):写方停着是「挂起」,不是「失准」。
    // 两者是性质不同的两件事,§2.3 起各有各的位 —— 见 misalignCountRecent 头注。
    // 坐实还需要 kSuspendStallMs(500ms),所以这里等,而不是跑固定块数。
    // [A-8] 走带在跑:本轨挂起后**保持在线、保持注入**(挂起 ≠ 掉线),Output 每块照读、读到的是「无数据」
    // (写头不动的失败读只记 stallFail,不计缺口),所以 suspended 亮、misalignCount 仍为 0。
    const auto suspendedNow = [&r] { return r.out.connSnapshot().channels[kTestChannel - 1].suspended; };
    bool raised = false;
    for (int waited = 0; waited < 3000 && !raised; waited += 80)
    {
        for (int b = 0; b < 8; ++b)
        {
            r.outBuf.clear();
            r.out.processBlock(r.outBuf, r.midi);
            r.ph.timeSamples += kBlock;
        }
        Rig::pumpMessages(80);
        raised = suspendedNow();
    }
    CHECK(raised); // 挂起态亮起(这是对的)
    CHECK(r.out.misalignCount(kTestChannel) == 0); // 而且**不是**失准 —— 用户自己 bypass 的,不该红灯

    // 重开 Input:两侧恢复正常推进 → 挂起态撤下。
    bool cleared = false;
    for (int waited = 0; waited < 4000 && !cleared; waited += 40)
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        cleared = !suspendedNow();
    }
    CHECK(cleared); // ← 修复前永远撤不下来
    CHECK(r.out.misalignCount(kTestChannel) == 0);
}

// ---------------------------------------------------------------------------
// L-6 采集链(A 族):Output 开采集 → 广播 → Input 布防写特征 → Output 拉取落账。
// 这条链上原本有两处断点:Input 的 captureArmed_ 没有写点、Output 侧没有读侧。
// ---------------------------------------------------------------------------
TEST_CASE("HOST L-6c:开采集 → 播放 → coverage 真实落账(分析按钮据此解锁)", "[host][t37][L6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采集关:不该有任何覆盖。
    r.out.setCaptureEnabled(false);
    r.runBlocks(40);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 10.0).coveredS == 0.0);

    // 开采集 → 等广播到 Input(ctrl OutputGlobalInfo.capture_enabled)→ 播放一段。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(400, 0.5f, /*pumpEveryN=*/4, /*pumpMs=*/6);
    Rig::pumpMessages(400);

    const auto cov = r.out.coverageOf(kTestChannel, 0.0, 4.0);
    CHECK(cov.coveredS > 0.0); // ← 修复前恒 0(界面显示「无采集数据」、分析按钮置灰)
    CHECK(cov.pct > 0.0f);
    CHECK(cov.pct <= 100.0f);
    CHECK_FALSE(cov.ranges.empty());

    // clearCoverage 打洞:清掉的量与之前落账的量同量级,清完覆盖归零。
    const double cleared = r.out.clearCoverage(1u << (kTestChannel - 1), 0.0, 4.0);
    CHECK(cleared > 0.0);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 4.0).coveredS == 0.0);
}

// ---------------------------------------------------------------------------
// L-4 配置双向同步(C 族):Output 改 priority/lead → Input 侧广播区可见;
// Input 远程改 priority → Output 的 state 真的变。
// ---------------------------------------------------------------------------
TEST_CASE("HOST L-4a:Output 改配置 → Input 侧广播区可见", "[host][t37][L4]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    Rig::pumpMessages(300);

    // Output 侧改:优先级 5→6、lead_lock 开、配对组 2、轨道名。
    auto& chCfg = r.out.runtime().channels[kTestChannel - 1];
    chCfg.priority = 6;
    chCfg.leadLock = true;
    chCfg.pairId = 2;
    chCfg.label = "Lead Vox";
    ++r.out.runtime().configSeq; // 桥面 setChannelConfig 的等效动作
    Rig::pumpMessages(300); // 让 Output 的 25Hz Timer 把广播区写出去

    const auto snap = r.in.bridgeTickSnapshot();
    REQUIRE(snap.broadcastValid); // ← 修复前广播区无布局、无人写,恒 false
    const auto& mirrored = snap.broadcast.channels[kTestChannel - 1];
    CHECK(mirrored.priority == 6); // ← 修复前 Input 侧恒 0
    CHECK((mirrored.flags & scvb::kCfgFlagLeadLock) != 0);
    CHECK(mirrored.pair_id == 2);
    CHECK(juce::String::fromUTF8(snap.broadcast.labels[kTestChannel - 1]) == "Lead Vox");
    CHECK(snap.configSeq != 0); // 变化检测真源可用(0 保留给「无广播」)

    // 再改一次 → Input 侧跟着变(「改 5→6 Input 不动」的直接回归)。
    chCfg.priority = 9;
    ++r.out.runtime().configSeq;
    Rig::pumpMessages(300);
    CHECK(r.in.bridgeTickSnapshot().broadcast.channels[kTestChannel - 1].priority == 9);
}

TEST_CASE("HOST L-4b:Input 远程改优先级 → 落到 Output 的 state 并广播回来", "[host][t37][L4]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    Rig::pumpMessages(300);

    const auto res = r.in.bridgeRemoteSetPriority(8);
    CHECK(res.queued); // 命令确实投进了 ctrl 命令环

    Rig::pumpMessages(400); // Output 的 25Hz Timer 消费命令环 → 落 state → 广播
    CHECK(r.out.runtime().channels[kTestChannel - 1].priority == 8); // ← 修复前记录被丢弃

    // 回执路径:改动经广播区回到 Input(UI 的乐观值据此让位)。
    const auto snap = r.in.bridgeTickSnapshot();
    REQUIRE(snap.broadcastValid);
    CHECK(snap.broadcast.channels[kTestChannel - 1].priority == 8);
}

// ---------------------------------------------------------------------------
// 手动写回(D 族):pan 与 vol 两个维度互相独立,且值真实落进段表。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 手动写回:改 vol 不动 pan、改 pan 不动 vol,值真实落段表", "[host][t37][manual]")
{
    Rig r;
    r.ph.playing = true;
    r.runBlocks(4);

    const auto manualSeg = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        const auto& segs =
            crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
        REQUIRE(segs.size() == 1); // 空表上 setTrackManual 的产物 = 单段全时限常值(非空表见 HOST SL-180)
        return segs.front();
    };

    int replaced = 0;
    int locked = 0;

    // ① 先调音量到 -8dB。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -8.0f, replaced, locked));
    CHECK(manualSeg().volDb == -8.0f);

    // ② 再调 pan 到 +55 —— 音量必须原样保留(修复前会被打回 0dB)。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 55.0f, replaced, locked));
    CHECK(manualSeg().pan == 55.0f);
    CHECK(manualSeg().volDb == -8.0f);

    // ③ 再调音量 —— pan 必须原样保留(修复前会被打回居中)。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, 2.0f, replaced, locked));
    CHECK(manualSeg().volDb == 2.0f);
    CHECK(manualSeg().pan == 55.0f);

    // ④ 越界钳制照契约:pan ±100 / vol -24..+12。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 999.0f, replaced, locked));
    CHECK(manualSeg().pan == 100.0f);
    CHECK(manualSeg().volDb == 2.0f); // 另一维仍不受影响
}

// ---------------------------------------------------------------------------
// 时间线跳变(A 族):定位/跳转不得被当成失准。
// [A-4] 只断言 misalign 是判据盲区(设计稿 §2 T1):定位后这一轨若一直读不到(H1 / LS-6 那一族的
// 形状 —— 读方锚错了本代起点,读失败又不计数),失准计数照样是 0、本用例照样绿。所以补一条
// 「定位后若干块内在场」:逐块推、逐块看本轨电平(电平按 Output 块发布,读失败的那一块就是 0)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 时间线跳变(定位)不误报失准", "[host][t37][L6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(40);
    REQUIRE(r.out.misalignCount(kTestChannel) == 0);
    // [A-4] 定位前本轨已在混音里(电平量得到):下面「定位后在场」才有对照。
    REQUIRE(r.waitUntilAudioFlowing());

    // 宿主定位到远处(epoch 跳变):两侧都会重置代际,追赶期不该计失准。
    r.ph.timeSamples = 48000 * 30;
    // [A-4] 本台 Input 与 Output 同块跳变(Δ = 0):定位后第一块就该读得到,给 2 块余量;
    // 读到之后每一块都要在场。
    constexpr int kSeekPresenceBlocks = 16;
    int firstPresent = -1;
    int presentBlocks = 0;
    for (int b = 0; b < kSeekPresenceBlocks; ++b)
    {
        r.runBlocks(1, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/2);
        if (r.out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f)
        {
            firstPresent = firstPresent < 0 ? b : firstPresent;
            ++presentBlocks;
        }
    }
    INFO("first present block after the seek " << firstPresent << ", present blocks " << presentBlocks);
    REQUIRE(firstPresent >= 0); // 一块都没读到时下面两条没有意义,别重复红
    CHECK(firstPresent <= 2);
    CHECK(presentBlocks == kSeekPresenceBlocks - firstPresent);
    r.runBlocks(60 - kSeekPresenceBlocks);

    for (int waited = 0; waited < 3000; waited += 40)
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        if (r.out.misalignCount(kTestChannel) == 0)
        {
            break;
        }
    }
    CHECK(r.out.misalignCount(kTestChannel) == 0);
}

// ---------------------------------------------------------------------------
// N2:宿主先渲染 Output 再渲染 Input。
// 这是 A-3 primed 门的两大动机场景之一(另一条是空环冷启动),默认顺序覆盖不到 ——
// Output 读 t0 时 Input 本块还没写,covered 判据必然不成立。primed 门必须对它免疫。
// [A-4] 拆成两条(设计稿 §4.2 A-4):
//   · N2a(本条,主条目):只有头几块是 Output-first(已注入却读不到的那段 < A-6 的 200 ms 宽限),之后
//     恢复源轨先算 —— 不报警,且恢复后即刻在场;
//   · N2b(`[.][sched]`,见下):Output-first 一直持续 —— 读方永远领先写头、本代永远 primed 不了,
//     A-6 之前每次读失败都不计失准:这一轨无声且不报警(H3)。目标「≤ 0.5 s 告警」,修复前 `[!shouldfail]`;
//     [A-6] E1b(持续读不到超过 200 ms 宽限即计失准,恢复要求正向在场)落地后摘掉标记,是必须绿的普通用例。
// 原 N2 末尾的 `CHECK(trackPeak >= 0.0f)` 恒真(峰值不可能是负数),它旁边那句「Output 读到的是上一块
// 的数据」也不成立:Output-first 下 Output 要的 [t0, t0+n) 恰是 Input 这一块还没写的那段,一块都读不到
// —— 这一轨的真实状态是 trackPeak == 0。N2a 拿它当前提,N2b 的前提用例直接断言它。
// ---------------------------------------------------------------------------
namespace
{
// 等到本轨确实交给了 Output:Input 侧 connected_mask 本位已置、目标档已是静音(muted 确认位随之置位),
// 再泵约 120 ms,让 Output 走完 [J32] 注入(见到 muted 位的下一拍即注入)。只等不断言。
bool waitUntilHandedOver(Rig& r, int maxMs = 3000)
{
    const auto handedOver = [&r]() {
        const auto snap = r.in.bridgeTickSnapshot();
        return snap.conn.maskBit && !snap.passthrough;
    };
    for (int waited = 0; waited < maxMs && !handedOver(); waited += 40)
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
    }
    if (!handedOver())
    {
        return false;
    }
    r.runBlocks(12, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/10);
    return true;
}
} // namespace

TEST_CASE("HOST N2a: Output-first only for the first blocks - present right after the order recovers, no misalign",
          "[host][t37][L6][N2]")
{
    Rig r;
    r.outputFirst_ = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(waitUntilHandedOver(r));
    // 「头几块」= 交接前后这一段:Output 的注入发生在 waitUntilHandedOver 最后那 12 块里,所以「已注入却读
    // 不到」最多约 14 块 × 512 ≈ 150 ms 音频。故意压在 A-6 计划的宽限(200 ms 读方时间线,设计稿 §3.4)
    // 之内 —— 换代之初短暂领先是正常的,修复之后这一条照样不该报警;持续领先(N2b)才该报。
    r.runBlocks(2);
    // 前提:Output-first 期间读方确实读不到这一轨(本块要的数据 Input 还没写)。
    REQUIRE(r.out.meterSnapshot().trackPeak[kTestChannel - 1] == 0.0f);

    // 恢复源轨先算:下一块起就读得到(本代第一次读成功 ⇒ primed;此前的失败不计失准)。
    r.outputFirst_ = false;
    int firstPresent = -1;
    for (int b = 0; b < 8 && firstPresent < 0; ++b)
    {
        r.runBlocks(1, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/2);
        if (r.out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f)
        {
            firstPresent = b;
        }
    }
    CHECK(firstPresent == 0);
    r.runBlocks(80);
    CHECK(r.out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f);
    for (int ch = 1; ch <= 15; ++ch)
    {
        CHECK(r.out.misalignCount(ch) == 0);
    }
}

// N2b:Output-first 一直持续(H3)。目标(A-6):交给 Output 之后 0.5 s 内亮「路由失准」,持续期间不灭(看 3 s:
// 跨过至少一次「失准窗满 → 放回注入集 → 宽限走完又踢出」)。
// 计时起点 = waitUntilHandedOver 返回(Input 侧静音之后再过约 120 ms)。
// 「不灭」是 A-6 的第二半:告警亮起后本轨被判持续读不到、踢出注入集(#459 起在告警之后再确认 kMisalignExcludeConfirmMs:
// 这段时间里一块都没读到、读方还在计缺口),read() 不再被调,1 s 后「无新缺口 ∧ 数据在推进」照样成立 —— 恢复还要求
// 本轨自上一笔缺口以来确实读到过数据(正向在场),否则横幅会以约 1 s 的周期假恢复。
// [B 线 M12b-fix] 「0.5 s 内亮」按读方时间线(样本)判,不按墙钟:告警来自 [A] 的缺口计数(misalignCount 直读
// gapCount,不等 [M] 的拍),而开始计缺口的宽限是 max(200 ms 读方时间线, …)、**按样本计**(ShmRingMixSource::
// unreadGrace,离线导出同一条规则)。用例每块泵 10 ms:Windows 上一块 ≈ 实时,两种量相同(实测 80–83 ms);mac CI
// 上 runDispatchLoopUntil 被拉长、一块 30–44 ms 墙钟,同样的样本量要 3–4 倍墙钟,墙钟量出来是 360–511 ms
// (run 38194842347 / 38198202147 / 38201052045 / 38201012625 / 38204335369,最后那次红在旧的墙钟 500 ms 上)。
// 所以首次告警按「t0 之后 Output 走过的样本」折成毫秒判 ≤ 500;墙钟只记录。踢出 / 放回的周期(maxMaskOffMs)
// 来自 [M] 的 1 s 失准窗(墙钟量),照旧按墙钟判。
TEST_CASE("HOST N2b: persistent Output-first - misalign is raised within 0.5 s of the hand-over and stays on",
          "[.][sched][host][N2]")
{
    Rig r;
    r.outputFirst_ = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(waitUntilHandedOver(r));
    const double t0 = juce::Time::getMillisecondCounterHiRes();
    const std::int64_t ph0 = r.ph.timeSamples; // 读方时间线起点(Output 每块按 kBlock 推进)
    double firstAlarmMs = -1.0; // 墙钟(只记录)
    double firstAlarmAudioMs = -1.0; // t0 之后 Output 走过的样本,折成毫秒(判据)
    int offAfterOn = 0;
    // Input 侧看到的 connected_mask 本位:告警期间本轨被判持续读不到、踢出,1 s 失准窗一满放回、宽限走完又踢出。量最长
    // 的一段连续断开(墙钟):它必须远短于 Input 的 5 s 滞回,否则 Input 会切直通、把原声放进总线。
    double maskOffSince = -1.0;
    double maxMaskOffMs = 0.0;
    for (double now = t0; now - t0 < 3000.0; now = juce::Time::getMillisecondCounterHiRes())
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/10);
        const double tNow = juce::Time::getMillisecondCounterHiRes();
        if (!r.in.bridgeTickSnapshot().conn.maskBit)
        {
            maskOffSince = maskOffSince < 0.0 ? tNow : maskOffSince;
            maxMaskOffMs = std::max(maxMaskOffMs, tNow - maskOffSince);
        }
        else
        {
            maskOffSince = -1.0;
        }
        const bool alarm = r.out.misalignCount(kTestChannel) > 0;
        if (alarm && firstAlarmMs < 0.0)
        {
            firstAlarmMs = juce::Time::getMillisecondCounterHiRes() - t0;
            firstAlarmAudioMs = static_cast<double>(r.ph.timeSamples - ph0) * 1000.0 / kSr;
        }
        else if (!alarm && firstAlarmMs >= 0.0)
        {
            ++offAfterOn;
        }
    }
    INFO("first alarm " << firstAlarmAudioMs << " ms of audio / " << firstAlarmMs
                        << " ms wall after the hand-over, alarm-off samples after onset " << offAfterOn
                        << ", longest connected_mask-off stretch " << maxMaskOffMs << " ms");
    CHECK(firstAlarmMs >= 0.0);
    CHECK(firstAlarmAudioMs <= 500.0);
    CHECK(offAfterOn == 0);
    CHECK(maxMaskOffMs >= 500.0); // 本轨确实被踢出过(#459 起只有持续读不到才踢,H3 正是这一形)
    CHECK(maxMaskOffMs < 2000.0); // 按现机制约 1 s;失准窗或放回的条件被意外拉长时这里先红
    WARN("N2b: first alarm " << firstAlarmAudioMs << " ms of audio / " << firstAlarmMs
                             << " ms wall, longest connected_mask-off stretch " << maxMaskOffMs << " ms");
}

TEST_CASE("HOST N2b: persistent Output-first - misalign is raised within 0.5 s of the hand-over and stays on - "
          "precondition",
          "[.][sched][host][N2]")
{
    Rig r;
    r.outputFirst_ = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(waitUntilHandedOver(r)); // 这一轨已交给 Output:connected_mask 本位已置、Input 侧目标档是静音……
    // ……此后 Input 一直静音(逐段采样;这一段不到 1 s,只是前提,不判通断周期 —— 那一条在判据用例里量)。[A-6] 起
    // 这里不再要求 connected_mask 本位一直在:告警亮起后本轨被判持续读不到(#459 起告警之后再确认
    // kMisalignExcludeConfirmMs),踢出 connected_mask / 注入集,1 s 后放回、宽限走完又踢出 —— 本位按约 1 s 的周期通断,
    // 采样落在哪一边看相位。
    int passthroughSamples = 0;
    for (int i = 0; i < 40; ++i)
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/10);
        passthroughSamples += r.in.bridgeTickSnapshot().passthrough ? 1 : 0;
    }
    REQUIRE(passthroughSamples == 0);
    // ……而 Output 一块都读不到它:真实状态是 trackPeak == 0(原 N2 那条 `>= 0.0f` 恒真,把这一点盖住了)。
    // 修复前后都成立:A-6 让它报警,但 Output-first 下这段数据在 Output 读的那一刻还没写。
    CHECK(r.out.meterSnapshot().trackPeak[kTestChannel - 1] == 0.0f);
    WARN("N2b: misalignCount " << r.out.misalignCount(kTestChannel) << " gapCount " << r.out.gapCount(kTestChannel));
}

// ---------------------------------------------------------------------------
// [#459] 实时下一笔瞬时缺口只缺读不到的那几块:本轨不被踢出注入集、connected_mask 本位不掉,读回来的那一块从 0 走
// 几毫秒的去咔嗒淡入(OutputProcessor 的 gapRampMask_ / kGapDeClickSeconds,不是 ADR-010 的 80 ms 段间过渡)。
// 修前:[M] 一看到缺口就把本轨踢出注入集整整 1 s(REAPER 开 anticipative FX 时循环回跳偶发,整圈无声约 1 s)。
// 这几条用直流素材(常数源经恒定增益还是常数,淡入的形状逐样本看得出来),失败与读回的那几块之间不泵消息:
// [M] 一拍都不跑,看的是 [A] 自己的行为。
// ---------------------------------------------------------------------------
namespace
{
constexpr float kGapDcLevel = 0.25f;
// 读回来的那一块里,这个样本起必须已经回到满幅:10 ms,远短于 80 ms 的段间过渡(那条斜坡在这里才到约 1/8)。
constexpr int kGapDeClickDoneBy = 480;

// 一块:Input 喂直流 level,按 r.outputFirst_ 的顺序跑;inputRuns = false 是宿主这一块没调 Input(挂起)。不泵消息。
void runDcBlock(Rig& r, float level, bool inputRuns = true)
{
    for (int c = 0; c < r.inBuf.getNumChannels(); ++c)
    {
        juce::FloatVectorOperations::fill(r.inBuf.getWritePointer(c), level, r.inBuf.getNumSamples());
    }
    r.outBuf.clear();
    if (r.outputFirst_)
    {
        r.out.processBlock(r.outBuf, r.midi);
        if (inputRuns)
        {
            r.in.processBlock(r.inBuf, r.midi);
        }
    }
    else
    {
        if (inputRuns)
        {
            r.in.processBlock(r.inBuf, r.midi);
        }
        r.out.processBlock(r.outBuf, r.midi);
    }
    r.ph.timeSamples += kBlock;
}

// 交给 Output、本代读到过数据(此后的读失败按旧口径计缺口)、80 ms 注入淡入与总线交叉都走完,再改喂直流跑几块。
// 返回 Output 的稳态输出(L 声道;直流下整块恒定)。
float settleDcForGap(Rig& r)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(waitUntilHandedOver(r));
    REQUIRE(r.waitUntilOutputReads());
    r.runBlocks(40, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/10);
    for (int b = 0; b < 16; ++b)
    {
        runDcBlock(r, kGapDcLevel);
    }
    const float steady = std::fabs(r.outBuf.getSample(0, kBlock - 1));
    REQUIRE(steady > 0.05f);
    REQUIRE(std::fabs(r.outBuf.getSample(0, 0)) == Catch::Approx(steady).margin(1e-4));
    REQUIRE(r.out.misalignCount(kTestChannel) == 0);
    return steady;
}

// 两块先算 Output:第一块写头还没动(只记饿读),第二块写方在推进 ⇒ 已读到过数据的这一代计一笔缺口。两块都没声。
void counted459Blip(Rig& r)
{
    const auto gapsBefore = r.out.gapCount(kTestChannel);
    r.outputFirst_ = true;
    runDcBlock(r, kGapDcLevel);
    CHECK(r.outBuf.getMagnitude(0, kBlock) == 0.0f); // 读不到的这一块:这一轨静音
    runDcBlock(r, kGapDcLevel);
    CHECK(r.outBuf.getMagnitude(0, kBlock) == 0.0f);
    r.outputFirst_ = false;
    REQUIRE(r.out.gapCount(kTestChannel) - gapsBefore == 1u); // 前提:第二块计了缺口
}

// 这一块(读回来的第一块)是从 0 起的短淡入:第一个样本近 0、一路不降、kGapDeClickDoneBy 起回到满幅。
void checkDeClickBlock(const Rig& r, float steady)
{
    const float* l = r.outBuf.getReadPointer(0);
    bool monotonic = true;
    for (int i = 1; i < kBlock; ++i)
    {
        monotonic = monotonic && std::fabs(l[i]) + 1e-6f >= std::fabs(l[i - 1]);
    }
    INFO("steady " << steady << ", first sample " << l[0] << ", sample " << kGapDeClickDoneBy << " "
                   << l[kGapDeClickDoneBy] << ", last " << l[kBlock - 1]);
    CHECK(std::fabs(l[0]) <= 0.02f * steady); // 修前:整幅接回,第一个样本就是满幅
    CHECK(monotonic);
    CHECK(std::fabs(l[kGapDeClickDoneBy]) >= 0.99f * steady); // 80 ms 的段间过渡在这里才到约 1/8
    CHECK(std::fabs(l[kBlock - 1]) == Catch::Approx(steady).margin(0.01 * steady));
}
} // namespace

TEST_CASE(
    "HOST #459: a two-block Output-first blip mid-play mutes only those blocks and fades back in within a few ms; "
    "connected_mask never drops",
    "[host][t37][L6][459]")
{
    Rig r;
    const float steady = settleDcForGap(r);
    counted459Blip(r);
    CHECK(r.out.misalignCount(kTestChannel) > 0); // 横幅照亮(misalignCount 直读缺口计数,不等 [M] 拍)

    runDcBlock(r, kGapDcLevel); // 读回来的那一块
    checkDeClickBlock(r, steady);
    runDcBlock(r, kGapDcLevel); // 再下一块:满幅
    CHECK(std::fabs(r.outBuf.getSample(0, 0)) == Catch::Approx(steady).margin(0.01 * steady));

    // 之后照常泵消息:本轨一直在注入集里、connected_mask 本位一直在(Input 不转「不健康」、不直通)、每块都有它;
    // 横幅亮满失准窗之后撤下(墙钟量,本仓惯例上界 1.5 s)。修前:第一拍就踢出,本位断开、这一轨无声约 1 s。
    int maskOffSamples = 0;
    int passthroughSamples = 0;
    int silentBlocks = 0;
    int blocks = 0;
    double clearMs = -1.0;
    const double t0 = juce::Time::getMillisecondCounterHiRes();
    for (double now = t0; now - t0 < 3000.0 && (now - t0 < 1500.0 || clearMs < 0.0);
         now = juce::Time::getMillisecondCounterHiRes())
    {
        r.runBlocks(1, kGapDcLevel, /*pumpEveryN=*/1, /*pumpMs=*/10);
        const double tNow = juce::Time::getMillisecondCounterHiRes();
        if (tNow - t0 < 1500.0)
        {
            ++blocks;
            silentBlocks += r.outBuf.getMagnitude(0, kBlock) > 0.0f ? 0 : 1;
            const auto snap = r.in.bridgeTickSnapshot();
            maskOffSamples += snap.conn.maskBit ? 0 : 1;
            passthroughSamples += snap.passthrough ? 1 : 0;
        }
        if (clearMs < 0.0 && r.out.misalignCount(kTestChannel) == 0)
        {
            clearMs = tNow - t0;
        }
    }
    INFO("blocks " << blocks << ", connected_mask off " << maskOffSamples << ", passthrough " << passthroughSamples
                   << ", silent blocks " << silentBlocks << ", banner cleared after " << clearMs << " ms");
    REQUIRE(blocks > 0);
    CHECK(maskOffSamples == 0);
    CHECK(passthroughSamples == 0);
    CHECK(silentBlocks == 0);
    CHECK(clearMs >= 0.0);
    CHECK(clearMs <= 1500.0);
}

TEST_CASE("HOST #459: after a counted gap the lane stays faded out through uncounted failures until data returns",
          "[host][t37][L6][459]")
{
    // 缺口之后宿主接着挂起 Input 两块:第一块写方自上一次失败以来推进过(照计缺口),第二块写头停着(只记饿读、不计缺口)。
    // 「从 0 接回」要一直留到真读到那一块,中间不计缺口的读失败不能把它清掉。
    Rig r;
    const float steady = settleDcForGap(r);
    counted459Blip(r);
    runDcBlock(r, kGapDcLevel, /*inputRuns=*/false);
    CHECK(r.outBuf.getMagnitude(0, kBlock) == 0.0f);
    runDcBlock(r, kGapDcLevel, /*inputRuns=*/false);
    CHECK(r.outBuf.getMagnitude(0, kBlock) == 0.0f);
    // Input 恢复:它的时间线跳了两块 ⇒ 写方换代,读方交接。跑到第一块有声的为止;每块只泵 2 ms(远不到
    // kMisalignExcludeConfirmMs,[M] 不会因为这几块判它持续读不到)。
    int firstAudible = -1;
    for (int b = 0; b < 16 && firstAudible < 0; ++b)
    {
        runDcBlock(r, kGapDcLevel);
        if (r.outBuf.getMagnitude(0, kBlock) > 0.0f)
        {
            firstAudible = b;
        }
        else
        {
            Rig::pumpMessages(2);
        }
    }
    INFO("first audible block after the Input resumed " << firstAudible);
    REQUIRE(firstAudible >= 0);
    checkDeClickBlock(r, steady);
}

TEST_CASE(
    "HOST #459: a one-block Output-first blip (not counted as a gap) is a plain one-block hole; the next block is "
    "at full level",
    "[host][t37][L6][459]")
{
    // 只先算一块 Output:读方只记饿读、不计缺口(写方是停着还是在走,一个采样判不出来)。这种失败不钉淡入 —— 与 A-8
    // 「写方一恢复同块接回」同一个口径,下一块整幅。
    Rig r;
    const float steady = settleDcForGap(r);
    const auto gapsBefore = r.out.gapCount(kTestChannel);
    r.outputFirst_ = true;
    runDcBlock(r, kGapDcLevel);
    r.outputFirst_ = false;
    CHECK(r.outBuf.getMagnitude(0, kBlock) == 0.0f);
    REQUIRE(r.out.gapCount(kTestChannel) == gapsBefore); // 前提:这一块没计缺口
    runDcBlock(r, kGapDcLevel);
    CHECK(std::fabs(r.outBuf.getSample(0, 0)) == Catch::Approx(steady).margin(0.01 * steady));
}

TEST_CASE("HOST #459: a counted gap, then the host bypasses the Output: back from bypass at full level, not faded in "
          "again",
          "[host][t37][L6][459]")
{
    // 旁路路径是 unity 求和、不走淡入(§5.4)。旁路期间读到了这一轨,「缺口之后从 0 接回」就作废:退出旁路的第一块
    // 不能凭一笔早已过去的缺口再淡入一次。
    Rig r;
    const float steady = settleDcForGap(r);
    counted459Blip(r);
    for (int b = 0; b < 8; ++b)
    {
        for (int c = 0; c < r.inBuf.getNumChannels(); ++c)
        {
            juce::FloatVectorOperations::fill(r.inBuf.getWritePointer(c), kGapDcLevel, r.inBuf.getNumSamples());
        }
        r.outBuf.clear();
        r.in.processBlock(r.inBuf, r.midi);
        r.out.processBlockBypassed(r.outBuf, r.midi);
        r.ph.timeSamples += kBlock;
    }
    REQUIRE(r.outBuf.getMagnitude(0, kBlock) > 0.0f); // 前提:旁路路径读到了这一轨
    runDcBlock(r, kGapDcLevel); // 退出旁路的第一块
    CHECK(std::fabs(r.outBuf.getSample(0, 0)) == Catch::Approx(steady).margin(0.01 * steady));
}

TEST_CASE("HOST #459: a counted gap still pending when the host switches to offline does not fade in the export",
          "[host][t37][L6][459]")
{
    // 实时下计了缺口、还没读回来,宿主就切到离线(不重新 prepare:JUCE 的 VST3 / AU 外壳允许,见 syncNonRealtimeFlag)。
    // 去咔嗒淡入只属于实时,离线路径逐字不变(IPC_CONTRACT §4):离线读到的第一块整幅,不能凭实时那笔缺口从 0 淡入。
    // 反向 = 删掉 renderSpan 里离线分支对 gapRampMask_ / gapDeClick_ 的复位 ⇒ 离线第一次读到时消费掉实时留下的位,
    // 这一块从 0 起淡入,本条红。不泵消息:[M] 一拍都不跑,离线读哪些轨用的是最后一拍实时发布的判定。
    Rig r;
    const float steady = settleDcForGap(r);
    counted459Blip(r);
    r.in.setNonRealtime(true);
    r.out.setNonRealtime(true);
    int firstAudible = -1;
    for (int b = 0; b < 16 && firstAudible < 0; ++b)
    {
        runDcBlock(r, kGapDcLevel);
        if (r.outBuf.getMagnitude(0, kBlock) > 0.0f)
        {
            firstAudible = b;
        }
    }
    INFO("first audible offline block " << firstAudible << ", steady " << steady << ", first sample "
                                        << r.outBuf.getSample(0, 0));
    REQUIRE(firstAudible >= 0);
    CHECK(std::fabs(r.outBuf.getSample(0, 0)) == Catch::Approx(steady).margin(0.01 * steady));
    CHECK(std::fabs(r.outBuf.getSample(0, kBlock - 1)) == Catch::Approx(steady).margin(0.01 * steady));
}

// ---------------------------------------------------------------------------
// I1–I4 换组边界:改组 → 下一拍 → 四条数据面各自复位/重发。
// changeGroup 是这四条新数据面共同的失效边界:广播区短路门、Input 缓存、participate 推导、
// 采集覆盖,四处都可能把**上一组**的状态带进新组。
// ---------------------------------------------------------------------------
TEST_CASE("HOST I1/I2 换组:新组广播区被重写,Input 不再显示上一组配置", "[host][t37][changegroup]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    Rig::pumpMessages(300);

    // 旧组:写一份可辨认的配置。
    auto& cfgA = r.out.runtime().channels[kTestChannel - 1];
    cfgA.priority = 6;
    cfgA.label = "GroupA";
    ++r.out.runtime().configSeq;
    Rig::pumpMessages(300);
    REQUIRE(r.in.bridgeTickSnapshot().broadcast.channels[kTestChannel - 1].priority == 6);

    // 两侧一起改到新组(用户在 UI 上改组的等效动作)。
    constexpr int kOtherGroup = 6;
    r.out.setGroupId(kOtherGroup);
    REQUIRE(r.out.groupId() == kOtherGroup); // [SL-324] 读回断言
    r.in.setGroupId(kOtherGroup);
    Rig::pumpMessages(200);
    r.runBlocks(20, 0.25f, 1, 20);

    // I1:新组 ctrl 段是全新的一张,广播区必须被重写 —— 短路门只比 config_seq 会让它永不写。
    // 注意 runtime_.configSeq 没变(改组不是配置变更),所以这条正是 I1 的判据。
    for (int waited = 0; waited < 3000; waited += 40)
    {
        r.runBlocks(2, 0.25f, 1, 20);
        const auto sn = r.in.bridgeTickSnapshot();
        if (sn.broadcastValid && sn.broadcast.config_seq != 0)
        {
            break;
        }
    }
    const auto after = r.in.bridgeTickSnapshot();
    CHECK(after.broadcastValid);
    CHECK(after.broadcast.config_seq != 0); // ← I1:新组广播区确实被写过
    CHECK(after.broadcast.channels[kTestChannel - 1].priority == 6); // 新组读到的是 Output 当前实况
    CHECK(juce::String::fromUTF8(after.broadcast.labels[kTestChannel - 1]) == "GroupA");

    // I2:改回旧组后,Input 的缓存不得把新组那份当成旧组的(缓存按组作废)。
    r.out.setGroupId(kTestGroup);
    REQUIRE(r.out.groupId() == kTestGroup); // [SL-324] 读回断言
    r.in.setGroupId(kTestGroup);
    Rig::pumpMessages(200);
    r.runBlocks(20, 0.25f, 1, 20);
    CHECK(r.in.bridgeTickSnapshot().broadcastValid == true);
}

TEST_CASE("HOST I3:本组无 Output 广播时,mono 轨 participate 不被误报成 false", "[host][t37][changegroup]")
{
    // Input 自己就是 ctrl 段的创建者:本组没有 Output 时段照样存在、广播区全零、seq=0 是偶数,
    // readBroadcast 会返回 true。若拿全零当实况,mono 轨的 participate_in_auto_pan 会被发成
    // false —— J60 默认应为 true。判据必须是 config_seq != 0 而不是 broadcastValid。
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbInputAudioProcessor lone;
    lone.setGroupId(5); // 一个确定没有 Output 的组
    lone.setChannelId(2);
    lone.prepareToPlay(kSr, kBlock);
    juce::MessageManager::getInstance()->runDispatchLoopUntil(300);

    const auto snap = lone.bridgeTickSnapshot();
    // 段被 Input 自己创建出来了,所以「读到了」——但 config_seq=0 说明没有 Output 在广播。
    CHECK(snap.configSeq == 0);

    scvb::input::bridge::ConfigSnapshot cfg;
    cfg.sourceChannels = 1; // mono
    cfg.configSeq = snap.configSeq;
    cfg.broadcastValid = snap.broadcastValid;
    cfg.channelId = 2;
    cfg.broadcast = snap.broadcast;

    const juce::var payload = scvb::input::bridge::buildConfigPayload(cfg);
    auto* o = payload.getDynamicObject();
    REQUIRE(o != nullptr);
    CHECK(static_cast<bool>(o->getProperty("participate_in_auto_pan")) == true); // ← 修复前会是 false
    CHECK(static_cast<int>(o->getProperty("priority")) == 0); // 无广播 → 默认值,不是「真的 0」

    lone.releaseResources();
}

TEST_CASE("SL-446(集成,真 Processor):冲突后 bridgeTickSnapshot/getStateInformation 回填真实"
          "持有的 channel",
          "[host][input][sl446]")
{
    // ⚠ 这是**真判据**,不是 tests/core/test_input_bridge_ipc.cpp 里那种"复刻"测试——
    // 那边受限于 ScvbInputAudioProcessor 依赖 WebView2,在 scvb_tests/scvb_input_bridge_tests
    // 里离线编不进去,只能用 InputSession + 编解码函数逐段复刻;而本目标(scvb_host_tests)
    // 恰恰**不编 *PluginEntry.cpp**(那里才是 createEditor() 真正拉 WebView2 的地方),只编
    // *Processor.cpp,createEditor() 由本文件顶部的桩实现顶替(见文件头「不编 *PluginEntry.cpp」
    // 那段注释)——`setChannelId`/`bridgeTickSnapshot`/`getStateInformation` 三个都是**真实
    // 生产代码**,直接调用、直接断言,不绕过 InputProcessor.cpp 一行代码。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor a;
    a.setGroupId(kTestGroup);
    a.setPlayHead(&ph);
    a.prepareToPlay(kSr, kBlock);

    ScvbInputAudioProcessor b;
    b.setGroupId(kTestGroup);
    b.setPlayHead(&ph);
    b.prepareToPlay(kSr, kBlock);

    // a 先在 kTestChannel 上站稳。
    REQUIRE(a.setChannelId(kTestChannel) == scvb::input::InputClaimState::kActive);
    // b 占住另一个 channel(心跳随 claim 即写,足够新鲜,构成真冲突)。
    REQUIRE(b.setChannelId(5) == scvb::input::InputClaimState::kActive);

    // a 试图切到 b 占着的 5:CAS 失败,补偿式回滚应该让 a 留在 kTestChannel。
    REQUIRE(a.setChannelId(5) == scvb::input::InputClaimState::kConflict);

    // ⚠ [SL-446 第 2 轮] 这个场景里"实际持有"与"配置"**不分叉**(回滚成功,a 稳稳留在
    // kTestChannel 上,两个源头都是 kTestChannel)——不代表两个出口共用同一个值就是对的,
    // 见下面那条"加载期冲突"用例:那里两个出口**必须给出不同的值**,合回同一个源必红。
    //
    // ① 广播源:bridgeTickSnapshot().channelId 必须是真实持有的 kTestChannel,
    // 不是抢失败的目标 5(这是 SL-446 的 UI 那一半:界面显示"转移成功了"的直接来源)。
    CHECK(a.bridgeTickSnapshot().channelId == kTestChannel);

    // ② 存档:getStateInformation() 写出来的 channel 号同样必须是 kTestChannel,不是 5
    // (这是 SL-446 后果最重的一半:下次打开工程才发作,当次运行看不出来)。
    juce::MemoryBlock blob;
    a.getStateInformation(blob);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks) ==
            scvb::state::DecodeStatus::Ok);
    const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfg != nullptr);
    scvb::state::InputState loaded;
    REQUIRE(scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), loaded));
    CHECK(loaded.channelId == kTestChannel);
    CHECK(loaded.channelId != 5);

    a.releaseResources();
    b.releaseResources();
}

TEST_CASE("SL-446(第 2 轮,集成,真 Processor):加载期冲突 —— 存档=配置、广播=实际,两者必须"
          "不同",
          "[host][input][sl446]")
{
    // ⚠ 这条判据的设计要点:**故意造一个两个出口必须给出不同值的输入**,不是各断各的。
    // 工程存了 channel 5,加载时 5 恰好被别的实例占着(启动期常见竞态,不是用户操作触发)——
    // 这种"配置了但没绑定"的场景下:
    //   · getStateInformation()(存档)必须是 5 ——那是用户配置的意图,不该被一次临时的
    //     加载期冲突擦掉(擦成 0 = 用户设置被永久抹掉,下次连"重试 5"的机会都没了);
    //   · bridgeTickSnapshot()(广播)必须是 0 ——那是这一刻的实际状态,说 5 就是撒谎。
    // 谁把两个出口合回同一个源,这条用例里两个断言不可能同时过——这正是本条要的效果。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    // occupant 先占住 channel 5,构成"加载时才发现被占用"的真实条件。
    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    // 构造一份"工程存了 channel=5"的存档字节(等价用户之前保存过、这次重新打开)。
    scvb::state::InputState saved;
    saved.channelId = 5;
    saved.groupId = static_cast<std::uint32_t>(kTestGroup);
    saved.uiScale = 100;
    saved.uiLanguage = "en";
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeInputState(saved, payload));
    scvb::state::StateChunks chunksOut;
    chunksOut.abi = scvb::state::kCurrentAbi;
    chunksOut.set(scvb::state::kFourccCfgs, payload);
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunksOut, blob));

    // victim:先 setStateInformation(等价宿主载入工程),再 prepareToPlay(等价宿主起播,
    // 触发真实 claim)——与 InputProcessor.cpp 头注写的"若已 prepare 立即 re-claim;否则
    // 由下一次 prepareToPlay 走 claim"顺序一致,走的是**从未 prepare 过**这条路径。
    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    victim.prepareToPlay(kSr, kBlock); // 真实 claim,撞上 occupant,失败(previousChannel==0,
                                       // 补偿式回滚不触发——与项目加载首次 claim 失败同形)。

    // 两个出口必须给出不同的值。
    CHECK(victim.bridgeTickSnapshot().channelId == 0); // 广播:实际没绑定
    // [SL-446 第 6 轮] prepareToPlay() 的 channelId_ 重新同步(:69)此前没有任何判据钉着——
    // 配置了但没绑定时(state()!=kActive),它若被误写成 boundChannel()==0,ensureCtrlOpen()
    // 会早退不开段、setGroupId() 会把"配置了"误判成"未分配",scvb.error 的 ch(经
    // configuredChannelId)也会变成 0。这条断言只依赖那一行的取值源,改回读 boundChannel()
    // 必红,读 session_.channelId() 才对(此刻硬失败、previousChannel==0,没被回滚改过,
    // 仍是请求值 5)。
    CHECK(victim.bridgeTickSnapshot().configuredChannelId == 5); // 配置镜像:读 session_.channelId()
    juce::MemoryBlock blob2;
    victim.getStateInformation(blob2);
    scvb::state::StateChunks chunks2;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(blob2.getData()), blob2.getSize(), chunks2) ==
            scvb::state::DecodeStatus::Ok);
    const scvb::state::Chunk* cfg2 = chunks2.find(scvb::state::kFourccCfgs);
    REQUIRE(cfg2 != nullptr);
    scvb::state::InputState loaded2;
    REQUIRE(scvb::state::decodeInputState(cfg2->payload.data(), cfg2->payload.size(), loaded2));
    CHECK(loaded2.channelId == 5); // 存档:配置原样留着,没被这次临时冲突擦掉

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("SL-446(第 2 轮,集成,真 Processor):setGroupId/ensureCtrlOpen —— 配置了但没绑定"
          "时,ctrl 段对齐仍按配置走,不当成未分配跳过",
          "[host][input][sl446]")
{
    // ⚠ 本条钉的是 ensureCtrlOpen() 里 `channelId_ == 0` 那个早退门槛——channelId_ 第 2 轮之后
    // 是**配置**镜像,"配置了但没绑定"时该门槛读到的仍是非零,ctrl 段的懒开/对齐必须照常进行,
    // 不能因为"这次没真的抢到"就被误当成 channel_id=0(未分配)跳过建段。
    // 观测点:一旦 ensureCtrlOpen() 因门槛判断错误提前 return,段就没开——不管 Output 那边广播
    // 写了多少次,bridgeTickSnapshot().broadcastValid 永远是 false(段未打开时 lastBroadcastValid_
    // 恒 false,见 HOST L-4a 头注)。反过来 broadcastValid 变 true 就直接证明段真的开了、
    // 门槛判断走的是"有配置"那条路,不是"未分配"那条路。
    // ⚠ 故意用 setChannelId()(不是 setStateInformation())触发分叉:setStateInformation()
    // 自己对 ctrl_ 有一条独立的、直接读解码出来的 s.channelId(天然就是"配置",不经 channelId_
    // 镜像)的 changeGroup 分支(见 InputProcessor.cpp:510-522)——那条路径提前把 ctrl 段开好了,
    // 会把本该由 ensureCtrlOpen() 单独决定的这件事悄悄做掉,使这条判据测不出真正的 bug(已实测
    // 确认:用 setStateInformation() 构造这条用例,即使把镜像源改回 boundChannel(),这里仍然
    // 假绿)。setChannelId() 完全不碰 ctrl_,ctrl 段只能靠 ensureCtrlOpen() 懒开,才是真正在测
    // 这个门槛。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbOutputAudioProcessor out;
    out.setGroupId(kTestGroup);
    out.setPlayHead(&ph);
    out.prepareToPlay(kSr, kBlock);

    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.prepareToPlay(kSr, kBlock);
    REQUIRE(victim.setChannelId(5) == scvb::input::InputClaimState::kConflict); // 配置=5,实际未绑定

    Rig::pumpMessages(300); // 让 out 的 25Hz Timer 把广播区写出去,victim 自己的 Timer 也顺带跑

    const auto snap = victim.bridgeTickSnapshot(); // 内部先调 ensureCtrlOpen()
    CHECK(snap.channelId == 0); // 广播的"实际持有"仍是 0(与上一条判据同口径),不受本条影响
    CHECK(snap.broadcastValid); // 段真的开了——channelId_ != 0(配置)这条门槛没被误判成 0

    out.releaseResources();
    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("SL-446(第 5 轮,集成,真 Processor):已绑定实例载入不同工程、加载期冲突回滚——"
          "存档记工程原值,寻址镜像另有落点,SL-454 就地关闭",
          "[host][input][sl446]")
{
    // ⚠ 复审 4057661131 抓到的场景:宿主复用一个已经 prepared_ 的实例(切 preset / 复制轨道后
    // load state 都走这条路),该实例这时已经 bind 在某个通道上(与即将载入的工程无关),载入
    // 的工程字节说的是另一个号。若加载触发的 prepare() 撞了冲突、补偿式回滚抢回了实例原来
    // 那个号,存档必须保留工程里原本的号——第 3 轮曾试图删掉 prepare() 后的重新同步来做到
    // 这一点,但那样会打破 `state()==kActive ⟹ channelId_==boundChannel()` 这条不变式(见
    // InputProcessor.cpp :557 那行的头注),第 4 轮因此回退了删除、把这条已知缺陷转卡搁置
    // (SL-454)。复核 base 后发现这个判断本身是错的:载入撞车会改写存档号**不是主线既有
    // 缺陷,是本卡(第 2 轮加的重新同步)自己引入的回归**——不能带着新回归发版,SL-454
    // 不能只是搁置。
    //
    // 第 5 轮的正确修法:`channelId_` 不用改语义(它已经在正确地跟踪配置/寻址用途,`prepare()`
    // 后的重新同步必须留着,理由不变),真正缺的是**给"工程原值"单开一个落点**——新增
    // `savedChannelId_` 成员,只在 `setStateInformation()` 解码时、以及 `setChannelId()` 用户
    // 主动改配置时写入,`prepare()` 触发的重新认领(不管成功失败)都不碰它。
    // `getStateInformation()` 改读它,不再读 `channelId_`。**这不是契约变更**——CFGS 的字节
    // 布局与 abi 都没动,只是内存里换了个成员去填同一个字段;改的是"这一个 bug 场景下取哪个
    // 值",不是数据格式。SL-454 在本 PR 就地关闭,不再需要单独立卡。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    // occupant 占住 channel 5,构成"工程要载入的那个号被占用"的条件。
    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    // victim:先在**与即将载入的工程无关**的 channel 3 上站稳(等价"这个实例之前的状态")。
    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.prepareToPlay(kSr, kBlock);
    REQUIRE(victim.setChannelId(3) == scvb::input::InputClaimState::kActive);

    // 构造"工程里存的是 channel 5"的字节(与 victim 当前实际持有的 3 无关)。
    scvb::state::InputState saved;
    saved.channelId = 5;
    saved.groupId = static_cast<std::uint32_t>(kTestGroup);
    saved.uiScale = 100;
    saved.uiLanguage = "en";
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeInputState(saved, payload));
    scvb::state::StateChunks chunksOut;
    chunksOut.abi = scvb::state::kCurrentAbi;
    chunksOut.set(scvb::state::kFourccCfgs, payload);
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunksOut, blob));

    // victim 已 prepared_==true,setStateInformation() 会立即触发 re-claim(不必等下一次
    // prepareToPlay())——真实撞上 occupant 占的 5,补偿式回滚抢回 victim 释放前那个 3。
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));

    // [合并前独立复核 🚩 判据恒真订正] 第 6 轮曾在这里(setStateInformation() 之后、不变式断言
    // 之前)插一次 prepareToPlay() 来覆盖 ②(见下段),但插在这个位置会让下面的不变式断言失去
    // 对 InputProcessor.cpp :570(setStateInformation() 里 prepared_==true 分支的重新同步)的
    // 分辨力——:72(prepareToPlay() 自己的重新同步)跑在这次 setStateInformation() 之后,把
    // channelId_ 又同步了一遍(快路径,此刻已经claim在 3 上,效果与 :570 重叠),即使删掉
    // :570,这里的不变式看起来仍然成立(复核员实测五种注入全绿)。现在把 :72 的覆盖挪到不变式
    // 断言与存档断言**之后**,拆成两处独立的删除式判据:① 紧接着这里先钉 :570;② 后面单开
    // 一段再钉 :72,互不重叠、各自可分辨。

    // 存档:第 5 轮修好之后的正确行为——记工程里原本写的 5,不是回滚抢回来的旧号 3。
    {
        juce::MemoryBlock stateBlob;
        victim.getStateInformation(stateBlob);
        scvb::state::StateChunks chunks;
        REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(stateBlob.getData()), stateBlob.getSize(),
                                             chunks) == scvb::state::DecodeStatus::Ok);
        const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
        REQUIRE(cfg != nullptr);
        scvb::state::InputState loaded;
        REQUIRE(scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), loaded));
        CHECK(loaded.channelId == 5); // 工程里原本的号,原样留着(savedChannelId_ 不受这次重新认领影响)
        CHECK(loaded.channelId != 3); // 不是回滚抢回来的旧号
        CHECK(loaded.channelId != 0); // 也没有被擦成未分配
    }

    // 广播/实际持有仍然正确:victim 真的活跃在 3 上。
    CHECK(victim.bridgeTickSnapshot().channelId == 3);

    // ①不变式(直接断言快照,不经存档这个中间人——存档现在读的是 savedChannelId_,不再是
    // channelId_,拿存档值去核这条不变式在语义上已经不对了):`state()==kActive` 时
    // `configuredChannelId`(=channelId_,寻址/配置用途)必须等于 `channelId`(=boundChannel(),
    // 实际持有)。这条不变式**只在 state()==kActive 时才有意义**——硬失败那条路
    // (state()==kConflict,没有旧 channel 可回滚)前件为假,不受这条不变式约束,那条路
    // channelId_ 合法地保留请求值、boundChannel()==0,两者不相等是设计如此,不是违反了这条
    // 不变式(见 InputSession.h prepare() 头注的不变式完整说明)。
    // [合并前独立复核] 这里钉的正是 :570——删掉那一行,channelId_ 会停在解码时写入的 5
    // (:503),不再跟 boundChannel()(3)一致,这里必红。
    {
        const auto snap = victim.bridgeTickSnapshot();
        REQUIRE(snap.claimState == scvb::input::InputClaimState::kActive);
        CHECK(snap.configuredChannelId == snap.channelId); // 不变式本身:活跃 ⟹ 配置镜像==实际持有
    }

    // ②[SL-446 第 6 轮,合并前独立复核订正位置] 宿主载入之后通常还会再 prepareToPlay() 一次
    // (带停走 / 设备重启 / 缓冲区变更)。这次调用会重新同步 channelId_(:72,必须的,理由见
    // 该行头注),但**不得**顺带改到 savedChannelId_——第 3/4 轮翻车两次的正是这条时序:第 5
    // 轮之所以不污染存档,唯一原因是 :72 那行不碰 savedChannelId_,而这一点此前没有任何判据
    // 钉着。这里补一次调用,再重新读一次存档,单独钉住 :72 不写 savedChannelId_ 这件事本身——
    // 挪到这里(不再跟①共用同一次不变式断言)是这一轮复核订正的地方,理由见上面那段注释。
    victim.prepareToPlay(kSr, kBlock);
    {
        juce::MemoryBlock stateBlob2;
        victim.getStateInformation(stateBlob2);
        scvb::state::StateChunks chunks2;
        REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(stateBlob2.getData()),
                                             stateBlob2.getSize(), chunks2) == scvb::state::DecodeStatus::Ok);
        const scvb::state::Chunk* cfg2 = chunks2.find(scvb::state::kFourccCfgs);
        REQUIRE(cfg2 != nullptr);
        scvb::state::InputState loaded2;
        REQUIRE(scvb::state::decodeInputState(cfg2->payload.data(), cfg2->payload.size(), loaded2));
        CHECK(loaded2.channelId == 5); // :72 跑过之后存档依旧是 5,没被顺带改写成 savedChannelId_
    }

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("SL-446(第 5 轮):全新实例(不载入 state、不调 setChannelId)的存档不受"
          "savedChannelId_ 新增影响",
          "[host][input][sl446]")
{
    // ⚠ savedChannelId_ 的初值必须与 channelId_ 相同(都是 0)——否则最常见的路径(新建轨道、
    // 从没配置过通道)存档会悄悄变成一个不同的数,这是本卡改动里最该被判据钉住、也最容易被
    // 漏掉的一格(它不在任何一条"撞车"用例的路径上)。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor fresh;
    fresh.setGroupId(kTestGroup);
    fresh.setPlayHead(&ph);
    fresh.prepareToPlay(kSr, kBlock);
    // 故意不调 setChannelId()、不调 setStateInformation()——纯新建实例。

    juce::MemoryBlock stateBlob;
    fresh.getStateInformation(stateBlob);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(stateBlob.getData()), stateBlob.getSize(),
                                         chunks) == scvb::state::DecodeStatus::Ok);
    const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfg != nullptr);
    scvb::state::InputState loaded;
    REQUIRE(scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), loaded));
    CHECK(loaded.channelId == 0); // 未配置实例的存档必须是 0,与改动前逐字节相同

    fresh.releaseResources();
}

TEST_CASE("SL-446(第 5 轮):用户主动 setChannelId() 成功后,存档跟着这次配置走", "[host][input][sl446]")
{
    // ⚠ 新增了两个写 savedChannelId_ 的点(setStateInformation 解码处、setChannelId 里),
    // 判据不能只钉一个——上一格钉的是 setStateInformation 那条路,这一格钉 setChannelId
    // 那条路,两者独立,任何一处漏接线都不该被另一处掩盖。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor p;
    p.setGroupId(kTestGroup);
    p.setPlayHead(&ph);
    p.prepareToPlay(kSr, kBlock);
    REQUIRE(p.setChannelId(7) == scvb::input::InputClaimState::kActive);

    juce::MemoryBlock stateBlob;
    p.getStateInformation(stateBlob);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(stateBlob.getData()), stateBlob.getSize(),
                                         chunks) == scvb::state::DecodeStatus::Ok);
    const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfg != nullptr);
    scvb::state::InputState loaded;
    REQUIRE(scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), loaded));
    CHECK(loaded.channelId == 7); // 用户主动配置的号,存档必须跟着走(不是停留在初值 0)

    p.releaseResources();
}

TEST_CASE("SL-458(集成,真 Processor):载入工程时目标组 ctrl 段打不开、寻址回退旧组——"
          "存档仍记工程组号,用户主动改组后才跟着走",
          "[host][input][sl458]")
{
    // 场景:实例已在 kTestGroup 上活跃;载入的工程写的是 kProjectGroup,而那一组的 ctrl 段是
    // abi 损坏的残段 ⇒ setStateInformation() 里 ctrl_.changeGroup() 失败,groupId_ 回退到
    // kTestGroup(寻址回退是既有设计,本卡不改)。缺陷是存档也读 groupId_,随后一次保存就把
    // 工程里的组号覆盖成了回退组。
    // 三个写 savedGroupId_ 的落点各配一格:①载入解码处 ②setGroupId() 同组 no-op ③setGroupId() 成功。
    constexpr int kProjectGroup = 6; // 本文件里无常驻段的组(同 HOST SL-381 的 kFreeGroup)
    constexpr int kUserGroup = 5; // ③ 用户改去的组(同 HOST I3 的空组)
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    // 预置 kProjectGroup 的 ctrl 段并把 abi 写坏(同 tests/core 里「换组失败返回 kAbiMismatch」
    // 那格的构造,换成真 Win32 段)。句柄在本用例结束前一直持有,段不会被内核回收。
    scvb::PlatformSegmentBackend backend;
    scvb::SegmentView bad;
    REQUIRE(backend.createOrOpen(
                L"Local\\" + scvb::segmentLogicalName(static_cast<scvb::u32>(kProjectGroup), scvb::SegmentKind::kCtrl),
                scvb::kCtrlSegmentSize, bad) == scvb::InitResult::kOk);
    auto* header = static_cast<scvb::CtrlHeader*>(bad.base);
    REQUIRE(backend.initHeader(bad, &header->magic, &header->abi, &header->generation, scvb::kCtrlBroadcastOffset,
                               /*initData=*/{}, /*allowOverwrite=*/true) == scvb::InitResult::kOk);
    header->abi.store(99, std::memory_order_release);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.prepareToPlay(kSr, kBlock);
    REQUIRE(victim.setChannelId(kTestChannel) == scvb::input::InputClaimState::kActive);

    const auto savedGroup = [&victim]() -> int {
        juce::MemoryBlock stateBlob;
        victim.getStateInformation(stateBlob);
        scvb::state::StateChunks chunks;
        if (scvb::state::decodeContainer(static_cast<const std::uint8_t*>(stateBlob.getData()), stateBlob.getSize(),
                                         chunks) != scvb::state::DecodeStatus::Ok)
            return -1;
        const scvb::state::Chunk* cfg = chunks.find(scvb::state::kFourccCfgs);
        scvb::state::InputState loaded;
        if (cfg == nullptr || !scvb::state::decodeInputState(cfg->payload.data(), cfg->payload.size(), loaded))
            return -1;
        return static_cast<int>(loaded.groupId);
    };

    scvb::state::InputState project;
    project.channelId = static_cast<std::uint32_t>(kTestChannel);
    project.groupId = static_cast<std::uint32_t>(kProjectGroup);
    project.uiScale = 100;
    project.uiLanguage = "en";
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeInputState(project, payload));
    scvb::state::StateChunks chunksOut;
    chunksOut.abi = scvb::state::kCurrentAbi;
    chunksOut.set(scvb::state::kFourccCfgs, payload);
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunksOut, blob));
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));

    // 前提:寻址确实回退了(否则下面那条存档断言恒真,测不出东西)。
    REQUIRE(victim.bridgeTickSnapshot().groupId == kTestGroup);

    // ① 存档记工程组号,不是回退组。
    CHECK(savedGroup() == kProjectGroup);

    // ② 桥调用 setGroupId(当前回退组):寻址 no-op,但存档要改成这一组。只覆盖 native/桥入口 ——
    // Input 页面的组胶囊对当前组直接早退、不调桥,用户在界面上走不到这一格。
    victim.setGroupId(kTestGroup);
    CHECK(victim.bridgeTickSnapshot().groupId == kTestGroup);
    CHECK(savedGroup() == kTestGroup);

    // ③ 用户改到别的组且换段成功:寻址与存档都跟着走。
    victim.setGroupId(kUserGroup);
    CHECK(victim.bridgeTickSnapshot().groupId == kUserGroup);
    CHECK(savedGroup() == kUserGroup);

    victim.releaseResources();
    backend.unmap(bad);
}

TEST_CASE("SL-446(轮 8 复审【重要】):releaseResources() 之后 configuredChannelId 原样留着——"
          "displayChannelId() 整套设计唯一的支点",
          "[host][input][sl446]")
{
    // [合并前独立复核后的轮 8 复审] displayChannelId()(InputBridgeLogic.h/.cpp)按 claimState
    // 分流、releaseResources() 之后仍显示配置值这整套设计,唯一的支点是一个从未被判据钉住的
    // 前提:releaseResources() ⇒ session_.state()==kUnassigned ∧ bridgeTickSnapshot().channelId
    // ==0 ∧ configuredChannelId **原样留着**(不被清零)。这个前提今天成立是因为
    // InputSession::release() 只清 claimedChannel_、不碰 channelId_,InputProcessor::
    // releaseResources() 也没有任何一行碰 channelId_——但这是"没人写"造成的成立,不是有判据
    // 钉住的成立。顺手给 release() 加一句清 channelId_(比如"顺便把配置也清掉,反正都释放
    // 了"这种直觉性的"清理"),今天没有任何一格判据会变红,而 displayChannelId() 整套分流
    // 就会全塌:releaseResources() 之后配置值也变 0,又退回本卡最初要修的"常见操作后误报未
    // 分配"那个用户可见回归。
    // [SL-465] 夹具里必须有 Output:maskBit 以 outputOnline 为前提(InputSession::connSnapshot()),
    // 没有 Output 时它恒为 false,下面那条 CHECK_FALSE(maskBit) 怎么改实现都绿 = 死格。
    // 所以先等到 release 之前 maskBit 确实为真(Output 在线且 connected_mask 本位已置),
    // release 之后仍为真的唯一来源才是「maskBit 没按实际持有算」。
    Rig r;
    REQUIRE(r.waitUntilInjected());
    bool maskBefore = false;
    for (int i = 0; i < 50 && !maskBefore; ++i)
    {
        r.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        maskBefore = r.in.bridgeTickSnapshot().conn.maskBit;
    }
    REQUIRE(maskBefore); // 前提:夹具能分辨(release 前为真)

    r.in.releaseResources();

    const auto snap = r.in.bridgeTickSnapshot();
    CHECK(snap.claimState == scvb::input::InputClaimState::kUnassigned); // release() 落的态
    CHECK(snap.channelId == 0); // 实际持有(boundChannel())如实清 0
    CHECK(snap.configuredChannelId == kTestChannel); // ⚠ 这一行就是本格的全部意义:配置值必须原样留着
    // [轮 8 复审【重要】① 的数据源]:web/input/app.js 的远程只读摘要行改用 conn.maskBit
    // 当闸(理由见那边注释:cfg.channelId 撞契约冻结、claim==="active" 会被 srMismatch 吃掉)。
    // 这里钉的是 JS 闸消费的那个数据源:release() 之后 Output 仍在线、connected_mask 本位
    // 也还没被收走(中间没有泵消息),maskBit 仍必须是 false —— 它只按实际持有的通道算。
    // JS 闸本身的接线由 web-preview/tests/smoke-input-conflict-page.mjs 的 remoteSummary 那段钉。
    CHECK(snap.conn.outputOnline); // 前提:false 是因为没持有,不是因为 Output 离线
    CHECK_FALSE(snap.conn.maskBit);

    // displayChannelId() 本身按 claimState 分流:kUnassigned 走 configuredChannelId。
    // 这里直接调用生产代码里那个真实分流函数,而不是重新写一遍它的逻辑——否则这一格测的是
    // "我以为分流该怎么做",不是"分流实际怎么做"。
    CHECK(scvb::input::bridge::displayChannelId(snap.claimState, snap.channelId, snap.configuredChannelId) ==
          kTestChannel);
}

TEST_CASE("HOST I4:换组后不继承上一组的采集覆盖", "[host][t37][changegroup]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 旧组:采集出一段真实覆盖。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(400, 0.5f, 4, 6);
    Rig::pumpMessages(300);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 4.0).coveredS > 0.0);

    // 改组:frameStore 按 channel 索引存、没有 group 维度 —— 不清的话新组 ch3 会继承旧组 ch3 的
    // CoverageMap,并把两组特征并进同一张表。
    r.out.setGroupId(6);
    REQUIRE(r.out.groupId() == 6); // [SL-324] 读回断言
    Rig::pumpMessages(200);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 4.0).coveredS == 0.0); // ← 修复前继承旧组覆盖
}

// ---------------------------------------------------------------------------
// N1 布防两个维度(契约 §1 setCaptureEnabled:ON = 对 {enabled 轨} × {global.range} 布防)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST N1:range 外不落账(布防时间维)", "[host][t37][arming]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 把范围限定在 [2s, 4s):时间线从 0 起跑,前 2 秒不该记账。
    r.out.runtime().rangeMode = 2; // manual
    r.out.runtime().rangeStartS = 2.0;
    r.out.runtime().rangeEndS = 4.0;
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);

    // 只跑到 ~1.5s(< 2s),全程在 range 外。
    r.runBlocks(140, 0.5f, 4, 6);
    Rig::pumpMessages(300);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 2.0).coveredS == 0.0); // ← 修复前整条时间线都记
}

TEST_CASE("HOST N1:Output 关掉的轨不写特征(布防轨维)", "[host][t37][arming]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // Output 侧把本轨关掉并广播下去。
    r.out.runtime().channels[kTestChannel - 1].enabled = false;
    ++r.out.runtime().configSeq;
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(500); // 等广播区写出 + Input 读到并据此撤防

    r.runBlocks(400, 0.5f, 4, 6);
    Rig::pumpMessages(300);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 4.0).coveredS == 0.0); // ← 修复前照写不误

    // 重新启用 → 恢复布防,能采到。
    r.out.runtime().channels[kTestChannel - 1].enabled = true;
    ++r.out.runtime().configSeq;
    Rig::pumpMessages(500);
    r.runBlocks(400, 0.5f, 4, 6);
    Rig::pumpMessages(300);
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 8.0).coveredS > 0.0);
}

// ---------------------------------------------------------------------------
// v4 实测 P0-2:持续 bypass 下「路由失准」不得自行清除。
// 上一轮把清除条件写成「连续 1s 无新缺口」,而 Input 被 bypass 后本轨会转 suspended、
// 缺口自然不再增长 → 警告在实际仍无声时撤下(假恢复)。当时缺口不长是因为它退出注入集、read() 不再被调;
// [A-8] 起走带在跑时它保持在注入集里、照读,但读到的是「无数据」(写头不动的失败读只记 stallFail)——
// 缺口同样不长。清除条件必须是「该轨数据真的在推进」。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-2:持续 bypass 期间失准警告不得清除", "[host][t37][v4][L6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.waitUntilOutputReads());
    r.runBlocks(40);
    REQUIRE(r.out.misalignCount(kTestChannel) == 0);

    // Input 被 bypass:不再 processBlock(写头停滞),Output 照常推进。
    const auto runOutputOnly = [&r](int blocks) {
        for (int b = 0; b < blocks; ++b)
        {
            r.outBuf.clear();
            r.out.processBlock(r.outBuf, r.midi);
            r.ph.timeSamples += kBlock;
            if ((b % 4) == 3)
            {
                Rig::pumpMessages(8);
            }
        }
    };

    // 信号来源(统筹裁定丙案):写头停着 = **挂起**(ChannelConnInfo::suspended),不是失准。
    // 这条用例守的「不得假恢复」保证与从前完全一致,只是换到了正确的那个位上:
    // 持续断流期间 suspended 必须一直亮,且该轨必须一直**无数据**(电平为 0)。
    // [A-8] 前一句原写「一直在注入集之外」:挂起 ≠ 掉线之后它留在注入集里,但读不到任何数据 —— 判据仍是
    // trackPeak == 0,意思从「没在混」改成「混进来的是空的」,两种口径下用户听到的都是该轨无声。
    const auto suspendedNow = [&r] { return r.out.connSnapshot().channels[kTestChannel - 1].suspended; };
    bool raised = false;
    for (int waited = 0; waited < 3000 && !raised; waited += 100)
    {
        runOutputOnly(10);
        Rig::pumpMessages(100);
        raised = suspendedNow();
    }
    REQUIRE(raised); // 挂起态亮起(这是对的)

    // 继续 bypass 远超恢复窗(1s)——此时缺口已不再增长(读到的都是「无数据」,见头注),
    // 但数据依然没有推进。**绝不能**因此被判成「已恢复」。
    for (int round = 0; round < 6; ++round)
    {
        runOutputOnly(20);
        Rig::pumpMessages(200);
        CHECK(suspendedNow()); // ← 修复前这里会被判成「已恢复」
        // 同时该轨必须无数据:状态在、还照混旧数据,是更坏的假恢复。[A-8] 起它仍在注入集里(挂起 ≠ 掉线),
        // 读环每块都读不到 —— 混进来的是空的。
        CHECK(r.out.meterSnapshot().trackPeak[kTestChannel - 1] == 0.0f);
    }
    // 全程都不是「失准」:用户自己 bypass 的,不该出红色警报。
    CHECK(r.out.misalignCount(kTestChannel) == 0);

    // 真正重开 Input:两侧一起推进 → 数据恢复 → 挂起态才该撤下。
    bool cleared = false;
    for (int waited = 0; waited < 5000 && !cleared; waited += 40)
    {
        r.runBlocks(2, 0.5f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        cleared = !suspendedNow();
    }
    CHECK(cleared);
}

// ---------------------------------------------------------------------------
// [A-8] U3(b)-ii:单轨时旁路唯一一条 Input。
// E2「挂起 ≠ 掉线」之后,走带在跑时被旁路的 Input(写头冻结、心跳照常)保持在线、保持注入 —— 不另作处理的话
// Output 会一直拿一份空混音替换总线,旁路出来的原声被吃掉(修前是 500 ms 后掉线、总线回直通)。用户裁定
// U3(b)-ii:注入轨**全部**停滞时总线回到原声,进出都走 80 ms 等功率交叉(ADR-010)。本格在样本级钉三件事:
//   ① 回原声:旁路坐实(写头冻结 ≥ 500 ms)之后,Output 的输出逐样本等于总线输入(直通稳态)—— 中途的乐句间隙
//      (总线静音 0.3 s)之后也一样(回原声闩到旁路结束,间隙不会把交叉拨回去、让下一句再淡入一遍);
//   ② 80 ms 交叉、不硬切:从「输出开始带原声」到「逐样本等于总线输入」约 3840 个样本,相邻样本的跳变不超过
//      正弦本身的斜率;
//   ③ 解除旁路后接回:总线输入回到静音(Input 一直在静音档 —— 挂起期间它始终认为 Output 健康,U3(c)),
//      Output 的混音在 80 ms 内由弱到满(不是当块满幅),随后稳态。
// 宿主侧总线在这里手工接:Output 的输入 = Input 本块的输出(Rig::runBlocks 给 Output 喂空缓冲,测不出直通)。
// 旁路走 JUCE 默认的 processBlockBypassed(Input 没覆写它 ⇒ 原样直通、不写环)。多轨时只旁路一条不触发回原声,
// 由 sched 的「E2 bypass lane 1 of 3」钉。
// 两个时间域分开判([B 线 M12b-fix]):
//   · 「旁路之后多久才回原声」由 [M] 决定 —— 写头冻结 ≥ kSuspendStallMs(500 ms)是**墙钟**量(steadyNowMs,
//     [M] 25Hz 拍上判),所以它的上下界按墙钟量:逐块记 Output 处理这一块时的 steadyNowMs(与 [M] 同一个时钟),
//     取旁路那一块与交叉开始那一块之差。每块泵 10 ms 消息:Windows 上近似实时(一块 10.7 ms 样本),样本差与
//     墙钟差几乎相同;mac CI 上 runDispatchLoopUntil 被拉长,旁路段一块平均 40–44 ms 墙钟(样本时长的 4 倍上下,
//     run 38198202147 / 38194842347),墙钟先到 500 ms 时样本才走了约 0.14–0.2 s —— 按样本量的下界在那里失真
//     (run 38191293784 红过:+0.2027 s 样本)。
//   · 交叉长度(3840 样本)、原声稳态、解除旁路后同块接回、淡入形状都在 [A] 上逐样本发生,照旧按样本判。
// ---------------------------------------------------------------------------
TEST_CASE("HOST A-8 U3(b)-ii: bypassing the only Input brings the bus back to raw through an 80 ms crossfade, "
          "un-bypassing rejoins the mix",
          "[host][a8][e2]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.waitUntilAudioFlowing());

    std::vector<float> busL; // 逐样本:Output 的输入(L)
    std::vector<float> outL; // 逐样本:Output 的输出(L)
    std::vector<scvb::u64> outWallMs; // 逐块:Output 处理这一块时的 steadyNowMs(第 k 块 = 样本 [k·kBlock, (k+1)·kBlock))
    const auto step = [&r, &busL, &outL, &outWallMs](bool bypassed, float amp = 0.25f) {
        Rig::fillSine(r.inBuf, amp, r.ph.timeSamples);
        if (bypassed)
        {
            r.in.processBlockBypassed(r.inBuf, r.midi);
        }
        else
        {
            r.in.processBlock(r.inBuf, r.midi);
        }
        for (int c = 0; c < 2; ++c)
        {
            r.outBuf.copyFrom(c, 0, r.inBuf, c, 0, kBlock); // 总线 = Input 本块的输出
        }
        const float* bus = r.outBuf.getReadPointer(0);
        busL.insert(busL.end(), bus, bus + kBlock);
        outWallMs.push_back(scvb::steadyNowMs());
        r.out.processBlock(r.outBuf, r.midi);
        const float* o = r.outBuf.getReadPointer(0);
        outL.insert(outL.end(), o, o + kBlock);
        r.ph.timeSamples += kBlock;
        Rig::pumpMessages(10);
    };
    const auto maxAbs = [](const std::vector<float>& v, std::size_t a, std::size_t b) {
        float m = 0.0f;
        for (std::size_t i = a; i < b && i < v.size(); ++i)
        {
            m = std::max(m, std::abs(v[i]));
        }
        return m;
    };
    const auto maxStep = [](const std::vector<float>& v, std::size_t a, std::size_t b) {
        float m = 0.0f;
        for (std::size_t i = std::max<std::size_t>(a, 1); i < b && i < v.size(); ++i)
        {
            m = std::max(m, std::abs(v[i] - v[i - 1]));
        }
        return m;
    };
    const auto suspendedNow = [&r] { return r.out.connSnapshot().channels[kTestChannel - 1].suspended; };

    // ⓪ 稳态:Input 把总线交给 Output(自己静音),Output 出混音。
    for (int b = 0; b < 40; ++b)
    {
        step(false);
    }
    const std::size_t s0 = outL.size();
    REQUIRE(maxAbs(busL, s0 - 20 * kBlock, s0) == 0.0f);
    const float mixPeak = maxAbs(outL, s0 - 20 * kBlock, s0);
    REQUIRE(mixPeak > 0.05f);

    // ① 旁路 3 s。旁路一开始 Output 就读不到这一轨(写头不动)⇒ 输出是空混音(0);坐实停滞后交叉回原声。
    //    旁路中途插一段 0.3 s 的静音(乐句间隙):回原声是闩住的,间隙之后下一句的原声照样逐样本直通,
    //    不会因为间隙里总线静音而把交叉拨回混音、下一句再淡入一遍。
    const std::size_t sb = outL.size();
    for (int b = 0; b < 280; ++b)
    {
        step(true, (b >= 140 && b < 170) ? 0.0f : 0.25f);
    }
    const std::size_t su = outL.size();
    std::size_t xStart = su; // 输出第一次带上原声
    for (std::size_t i = sb; i < su; ++i)
    {
        if (outL[i] != 0.0f)
        {
            xStart = i;
            break;
        }
    }
    std::size_t xEnd = su; // 此后到旁路结束,输出逐样本 == 总线输入
    while (xEnd > sb && outL[xEnd - 1] == busL[xEnd - 1])
    {
        --xEnd;
    }
    INFO("bypass at " << sb << ", crossfade " << xStart << " .. " << xEnd << ", end " << su);
    REQUIRE(xStart < su); // ← 删掉「全部停滞回原声」时,旁路期间输出一直是空混音
    // 多久之后才回原声:按墙钟判(见头注)。旁路那一块与交叉开始那一块各自送进 Output 时的 steadyNowMs 之差;
    // 样本差只记录、不判。
    const std::size_t blockLen = static_cast<std::size_t>(kBlock);
    const scvb::u64 wallToRawMs = outWallMs[xStart / blockLen] - outWallMs[sb / blockLen];
    const double samplesToRawS = static_cast<double>(xStart - sb) / kSr;
    INFO("raw crossfade starts " << wallToRawMs << " ms wall / " << samplesToRawS << " s of samples after bypass");
    CHECK(wallToRawMs >= 300u); // 要等 [M] 坐实停滞,不是当块就切
    CHECK(wallToRawMs <= 1500u);
    REQUIRE(xEnd >= xStart);
    CHECK(xEnd - xStart >= 3840 - 64); // 80 ms @48k
    CHECK(xEnd - xStart <= 3840 + 64);
    CHECK(su - xEnd >= static_cast<std::size_t>(1.5 * kSr)); // 原声稳态持续到旁路结束(含间隙与间隙后的下一句)
    CHECK(maxStep(outL, xStart, xEnd + 1) <= 0.02f); // 不硬切:正弦 0.25 × 2π·440/48000 ≈ 0.0144
    CHECK(suspendedNow()); // 「挂起」照常上桥
    CHECK(r.in.bridgeTickSnapshot().conn.maskBit); // U3(c):挂起不掉线,Input 侧仍是已连接
    CHECK(r.out.misalignCount(kTestChannel) == 0);

    // ② 解除旁路 1 s:Input 仍在静音档 ⇒ 总线输入立刻是静音;Output 读到数据 ⇒ 交叉回混音。
    for (int b = 0; b < 100; ++b)
    {
        step(false);
    }
    const std::size_t se = outL.size();
    CHECK(maxAbs(busL, su, se) == 0.0f);
    std::size_t yStart = se; // 混音第一次出现
    for (std::size_t i = su; i < se; ++i)
    {
        if (outL[i] != 0.0f)
        {
            yStart = i;
            break;
        }
    }
    INFO("un-bypass at " << su << ", mix back at " << yStart << ", mix peak " << mixPeak);
    REQUIRE(yStart < se);
    // 写方一恢复,同一块就读到、交叉当块开始(第一个样本 sin 0 = 0,所以实测是 +1)—— 不等 [M] 下一拍撤停滞位
    // (那要晚至少一块 = 512 样本;删除式 D8 去掉「本段读到数据即不算停滞」时红在这里)。
    CHECK(yStart - su <= static_cast<std::size_t>(kBlock / 2));
    CHECK(maxAbs(outL, yStart, yStart + kBlock) < 0.6f * mixPeak); // 淡入,不是当块满幅
    const std::size_t settled = yStart + 3840 + kBlock;
    CHECK(maxAbs(outL, settled, se) >= 0.9f * mixPeak); // 80 ms 之后回到稳态混音
    CHECK(maxAbs(outL, settled, se) <= 1.1f * mixPeak);
    CHECK(maxStep(outL, yStart, settled) <= mixPeak * 0.0576f * 1.2f + 1.0e-3f); // 不硬切
    bool cleared = false;
    for (int b = 0; b < 40 && !cleared; ++b)
    {
        step(false);
        cleared = !suspendedNow();
    }
    CHECK(cleared);
    CHECK(r.out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f);
    // 旁路段里一块的平均墙钟(一块的样本时长 = 10.67 ms):两个时间域差多少,一眼看得出。
    const double bypassMsPerBlock = static_cast<double>(outWallMs[su / blockLen - 1] - outWallMs[sb / blockLen]) /
                                    static_cast<double>((su - sb) / blockLen - 1);
    WARN("A-8 U3(b)-ii: raw crossfade starts +"
         << wallToRawMs << " ms wall / +" << samplesToRawS << " s of samples after bypass (bypass blocks ran at "
         << bypassMsPerBlock << " ms wall each), lasts " << (xEnd - xStart) << " samples; mix back +" << (yStart - su)
         << " samples after un-bypass");
}

// ---------------------------------------------------------------------------
// [A-8] U3(b)-ii 的边界(只表征;PR #387 第 1 轮评审):「总线听得见」只是「旁路」的近似。人声总线上除了装 Input 的轨
// 还接着别的声源(没装 Input 的和声轨 / FX return / send)时,装 Input 的轨被宿主挂起(这里:宿主不调用它,该轨送进
// 总线的是静音),注入轨全部停滞,而总线因为那路声源「听得见」⇒ Output 照样回原声(那路声源在间奏里出声);写方恢复时
// 要走 80 ms 交叉回混音,句首被淡入吃掉一截 —— E2-a 的淡入在这种工程里仍在,与修前相同(修前 500 ms 掉线后同样回直通)。
// 总线上全是装 Input 的轨时句首第一帧在场,见 sched 的 LS-12 单轨格。本格钉的是这个形状本身:以后改判据(比如改成
// 按「旁路」本身判)时这里会变,CHANGELOG「修复」里那句例外与变更文档的「边界」要一起改。
// ---------------------------------------------------------------------------
TEST_CASE("HOST A-8 U3(b)-ii boundary: with a non-SCVB source on the bus, suspending every Input falls back to raw "
          "and the next phrase fades in over 80 ms",
          "[host][a8][e2]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.waitUntilAudioFlowing());

    static constexpr float kOtherAmp = 0.02f; // 没装 Input 的那路声源(220 Hz,约 -34 dBFS)
    std::vector<float> busL;
    std::vector<float> outL;
    const auto step = [&r, &busL, &outL](bool inputCalled) {
        Rig::fillSine(r.inBuf, 0.25f, r.ph.timeSamples);
        if (inputCalled)
        {
            r.in.processBlock(r.inBuf, r.midi);
        }
        for (int c = 0; c < 2; ++c)
        {
            const float* vocal = r.inBuf.getReadPointer(c);
            float* bus = r.outBuf.getWritePointer(c);
            for (int i = 0; i < kBlock; ++i)
            {
                const double t = static_cast<double>(r.ph.timeSamples + i) / kSr;
                const float other =
                    kOtherAmp * static_cast<float>(std::sin(2.0 * juce::MathConstants<double>::pi * 220.0 * t));
                bus[i] = (inputCalled ? vocal[i] : 0.0f) + other; // 被挂起的轨送进总线的是静音
            }
        }
        const float* bus = r.outBuf.getReadPointer(0);
        busL.insert(busL.end(), bus, bus + kBlock);
        r.out.processBlock(r.outBuf, r.midi);
        const float* o = r.outBuf.getReadPointer(0);
        outL.insert(outL.end(), o, o + kBlock);
        r.ph.timeSamples += kBlock;
        Rig::pumpMessages(10);
    };
    const auto maxAbs = [](const std::vector<float>& v, std::size_t a, std::size_t b) {
        float m = 0.0f;
        for (std::size_t i = a; i < b && i < v.size(); ++i)
        {
            m = std::max(m, std::abs(v[i]));
        }
        return m;
    };
    const auto sameAsBus = [&busL, &outL](std::size_t a, std::size_t b) {
        for (std::size_t i = a; i < b; ++i)
        {
            if (outL[i] != busL[i])
            {
                return false;
            }
        }
        return true;
    };

    // ⓪ 稳态:Output 用混音替换总线(那路声源被替换掉)。
    for (int b = 0; b < 40; ++b)
    {
        step(true);
    }
    const std::size_t s0 = outL.size();
    const float mixPeak = maxAbs(outL, s0 - 20 * kBlock, s0);
    REQUIRE(mixPeak > 0.05f);
    REQUIRE_FALSE(sameAsBus(s0 - 20 * kBlock, s0)); // 前提:此刻是混音,不是直通

    // ① 宿主挂起这条 Input 1.1 s(Cubase「无信号时挂起」一类):坐实停滞后总线回原声,那路声源出声。
    for (int b = 0; b < 100; ++b)
    {
        step(false);
    }
    const std::size_t sr = outL.size();
    CHECK(sameAsBus(sr - 20 * kBlock, sr));
    CHECK(maxAbs(outL, sr - 20 * kBlock, sr) <= kOtherAmp + 1.0e-4f);

    // ② 恢复:写方同块读到,但总线要从原声交叉回混音 ⇒ 句首淡入(第一块远不到满幅),80 ms 之后回到稳态混音。
    for (int b = 0; b < 40; ++b)
    {
        step(true);
    }
    const std::size_t se = outL.size();
    const float headPeak = maxAbs(outL, sr, sr + kBlock);
    const float settledPeak = maxAbs(outL, sr + 3840 + kBlock, se);
    CHECK(headPeak < 0.6f * mixPeak);
    CHECK(settledPeak >= 0.9f * mixPeak);
    CHECK(settledPeak <= 1.1f * mixPeak);
    WARN("A-8 U3(b)-ii boundary: during the suspension the output follows the bus (other source "
         << maxAbs(outL, sr - 20 * kBlock, sr) << "); after resume the first block peaks at " << headPeak / mixPeak
         << " of the steady mix");
}

// ---------------------------------------------------------------------------
// v5 实测 P1-7:静音段里宿主挂起 Input(write_head 停滞)不得报失准。
// Cubase/Nuendo 的「无信号时挂起 VST3 处理」会在 -inf 段停调 Input 的 processBlock;
// 写头一冻,covered 判据在 CH_SUSPENDED 的 500ms 判定窗里连续失败 —— 老实现把这段
// 全记成缺口,于是每个静音边界都闪一次「失准」,1s 恢复窗过后自愈。用户看到的正是
// 「偶发短暂失准后自愈」。真失准(写方套圈)不在此列,仍照计。
// ---------------------------------------------------------------------------
namespace
{
// [SL-495/SL-462] 造一份「工程里存的是 channel=ch」的 Input state 字节。
std::vector<std::uint8_t> sl462InputStateBlob(std::uint32_t ch)
{
    scvb::state::InputState saved;
    saved.channelId = ch;
    saved.groupId = static_cast<std::uint32_t>(kTestGroup);
    saved.uiScale = 100;
    saved.uiLanguage = "en";
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeInputState(saved, payload));
    scvb::state::StateChunks chunksOut;
    chunksOut.abi = scvb::state::kCurrentAbi;
    chunksOut.set(scvb::state::kFourccCfgs, payload);
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunksOut, blob));
    return blob;
}
} // namespace

TEST_CASE("HOST SL-495:冲突态的 Input 在占用方释放后自己接管,不用用户重选", "[host][input][sl495]")
{
    // 删除式:把 timerCallback 里的 retryConflictClaim(now) 删掉,「释放后接管」那两条必红。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.prepareToPlay(kSr, kBlock);
    REQUIRE(victim.setChannelId(5) == scvb::input::InputClaimState::kConflict);

    // 占用方还在:重试照跑但抢不到,停在冲突态,配置号不被改写。
    Rig::pumpMessages(1300);
    {
        const auto snap = victim.bridgeTickSnapshot();
        CHECK(snap.claimState == scvb::input::InputClaimState::kConflict);
        CHECK(snap.channelId == 0);
        CHECK(snap.configuredChannelId == 5);
    }

    // 占用方改号(等价用户删掉原轨 / 改了它的通道)。
    REQUIRE(occupant.setChannelId(0) == scvb::input::InputClaimState::kUnassigned);

    // 1Hz 节流:最多等 ~2.5s(一个重试周期 + 4Hz 分支的粒度 + 余量)。
    bool active = false;
    for (int i = 0; i < 25 && !active; ++i)
    {
        Rig::pumpMessages(100);
        active = victim.bridgeTickSnapshot().claimState == scvb::input::InputClaimState::kActive;
    }
    CHECK(active);
    CHECK(victim.bridgeTickSnapshot().channelId == 5);

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("HOST SL-495:未分配的 Input 不参与重试(没有要抢的号)", "[host][input][sl495]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;
    ScvbInputAudioProcessor p;
    p.setGroupId(kTestGroup);
    p.setPlayHead(&ph);
    p.prepareToPlay(kSr, kBlock);
    Rig::pumpMessages(1300);
    const auto snap = p.bridgeTickSnapshot();
    CHECK(snap.claimState == scvb::input::InputClaimState::kUnassigned);
    CHECK(snap.channelId == 0);
    p.releaseResources();
}

TEST_CASE("HOST SL-462:已绑定实例载入工程撞车、回滚成功 —— 记下一次性冲突信号(号 = 工程里的号)", "[host][input][sl462]")
{
    // 删除式:删掉 setStateInformation() 里的 noteLoadConflict(loadResult, ...),
    // loadConflictChannelId==5 那条必红(回滚成功后 claim 是 active,别处没有第二个出口)。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    victim.prepareToPlay(kSr, kBlock);
    REQUIRE(victim.setChannelId(3) == scvb::input::InputClaimState::kActive);
    CHECK(victim.bridgeTickSnapshot().loadConflictChannelId == 0); // 点击路径不记(RPC 返回值承载)

    const auto blob = sl462InputStateBlob(5);
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));

    const auto snap = victim.bridgeTickSnapshot();
    REQUIRE(snap.claimState == scvb::input::InputClaimState::kActive); // 回滚成功,仍在 3 上
    CHECK(snap.channelId == 3);
    CHECK(snap.loadConflictChannelId == 5);
    CHECK(snap.loadConflictGroupId == kTestGroup);
    // 发出前的「仍然成立」核验在此刻为真(5 被 occupant 新鲜占着,本实例在 3 上)。
    CHECK(scvb::input::bridge::loadConflictStillHolds(snap.loadConflictChannelId, snap.loadConflictGroupId,
                                                      snap.groupId, snap.channelId, snap.conn.occupiedMask));

    // 界面确认(ack)后清掉;别的 serial 的确认不清这一次。
    const auto serial = snap.loadConflictSerial;
    victim.bridgeAckLoadConflict(serial + 1);
    CHECK(victim.bridgeTickSnapshot().loadConflictChannelId == 5);
    victim.bridgeAckLoadConflict(serial);
    CHECK(victim.bridgeTickSnapshot().loadConflictChannelId == 0);

    // 再载入一次同样撞车 ⇒ 又记一次;用户随后主动选通道 ⇒ 作废。
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    REQUIRE(victim.bridgeTickSnapshot().loadConflictChannelId == 5);
    REQUIRE(victim.setChannelId(3) == scvb::input::InputClaimState::kActive);
    CHECK(victim.bridgeTickSnapshot().loadConflictChannelId == 0);

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("HOST SL-462:首次 prepareToPlay() 前已绑通道又载入工程,起播时撞车回滚 —— 同样记信号", "[host][input][sl462]")
{
    // SL-455 那个窗口:prepared_==false 时 setStateInformation() 不 re-claim,撞车发生在随后的
    // prepareToPlay() 里。删除式:删掉 prepareToPlay() 里的 noteLoadConflict(...),本格必红。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    REQUIRE(victim.setChannelId(3) == scvb::input::InputClaimState::kActive); // 起播前交互式绑定
    const auto blob = sl462InputStateBlob(5);
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size())); // 未 prepared:只改配置
    victim.prepareToPlay(kSr, kBlock); // 抢 5 撞车 → 回滚回 3

    const auto snap = victim.bridgeTickSnapshot();
    REQUIRE(snap.claimState == scvb::input::InputClaimState::kActive);
    CHECK(snap.channelId == 3);
    CHECK(snap.loadConflictChannelId == 5);

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("HOST SL-462:全新实例载入工程时硬冲突 —— 不走一次性信号,claim 停在 conflict", "[host][input][sl462]")
{
    // 这一支由首帧基线(initialClaimErrorBaseline)+ claim 边沿补发 channelConflict,
    // noteLoadConflict 只收「回滚成功」那一种;这里钉住它不越界(否则同一次冲突会弹两次)。
    juce::ScopedJuceInitialiser_GUI juceInit;
    FakePlayHead ph;

    ScvbInputAudioProcessor occupant;
    occupant.setGroupId(kTestGroup);
    occupant.setPlayHead(&ph);
    occupant.prepareToPlay(kSr, kBlock);
    REQUIRE(occupant.setChannelId(5) == scvb::input::InputClaimState::kActive);

    ScvbInputAudioProcessor victim;
    victim.setGroupId(kTestGroup);
    victim.setPlayHead(&ph);
    const auto blob = sl462InputStateBlob(5);
    victim.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    victim.prepareToPlay(kSr, kBlock);

    const auto snap = victim.bridgeTickSnapshot();
    CHECK(snap.claimState == scvb::input::InputClaimState::kConflict);
    CHECK(snap.configuredChannelId == 5);
    CHECK(snap.loadConflictChannelId == 0);
    CHECK(scvb::input::bridge::initialClaimErrorBaseline(
              scvb::input::bridge::claimValue(snap.claimState, snap.conn.maskBit, false))
              .isEmpty());

    occupant.releaseResources();
    victim.releaseResources();
}

TEST_CASE("HOST P1-7:宿主在静音段挂起 Input,短暂停流不报失准", "[host][t37][v5][misalign]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(40);
    REQUIRE(r.out.misalignCount(kTestChannel) == 0);

    // 只跑 Output:模拟宿主在静音段跳过 Input 的处理。停 12 块 ≈ 128ms,
    // 远短于 kSuspendStallMs(500ms)——这正是「判定窗内」那段。
    for (int b = 0; b < 12; ++b)
    {
        r.outBuf.clear();
        r.out.processBlock(r.outBuf, r.midi);
        r.ph.timeSamples += kBlock;
        if ((b % 4) == 3)
        {
            Rig::pumpMessages(8);
        }
    }
    Rig::pumpMessages(60);
    // ← 修复前:12 块里每一块 covered 都失败,gapCount 加满 12,失准当场亮起
    CHECK(r.out.misalignCount(kTestChannel) == 0);

    // 恢复供数后继续跑,依然干净(不是「先报了再自愈」,是根本没报过)。
    r.runBlocks(40);
    CHECK(r.out.misalignCount(kTestChannel) == 0);
}

// ---------------------------------------------------------------------------
// v4 实测 P1-5:轨「启用」开关必须真的影响音频。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P1-5:关掉的轨不进混音", "[host][t37][v4][enabled]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true);
    REQUIRE(r.waitUntilOutputReads(0.5f));
    r.runBlocks(60, 0.5f);

    // 启用时:总线有声。
    CHECK(r.out.meterSnapshot().busPeak[0] > 0.0f);

    // 关掉该轨 → 整轨不注入 → 总线电平回零(本组只有这一条 Input)。
    r.out.runtime().channels[kTestChannel - 1].enabled = false;
    ++r.out.runtime().configSeq;
    Rig::pumpMessages(200); // 等 timerCallback 把位图推下去
    r.runBlocks(60, 0.5f);
    const auto off = r.out.meterSnapshot();
    CHECK(off.trackPeak[kTestChannel - 1] == 0.0f); // ← 修复前照混不误
    CHECK(off.busPeak[0] == 0.0f);

    // 重新启用 → 恢复出声。
    r.out.runtime().channels[kTestChannel - 1].enabled = true;
    ++r.out.runtime().configSeq;
    Rig::pumpMessages(200);
    r.runBlocks(60, 0.5f);
    CHECK(r.out.meterSnapshot().busPeak[0] > 0.0f);
}

// ---------------------------------------------------------------------------
// v4 实测 P1-4:手动写回反复多轮都必须生效,且必须落到冻结维度真正读的参数面。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P1-4:手动写回落参数面 + 多轮交替不失效", "[host][t37][v4][manual]")
{
    Rig r;
    r.ph.playing = true;
    r.runBlocks(4);

    auto& apvts = r.out.getAPVTS();
    const int v = r.out.versionActive();
    auto* panP = apvts.getParameter(scvb::params::panId(v, kTestChannel));
    auto* volP = apvts.getParameter(scvb::params::volId(v, kTestChannel));
    REQUIRE(panP != nullptr);
    REQUIRE(volP != nullptr);

    int replaced = 0;
    int locked = 0;

    // 十轮交替写回:每轮两维都必须同时在**段表**与**参数面**上生效。
    for (int round = 1; round <= 10; ++round)
    {
        const float pan = static_cast<float>(round * 7 % 100) - 50.0f;
        const float vol = static_cast<float>(round % 12) - 6.0f;

        REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, vol, replaced, locked));
        REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, pan, replaced, locked));
        r.runBlocks(2);

        const auto crvs = r.out.crvsSnapshot();
        const auto& segs = crvs.versions[static_cast<std::size_t>(v - 1)].tracks[kTestChannel - 1].segments;
        REQUIRE(segs.size() == 1);
        CHECK(segs.front().pan == pan);
        CHECK(segs.front().volDb == vol); // 两维互不冲掉(D 族)

        // 参数面同步:冻结维度上引擎只读这里,不同步就等于「改了没反应」。
        CHECK(panP->convertFrom0to1(panP->getValue()) == Catch::Approx(pan).margin(0.01));
        CHECK(volP->convertFrom0to1(volP->getValue()) == Catch::Approx(vol).margin(0.01));
    }
}

// ---------------------------------------------------------------------------
// v4 实测 P0-1:点「分析」后必须真的跑完并出段表,不能永久停在「分析中」。
// 原因是 handleAnalyze 是 T29 占位:回 {ok:true} 却从不置 analysis_run.running,
// 而 web 要等 running 翻真才交回状态面驱动 —— 于是它的在途标志永远挂着。
// 本例走完整链:采集 → coverage 落账 → 触发分析 → 后台线程跑完 → 段表落 CRVS。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-1:采集 → 分析 → 出段表(全链,不卡死)", "[host][t37][v4][analyze]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采集一段**有声有静**的素材:让 VAD 能切出多个段,而不是一整条常响。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 6; ++burst)
    {
        r.runBlocks(60, 0.5f, 4, 4); // 有声
        r.runBlocks(40, 0.0f, 4, 4); // 静音
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 20.0).coveredS;
    REQUIRE(coveredS > 0.0); // 前置:确实采到了东西

    // 干跑:影响面应报出「有数据的轨」。
    const auto preview = r.out.previewAnalysis(0, 0.0, coveredS);
    CHECK(preview.tracks >= 1);

    // 触发分析:受理必须成功,且**立刻**进入 running(web 就等这一位)。
    const auto accepted = r.out.startAnalysis(0, 0.0, coveredS);
    REQUIRE(accepted.ok); // ← 修复前 ok 恒 true 但 running 恒 false
    CHECK(accepted.tracks >= 1);
    CHECK(r.out.runtime().analysisRunning);

    // 等后台线程跑完并回落到消息线程(callAsync 需要消息泵)。
    bool finished = false;
    for (int waited = 0; waited < 20000 && !finished; waited += 50)
    {
        Rig::pumpMessages(50);
        finished = !r.out.analysisRunning() && !r.out.runtime().analysisRunning;
    }
    REQUIRE(finished); // ← 修复前永远不会变 false:「分析中」卡死
    CHECK(r.out.runtime().analysisProgress == 1.0f);

    // 出结果:该轨段表非空,且段是分析产物(origin=auto),时间递增不重叠。
    const auto crvs = r.out.crvsSnapshot();
    const auto& segs =
        crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    REQUIRE_FALSE(segs.empty()); // ← 核心断言:真的出段表了
    for (std::size_t i = 0; i < segs.size(); ++i)
    {
        CHECK(segs[i].t1 > segs[i].t0);
        CHECK(scvb::state::segmentOrigin(segs[i].flags) == scvb::state::SegmentOrigin::Auto);
        CHECK(segs[i].pan >= -100.0f);
        CHECK(segs[i].pan <= 100.0f);
        CHECK(segs[i].volDb >= -24.0f);
        CHECK(segs[i].volDb <= 12.0f);
        if (i > 0)
        {
            CHECK(segs[i].t0 >= segs[i - 1].t1); // 有序且不重叠
        }
    }

    // [SL-193] 段表出来之后再干跑一次 —— §1.5 的三个数这时候必须都说得出话。
    //
    // 修复前 `previewAnalysis()` **从来没给 `intervals` 赋过值**,它一路留在成员初值 0,
    // 桥面把这个 0 原样回给 web;而 web 的「重分析选区」判据当时正是 `intervals > 0`,
    // 于是真机上这颗钮**恒灰**、影响预览行恒报「将影响 0 区段」(用户 v5.4 实测原话:
    // 「为什么重分析选区一直是灰色的?」)。mock 的 affectedOf() 一直算得好好的,
    // web-preview 里永远复现不出来 —— 只有真跑到这里才拦得住。
    //
    // **反向验证**:把 previewAnalysis 里的 `++a.intervals` 删掉,本条即红。
    const auto preview2 = r.out.previewAnalysis(0, 0.0, coveredS);
    CHECK(preview2.tracks >= 1);
    CHECK(preview2.intervals >= 1);
    // 范围过滤真的在生效:取一个**远在采集区之后**的空窗,三个数必须全 0
    // (修复前 manualKept 不按范围过滤,整轨的用户段会漏进来)。
    const auto preview3 = r.out.previewAnalysis(0, coveredS + 60.0, coveredS + 120.0);
    CHECK(preview3.tracks == 0);
    CHECK(preview3.intervals == 0);
    CHECK(preview3.manualKept == 0);
}

TEST_CASE("HOST SL-278/SL-279:全量分析前移基线,撤销/重做两向都跟着走", "[host][t37][analyze][sl278][sl279]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 6; ++burst)
    {
        r.runBlocks(60, 0.5f, 4, 4);
        r.runBlocks(40, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 20.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto waitDone = [&r] {
        bool finished = false;
        for (int waited = 0; waited < 20000 && !finished; waited += 50)
        {
            Rig::pumpMessages(50);
            finished = !r.out.analysisRunning() && !r.out.runtime().analysisRunning;
        }
        REQUIRE(finished);
    };

    // 前置:先跑一次全量分析,把基线钉在默认档上(否则下面分不清「本来就相等」与「前移了」)。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, false, /*fullScope=*/true).ok);
    waitDone();
    // 取局部变量:连调两次 = 两次 ScopedLock,正是本轮要根除的形态。这一行是新入口最显眼的
    // 示范用法,照抄的人会把「一次读全」又拆开(复审第 2 轮)。
    const auto cfgAfterFirst = r.out.analysisConfigWithApplied();
    REQUIRE(cfgAfterFirst.appliedLoudnessMode == cfgAfterFirst.loudnessMode);

    // ① 改档 ⇒ 基线不动(只有分析才前移它),于是 stale。
    REQUIRE(r.out.setAnalysisConfig("rms", juce::String(), true, false));
    CHECK(r.out.analysisConfigWithApplied().loudnessMode == "rms");
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "kw_integrated");

    // ② **局部**分析(fullScope=false)**不得**前移基线 —— 其余段仍按旧口径。
    //    这一条是 [SL-279] 「只在全量分析时 markApplied」的执行者:去掉那个条件就红在这里。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS / 2.0, false, /*fullScope=*/false).ok);
    waitDone();
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "kw_integrated");

    // ③ 全量分析 ⇒ 基线前移到 rms。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, false, /*fullScope=*/true).ok);
    waitDone();
    REQUIRE(r.out.analysisConfigWithApplied().appliedLoudnessMode == "rms");

    // ④ **撤销**:段表与基线在**同一条撤销步**里,一次 Ctrl+Z 两者一起回退。
    //    ⚠ [复审第 1 轮] 只断基线**钉不住「同一条」**:若 AppliedAnalysisAction 落进另一条
    //    事务(最现实的回归形态 —— 有人在 commitCrvsTransaction 尾部补一句 beginNewTransaction
    //    收口),④⑤ 两格照样绿,而真实体验是「按一次 Ctrl+Z 段表纹丝不动」。
    //    所以**同时断段表**:一次 undo 必须两样都动。
    const auto segsAfterAnalyze = r.out.crvsSnapshot();
    REQUIRE(r.out.undo());
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "kw_integrated");
    const auto segsAfterUndo = r.out.crvsSnapshot();
    bool tableMoved = false;
    for (std::size_t v = 0; v < segsAfterAnalyze.versions.size() && !tableMoved; ++v)
    {
        for (std::size_t t = 0; t < segsAfterAnalyze.versions[v].tracks.size() && !tableMoved; ++t)
        {
            tableMoved = !scvb::output::segmentsIdentical(segsAfterAnalyze.versions[v].tracks[t].segments,
                                                          segsAfterUndo.versions[v].tracks[t].segments);
        }
    }
    CHECK(tableMoved); // ← 同一条撤销步的证据:基线回退的**那一次** undo 也动了段表

    // ⑤ **重做**:再前移回去。只钉 undo 不钉 redo 的话,perform() 写反了也照绿。
    REQUIRE(r.out.redo());
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "rms");
}

// ---------------------------------------------------------------------------
// [SL-279 复审第 5 轮] `applied.*` 的**第二个**前移来源:§1.18/§1.19 的松手自动重分段。
//
// 为什么必须单独钉:它不经桥面 scope,上一版两侧**零判据** —— 把
// `tickResegmentDebounce` 那句 `fullScope` 拿掉,两套 C++ 用例全绿(上一格走的是
// `startAnalysis(..., fullScope=true)` 直调,一次都没碰 `armResegment`)。
// 而它是本卡新加的产品行为,没有机器守着就会漂回去。
//
// 后半格钉的是同一轮的裁定:范围档下这条路**也不**前移(重算只覆盖 global.range)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-279:松手重分段前移基线;范围档下不前移", "[host][t37][analyze][sl279]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 6; ++burst)
    {
        r.runBlocks(60, 0.5f, 4, 4);
        r.runBlocks(40, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 20.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto waitDone = [&r] {
        bool finished = false;
        for (int waited = 0; waited < 20000 && !finished; waited += 50)
        {
            Rig::pumpMessages(50);
            finished = !r.out.analysisRunning() && !r.out.runtime().analysisRunning;
        }
        REQUIRE(finished);
    };

    // 前置:跑一次全量分析把基线钉在默认档(否则分不清「本来就相等」与「前移了」)。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, false, /*fullScope=*/true).ok);
    waitDone();
    REQUIRE(r.out.analysisConfigWithApplied().appliedLoudnessMode == "kw_integrated");

    // ★ 走带停下来:PRINT 态是 §1.18 的抑制条件之一,不停的话重分段会被合法地抑制掉
    //   —— 那样这一格会「因为流水线没跑」而绿,测不到前移(SL-255 :6780 的同款前置)。
    r.ph.playing = false;
    Rig::pumpMessages(100);

    // ① follow 档(rangeMode=0)下松手重分段 ⇒ 整表按新档重算 ⇒ 基线前移。
    REQUIRE(r.out.runtime().rangeMode == 0);
    REQUIRE(r.out.setAnalysisConfig("rms", juce::String(), true, false));
    REQUIRE(r.out.analysisConfigWithApplied().appliedLoudnessMode == "kw_integrated"); // 改档不前移
    r.out.runtime().vadThresholdDb = 12.0f; // 与默认差得远,保证真的重分段
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(600); // 防抖 300ms(25Hz tick 分辨率 40ms ⇒ 实际 300~340ms)
    waitDone();
    // ← 删掉 tickResegmentDebounce 那句 fullScope(或恒传 false),只红这一格。
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "rms");
    // 且流水线**真的跑过**:reason 一路带到了 editor 那一层。缺了这条,上面那格在
    // 「重分段根本没起来、而基线恰好本来就等于 rms」时也能绿。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);

    // ② manual 档 + 有效范围:同一条路只重算 [0, coveredS/2),范围外仍是旧口径 ⇒ **不**前移。
    //    注记保留是真话,前移才是漏报(§1.21 产品决定)。
    REQUIRE(r.out.setAnalysisConfig("kw_integrated", juce::String(), true, false));
    r.out.runtime().rangeMode = 2; // manual
    r.out.runtime().rangeStartS = 0.0;
    r.out.runtime().rangeEndS = coveredS / 2.0;
    r.out.runtime().vadThresholdDb = 4.0f; // 再动一次,保证这一轮也真的重分段
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(600);
    waitDone();
    // ← 去掉 analyzeAllRange 里的 rangeMode 条件(恒置 wholeTimeline=true),只红这一格。
    CHECK(r.out.analysisConfigWithApplied().appliedLoudnessMode == "rms");
    CHECK(r.out.analysisConfigWithApplied().loudnessMode == "kw_integrated"); // 仍 stale,注记仍亮
    // 同样要证「这一轮真的跑了」—— 否则「没跑 ⇒ 没前移」会冒充「跑了 ⇒ 判据挡住了」。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
}

TEST_CASE("HOST P0-1:无采集数据时分析被拒,不会挂起", "[host][t37][v4][analyze]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(false);
    r.runBlocks(40);

    const auto accepted = r.out.startAnalysis(0, 0.0, 5.0);
    CHECK_FALSE(accepted.ok);
    // §1.6 拒绝态:range ∩ coverage = ∅ → {ok:false, affected:{0,0,0}},**不带 reason**
    // (§5.6 的 reason 是八值闭集,analyze 只登记了 "busy")。
    CHECK_FALSE(accepted.busy);
    CHECK(accepted.tracks == 0);
    CHECK_FALSE(r.out.runtime().analysisRunning); // 不置 running → UI 不会转圈
}

TEST_CASE("HOST P0-1:分析可取消,取消后不改段表", "[host][t37][v4][analyze]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(300, 0.5f, 4, 4);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 20.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto before = r.out.crvsSnapshot()
                            .versions[static_cast<std::size_t>(r.out.versionActive() - 1)]
                            .tracks[kTestChannel - 1]
                            .segments.size();

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    r.out.cancelAnalysis();
    CHECK_FALSE(r.out.analysisRunning());
    CHECK_FALSE(r.out.runtime().analysisRunning);

    Rig::pumpMessages(300);
    const auto after = r.out.crvsSnapshot()
                           .versions[static_cast<std::size_t>(r.out.versionActive() - 1)]
                           .tracks[kTestChannel - 1]
                           .segments.size();
    CHECK(after == before); // 取消 = 结果整份丢弃
}

// ---------------------------------------------------------------------------
// 复审 R6:局部分析不得删掉分析范围**之外**的既有 auto 段(ADR-008 / §4.4)。
// 触发路径不是边角:parseAnalyzeScope 在 daw_loop / manual 档会把 "all" 也收成
// [range.start_s, range.end_s) —— 「划了循环区 → 点分析」就会走到这里。
// ---------------------------------------------------------------------------
TEST_CASE("HOST R6:范围 A 分析 → 范围 B 分析 → A 的段仍在", "[host][t37][analyze][r6]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采一段足够长的素材(有声/静音交替,保证前后两段范围里都切得出段)。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 10; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 4.0);

    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto runAnalysis = [&r](double a, double b) {
        REQUIRE(r.out.startAnalysis(0, a, b).ok);
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };

    // ① 只分析后半段 [half, covered)。
    const double half = coveredS * 0.5;
    runAnalysis(half, coveredS);
    const auto afterB = segsOf();
    REQUIRE_FALSE(afterB.empty());
    // 阈值必须落在**同一个 hop 栅格**上:startAnalysis 会把 startS 截断到 hop 边界
    // (firstHop = startS/hopS 向下取整),范围真正的起点是 firstHop*hopSamples,
    // 可能略早于 half*kSr。直接拿原始值比会把边界那一段误判成「范围外」。
    const std::int64_t hopSamplesT = static_cast<std::int64_t>(0.01 * kSr);
    const std::int64_t halfSample = static_cast<std::int64_t>(half / 0.01) * hopSamplesT;
    int inB = 0;
    for (const auto& sg : afterB)
    {
        if (sg.t0 >= halfSample)
        {
            ++inB;
        }
    }
    REQUIRE(inB > 0); // 后半段确实产出了

    // ② 再只分析前半段 [0, half)。后半段那些 auto 段**必须**还在。
    runAnalysis(0.0, half);
    const auto afterA = segsOf();

    int stillInB = 0;
    int inA = 0;
    for (const auto& sg : afterA)
    {
        if (sg.t0 >= halfSample)
        {
            ++stillInB;
        }
        else
        {
            ++inA;
        }
    }
    CHECK(inA > 0); // 前半段有了新产出
    CHECK(stillInB == inB); // ← 修复前:整表替换,后半段的 auto 段被静默抹掉(这里会是 0)
}

// ---------------------------------------------------------------------------
// 复审 R5:分析在途时销毁 processor 不得崩溃(裸 callAsync 捕获 owner 指针 = use-after-free)。
//
// [SL-501] 两种销毁时机交替跑:
//   · 偶数轮:起跑后立刻销毁 —— worker 多半还在管线里,在取消检查点早退,到不了交接那一步;
//   · 奇数轮:不泵消息、等 worker 把进度写到 1.0 后再多睡 100ms,再销毁 —— 目标是让「消息队列里
//     已经有一条指向本对象的派发」这个状态出现,但这是**概率性覆盖,不是判据**:进度 1.0 是
//     worker 在管线内写的(runAnalysisPipeline 返回之前),此后它还要过取消检查、持 pendingMutex_
//     填交接槽,最后才调 triggerAsyncUpdate()(见 ScvbOutputAudioProcessor::AnalysisJob::run())。
//     下面两条前提 REQUIRE 在「进度已是 1.0、triggerAsyncUpdate() 尚未调用」的窗口里同样成立,
//     分不出派发入没入队;让本臂落进目标状态的只有其后那段 sleep(100) 的余量。余量不够时本臂
//     退化成与偶数轮同形的时机(不会红)。更贴的信号要一个只读探针,属产品代码改动,不在本卡。
// ⚠ 本用例能钉的只有「不崩」,而 Release 下 use-after-free 不一定崩。另一个钉不住的点要写明:
// 把析构里撤销挂起派发的那一句删掉,本用例(两臂)都**不会红** —— JUCE 的 AsyncUpdater 基类
// 析构自己也会把挂起的那条消息作废(juce_AsyncUpdater.cpp ~AsyncUpdater),而本用例在消息线程
// 上销毁,两者之间没有别的线程能插进来派发。这条兜底本身由下一格探针钉住。那一句防的是
// 「析构跑在非消息线程、消息线程同时在派发」的时机,本用例没有造这种时机。
// 内存安全那一半要靠 Debug 运行时 / 地址消毒的 CI 通道,不在本用例。
// ---------------------------------------------------------------------------
TEST_CASE("HOST R5:分析在途销毁 processor 不崩溃", "[host][t37][analyze][r5]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    for (int round = 0; round < 4; ++round)
    {
        auto rig = std::make_unique<Rig>();
        rig->ph.playing = true;
        REQUIRE(rig->waitUntilInjected());

        rig->out.setCaptureEnabled(true);
        Rig::pumpMessages(300);
        for (int burst = 0; burst < 8; ++burst)
        {
            rig->runBlocks(50, 0.5f, 4, 4);
            rig->runBlocks(30, 0.0f, 4, 4);
        }
        Rig::pumpMessages(300);

        const double coveredS = rig->out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
        REQUIRE(coveredS > 0.0);
        REQUIRE(rig->out.startAnalysis(0, 0.0, coveredS).ok);

        if (round % 2 == 1)
        {
            // 不泵消息地等 worker 跑完管线(进度 1.0 在管线返回前写,早于交接),再给交接留余量。
            // 期间消息线程不转 ⇒ 结果只能停在交接槽里,analysisRunning() 仍为真。
            for (int waited = 0; waited < 10000 && rig->out.runtime().analysisProgress.load() < 1.0f; waited += 10)
            {
                juce::Thread::sleep(10);
            }
            juce::Thread::sleep(100);
            REQUIRE(rig->out.runtime().analysisProgress.load() == 1.0f); // 前提:worker 已跑完管线(不证明已交接)
            REQUIRE(rig->out.analysisRunning()); // 前提:消息线程还没收走这份结果
        }

        // **不等消息线程收结果**,直接销毁(= 用户在分析跑着时把插件从轨上删掉)。
        // 析构里各步的顺序与理由见 ScvbOutputAudioProcessor 析构函数头注。
        rig.reset();

        // 再泵一轮消息:修复前这里会把 finishAnalysis 打在已析构对象上。
        Rig::pumpMessages(300);
    }
    SUCCEED("分析在途销毁 + 消息泵未崩溃");
}

// ---------------------------------------------------------------------------
// [SL-501] 上一格「删掉析构里撤销挂起派发那一句也不红」的原因,落成可执行的前提:
// 在消息线程上销毁一个挂着派发的 AsyncUpdater,**不**手动撤销,之后泵消息也不会派发。
// 对照臂先证明探针本身能计数(触发 + 泵 ⇒ 恰好一次),否则「零次」恒真。
// 若哪天升级 JUCE 后这条红了,上一格那一句就从「双保险」变成唯一防线,要回去补真覆盖。
// ---------------------------------------------------------------------------
namespace
{
struct AsyncProbe final : juce::AsyncUpdater
{
    explicit AsyncProbe(int& hits) : hits_(hits) {}
    void handleAsyncUpdate() override { ++hits_; }
    int& hits_;
};
} // namespace

TEST_CASE("HOST R5 前提:消息线程上销毁的 AsyncUpdater 不再派发挂起的那条", "[host][r5][sl501]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    int controlHits = 0;
    {
        AsyncProbe probe(controlHits);
        probe.triggerAsyncUpdate();
        Rig::pumpMessages(200);
    }
    CHECK(controlHits == 1); // 对照:探针能计数

    int hits = 0;
    {
        AsyncProbe probe(hits);
        probe.triggerAsyncUpdate(); // 挂着,不泵、不 cancelPendingUpdate() 就销毁
    }
    Rig::pumpMessages(200);
    CHECK(hits == 0);
}

// ---------------------------------------------------------------------------
// 复审【重要】1:opts.clearManual 必须真的生效(此前 a[1] 从没被读过)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST clearManual:true 时连用户段一并重算", "[host][t37][analyze]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 0.0);

    // 先手动写回:段表变成单段 user_edited 常值。
    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 40.0f, replaced, locked));

    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto waitDone = [&r]() {
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };

    const auto hasUserSeg = [&segsOf]() {
        for (const auto& sg : segsOf())
        {
            if (scvb::state::segmentOrigin(sg.flags) != scvb::state::SegmentOrigin::Auto)
            {
                return true;
            }
        }
        return false;
    };
    REQUIRE(hasUserSeg());

    // ① 普通分析:ADR-008 —— 用户段必须保留。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/false).ok);
    waitDone();
    CHECK(hasUserSeg());

    // ② clearManual=true:用户读了二次确认、点了确认 —— 手动段该被真的清掉。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/true).ok);
    waitDone();
    CHECK_FALSE(hasUserSeg()); // ← 修复前 opts 整个被丢弃,这里仍为 true
}

// ---------------------------------------------------------------------------
// #148 复审【重要】③:clearManual × locked 三方一致。
//
// 契约 §1.6「`locked=true` 段不受影响,**须先逐段解锁**」/ §5.4「`locked` 段免疫」,
// mock 的 `isProtectedSegment` 也是「先看 locked、再看 clearManual」—— 只有 native 把这两
// 个判据折进同一个 `!clearManual &&` 短路里(#87 接 opts 时漏的),于是「重新识别(含手动段)」
// 把用户显式上的锁一并抹掉。三方里错的是 native,契约与 mock 一字未动。
//
// 反向验证:把 finishAnalysis 的 `isLocked ||` 去掉(退回旧式)后本用例的 ② 必红。
// ---------------------------------------------------------------------------
TEST_CASE("HOST clearManual 不得清掉 locked 段(契约 §1.6/§5.4)", "[host][t37][analyze][SL230]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto waitDone = [&r]() {
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };
    const auto lockedCount = [&segsOf]() {
        int n = 0;
        for (const auto& sg : segsOf())
        {
            if (scvb::state::segmentLocked(sg.flags))
            {
                ++n;
            }
        }
        return n;
    };

    // 手动写回 → 每段 user_edited 且 **locked=false**(makeManualDimSegments 的口径;[J131] 起
    // 分析过的轨不再压成单段,段数 = 分析产出的段数)。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 40.0f, replaced, replacedLocked));
    REQUIRE_FALSE(segsOf().empty());
    REQUIRE(lockedCount() == 0);

    // 用户显式挂锁(§5.4 set_locked:只改 locked,不动 origin)。
    scvb::state::SegmentEditArgs lock;
    lock.op = scvb::state::SegmentEditOp::SetLocked;
    lock.segIdx = 0;
    lock.locked = true;
    // ⚠ editSegment 的 track 是 **0 基**(桥面 OutputEditor.cpp 也是 `ch - 1` 再进来),
    // 与同一个类上 1 基的 setTrackManual(ch) 不同口径 —— 传错不会报错,只会静默改到隔壁轨。
    REQUIRE(r.out.editSegment(kTestChannel - 1, lock) == scvb::state::SegmentEditResult::Ok);
    REQUIRE(lockedCount() == 1);

    // ① 普通分析:锁定段当然保留(存量口径,顺带把「锁真的挂上了」再钉一遍)。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/false).ok);
    waitDone();
    CHECK(lockedCount() == 1);

    // ② clearManual=true:origin 那层保护放开,**锁这层不放** —— 段必须还在。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/true).ok);
    waitDone();
    CHECK(lockedCount() == 1); // ← 修复前锁定段被一并抹掉,这里为 0
}

// ===========================================================================
// v5 实测 —— 多轨分析(P0-1)/ 重新识别清手动(P0-3)/ 波形瓦片(P0-4)/ 换组发布(P0-5)
// ===========================================================================

namespace
{

// 多轨机台:一台 Output + n 个 **mono** Input(各占一条 channel)。
//
// 为什么取 mono:立这台机器时按 [J60] 的默认口径(「mono 参与自动 pan / stereo 不参与」),
// 而 Rig 的 Input 走默认 stereo 布局 —— 不改成 mono 这些轨就不参与,验不了「分析真的把轨
// 分到不同声像上」。[J83] 之后**三种检测态一律参与**,本 rig 已不再依赖这一点;保留 mono
// 是因为它就是真机上一条人声/贝斯轨的样子,顺带让 source_channels 有个确定值。
struct MonoMultiRig
{
    // [SL-324] 原为 **9 —— 一个不存在的组**。契约把组号钉死在 G=1..8
    // (`kMaxGroups = 8`,`docs/IPC_CONTRACT.md`「§1 registry:G=1..8」与冻结那节),
    // 而 `Input/OutputSession::setGroupId` 对越界值**不报错、静默回落到默认组 1**:
    //     groupId_ = (g >= 1 && g <= kMaxGroups) ? g : kOutputDefaultGroup;  // 默认 = 1
    // 所以这 24 个用例一直跑在 **g1** 上 —— 而 g1 当时是 ipc 套件砸得最狠的组
    // (`--group=1` 三十余处 + `resetRegistry(backend, 1)` 六处,后者**重置 registry**;#490 起 ipc 套件不再碰 g1),
    // 也是 `scvb_tests` 的 lifecycle 用例和**真 DAW 实例**的默认组。代码、注释、日志
    // 三处都会告诉你它在 g9,只有读回 `groupId()` 才看得见真相 —— 见下面的读回断言。
    //
    // 改用 **g3**:host 套件自己不用 g3(它用 4/5/6/7/8),所以**同一进程内无同组用例**;
    // 跨进程的重叠(ipc 也用 g3)由本卡的共用互斥 `Local\SCVB-tests-proc` 兜住。
    // 拆卸依据:本 rig 的析构对 Output 与每个 Input 都调 `releaseResources()`,
    // 段随最后一个句柄关闭而销毁,所以同一进程内下一个用例拿到的是干净的 g3。
    static constexpr int kGroup = 3;
    static constexpr int kCount = 3;

    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbOutputAudioProcessor out;
    std::vector<std::unique_ptr<ScvbInputAudioProcessor>> ins;
    FakePlayHead ph;
    juce::AudioBuffer<float> outBuf{2, kBlock};
    juce::AudioBuffer<float> inBuf{1, kBlock};
    juce::MidiBuffer midi;

    // inputChannels = 2:三个 Input 都走立体声布局,Output 经音频环段头检测成 stereo 轨。
    explicit MonoMultiRig(int inputChannels = 1)
    {
        inBuf.setSize(inputChannels, kBlock);
        out.setGroupId(kGroup);
        // [SL-324] **读回断言**:越界会静默回落到默认组,写了什么不等于用了什么。
        REQUIRE(out.groupId() == kGroup);
        out.setPlayHead(&ph);
        out.prepareToPlay(kSr, kBlock);
        for (int i = 0; i < kCount; ++i)
        {
            auto p = std::make_unique<ScvbInputAudioProcessor>();
            juce::AudioProcessor::BusesLayout mono;
            const auto set = inputChannels == 2 ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono();
            mono.inputBuses.add(set);
            mono.outputBuses.add(set);
            p->setBusesLayout(mono);
            p->setGroupId(kGroup);
            p->setChannelId(i + 1);
            p->setPlayHead(&ph);
            p->prepareToPlay(kSr, kBlock);
            ins.push_back(std::move(p));
        }
        // [SL-324] Input 侧也读回一次。**为什么不像 Output 那样紧跟 setGroupId 断言**:
        // `ScvbInputAudioProcessor` 没有无副作用的组号访问器,唯一能读到的是
        // `bridgeTickSnapshot()`,而它会**懒打开 ctrl 段** —— 在构造中途调它会改变
        // 本 rig 所测的东西。所以放在三个 Input 都 `prepareToPlay` 之后统一读一次;
        // 越界回落若发生,这里同样会红。
        for (auto& p : ins)
        {
            REQUIRE(p->bridgeTickSnapshot().groupId == kGroup);
        }
    }

    ~MonoMultiRig()
    {
        out.releaseResources();
        for (auto& p : ins)
        {
            p->releaseResources();
        }
    }

    static void pump(int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil(ms); }

    // -----------------------------------------------------------------------
    // [SL-273] 每轨**不同波形**(峰值因数各异)的素材。
    //
    // **为什么非要它** —— 这是本卡改的核心缺陷。本机台原本三轨都是
    // `fillSine(amp_i · s(t))`:同一条正弦、同一相位,只缩幅度。于是三轨互为**标量倍**,
    // x_i(t) = c_i · s(t),而三档 z 全都正比于 c_i²:
    //     z_kw   = mean(kw_i)        = c_i² · mean(kw_s)          (K 加权是线性滤波,能量二次)
    //     z_rms  = (mean √kw_i)²     = c_i² · (mean √kw_s)²
    //     z_peak = max(peak_i)²      = c_i² · max(peak_s)²         (峰值是未加权样本峰)
    // 换档相当于给每轨的 z 乘一个系数 r_i = z_mode/z_kw,而上面三行说明
    // **r_i 与 i 无关**(那三个比值把 c_i² 整个约掉了)—— 换档是纯粹的**共模缩放**。
    // 平衡解对「所有 z 同乘一个常数」严格不变(`zHat = z/zSum` 约掉,增益求解同理),
    // 所以理论上换档后产出应当**逐位相同**;实测残留的 maxDiff ≈ 0.0011 是每轨
    // K 加权 IIR 在 float 下各自舍入的产物,**不是信号**。
    // 旧用例把这 0.0011 当成「换档真的传到了」的证据,阈值只好一路调到 1e-6 ——
    // 那是在拿浮点噪声当判据:实现真的断链时它同样可能非零,方向上并不安全。
    //
    // 旧注释里那句「均值 ∝ amp²、峰值 ∝ amp,两种基准给出的相对能量排序不同」是**错的**:
    // `peak_dbfs` 档返回的是 `max(peak)²`,与均值一样 ∝ amp²(见 `BalanceBasis.h` 该分支)。
    // 幅度差**永远**产生不了档间分歧,不管幅度差多大。
    //
    // **改法**:让三轨不再互为标量倍 —— 同样的响歇包络、同样的基频,但**峰值因数**
    // (peak / rms)差一个数量级。峰值因数正是 `max(peak)²` 与 `mean(kw)` 之间的那个比,
    // 它一变,r_i 就真的离散了,换档才有**设计出来的**信号可断言。
    //   · ch1 正弦     —— crest = √2 ≈ 1.41
    //   · ch2 窄脉冲串 —— 64 样本周期里只响 4 个,crest ≈ 5.7(齿音/爆破音的替身)
    //   · ch3 方波     —— crest = 1(压过头的垫底轨的替身)
    // 三路都是 `amp × (值域含在 [-1, 1] 的波形)`,故 **没有任何一路会削顶**
    // (amp 最大 0.5)。方波的样本峰恰好是 amp;正弦在足够多样本上取到 amp;
    // 窄脉冲串取到的是那 4 个开窗样本里的最大值,略低于 amp —— 三者的**样本峰**
    // 都在同一量级,而 `mean(kw)` 被 crest 拉开一个数量级,
    // r_peak = max(peak)²/mean(kw) 的离散度就是这么来的。
    // (所以本机台的离散度是**设计出来的**,不像旧版那样来自舍入残差;
    //  具体数值由用例自己断言,不在这里写死。)
    //
    // ⚠ 只有显式 `variedCrest = true` 的用例吃这份素材。默认档保持原样,是为了让
    // 本文件另外二十余条用例的产出**逐位不变** —— 它们断的是别的面,不该被本卡搅动。
    static void fillVaried(juce::AudioBuffer<float>& buf, float amp, std::int64_t t0, int trackIdx)
    {
        for (int c = 0; c < buf.getNumChannels(); ++c)
        {
            float* d = buf.getWritePointer(c);
            for (int i = 0; i < buf.getNumSamples(); ++i)
            {
                const std::int64_t n = t0 + i;
                const double t = static_cast<double>(n) / kSr;
                const double s = std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * t);
                double v = 0.0;
                if (trackIdx == 1)
                {
                    // 窄脉冲串:64 样本一个周期,只有头 4 个样本出声。
                    // 峰值 **≈** amp(不是恰好 amp:64 样本窗相对 440Hz 的 109.09 样本
                    // 周期在滑动,开窗那几个样本里 |sin| 的上确界实测 0.99999)——
                    // 与本函数头注「略低于 amp」同口径,别把这两句写成一句「就是 amp」。
                    // 均方则降到 ~1/16 ⇒ crest 拉高约 4 倍。
                    v = ((n % 64) < 4) ? s : 0.0;
                }
                else if (trackIdx == 2)
                {
                    // 方波:峰值 = amp、均方 = amp² ⇒ crest = 1(三轨里最低)。
                    v = (s >= 0.0) ? 1.0 : -1.0;
                }
                else
                {
                    v = s; // 正弦:crest = √2
                }
                d[i] = amp * static_cast<float>(v);
            }
        }
    }

    // [SL-273] 每轨波形是否**各不相同**。默认 false = 三轨同相位正弦、只缩幅度
    // (本文件二十余条用例的既有素材,保持逐位不变);置 true 见 `fillVaried` 头注。
    bool variedCrest = false;

    // 每轨给**不同幅度**的素材:平衡层要有可分的能量差,否则三轨完全对称,
    // 「全是 0」与「解本身就是 0」分不开。
    void runBlocks(int blocks, float amplitude, int pumpEveryN = 4, int pumpMs = 8)
    {
        for (int b = 0; b < blocks; ++b)
        {
            outBuf.clear();
            for (int i = 0; i < kCount; ++i)
            {
                const float amp = amplitude * (0.4f + 0.3f * static_cast<float>(i));
                if (variedCrest)
                {
                    fillVaried(inBuf, amp, ph.timeSamples, i);
                }
                else
                {
                    Rig::fillSine(inBuf, amp, ph.timeSamples);
                }
                ins[static_cast<std::size_t>(i)]->processBlock(inBuf, midi);
            }
            out.processBlock(outBuf, midi);
            if (ph.playing)
            {
                ph.timeSamples += kBlock;
            }
            if (pumpEveryN > 0 && (b % pumpEveryN) == pumpEveryN - 1)
            {
                pump(pumpMs);
            }
        }
    }

    bool waitUntilInjected(int maxMs = 4000)
    {
        for (int waited = 0; waited < maxMs; waited += 40)
        {
            runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
            const auto snap = out.connSnapshot();
            int live = 0;
            for (int i = 0; i < kCount; ++i)
            {
                const auto& c = snap.channels[static_cast<std::size_t>(i)];
                if (c.slotState == scvb::kSlotActive && c.heartbeatAgeMs <= 2000)
                {
                    ++live;
                }
            }
            if (live == kCount)
            {
                return true;
            }
        }
        return false;
    }

    // 采一段有声有静的素材,返回覆盖到的秒数。
    // ⚠ 返回的是覆盖**时长**,不是覆盖的**结束时刻** —— 别拿它当分析窗右端。
    //   本 rig 的采集是在 `waitUntilInjected()` 把播放头推出去之后才打开的,所以覆盖区
    //   **不从 0 起**;`[0, coveredS)` 与真实覆盖区只是部分相交,相交多少取决于机器负载。
    //   要分析窗请用 `coverageWindow()`(见下)。[SL-292]
    double capture()
    {
        out.setCaptureEnabled(true);
        pump(400);
        for (int burst = 0; burst < 6; ++burst)
        {
            runBlocks(60, 0.5f);
            runBlocks(40, 0.0f);
        }
        pump(400);
        return out.coverageOf(1, 0.0, 30.0).coveredS;
    }

    // [SL-292] 真实覆盖区间 → 分析窗 `[startS, endS)`。
    // `HOST SL263` 因 #171 复审【重要】已经这么取窗,那段口径抽成 helper 放这儿,
    // 免得每个新用例都要重新想一遍「coveredS 是时长不是时刻」——同族判例复发过一次
    // (SL-284 写这台 rig 的新用例时又拿 coveredS 当了右端),抽出来才不会再复发。
    struct Window
    {
        double startS = 0.0;
        double endS = 0.0;
    };
    // ⚠ 窗口取自 **`ch` 这一轨**的覆盖区,不是多轨并集;`MonoMultiRig` 有三轨,默认按 ch1 定窗。
    //   (三轨是同一次 `runBlocks` 一起喂的,覆盖区实质同步,所以按 ch1 定窗对本 rig 成立;
    //    哪天有用例让某一轨单独起停,就得显式传 `ch` 或改成并集,别默认它还成立。)
    // `probeEndS` 只是**探测窗**,与 `capture()` 里写死的 30.0 是两个口径:
    // `capture()` 返回的 `coveredS` 是被那个 30 s 查询窗**截断过**的时长,
    // 而这里默认探到 600 s,为的是别把覆盖区右端截掉。两个数不必相等,但别把它们读成同一个。
    Window coverageWindow(int ch = 1, double probeEndS = 600.0)
    {
        const auto cov = out.coverageOf(ch, 0.0, probeEndS);
        if (cov.ranges.empty())
        {
            // 出声再回 {0,0}:否则调用处只红出 `0.0 > 0.0`,读不出「压根没采到覆盖」——
            // 正是本卡要治的「红错原因」。
            // ⚠ **必须是 `UNSCOPED_INFO` 不能是 `INFO`**:`INFO` 展开成栈上的
            // `Catch::ScopedMessage`,析构即 `popScopedMessage`(见 catch_message.cpp),
            // `return` 一走消息就被弹掉,**到不了调用处**——上一版就是这么写的,实测红出来
            // 仍只有 `0.0 > 0.0`,等于没加。`UNSCOPED_INFO` 留到**下一条断言**为止,
            // 而调用处紧跟着的就是那条 `REQUIRE(win.endS > win.startS)`,窗口正好对上。
            UNSCOPED_INFO("coverageWindow: ch=" << ch << " 在 [0, " << probeEndS << ") 内没有任何覆盖区间");
            return {}; // 调用处用 `REQUIRE(w.endS > w.startS)` 接住:没采到东西就该红在那儿
        }
        const double hopS = ScvbOutputAudioProcessor::featHopSeconds();
        return {static_cast<double>(cov.ranges.front().begin) * hopS,
                static_cast<double>(cov.ranges.back().end) * hopS};
    }

    // [#152 复审【建议】1] 只采**纯静音**:覆盖区有,但一句人声都没有 —— 分析零产出。
    // 返回 {采集起点秒, 该起点之后的覆盖时长}。
    //
    // ⚠ 必须**先在采集关闭下跑够静音**再开采集,冲的是 **Input 的响度状态**,不是环深度:
    // ADR-007 / IPC_CONTRACT §3「仅采集开关 ON 且播放时写」—— 采集 OFF 期间特征环里**根本
    // 不会有帧**;但 `InputProcessor.cpp` 那一步的注释同时写明「K 加权与 hop 累加**在播放中恒跑**」,
    // 于是 `captureArmed_` 翻 true 的那一刻,**K 加权 IIR 与 hop 累加器里还存着 `waitUntilInjected`
    // 那段 0.25f 正弦的能量** —— 头几个 hop 带残余响度,VAD 真检出一小段。
    // 「零产出」这个前提于是随时序摇摆(实测:同一份 C++ 换个构建就翻面,4 连过与 4 连红各出现过)。
    // 240 块 ≈ 2.56 s 静音是给那条 IIR 衰减留的余量(所以这个数冲的是滤波器状态,调它要按衰减想)。
    struct SilentCapture
    {
        double fromS = 0.0; // 开采集那一刻的时间轴位置(绝对秒)
        double coveredS = 0.0; // 自 fromS 起的覆盖时长
    };
    SilentCapture captureSilence()
    {
        runBlocks(240, 0.0f); // 采集**关闭**下空跑:把 K 加权 IIR / hop 累加器里的残余能量衰掉
        pump(400);
        SilentCapture r{};
        r.fromS = static_cast<double>(ph.timeSamples) / kSr;
        out.setCaptureEnabled(true);
        pump(400);
        for (int burst = 0; burst < 6; ++burst)
        {
            runBlocks(100, 0.0f);
        }
        pump(400);
        // 只问**开采集之后**那一段的覆盖:排空段在采集关闭期跑过,不该算进来。
        r.coveredS = out.coverageOf(1, r.fromS, r.fromS + 30.0).coveredS;
        return r;
    }

    bool runAnalysisToCompletion(double endS, bool clearManual) { return runAnalysisIn(0.0, endS, clearManual); }

    // [SL-393] 带**写回掩码**的版本 —— 段级「恢复自动」与 Tab2 单轨「重新识别」走的就是
    // 这个形状(`tracksMask` 只置一位)。上面那个恒传 0(全轨),测不到本卡的面。
    bool runAnalysisMasked(std::uint16_t mask, double startS, double endS, bool clearManual)
    {
        const auto accepted = out.startAnalysis(mask, startS, endS, clearManual);
        if (!accepted.ok)
        {
            return false;
        }
        for (int waited = 0; waited < 20000; waited += 50)
        {
            pump(50);
            if (!out.analysisRunning() && !out.runtime().analysisRunning)
            {
                return true;
            }
        }
        return false;
    }

    // 显式起点版(#152 复审:captureSilence 的覆盖不再从 0 起,区间得跟着走 ——
    // 否则排空块数一调大,startAnalysis 会直接拒受,红在这里而错误指不到真原因)。
    bool runAnalysisIn(double startS, double endS, bool clearManual)
    {
        const auto accepted = out.startAnalysis(0, startS, endS, clearManual);
        if (!accepted.ok)
        {
            return false;
        }
        for (int waited = 0; waited < 20000; waited += 50)
        {
            pump(50);
            if (!out.analysisRunning() && !out.runtime().analysisRunning)
            {
                return true;
            }
        }
        return false;
    }

    // [SL-263] 全轨全段的展平快照 —— 换响度档前后对拍用。
    // 挂在本机台上而不是另造一台:本文件 ~25 条用例已经在用它,再造第二台多轨 rig
    // 就是「同一语义两个落点」(#171 复审【重要】;判例见 analysis/HopMath.h 头注)。
    //
    // [SL-273] 原本只有一个 `panVolOf()`,把 pan 与 volDb 交错压进同一条 vector。
    // 那样只答得出「有没有哪一位变了」,答不出「变的是 pan 还是 vol」—— 而这两件事的
    // 性质完全不同(pan 只在指派掉到 level 2 时才动,vol 才是换档的必然信号,
    // 逐字见 tests/core/test_analysis_pipeline.cpp 里 [SL252/SL-273] 那条的头注)。
    // 拆成两个取值器,断言各断各的。
    std::vector<double> flatOf(bool wantPan)
    {
        std::vector<double> v;
        const auto crvs = out.crvsSnapshot();
        const auto& ver = crvs.versions[static_cast<std::size_t>(out.versionActive() - 1)];
        for (int ch = 1; ch <= kCount; ++ch)
        {
            for (const auto& seg : ver.tracks[static_cast<std::size_t>(ch - 1)].segments)
            {
                v.push_back(static_cast<double>(wantPan ? seg.pan : seg.volDb));
            }
        }
        return v;
    }
    std::vector<double> pansOf() { return flatOf(true); }
    std::vector<double> volsOf() { return flatOf(false); }

    // [SL-284] 最近一次落地分析里最坏的平衡回退级(§6.4;1..4,0 = 没跑过平衡)。
    //
    // 存在的理由是**让断言钉住前提,而不是它的推论**:本文件多条「换档/换素材后 pan 该不该动」
    // 的断言,成立前提都是「首趟 `solveBalance` 收敛」——z 只有在 level 2 的 `balHint->zHat`
    // 里才进指派代价。前提断不了时,红出来的是结论层现象(「pan 变了」),
    // 得从结论倒推回原因;有了它就能先断前提、再断推论,红在哪一层一目了然。
    int fallbackLevel() { return out.lastMaxFallbackLevel(); }

    // 该轨段表里第一个段的 pan(无段回 NaN)。
    double firstPan(int ch)
    {
        const auto crvs = out.crvsSnapshot();
        const auto& segs = crvs.versions[static_cast<std::size_t>(out.versionActive() - 1)]
                               .tracks[static_cast<std::size_t>(ch - 1)]
                               .segments;
        return segs.empty() ? std::numeric_limits<double>::quiet_NaN() : static_cast<double>(segs.front().pan);
    }

    // [SL-393] 该轨段表里第一个段的 volDb(无段回 NaN)。
    double firstVolDb(int ch)
    {
        const auto crvs = out.crvsSnapshot();
        const auto& segs = crvs.versions[static_cast<std::size_t>(out.versionActive() - 1)]
                               .tracks[static_cast<std::size_t>(ch - 1)]
                               .segments;
        return segs.empty() ? std::numeric_limits<double>::quiet_NaN() : static_cast<double>(segs.front().volDb);
    }

    // [SL-393] 单轨段表的可比对快照(t0/t1/pan/volDb/flags 全带上)——
    // 「掩码外的轨一个字节不动」那条断言要的是**整表**逐字段相等,只比第一个段的 pan
    // 会放过「段被重新切了但首段恰好同值」这一类改写。
    std::vector<std::array<double, 5>> segTableOf(int ch)
    {
        std::vector<std::array<double, 5>> v;
        const auto crvs = out.crvsSnapshot();
        const auto& segs = crvs.versions[static_cast<std::size_t>(out.versionActive() - 1)]
                               .tracks[static_cast<std::size_t>(ch - 1)]
                               .segments;
        for (const auto& sg : segs)
        {
            v.push_back({static_cast<double>(sg.t0), static_cast<double>(sg.t1), static_cast<double>(sg.pan),
                         static_cast<double>(sg.volDb), static_cast<double>(sg.flags)});
        }
        return v;
    }
};

} // namespace

// ---------------------------------------------------------------------------
// P0-1 ①:source_channels 检测值必须真的落进 runtime state。
// 这一格此前**没有任何生产写入方**(恒 0「未检测」),而 [J60] 的默认推导写的是
// `sourceChannels == 1`,0 落进 else 分支 → 全 15 轨 participate=false → 指派层按
// 「非参与 = 保持现值」处理 → 分析出来的 pan 全是参数面的 0 = 全居中。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-1:音频环段头的 source_channels 回填进 runtime state", "[host][t37][v5][analyze]")
{
    Rig r; // 默认 stereo 布局的 Input
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(20);
    Rig::pumpMessages(200); // 等 timerCallback 跑一次 refreshSourceChannels

    // ← 修复前恒 0
    CHECK(r.out.runtime().channels[kTestChannel - 1].sourceChannels == 2);
    // 未连接的轨保持「未检测」,不许瞎猜。
    CHECK(r.out.runtime().channels[0].sourceChannels == 0);
}

TEST_CASE("HOST P0-1:mono Input 被检测成单声道并默认参与自动声像", "[host][t37][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(20, 0.25f);
    MonoMultiRig::pump(200);

    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const auto& c = r.out.runtime().channels[static_cast<std::size_t>(ch - 1)];
        CHECK(c.sourceChannels == 1);
        CHECK(c.participatesInAutoPan());
    }
}

// ---------------------------------------------------------------------------
// v5.1 实测 P0-B:**stereo 轨也必须默认参与自动声像**。
// 检测值来自轨道总线布局,不是素材本身 —— Cubase 里单声道人声放在立体声轨上就报 2。
// 按 [J60] 原默认把它们判成「不参与」,AutoAssign 会给它们「保持现值」;而现值取自从未被
// 打印过的 pan 参数 = 0,分析再把 0 烘焙进段表:真机上「大部分轨回到中间、只剩两条在左边」。
//
// 这一条**只断言取值口径本身**(纯函数,不经共享内存):它就是回归点,而端到端的
// 「多轨分析后 pan 非全零」由 MonoMultiRig 那条用例守着。走 IPC 反而会把断言绑到
// harness 里 Input 总线布局的解析结果上 —— 那个在单独跑与全量跑之间并不稳定,
// 是「测试自己的噪声」,不是被测行为。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-B:stereo 检测值不得把轨挤出自动声像", "[host][t37][v51][analyze]")
{
    OutputRuntimeState::Channel c;

    // 未显式设置:三种检测态(未检测 / mono / stereo)一律参与。
    REQUIRE_FALSE(c.participateAutoPanSet);
    for (const int detected : {0, 1, 2})
    {
        c.sourceChannels = detected;
        CHECK(c.participatesInAutoPan()); // ← 改回 `sourceChannels != 2` 时 detected=2 即红
    }

    // 显式设置仍然说了算(该由用户决定的那一档没有被写死)。
    c.participateAutoPanSet = true;
    c.participateAutoPan = false;
    for (const int detected : {0, 1, 2})
    {
        c.sourceChannels = detected;
        CHECK_FALSE(c.participatesInAutoPan());
    }
    c.participateAutoPan = true;
    CHECK(c.participatesInAutoPan());
}

// ---------------------------------------------------------------------------
// P0-1 ②(核心端到端):多轨分析后段表 pan **不得全零**。
// 真机现象:回执报「影响 10 区段 / 9 轨」,分布图与泳道却全在中线,自动化零写入。
// 单轨情形本就该居中(§5「独唱段居中」),所以这条必须用多轨。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-1:多轨分析后段表 pan 非全零且轨间有差异", "[host][t37][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    std::vector<double> pans;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const double p = r.firstPan(ch);
        REQUIRE(std::isfinite(p)); // 每轨都得出段(前置:分析真的跑过这些轨)
        pans.push_back(p);
    }

    // ← 核心断言:修复前这里三个数全是 0.0
    const bool anyNonZero = std::any_of(pans.begin(), pans.end(), [](double p) { return std::abs(p) > 1.0; });
    CHECK(anyNonZero);

    // 而且不是「三轨被推到同一个非零点」:槽位分配本就该把它们分开。
    const double lo = *std::min_element(pans.begin(), pans.end());
    const double hi = *std::max_element(pans.begin(), pans.end());
    CHECK(hi - lo > 1.0);
}

// ---------------------------------------------------------------------------
// [SL-393] 段级「恢复自动」/ Tab2 单轨「重新识别」发的是**只置一位**的 tracksMask。
//
// 用户实测(v5.6.12 B17):点「恢复自动」之后被恢复段的声像回到正中、音量变 0.0 ——
// 而确认文案许诺的是「只重算选中的这一段」,该回到引擎算出来的自动值。
//
// 病根不是哪一步失败了,是**只喂一条轨**:一个区间里活跃轨只有一条时,`generateSlots`
// 的多轨分支整个跳过、唯一的槽就是正中(AutoAssign.cpp:200-208,reason 逐字写着
// 「独唱段居中」),单轨居中又让左右系数相等 ⇒ 平衡解首轮收敛、修正量恒 0。
// 那是引擎的**设计行为**(tests/core/test_assign.cpp:120 已逐字钉着),不是失败路径。
//
// 修法:计算集(范围内全部 enabled + 有覆盖的轨)与写回集(tracksMask)分开。
// 这条用例钉「写回集那一轨拿到的是**多轨上下文**下的值」——
// **必须用多轨**,单轨 rig 本就该居中,那样这条断言恒真(P0-1 ② 的头注同款理由)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-393:单轨掩码的重算走多轨上下文,不再把该轨按到正中", "[host][sl393][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    // 先跑一遍全轨分析,拿到「引擎在多轨上下文下给每条轨的自动值」当参照系。
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    // 挑一条参照值**两个维度都不在原点**的轨:恢复到 (0,0) 与恢复到正确值,只有在
    // `|pan| > 1` **且** `|volDb| > 0.5` 的轨上才同时区分得开。
    // 三轨的槽位本就是「左 / 中 / 右」,居中那条挑出来测不到 pan 那一半;
    // 而只按 pan 挑的话,若该轨的 volDb 恰好 ≈ 0,下面那条
    // `gotVol == Approx(wantVol).margin(0.5)` 就**恒真** —— 用户症状的另一半
    // (音量变成 0.0)在这条用例里就白测了(第 2 轮 bot 指出)。
    int ch = 0;
    double wantPan = 0.0;
    double wantVol = 0.0;
    for (int c = 1; c <= MonoMultiRig::kCount; ++c)
    {
        const double p = r.firstPan(c);
        const double v = r.firstVolDb(c);
        if (std::isfinite(p) && std::abs(p) > 1.0 && std::isfinite(v) && std::abs(v) > 0.5)
        {
            ch = c;
            wantPan = p;
            wantVol = v;
            break;
        }
    }
    if (ch == 0)
    {
        // 挑不到就**明说跳过**,不许静默过:这一轮的素材没给出「两维都离原点」的轨,
        // 那么本用例判别不了,报出来比让它绿着更有用(口径同本文件既有那条 WARN)。
        WARN("[SL-393] 本轮没有 |pan|>1 且 |volDb|>0.5 的参照轨:本用例未做断言");
        SUCCEED("SL-393:无可判别的参照轨,已跳过(见上方 WARN)");
        return;
    }

    // 再单独对这一条轨发一次带写回掩码的重算 —— 段级「恢复自动」的形状。
    const auto mask = static_cast<std::uint16_t>(1u << (ch - 1));
    REQUIRE(r.runAnalysisMasked(mask, 0.0, coveredS, /*clearManual=*/true));

    const double gotPan = r.firstPan(ch);
    const double gotVol = r.firstVolDb(ch);
    REQUIRE(std::isfinite(gotPan));
    REQUIRE(std::isfinite(gotVol));

    // ← 核心断言:修复前这两个数是 0.0 / 0.0(「独唱段居中」+ 平衡修正量恒 0)
    CHECK(std::abs(gotPan) > 1.0);
    CHECK(gotPan == Catch::Approx(wantPan).margin(1.0));
    CHECK(gotVol == Catch::Approx(wantVol).margin(0.5));
}

// ---------------------------------------------------------------------------
// [SL-393] 写回集也管着 **VAD 后验(vadP)写回 FrameStore** 那一步。
//
// 段表那一半有 `applyAnalysisSegments` 的掩码守着,vadP 那一半没有:`finishAnalysis` 里
// 那个循环原来是 `for (t : 0..14)` 无条件写。计算集放宽之后,`result.vadPosterior` 里会
// 带着**上下文轨**的后验 —— 于是「恢复这一段」会把别的轨的 vadP(§1.27 瓦片 vad 列、
// 泳道绿线的唯一数据源)静默重写。
//
// 比段表那一半更要紧的一点:vadP 写回**在 CRVS 事务之外**(它写的是 FrameStore,不在
// commitCrvsTransaction 的快照口径里),所以**撤销救不回来**。
//
// 判据要一对正反:先改 VAD 阈值,让「重算一次」必然产出与现存不同的后验,再做单轨恢复 ——
// 掩码外那一轨的 vad 列必须逐列不变(否则就是被静默重写了),掩码内那一轨必须变
// (否则「没写」也能让前一条绿,那是把整步写回都判没了)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-393:单轨恢复不得重写掩码外轨的 vadP", "[host][sl393][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCols = 96;
    const int target = 1;
    const int other = 2;
    auto vadColsOf = [&](int ch) {
        // ⚠ 逐字沿用 `WaveformTile::vad` 的类型(`std::vector<int>`)。
        // 写成 `std::vector<std::uint8_t>(begin, end)` 会在 MSVC 的 <xmemory> 里触发
        // C4244(int → 窄类型可能丢数据),而 ADR-011 要求 /W4 **零 warning** ⇒ gate 5 判负。
        // 这里只是要一份可比对的快照,没有任何理由换宽度。
        const auto tile = r.out.waveformOf(ch, 0.0, coveredS, kCols);
        return tile.vad;
    };

    const auto beforeOther = vadColsOf(other);
    const auto beforeTarget = vadColsOf(target);
    // 前置:分析真的产出过后验,否则「没变」与「本来就空」分不开。
    REQUIRE(std::any_of(beforeOther.begin(), beforeOther.end(), [](int v) { return v != 0; }));
    REQUIRE(std::any_of(beforeTarget.begin(), beforeTarget.end(), [](int v) { return v != 0; }));

    // 把 VAD 阈值挪远,让下一次重算必然算出**不一样**的后验(与本文件既有那几处同款手法)。
    r.out.runtime().vadThresholdDb = 12.0f;
    MonoMultiRig::pump(120);

    const auto mask = static_cast<std::uint16_t>(1u << (target - 1));
    REQUIRE(r.runAnalysisMasked(mask, 0.0, coveredS, /*clearManual=*/true));

    // ★ 掩码外:vad 列逐列不变(修复前这里会被上下文轨的后验静默盖掉)
    CHECK(vadColsOf(other) == beforeOther);
    // ★ 正对照 —— 掩码内确实被重写了(否则上一条会被「整步都没写」蒙混过去)
    CHECK(vadColsOf(target) != beforeTarget);
}

// ---------------------------------------------------------------------------
// [SL-393] 计算集变宽了,**写回集不许跟着变宽**:确认文案许诺「只重算选中的这一段」,
// 掩码外的轨只是拿来当上下文的,它们的段表一个字段都不许动。
//
// 比的是**整表**(t0/t1/pan/volDb/flags),不是首段的 pan:只比首段会放过「段被重新
// 切过、恰好首段同值」这一类改写。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-393:掩码外的轨段表一个字节不动", "[host][sl393][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    const int target = 1;
    const int other = 2;

    // ⚠ 光靠「全轨分析之后再单轨重算」是**测不出**这条的:掩码外那些轨此刻的值,本来就是
    // 同一段音频、同一套上下文算出来的 —— 少了写回掩码、把它们原样重算一遍,结果**逐字节
    // 相同**,断言照样绿(第一版删除式实测:拆掉掩码 host 仍绿)。
    // 所以先在**掩码外**的一条轨上按一个引擎绝不会算出来的手动值:`setTrackManual` 写的是
    // 覆盖全时间线的 `origin=user_edited` 常值段,而 `clearManual` 恰好会把这种段放开重算。
    // 于是「写回集有没有变宽」就有了可分辨的痕迹:掩码在 ⇒ 77 还在;掩码没了 ⇒ 被 auto 值顶掉。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(other, /*isPan=*/true, 77.0f, replaced, replacedLocked));
    r.pump(200);
    REQUIRE(r.firstPan(other) == Catch::Approx(77.0).margin(0.01));

    std::vector<std::vector<std::array<double, 5>>> before;
    for (int c = 1; c <= MonoMultiRig::kCount; ++c)
    {
        before.push_back(r.segTableOf(c));
    }
    REQUIRE_FALSE(before[0].empty()); // 前提:分析真的产出了段,否则「没变」毫无意义

    const auto mask = static_cast<std::uint16_t>(1u << (target - 1));
    REQUIRE(r.runAnalysisMasked(mask, 0.0, coveredS, /*clearManual=*/true));

    for (int c = 1; c <= MonoMultiRig::kCount; ++c)
    {
        if (c == target)
        {
            continue;
        }
        CHECK(r.segTableOf(c) == before[static_cast<std::size_t>(c - 1)]);
    }
}

// ---------------------------------------------------------------------------
// [SL-535] 没连上 Input 的轨,旧采集数据不进分析(J119 方案 B)。
//
// 用户实测:通道 10 的轨改到通道 1 之后,通道 10 已没有 Input,但它的旧采集数据还在
// Output 的 FrameStore 里;点「分析」时它照样进了计算集,唯一出声的那条轨(通道 2)
// 于是被当成「两条之一」分到一侧,而不是居中。
//
// 判据分四格,各钉一个落点(startAnalysis 的预扫 = 写回集、取样 = 计算集,previewAnalysis,
// 以及「全都没连上 ⇒ 拒绝」):
//   ① 计算集:只剩一条已连接轨时它必须居中(「独唱段居中」,AutoAssign 的设计行为)。
//      拆掉取样那一处的连接判据 ⇒ 另两条的旧数据回到计算集 ⇒ 它回到三轨上下文里的那个值(|pan|>1)。
//   ② 写回集:受理回执 tracks == 1;全都没连上时(④)照样受理 = 预扫那一处没了。
//      拆掉预扫那一处 ⇒ tracks == 3、④ 的拒绝变成受理(删除式实测)。
//      「未连接轨的段表逐字段不动」那条在这一格里**仍绿**:写回那一步对没进计算集的轨本来就
//      不改写。它钉的是「不清数据」这件事本身,不是预扫这一处落点 —— 别把它读成 ② 的判据。
//   ③ 干跑:previewAnalysis 的 tracks 与真跑同口径(== 1)。
//   ④ 全都没连上 ⇒ 干跑 0 轨、真跑按 §1.6 既有拒绝态回 ok=false(不偷用旧数据跑)。
// 最后把 Input 接回来:不改 enabled、不清数据,它们自动回到参与面(幸存轨重新离开正中)。
//
// 为什么用 MonoMultiRig 的三轨、并**挑一条全量分析下不在正中的轨**当幸存者:三轨的槽位是
// 「左 / 中 / 右」,正好落在中间那条当幸存者时 ① 恒真,测不到任何东西(同 SL-393 那条的挑法)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-535:没连上 Input 的轨,旧采集数据不进分析", "[host][sl535][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    REQUIRE(r.capture() > 0.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    // 参照系:三轨都连着时的全量分析。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));

    int survivor = 0;
    for (int c = 1; c <= MonoMultiRig::kCount; ++c)
    {
        const double p = r.firstPan(c);
        if (std::isfinite(p) && std::abs(p) > 1.0)
        {
            survivor = c;
            break;
        }
    }
    // 挑不到就红,不跳过:三轨都在正中说明多轨指派本身坏了(HOST P0-1 那条同样会红)。
    REQUIRE(survivor != 0);

    // 之后不再采集:接下来推块只为让 Input 重新连上,不许顺带改写采集数据。
    r.out.setCaptureEnabled(false);
    r.pump(200);

    std::vector<int> gone;
    for (int c = 1; c <= MonoMultiRig::kCount; ++c)
    {
        if (c != survivor)
        {
            gone.push_back(c);
        }
    }
    std::vector<std::vector<std::array<double, 5>>> before(static_cast<std::size_t>(MonoMultiRig::kCount));
    for (int c : gone)
    {
        before[static_cast<std::size_t>(c - 1)] = r.segTableOf(c);
        REQUIRE_FALSE(before[static_cast<std::size_t>(c - 1)].empty()); // 前提:有段可比,否则「没变」毫无意义
        // 断开 = Input 释放 slot(用户场景:轨改到别的通道 / 删掉插件)。
        r.ins[static_cast<std::size_t>(c - 1)]->releaseResources();
    }
    r.pump(200);

    // 前提:连接态确实是「幸存轨连着、另两条没连」,且没连的那两条**旧采集数据还在**
    // (本卡的前提就是数据还在;数据没了的话下面几格靠覆盖判据也会绿,测不到连接判据)。
    {
        const auto snap = r.out.connSnapshot();
        REQUIRE(scvb::output::isConnectedForDisplay(snap.channels[static_cast<std::size_t>(survivor - 1)]));
        for (int c : gone)
        {
            REQUIRE_FALSE(scvb::output::isConnectedForDisplay(snap.channels[static_cast<std::size_t>(c - 1)]));
            REQUIRE(r.out.coverageOf(c, win.startS, win.endS).coveredS > 0.0);
        }
    }

    // ③ 干跑与真跑同口径。
    CHECK(r.out.previewAnalysis(0, win.startS, win.endS).tracks == 1);

    // ② 写回集 + ① 计算集。
    const auto accepted = r.out.startAnalysis(0, win.startS, win.endS, /*clearManual=*/false);
    REQUIRE(accepted.ok);
    CHECK(accepted.tracks == 1);
    bool done = false;
    for (int waited = 0; waited < 20000 && !done; waited += 50)
    {
        r.pump(50);
        done = !r.out.analysisRunning() && !r.out.runtime().analysisRunning;
    }
    REQUIRE(done);

    const double solo = r.firstPan(survivor);
    REQUIRE(std::isfinite(solo));
    CHECK(std::abs(solo) < 1.0); // ← 修复前:另两条的旧数据仍在计算集里,这里是三轨上下文的那个值
    for (int c : gone)
    {
        CHECK(r.segTableOf(c) == before[static_cast<std::size_t>(c - 1)]);
    }

    // ④ 全都没连上:不偷用旧数据跑。
    r.ins[static_cast<std::size_t>(survivor - 1)]->releaseResources();
    r.pump(200);
    REQUIRE_FALSE(
        scvb::output::isConnectedForDisplay(r.out.connSnapshot().channels[static_cast<std::size_t>(survivor - 1)]));
    CHECK(r.out.previewAnalysis(0, win.startS, win.endS).tracks == 0);
    CHECK_FALSE(r.out.startAnalysis(0, win.startS, win.endS, /*clearManual=*/false).ok);
    CHECK_FALSE(r.out.analysisRunning());

    // 接回来:enabled 没动、数据没清,它们自动回到参与面。
    for (auto& p : r.ins)
    {
        p->prepareToPlay(kSr, kBlock);
    }
    REQUIRE(r.waitUntilInjected());
    CHECK(r.out.previewAnalysis(0, win.startS, win.endS).tracks == MonoMultiRig::kCount);
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    CHECK(std::abs(r.firstPan(survivor)) > 1.0);
}

// ---------------------------------------------------------------------------
// P0-1 ③(消费链):段表 pan → CRVS → 打印器 → 宿主参数。
// 用户报的另一半是「自动化零写入」。段表有值而参数不动 = 消费链断在打印这一跳。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-1:分析产物经打印器写进宿主参数(自动化非零写入)", "[host][t37][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    // 找一条分析结果非居中的轨。
    int pannedCh = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount && pannedCh == 0; ++ch)
    {
        if (std::abs(r.firstPan(ch)) > 1.0)
        {
            pannedCh = ch;
        }
    }
    REQUIRE(pannedCh != 0);

    // 引擎权威 + 走带回到已分析区域 → 打印器按曲线真身写参数(03 §3.2)。
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);

    const auto* raw = r.out.getAPVTS().getRawParameterValue(scvb::params::panId(r.out.versionActive(), pannedCh));
    REQUIRE(raw != nullptr);
    CHECK(std::abs(raw->load()) > 1.0f); // ← 段表有值、参数还停在 0 就说明消费链断了
}

// ---------------------------------------------------------------------------
// P0-3:「重新识别(含手动段)」必须连**冻结位**一起清。
// 只清段不清位时:指派层看见 freeze&1=1 仍把该轨当 manual,pan 取参数面的手动值 →
// 新产出的 auto 段把手动值原样烘焙进去;DspArbiter 对冻结维度读的也仍是参数面。
// 于是「点重新识别 → 再分析 / 关冻结,pan 还是那个手动值」。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-3:clearManual 清冻结位,pan 不再被手动值钉住", "[host][t37][v5][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    // 造出真机上的起点:轨 1 手动固定到 −80 且 pan 维冻结(UI 的「拖动 = 接管手动」)。
    constexpr int kCh = 1;
    constexpr float kManualPan = -80.0f;
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, kManualPan, replaced, replacedLocked));
    auto& apvts = r.out.getAPVTS();
    const juce::String frzId = scvb::params::freezeId(r.out.versionActive(), kCh);
    auto* frz = apvts.getParameter(frzId);
    REQUIRE(frz != nullptr);
    frz->beginChangeGesture();
    frz->setValueNotifyingHost(frz->convertTo0to1(1.0f)); // bit0 = pan 维冻结
    frz->endChangeGesture();
    MonoMultiRig::pump(100);
    REQUIRE(juce::roundToInt(apvts.getRawParameterValue(frzId)->load()) == 1);
    REQUIRE(r.firstPan(kCh) == Catch::Approx(kManualPan));

    // 重新识别(含手动段)。
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/true));

    // ① 冻结位被清 → 引擎重新驾驶该维度(关冻结这条出口也就真的通了)。
    CHECK(juce::roundToInt(apvts.getRawParameterValue(frzId)->load()) == 0);
    // ② 段表不再是那个手动值 —— 修复前这里恒等于 −80(手动值被烘焙进新的 auto 段)。
    const double after = r.firstPan(kCh);
    REQUIRE(std::isfinite(after));
    CHECK(std::abs(after - static_cast<double>(kManualPan)) > 1.0);
}

// ---------------------------------------------------------------------------
// P0-4:requestWaveform 的数据面(此前是写死「全未覆盖」的桩)。
// 桩的形状合法,能过 JS 侧的 isTileShape,于是泳道照常画斜纹与栅格 —— 但每列
// covered=0,包络层整体跳过,真机上就是「有斜纹、没波形」的纯黑泳道。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-4:已采集区间的波形瓦片带真实包络", "[host][t37][v5][waveform]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f);
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto tile = r.out.waveformOf(kTestChannel, 0.0, coveredS, 64);
    REQUIRE(tile.covered.size() == 64);
    REQUIRE(tile.maxDb.size() == 64);

    int coveredCols = 0;
    int loudCols = 0;
    for (std::size_t i = 0; i < tile.covered.size(); ++i)
    {
        if (tile.covered[i] != 0)
        {
            ++coveredCols;
            CHECK(tile.maxDb[i] > -160.0); // 哨兵没被当成真数据留下
            CHECK(tile.minDb[i] <= tile.maxDb[i]); // 包络下沿不高过上沿
            if (tile.maxDb[i] > -60.0)
            {
                ++loudCols;
            }
        }
    }
    CHECK(coveredCols > 0); // ← 修复前恒 0:整条泳道判成未采集
    CHECK(loudCols > 0); // 有声素材必须画得出包络,不是一排地板

    // 完全没采过的远端区间仍如实回「未覆盖」(斜纹是对的,不能假装有数据)。
    const auto empty = r.out.waveformOf(kTestChannel, 600.0, 610.0, 16);
    for (const int c : empty.covered)
    {
        CHECK(c == 0);
    }
}

// ---------------------------------------------------------------------------
// [J145] requestWaveform 的 `valleys[]`(边界拖拽吸附的数据面)。
// 此前 OutputEditor 回的是一个**从不填**的空数组,tab-wave 的 snapBoundary 读的就是它 ⇒
// tooltip 许诺的「拖动时吸附到能量谷」在真机上从没发生过(mock 一直给谷点,web 冒烟一直绿)。
// 这里走整条链:Input 真采一段「响 · 静 · 响」→ IPC → Output FrameStore → waveformOf 的瓦片。
// 再往下一跳:瓦片 → §1.27 回包(`waveformResponse`,OutputEditor::handleRequestWaveform 原样 resolve 它)。
// 编辑器那一行 `c(waveformResponse(waveformOf(...)))` 本身要真 WebView2,不在本套件 TU 清单里;
// 页面拿到回包之后「拖动吸附 / Alt 关吸附」那一半走 mock:smoke-valley-snap-page.mjs。
// 判据:窗里**恰有一个**谷点、落在静音段内、离静音段中心不超过 kTolS;回包里的 valleys 与之逐个相同。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J145:采一段响-静-响,瓦片的 valleys 恰有一个谷点落在静音段中心", "[host][waveform][J145]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(100, 0.5f); // ≈ 1.07 s 响
    const std::int64_t quietT0 = r.ph.timeSamples;
    r.runBlocks(30, 0.0f); // 30 × 512 / 48k = 320 ms 数字静音
    const std::int64_t quietT1 = r.ph.timeSamples;
    r.runBlocks(100, 0.5f); // ≈ 1.07 s 响
    Rig::pumpMessages(400);

    const double q0 = static_cast<double>(quietT0) / kSr;
    const double q1 = static_cast<double>(quietT1) / kSr;
    const double mid = 0.5 * (q0 + q1);
    // 前置:窗两侧都真被采到了(否则「没谷」与「没数据」分不开)。
    REQUIRE(r.out.coverageOf(kTestChannel, q0 - 0.8, q1 + 0.8).pct > 99.0f);

    const auto tile = r.out.waveformOf(kTestChannel, q0 - 0.8, q1 + 0.8, 256);
    INFO("quiet=[" << q0 << "," << q1 << ") mid=" << mid << " valleys=" << tile.valleys.size()
                   << " first=" << (tile.valleys.empty() ? -1.0 : tile.valleys.front()));
    REQUIRE(tile.valleys.size() == 1); // ← 修复前恒 0
    CHECK(tile.valleys[0] > q0);
    CHECK(tile.valleys[0] < q1);
    // 容差 kTolS 的来历:静音一开始,K 加权滤波器的余振还要衰减一段才落到量化地板 −120 dB,
    // 谷底平坦区因此整体偏后(谷点 = 平坦区中心)。实测(本机 Release)谷点比静音段中心**晚 27 ms**
    // (静音段 [1.088, 1.408) s、中心 1.248、谷点 1.275)。60 ms 约为静音段中间三分之一的半宽:
    // 盖得住余振,又能把「谷点落在静音段边缘(±160 ms)/ 落到响段里」判红。
    constexpr double kTolS = 0.06;
    CHECK(std::abs(tile.valleys[0] - mid) <= kTolS);

    // 回包:七个字段都在,六列与 cols 等长,valleys 与瓦片逐个相同(修复前回包里恒是空数组)。
    const juce::var resp = ScvbOutputAudioProcessor::waveformResponse(tile);
    for (const char* key : {"minDb", "maxDb", "vad", "covered", "stale", "passId"})
    {
        INFO("key=" << key);
        REQUIRE(resp[key].isArray());
        CHECK(resp[key].size() == 256);
    }
    REQUIRE(resp["valleys"].isArray());
    REQUIRE(resp["valleys"].size() == static_cast<int>(tile.valleys.size()));
    for (int i = 0; i < resp["valleys"].size(); ++i)
    {
        CHECK(static_cast<double>(resp["valleys"][i]) == tile.valleys[static_cast<std::size_t>(i)]);
    }

    // 对照:只看响段(静音段整个在窗外)⇒ 没有谷 —— 证明上面那个谷来自静音段,而不是窗边。
    const auto loudOnly = r.out.waveformOf(kTestChannel, q1 + 0.1, q1 + 0.8, 256);
    CHECK(loudOnly.valleys.empty());
}

// ---------------------------------------------------------------------------
// [J145] 吸附谷的门槛跟着**分段灵敏度**走(与 S1 候选谷同一条 minDepth = 6·2^((50−s)/50))。
// waveformOf 里 `sp.sensitivity = runtime_.segmentationSensitivity` 那一行是接线;默认档 50 下
// 删掉它也照样是 50 —— 所以这里造一个**只有高灵敏度才认**的浅谷:0.5 → 0.3 → 0.5 的正弦,
// 落差 20·log10(0.3/0.5) = −4.44 dB,夹在 minDepth(50)=6 与 minDepth(100)=3 之间。
// (440 Hz × 10 ms hop = 4.4 周,5 个 hop 恰 22 周 ⇒ 逐 hop 能量以 5 hop 为周期,5 hop 平滑后是平的,
//  平台上不会冒出别的极小。)
// ---------------------------------------------------------------------------
TEST_CASE("HOST J145:吸附谷门槛随分段灵敏度 —— 4.4 dB 的浅谷只在高灵敏度下出现", "[host][waveform][J145]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(100, 0.5f);
    const std::int64_t dipT0 = r.ph.timeSamples;
    r.runBlocks(30, 0.3f);
    const std::int64_t dipT1 = r.ph.timeSamples;
    r.runBlocks(100, 0.5f);
    Rig::pumpMessages(400);

    const double q0 = static_cast<double>(dipT0) / kSr;
    const double q1 = static_cast<double>(dipT1) / kSr;
    REQUIRE(r.out.coverageOf(kTestChannel, q0 - 0.8, q1 + 0.8).pct > 99.0f);

    r.out.runtime().segmentationSensitivity = 50.0f; // minDepth 6 dB
    const auto atDefault = r.out.waveformOf(kTestChannel, q0 - 0.8, q1 + 0.8, 256);
    CHECK(atDefault.valleys.empty());

    r.out.runtime().segmentationSensitivity = 100.0f; // minDepth 3 dB
    const auto atMax = r.out.waveformOf(kTestChannel, q0 - 0.8, q1 + 0.8, 256);
    INFO("dip=[" << q0 << "," << q1 << ") valleys=" << atMax.valleys.size()
                 << " first=" << (atMax.valleys.empty() ? -1.0 : atMax.valleys.front()));
    REQUIRE(atMax.valleys.size() == 1);
    CHECK(atMax.valleys[0] > q0);
    CHECK(atMax.valleys[0] < q1);
}

// ---------------------------------------------------------------------------
// P0-5:prepareToPlay **之后**才灌工程 chunk 时,viz 段必须跟着换组。
// 宿主(Cubase)的真实次序就是「先激活组件、再推工程/预设 chunk」;离线测试恒是
// 「先 setState 再 prepare」,于是这条路径从没被走到 —— Output 把 viz 段发布在旧组、
// Monitor 在工程组上等,永远显示未连接。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-5:prepare 后再加载工程 state,viz 段随组重开", "[host][t37][v5][viz]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr scvb::u32 kFromGroup = 5;
    constexpr scvb::u32 kToGroup = 6;

    ScvbOutputAudioProcessor out;
    FakePlayHead ph;
    out.setPlayHead(&ph);
    out.setGroupId(static_cast<int>(kFromGroup));
    REQUIRE(out.groupId() == static_cast<int>(kFromGroup)); // [SL-324] 读回断言
    out.prepareToPlay(kSr, kBlock); // ← 宿主先激活
    juce::MessageManager::getInstance()->runDispatchLoopUntil(300);

    // 先确认起点:旧组的 viz 段确实开着(否则下面的断言证明不了什么)。
    {
        scvb::PlatformSegmentBackend backend;
        scvb::VizPlane probe(backend, kFromGroup);
        REQUIRE(probe.attachReadOnly() == scvb::InitResult::kOk);
    }

    // 宿主再灌工程 chunk:组号换到 kToGroup。
    juce::MemoryBlock blob;
    {
        ScvbOutputAudioProcessor donor;
        donor.setGroupId(static_cast<int>(kToGroup));
        REQUIRE(donor.groupId() == static_cast<int>(kToGroup)); // [SL-324] 读回断言
        donor.getStateInformation(blob);
    }
    out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));

    bool attached = false;
    for (int waited = 0; waited < 3000 && !attached; waited += 100)
    {
        juce::MessageManager::getInstance()->runDispatchLoopUntil(100);
        scvb::PlatformSegmentBackend backend;
        scvb::VizPlane probe(backend, kToGroup);
        attached = (probe.attachReadOnly() == scvb::InitResult::kOk);
    }
    CHECK(attached); // ← 修复前:publisher 仍指着 kFromGroup,新组的段永远不存在

    out.releaseResources();
}

// ---------------------------------------------------------------------------
// #96:UICF 读取必须在 CFGS 早退点之前 —— CFGS 缺失/损坏时 master_chart_mode 也要按新
// 工程的 UICF 值生效,不能停在上一个工程的值(否则下次保存写陈旧值)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST UICF:CFGS 缺失/损坏时 master_chart_mode 仍按 UICF 生效(不残留旧值)", "[host][uicf]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbOutputAudioProcessor out;

    // 场景 1:CFGS 缺失(只有 UICF=distribution)。旧值 trajectory 必须被覆盖成 distribution。
    out.setMasterChartMode("trajectory");
    REQUIRE(out.masterChartMode() == "trajectory");
    {
        scvb::state::StateChunks chunks;
        chunks.abi = scvb::state::kCurrentAbi;
        std::vector<std::uint8_t> uicf;
        REQUIRE(scvb::state::encodeUiConfig(scvb::state::kMasterChartModeDistribution, uicf));
        chunks.set(scvb::state::kFourccUiConfig, std::move(uicf));
        std::vector<std::uint8_t> blob;
        REQUIRE(scvb::state::encodeContainer(chunks, blob));
        out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(out.masterChartMode() == "distribution"); // 修复前:停在 trajectory(陈旧值)
    }

    // 场景 2:CFGS 损坏(UICF=trajectory + 4 字节坏 CFGS)。UICF 仍须生效为 trajectory。
    out.setMasterChartMode("distribution");
    REQUIRE(out.masterChartMode() == "distribution");
    {
        scvb::state::StateChunks chunks;
        chunks.abi = scvb::state::kCurrentAbi;
        std::vector<std::uint8_t> uicf;
        REQUIRE(scvb::state::encodeUiConfig(scvb::state::kMasterChartModeTrajectory, uicf));
        chunks.set(scvb::state::kFourccUiConfig, std::move(uicf));
        chunks.set(scvb::state::kFourccCfgs, std::vector<std::uint8_t>(4, 0xFF)); // 不足 CFGS 头 → decode 失败
        std::vector<std::uint8_t> blob;
        REQUIRE(scvb::state::encodeContainer(chunks, blob));
        out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(out.masterChartMode() == "trajectory"); // 修复前:停在 distribution(旧值)

        // 往返:#96 原始症状是「下次保存写陈旧值」—— 保存(getStateInformation)再载回
        // (setStateInformation)必须仍是 trajectory,证明保存时没有把上一个工程的值写进去。
        juce::MemoryBlock saved;
        out.getStateInformation(saved);
        out.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
        CHECK(out.masterChartMode() == "trajectory");
    }
}

// ---------------------------------------------------------------------------
// [J148] ui.active_tab 随工程保存:契约 §1.31「写 state ui.active_tab(重开面板恢复上次 tab)」。
// 此前它只活在运行期 —— 同一会话里关窗再开能回到原 tab,**存盘重开工程**一律回 Tab1。
// 这里走真 Processor 的 get/setStateInformation(宿主存/开工程就是这两个口);编码本身
// (名字表、非法值)由 scvb_params_tests 的 J148 那一格钉。
// 各段读数彼此独立,一律 CHECK(REQUIRE 一红就掐断整格,「另一条仍绿」与「没跑」同形)。
// ---------------------------------------------------------------------------
namespace
{
using scvb::output::OutputActiveTab;

OutputActiveTab tabOf(ScvbOutputAudioProcessor& p)
{
    return p.runtime().activeTab.load(std::memory_order_relaxed);
}

// 把一份完整工程的 PRMS 根节点属性面改一下再原样封回(其余 chunk 一字不动)。
// 用来造「本版之前存的工程」(删掉属性)与「手改过的工程」(塞非法值)——
// 新构建自己存出来的工程恒带合法属性,这两种形状只能这样造。
std::vector<std::uint8_t> withPrmsRoot(const juce::MemoryBlock& full, const std::function<void(juce::ValueTree&)>& edit)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), chunks) ==
            scvb::state::DecodeStatus::Ok);
    const scvb::state::Chunk* prms = chunks.find(scvb::state::kFourccPrms);
    REQUIRE(prms != nullptr);
    std::unique_ptr<juce::XmlElement> xml(
        juce::AudioProcessor::getXmlFromBinary(prms->payload.data(), static_cast<int>(prms->payload.size())));
    REQUIRE(xml != nullptr);
    juce::ValueTree root = juce::ValueTree::fromXml(*xml);
    edit(root);
    std::unique_ptr<juce::XmlElement> outXml(root.createXml());
    REQUIRE(outXml != nullptr);
    juce::MemoryBlock mb;
    juce::AudioProcessor::copyXmlToBinary(*outXml, mb);
    const auto* bytes = static_cast<const std::uint8_t*>(mb.getData());
    chunks.set(scvb::state::kFourccPrms, std::vector<std::uint8_t>(bytes, bytes + mb.getSize()));
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunks, blob));
    return blob;
}

juce::String prmsActiveTabOf(const juce::MemoryBlock& full)
{
    juce::String seen = "<none>";
    (void)withPrmsRoot(full, [&seen](juce::ValueTree& root) {
        seen = root.getProperty(scvb::output::kUiActiveTabProp, juce::String("<none>")).toString();
    });
    return seen;
}
} // namespace

TEST_CASE("HOST J148:ui.active_tab 随工程往返,老工程/非法值回落 Tab1 且不残留上一个工程的 tab", "[host][j148]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    // ① 新实例默认 Tab1(新建工程打开面板就在总览页)。
    ScvbOutputAudioProcessor a;
    CHECK(tabOf(a) == OutputActiveTab::kMaster);

    // ② 往返:切到 Tab3(= 桥入口 setActiveTab 做的那件事)→ 宿主存工程 → 另一个实例开这份工程。
    //    四个值里挑一个非默认的,读回若是 master 就分不清「恢复了」还是「根本没存」。
    a.runtime().activeTab.store(OutputActiveTab::kWave, std::memory_order_relaxed);
    juce::MemoryBlock saved;
    a.getStateInformation(saved);
    CHECK(prmsActiveTabOf(saved) == "wave"); // 工程文件里写的是 §1.31 字面量(落在 PRMS 根节点)

    ScvbOutputAudioProcessor b;
    REQUIRE(tabOf(b) == OutputActiveTab::kMaster); // 前置:b 起点不是 wave,下面的读数才有分辨力
    b.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
    CHECK(tabOf(b) == OutputActiveTab::kWave);

    // ③ 其余三个值同样往返(同一个实例连续载入,每次都与上一次不同)。
    for (const OutputActiveTab t : {OutputActiveTab::kSettings, OutputActiveTab::kTracks, OutputActiveTab::kMaster})
    {
        a.runtime().activeTab.store(t, std::memory_order_relaxed);
        juce::MemoryBlock blob;
        a.getStateInformation(blob);
        b.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
        CHECK(tabOf(b) == t);
    }

    // ④ 本版之前存的工程(PRMS 没有这个属性):停在 Tab3 的实例载入它 ⇒ 回 Tab1,
    //    **不许**停在上一个工程的 Tab3 —— 否则下次保存就把别的工程的 tab 写进这一份(#96 同族)。
    b.runtime().activeTab.store(OutputActiveTab::kWave, std::memory_order_relaxed);
    const std::vector<std::uint8_t> oldProject = withPrmsRoot(
        saved, [](juce::ValueTree& root) { root.removeProperty(scvb::output::kUiActiveTabProp, nullptr); });
    b.setStateInformation(oldProject.data(), static_cast<int>(oldProject.size()));
    CHECK(tabOf(b) == OutputActiveTab::kMaster);

    // ⑤ 手改过 / 来自未来版本的值(四值之外)⇒ 同样回 Tab1,不报错。
    b.runtime().activeTab.store(OutputActiveTab::kSettings, std::memory_order_relaxed);
    const std::vector<std::uint8_t> tampered = withPrmsRoot(saved, [](juce::ValueTree& root) {
        root.setProperty(scvb::output::kUiActiveTabProp, juce::String("suggest"), nullptr);
    });
    b.setStateInformation(tampered.data(), static_cast<int>(tampered.size()));
    CHECK(tabOf(b) == OutputActiveTab::kMaster);

    // ⑥ 载入之后再存:存下来的是**这份工程自己的** tab(⑤ 之后是 master),不是加载前的 settings。
    juce::MemoryBlock resaved;
    b.getStateInformation(resaved);
    CHECK(prmsActiveTabOf(resaved) == "master");
}

// ---------------------------------------------------------------------------
// #100 复审【重要】3:打印区间必须跟着**段编辑**走。
// 打印区间此前挂在 crvsRevision_ 上,而那个号只在「段表整体被替换」时才 +1
// (加载工程 / 分析回落)。手动拖一条段的边界拖出旧包络之后,打印区间仍停在旧范围 ——
// 播放头一走出去,打印器就回落 ARMED、自动化面停写,而用户听到的曲线已经变了。
// 改判据为 curvesRevision_(每次 rebuildAllCurves 都 +1,涵盖全部改曲线路径)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 编辑段把包络拖长 → 打印区间跟随(自动化不在新区间停写)", "[host][t37][v5][print]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    // 找一条分析结果非居中的轨(打印器只对有值可写的轨有可观察行为)。
    int ch = 0;
    for (int t = 1; t <= MonoMultiRig::kCount && ch == 0; ++t)
    {
        if (std::abs(r.firstPan(t)) > 1.0)
        {
            ch = t;
        }
    }
    REQUIRE(ch != 0);

    // 旧包络的右端 = 全轨段表里最大的 t1。
    const auto endOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        std::int64_t hi = 0;
        for (const auto& track : crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks)
        {
            for (const auto& sg : track.segments)
            {
                hi = std::max(hi, sg.t1);
            }
        }
        return hi;
    };
    const std::int64_t beforeEnd = endOf();
    REQUIRE(beforeEnd > 0);

    // 把该轨最后一段的 t1 往后拖 4 秒 —— 造出「新曲线比已分析区间长」的局面。
    const double sr = r.out.sampleRate();
    const std::int64_t grownEnd = beforeEnd + static_cast<std::int64_t>(4.0 * sr);
    {
        const auto crvs = r.out.crvsSnapshot();
        const auto& segs = crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)]
                               .tracks[static_cast<std::size_t>(ch - 1)]
                               .segments;
        REQUIRE_FALSE(segs.empty());
        scvb::state::SegmentEditArgs args;
        args.op = scvb::state::SegmentEditOp::MoveBoundary;
        args.segIdx = static_cast<int>(segs.size()) - 1;
        args.edgeIsT0 = false; // 移 t1 边
        args.tSamples = grownEnd;
        REQUIRE(r.out.editSegment(ch, args) == scvb::state::SegmentEditResult::Ok);
    }
    REQUIRE(endOf() == grownEnd); // 前置:段真的拖长了

    // 走带开到**旧包络之外、新包络之内**的位置,并开输出。
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = beforeEnd + static_cast<std::int64_t>(1.0 * sr);
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);

    // 打印区间若没跟着段编辑走,这里播放头落在旧区间之外 → 打印器回落 ARMED → 零写入,
    // 该轨 pan 参数会停在 0(harness 里从没有人写过它)。
    const auto* raw = r.out.getAPVTS().getRawParameterValue(scvb::params::panId(r.out.versionActive(), ch));
    REQUIRE(raw != nullptr);
    CHECK(std::abs(raw->load()) > 1.0f); // ← 判据挂回 crvsRevision_ 即红:停在 0.0f
}

// ---------------------------------------------------------------------------
// v5.1 实测 P1-F:follow 档「分析全部」的范围**与播放头无关**。
// 老实现取 [0, 当前播放头];Cubase「播完回开头」会把播放头送回 0,于是范围恒空、
// 分析永远受理不了 —— 用户看到的就是「分析键点了没反应」。
// v5 的 P2-9 只拆掉了按钮的置灰条件,这条真正的前置留在了 C++ 侧,所以现象照旧。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P1-F:采集后把播放头送回 0,分析仍可受理", "[host][t37][v51][analyze]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f);
    Rig::pumpMessages(400);

    const double extent = r.out.capturedExtentSeconds();
    REQUIRE(extent > 0.0); // 前置:确实采到了东西

    // 模拟「播完回开头」:播放头回 0(采集数据仍在)。
    r.ph.timeSamples = 0;
    r.runBlocks(4, 0.0f);
    Rig::pumpMessages(120);

    // 已采集范围与播放头无关,仍是那一段。
    CHECK(r.out.capturedExtentSeconds() == Catch::Approx(extent));
    // 按该范围发起分析:必须受理(老实现在这里 endS≈0 → 恒拒)。
    const auto accepted = r.out.startAnalysis(0, 0.0, r.out.capturedExtentSeconds());
    CHECK(accepted.ok);
    r.out.cancelAnalysis();
}

// ---------------------------------------------------------------------------
// v5.1 实测 P1-D:「自动化 write 没开时,怎么调音量都没变化;write 打开才有效」。
//
// 用户的这句话把嫌疑指向**消费端**:若音频通路的 vol 目标恒取自参数面,而参数面只有
// 打印器在 PRINT 态才写,那么关掉 write 就等于切断了唯一的写入源 —— 现象与之完全吻合。
// 但那是推测。这一组把全链**三跳**拆开逐跳定谳,不猜:
//   ① 参数 → DSP:直接 setValue 参数,断言下一块总线增益真的变(FOLLOW 档,host 权威);
//   ② 冻结维度 → DSP:引擎权威 + 冻结 vol,参数仍须是权威(§2.3 / J65);
//   ③ 引擎曲线 → DSP:引擎权威 + 未冻结,曲线说了算,改参数**不该**有效。
// 三条都用**总线电平**做判据(单轨工程,vol 改动直接反映在总线上),不看中间量。
// ---------------------------------------------------------------------------
namespace
{
// 跑几块并回报总线峰值(取几块里的最大,避开平滑器的爬坡)。
float busPeakAfter(Rig& r, int blocks)
{
    float peak = 0.0f;
    for (int i = 0; i < blocks; ++i)
    {
        r.runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/4);
        peak = std::max(peak, r.out.meterSnapshot().busPeak[0]);
    }
    return peak;
}
} // namespace

TEST_CASE("HOST P1-D:参数 → DSP 这一跳(FOLLOW 档,host 参数是权威)", "[host][t37][v51][pld]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(false); // FOLLOW:§2.3 规定 host 参数是权威
    r.runBlocks(60, 0.5f);

    const float loud = busPeakAfter(r, 12);
    REQUIRE(loud > 0.0f); // 前置:确实有声

    // 直接把该轨 vol 压到 −24 dB(不经 UI、不经打印器 —— 只验最后一跳)。
    auto& apvts = r.out.getAPVTS();
    auto* vol = apvts.getParameter(scvb::params::volId(r.out.versionActive(), kTestChannel));
    REQUIRE(vol != nullptr);
    vol->beginChangeGesture();
    vol->setValueNotifyingHost(vol->convertTo0to1(-24.0f));
    vol->endChangeGesture();
    Rig::pumpMessages(120);

    const float quiet = busPeakAfter(r, 20);
    // −24 dB ≈ ×0.063;留足平滑与余量,断言「显著变小」而不是精确值。
    CHECK(quiet < loud * 0.5f);
}

TEST_CASE("HOST P1-D:冻结维度 → DSP(引擎权威下参数面仍是权威,J65)", "[host][t37][v51][pld]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true); // 引擎权威(ARMED/PRINT)
    r.runBlocks(60, 0.5f);

    auto& apvts = r.out.getAPVTS();
    const int v = r.out.versionActive();
    // 冻结 vol 维(bit1)。
    auto* frz = apvts.getParameter(scvb::params::freezeId(v, kTestChannel));
    REQUIRE(frz != nullptr);
    frz->beginChangeGesture();
    frz->setValueNotifyingHost(frz->convertTo0to1(2.0f));
    frz->endChangeGesture();
    Rig::pumpMessages(120);

    const float loud = busPeakAfter(r, 12);
    REQUIRE(loud > 0.0f);

    auto* vol = apvts.getParameter(scvb::params::volId(v, kTestChannel));
    REQUIRE(vol != nullptr);
    vol->beginChangeGesture();
    vol->setValueNotifyingHost(vol->convertTo0to1(-24.0f));
    vol->endChangeGesture();
    Rig::pumpMessages(120);

    const float quiet = busPeakAfter(r, 20);
    CHECK(quiet < loud * 0.5f); // 冻结维度必须听得见参数面的改动
}

TEST_CASE("HOST P1-D:未冻结 + 引擎权威 → 曲线说了算,改参数无效", "[host][t37][v51][pld]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true);
    r.runBlocks(60, 0.5f);

    const float base = busPeakAfter(r, 12);
    REQUIRE(base > 0.0f);

    // 未冻结:§2.3 规定引擎权威读曲线。此时改 host 参数**不该**影响听感 ——
    // 这一条是前两条的对照组:它保证前两条不是「凑巧总是读参数」。
    auto& apvts = r.out.getAPVTS();
    auto* vol = apvts.getParameter(scvb::params::volId(r.out.versionActive(), kTestChannel));
    REQUIRE(vol != nullptr);
    vol->beginChangeGesture();
    vol->setValueNotifyingHost(vol->convertTo0to1(-24.0f));
    vol->endChangeGesture();
    Rig::pumpMessages(120);

    const float after = busPeakAfter(r, 20);
    CHECK(after > base * 0.7f); // 基本不变(无曲线时曲线求值回 0 dB)
}

// ---------------------------------------------------------------------------
// v5.2 实测 P0-A(活锁,dump 定谳):waveformOf 的代价必须与**覆盖**同阶,不与请求跨度同阶。
//
// 真机现场:前端把被污染的工程时长(2^40 采样 ÷ 48k = 22,906,492 s)当 endS 发进来,
// 内层循环按「跨度 ÷ 10ms hop」空转 22.9 亿次、全程持 lifecycleMutex_ 且跑在 WebView2 的
// web-message 回调里 —— 宿主消息泵被占住,UI 整体冻死。那次现场真正有数据的只有 2475 个 hop。
// 这一组用**时间预算**做判据:病态跨度下必须仍然毫秒级返回。
// ---------------------------------------------------------------------------
TEST_CASE("HOST P0-A:病态跨度的 waveformOf 仍在时间预算内返回", "[host][t37][v52][hang]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f); // 只采几秒:覆盖极稀疏,正是真机现场的形状
    Rig::pumpMessages(400);

    const double covered = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(covered > 0.0);

    // 转储里的那个数,逐字:2^40 采样 ÷ 48000。
    constexpr double kPoisonedEndS = 1099511627776.0 / 48000.0;
    const auto t0 = juce::Time::getMillisecondCounterHiRes();
    const auto tile = r.out.waveformOf(kTestChannel, 0.0, kPoisonedEndS, 512);
    const double elapsedMs = juce::Time::getMillisecondCounterHiRes() - t0;

    // 修复前:内层要跑 22.9 亿次,单次调用 9–23 秒。预算给到 2000ms 仍有两个数量级余量,
    // 既不会因构建机器慢而假红,也绝不可能被旧实现蒙混过关。
    CHECK(elapsedMs < 2000.0);
    REQUIRE(tile.covered.size() == 512);
    // 形状仍然合法(否则 JS 侧 isTileShape 不过,泳道整块变黑)。
    for (std::size_t i = 0; i < tile.covered.size(); ++i)
    {
        CHECK(tile.minDb[i] <= tile.maxDb[i]);
    }
}

TEST_CASE("HOST P0-A:covered 列的抽样上界不影响「有没有数据」的判定", "[host][t37][v52][hang]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f);
    Rig::pumpMessages(400);

    const double covered = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(covered > 0.0);

    // 抽样只影响「取到哪些 hop」,不影响「这一列有没有数据」——
    // 正常跨度与病态跨度下,已覆盖区间对应的列都必须仍然是 covered。
    const auto normal = r.out.waveformOf(kTestChannel, 0.0, covered, 64);
    int normalCovered = 0;
    for (const int c : normal.covered)
    {
        normalCovered += c;
    }
    CHECK(normalCovered > 0);
}

// ---------------------------------------------------------------------------
// v5.3 R4:**只有一个「无末端」段的轨**,上桥的 t1S 必须严格大于 t0S。
//
// setTrackManual 在空表上的产物是「单段全时限常值」(makeManualDimSegments),于是
// 手动/冻结轨这一整类**本轨内一个非哨兵段都没有**。降级值若按本轨算就永远得 0,
// t1S == t0S,段在波形页上坍缩成零宽:点不中、切不开 —— 而那正是最常被点的那批轨。
// 降级必须取**工程级**已知末端(全轨非哨兵段最大 t1 → 采集覆盖 → 最小非零宽度)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST R4:单哨兵段轨的降级右端严格大于左端", "[host][t37][v53][segments]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 造出「整轨只有一个无末端段」:空表上 setTrackManual 写入单段全时限。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -40.0f, replaced, replacedLocked));

    const auto crvs = r.out.crvsSnapshot();
    const auto& vc = crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)];
    const auto& segs = vc.tracks[kTestChannel - 1].segments;
    REQUIRE(segs.size() == 1); // 前置:确实是单段
    REQUIRE(segs.front().t1 >= scvb::output::kOpenEndedT1); // 且确实是无末端哨兵

    // 上桥值走真实降级链(BridgeArgs.h 三函数 —— buildSegmentsPayload 用的就是这一份实现),
    // 输入全部取自真实快照/处理器,不用局部常量重演:revert 降级链的任何一级这里都会红。
    const double sr = r.out.sampleRate();
    REQUIRE(sr > 0.0);
    const std::int64_t knownEnd = scvb::output::knownTimelineEndSamples(vc, r.out.capturedExtentSeconds(), sr);
    const std::int64_t minSpan = scvb::output::minOpenEndedSpanSamples(ScvbOutputAudioProcessor::featHopSeconds(), sr);
    const std::int64_t t1Effective =
        scvb::output::effectiveT1Samples(segs.front().t0, segs.front().t1, knownEnd, minSpan);

    // 核心断言:哨兵不再以「2^40 采样」伪装上桥,且**严格大于 t0**(零宽段点不中、切不开)。
    CHECK(t1Effective < scvb::output::kOpenEndedT1);
    CHECK(t1Effective > segs.front().t0);
    // 秒域同款(§2.8 载荷字段就是这两个数的换算):t1S 必须严格大于 t0S。
    const double t0S = scvb::output::samplesToSeconds(segs.front().t0, sr);
    const double t1S = scvb::output::samplesToSeconds(t1Effective, sr);
    CHECK(t1S > t0S);
}

// ===========================================================================
// v5.3 A2 实测 / 裁决 [J85]「冻结语义修订」—— 冻结只存参数面 + 冻结位,曲线真身不动
//
// 用户现场:冻结某轨 pan 调了个值,**解冻后 pan 永远停在冻结时的那个值,重新分析也不动**
// —— 一次冻结即永久锁死。链条:
//   ① 冻结中调整走 setTrackManual,它把静态值**整表烘焙**进曲线(单段全时限常值,
//      t1 = 1<<40 哨兵,origin=user_edited);
//   ② 解冻后 DspArbiter 回读曲线(DspArbiter.cpp §2.3 引擎权威分支),读到的仍是那条常值段;
//   ③ 再分析按 ADR-008 不覆盖 origin=user 段 → 那条常值段永远不会被重算掉。
// 三条合起来 = 冻结这个「临时接管」把曲线永久改写了。
//
// 修法:冻结通道**不写曲线**,只写参数面(冻结维度的取值仲裁与打印器读的都是那里)。
// 手动接管(非冻结)与 clearManual 两条通道逐字不变 —— 用户主动「设为手动」仍然写曲线。
// ===========================================================================

namespace
{

// 段的逐字节相等(harness 里比「段表被没被改写」用;不比浮点近似,要的就是「一个字节都没动」)。
bool sameSegments(const std::vector<scvb::state::Segment>& a, const std::vector<scvb::state::Segment>& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].t0 != b[i].t0 || a[i].t1 != b[i].t1 || a[i].pan != b[i].pan || a[i].volDb != b[i].volDb ||
            a[i].flags != b[i].flags)
            return false;
    }
    return true;
}

std::vector<scvb::state::Segment> segmentsOfTrack(ScvbOutputAudioProcessor& out, int ch)
{
    const auto crvs = out.crvsSnapshot();
    return crvs.versions[static_cast<std::size_t>(out.versionActive() - 1)]
        .tracks[static_cast<std::size_t>(ch - 1)]
        .segments;
}

// 冻结位一次性写入(gesture 三段式 = UI 的 toggleFreeze 同款)。
void setFreezeBits(ScvbOutputAudioProcessor& out, int ch, int bits)
{
    auto* p = out.getAPVTS().getParameter(scvb::params::freezeId(out.versionActive(), ch));
    REQUIRE(p != nullptr);
    p->beginChangeGesture();
    p->setValueNotifyingHost(p->convertTo0to1(static_cast<float>(bits)));
    p->endChangeGesture();
    juce::MessageManager::getInstance()->runDispatchLoopUntil(120);
}

float paramValueOf(ScvbOutputAudioProcessor& out, const juce::String& id)
{
    auto* p = out.getAPVTS().getParameter(id);
    REQUIRE(p != nullptr);
    return p->convertFrom0to1(p->getValue());
}

// 该轨段表是否全是 auto 段(分析产物没被手动值烘焙掉)。
bool allAutoSegments(ScvbOutputAudioProcessor& out, int ch)
{
    const auto segs = segmentsOfTrack(out, ch);
    if (segs.empty())
        return false;
    for (const auto& s : segs)
        if (scvb::state::segmentOrigin(s.flags) != scvb::state::SegmentOrigin::Auto)
            return false;
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// [J85] 核心断言:**冻结期间 crvsSnapshot 段表不被改写**。修的就是这一条。
// 顺带守住 J85 ⑤:手动接管(非冻结)那条通道原样写曲线,一个字都没改。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J85:冻结中调整只落参数面,段表逐字节不变", "[host][t37][v53][J85]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const int v = r.out.versionActive();
    int replaced = 0;
    int replacedLocked = 0;

    // —— 通道②(不受本次改动影响):未冻结 = 用户主动接管手动 → 照旧写曲线真身 ——
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -40.0f, replaced, replacedLocked));
    {
        const auto segs = segmentsOfTrack(r.out, kTestChannel);
        REQUIRE(segs.size() == 1);
        CHECK(segs.front().pan == -40.0f); // 接管通道确实写进了曲线
        CHECK(scvb::state::segmentOrigin(segs.front().flags) == scvb::state::SegmentOrigin::UserEdited);
    }

    // —— 通道①:冻结 pan 维后再调 —— 只许动参数面 ——
    setFreezeBits(r.out, kTestChannel, 1); // bit0 = pan
    const auto before = segmentsOfTrack(r.out, kTestChannel);

    replaced = -1;
    replacedLocked = -1;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 70.0f, replaced, replacedLocked));

    // ★ 核心:段表逐字节不变(修复前这里被整表换成 pan=70 的常值段)。
    CHECK(sameSegments(segmentsOfTrack(r.out, kTestChannel), before));
    // 没替换任何段就得如实回 0(UI 的一次性确认条按这两个数报计数)。
    CHECK(replaced == 0);
    CHECK(replacedLocked == 0);
    // 值落在冻结维度真正会被读的那个平面上。
    CHECK(paramValueOf(r.out, scvb::params::panId(v, kTestChannel)) == Catch::Approx(70.0f).margin(0.01));

    // 冻结是**逐维**的:pan 冻着,vol 没冻 → vol 仍走接管通道写曲线,且不冲掉 pan 那一维。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -9.0f, replaced, replacedLocked));
    {
        const auto segs = segmentsOfTrack(r.out, kTestChannel);
        REQUIRE(segs.size() == 1);
        CHECK(segs.front().volDb == -9.0f);
        CHECK(segs.front().pan == -40.0f); // 段表里的 pan 仍是接管时那个值(T37 D 族口径)
        CHECK(replaced == 1); // 这一路确实替换了 1 段,如实回报
    }
    CHECK(paramValueOf(r.out, scvb::params::volId(v, kTestChannel)) == Catch::Approx(-9.0f).margin(0.01));

    // 冻结通道不建段,值域钳制也得照 §1.16 的 value 域执行(不能靠建段函数顺手夹)。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 999.0f, replaced, replacedLocked));
    CHECK(paramValueOf(r.out, scvb::params::panId(v, kTestChannel)) == Catch::Approx(100.0f).margin(0.01));

    // 非有限值绝不许穿进参数面(#106 复审重要4):冻结维度上它就是 DspArbiter 的音频目标值,
    // NaN 进去等于整条总线出 NaN。桥面另有 badArg 拒绝,这里断的是 native 兜底那一层。
    const float nan = std::numeric_limits<float>::quiet_NaN();
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, nan, replaced, replacedLocked));
    const float panAfterNan = paramValueOf(r.out, scvb::params::panId(v, kTestChannel));
    CHECK(std::isfinite(panAfterNan));
    CHECK(panAfterNan == Catch::Approx(0.0f).margin(0.01)); // 回中性值(pan 居中)
    r.runBlocks(20, 0.5f);
    const auto meters = r.out.meterSnapshot();
    CHECK(std::isfinite(meters.busPeak[0])); // 总线没被污染
    CHECK(std::isfinite(meters.busPeak[1]));
}

// ---------------------------------------------------------------------------
// [J85] ②preview + ③解冻即回曲线:引擎权威下冻结维度播冻结静态值(= 写入自动化前的
// preview),解冻后立刻回到**曲线采样值**并随时间运动(两个不同 tSec 取到两个不同的值 ——
// 常值段是取不出这个差的,这一条就是「不残留常值段」的听感证据)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J85:解冻回引擎曲线,输出随时间运动(不残留常值段)", "[host][t37][v53][J85]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true); // 引擎权威(ARMED/PRINT)

    const int v = r.out.versionActive();
    int replaced = 0;
    int replacedLocked = 0;

    // 造一条**随时间变化**的曲线:先接管出一条全时限常值段,再切成两段、两段给相反的 pan。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -100.0f, replaced, replacedLocked));
    scvb::state::SegmentEditArgs split;
    split.op = scvb::state::SegmentEditOp::Split;
    split.segIdx = 0;
    split.tSamples = static_cast<std::int64_t>(5.0 * kSr);
    REQUIRE(r.out.editSegment(kTestChannel - 1, split) == scvb::state::SegmentEditResult::Ok);
    for (int i = 0; i < 2; ++i)
    {
        scvb::state::SegmentEditArgs sv;
        sv.op = scvb::state::SegmentEditOp::SetValues;
        sv.segIdx = i;
        sv.hasPan = true;
        sv.pan = (i == 0) ? -100.0f : 100.0f; // 前段硬左、后段硬右
        REQUIRE(r.out.editSegment(kTestChannel - 1, sv) == scvb::state::SegmentEditResult::Ok);
    }
    REQUIRE(segmentsOfTrack(r.out, kTestChannel).size() == 2);

    // 总线 L/R 比:>1 = 偏左,<1 = 偏右(本组只有这一条 Input)。
    const auto balanceAt = [&r](double tSec) {
        r.ph.timeSamples = static_cast<std::int64_t>(tSec * kSr);
        r.runBlocks(40, 0.5f); // 走过切换斜坡
        float l = 0.0f;
        float rr = 0.0f;
        for (int i = 0; i < 12; ++i)
        {
            r.runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/4);
            const auto m = r.out.meterSnapshot();
            l = std::max(l, m.busPeak[0]);
            rr = std::max(rr, m.busPeak[1]);
        }
        REQUIRE(l > 0.0f);
        REQUIRE(rr > 0.0f);
        return l / rr;
    };

    // 前置:未冻结时曲线说了算 —— 前段偏左、后段偏右,两个 tSec 取到两个不同的值。
    const float leftEarly = balanceAt(2.0);
    const float rightLate = balanceAt(8.0);
    REQUIRE(leftEarly > 1.2f);
    REQUIRE(rightLate < 0.83f);

    // —— ② 冻结 pan 并调到居中:引擎权威下必须**立刻**播这个冻结静态值(preview 成立)——
    setFreezeBits(r.out, kTestChannel, 1);
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 0.0f, replaced, replacedLocked));
    CHECK(paramValueOf(r.out, scvb::params::panId(v, kTestChannel)) == Catch::Approx(0.0f).margin(0.01));
    const float frozenEarly = balanceAt(2.0);
    const float frozenLate = balanceAt(8.0);
    CHECK(frozenEarly == Catch::Approx(1.0f).margin(0.15)); // 冻结值居中 → 两声道等量
    CHECK(frozenLate == Catch::Approx(1.0f).margin(0.15)); // 且**与时间无关**(冻结 = 平直线)

    // 居中值单独一条断不出「参数面被按什么值域读」:pan=0 归一化后是 0.5,若 DspArbiter 误把
    // 归一化值当工程值读,0.5 仍然≈居中,断言照样绿(#106 复审建议)。所以再取两个**非居中**
    // 的冻结值走完整 DSP 链,按 equal-power + dual-pan 解析值对拍:
    //   stereo 源、width=100 → 子声像 = clamp(pan∓100);两路子声像增益叠加后
    //   pan=+70 → L/R ≈ 0.8526/1.5225 ≈ 0.56;pan=−70 → 镜像 ≈ 1.79。
    // 若参数被当成归一化值读(+70 → 0.85),L/R 会是 ≈0.99 —— 与 0.56 差着一个数量级的判据。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 70.0f, replaced, replacedLocked));
    const float frozenRight = balanceAt(2.0);
    CHECK(frozenRight < 0.75f); // 明显偏右(解析值 0.56)
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -70.0f, replaced, replacedLocked));
    const float frozenLeft = balanceAt(2.0);
    CHECK(frozenLeft > 1.33f); // 明显偏左(解析值 1.79)
    CHECK(frozenLeft > frozenRight * 2.0f); // 两个冻结静态值真的推动了声像,不是同一个数

    // 回到居中,免得下一段解冻断言把「冻结值恰好也偏左」当成曲线在动。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 0.0f, replaced, replacedLocked));

    // —— ③ 解冻:立刻回到曲线采样值,并随时间运动 ——
    setFreezeBits(r.out, kTestChannel, 0);
    const float thawedEarly = balanceAt(2.0);
    const float thawedLate = balanceAt(8.0);
    // 修复前:曲线已被冻结中那次调整整表烘焙成 pan=0 的常值段 → 这两个数都还是 1.0(居中),
    // 而且再也回不来 —— 这正是用户现场的「解冻后 pan 永远停在冻结时的值」。
    CHECK(thawedEarly > 1.2f);
    CHECK(thawedLate < 0.83f);
    CHECK(thawedEarly > thawedLate * 1.5f); // 两个 tSec 取到两个不同的值 = 曲线在动,不是常值

    // 段表也得是原来那两段:冻结那一轮一个字节都没往里写。
    const auto segs = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(segs.size() == 2);
    CHECK(segs[0].pan == -100.0f);
    CHECK(segs[1].pan == 100.0f);
}

// ---------------------------------------------------------------------------
// [J131] / SL-180:**未冻结**轨拖音量卡箍(手动接管通道)只把 vol 固定为常值,pan 曲线逐段保留。
//
// 修复前 `setTrackManual` 把段表整表换成「单段全时限常值、另一维从首段继承」—— 拖一下音量,
// 整条 pan 曲线被压成首段那个 pan(前段硬左、后段硬右的曲线变成全程硬左)。
// 镜像(拖 pan 卡箍压平 vol 曲线)走的是同一个函数的另一支,一并钉住。
//
// 夹具:空表接管 → 切成两段 → 两段 pan / vol 各不相同(与 HOST J85 解冻用例同一造法)。
// 删除式:把 `makeManualDimSegments` 非空表那一支改回「压成单段、另一维取首段」⇒
// ① 的 `size() == 2` 与逐段 pan 两格、② 的听感「后段偏右」、③ 的逐段 vol 两格一起红。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-180:未冻结拖音量卡箍只固定 vol,pan 曲线逐段保留(镜像同款)", "[host][t37][manual][SL180]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true); // 引擎权威:曲线真身驱动 DSP(听感格要它)

    const int v = r.out.versionActive();
    int replaced = 0;
    int replacedLocked = 0;

    // 造一条两维都随时间变化的曲线。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -100.0f, replaced, replacedLocked));
    scvb::state::SegmentEditArgs split;
    split.op = scvb::state::SegmentEditOp::Split;
    split.segIdx = 0;
    split.tSamples = static_cast<std::int64_t>(5.0 * kSr);
    REQUIRE(r.out.editSegment(kTestChannel - 1, split) == scvb::state::SegmentEditResult::Ok);
    for (int i = 0; i < 2; ++i)
    {
        scvb::state::SegmentEditArgs sv;
        sv.op = scvb::state::SegmentEditOp::SetValues;
        sv.segIdx = i;
        sv.hasPan = true;
        sv.pan = (i == 0) ? -100.0f : 100.0f; // 前段硬左、后段硬右
        sv.hasVol = true;
        sv.volDb = (i == 0) ? -6.0f : 3.0f;
        REQUIRE(r.out.editSegment(kTestChannel - 1, sv) == scvb::state::SegmentEditResult::Ok);
    }
    const auto before = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(before.size() == 2);
    REQUIRE(before[0].pan != before[1].pan); // 前置:pan 确实是一条曲线,不是常值(否则下面空绿)
    REQUIRE(before[0].volDb != before[1].volDb);

    // —— ① 拖音量卡箍:vol 未冻结 ⇒ 手动接管通道 ——
    setFreezeBits(r.out, kTestChannel, 0);
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -9.0f, replaced, replacedLocked));
    const auto afterVol = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(afterVol.size() == 2); // ← 修复前 1(整表压成单段)
    for (std::size_t i = 0; i < afterVol.size(); ++i)
    {
        CHECK(afterVol[i].pan == before[i].pan); // ← 修复前两段都是 -100(后段那格红)
        CHECK(afterVol[i].t0 == before[i].t0);
        CHECK(afterVol[i].t1 == before[i].t1);
        CHECK(afterVol[i].volDb == -9.0f); // vol 维 = 常值
        CHECK(scvb::state::segmentOrigin(afterVol[i].flags) == scvb::state::SegmentOrigin::UserEdited);
        CHECK_FALSE(scvb::state::segmentLocked(afterVol[i].flags));
        // [SL-548 / J162] 只置被拖那一维的手动位(夹具两段来自 set_values,本来没有位)。
        CHECK((afterVol[i].flags & scvb::state::kSegmentManualMask) == scvb::state::kSegmentManualVolBit);
    }
    CHECK(replaced == 2); // 如实回报被改写的段数(两段都是 set_values 产物 ⇒ 都锁着)
    CHECK(replacedLocked == 2);
    CHECK(paramValueOf(r.out, scvb::params::volId(v, kTestChannel)) == Catch::Approx(-9.0f).margin(0.01));

    // 读回链(Tab1 分布图 / Monitor 的 panNow 同一份):vol 读成手动常值,pan 仍按播放头读曲线。
    {
        const auto rb = scvb::output::readbackSegsOf(afterVol, /*freezeBits=*/0, /*outputOn=*/true,
                                                     static_cast<std::int64_t>(8.0 * kSr));
        REQUIRE(rb.pan != nullptr);
        REQUIRE(rb.vol != nullptr);
        CHECK(rb.pan->pan == 100.0f); // 播放头在后段 ⇒ 后段的 pan(不是首段的 -100)
        CHECK(rb.vol->volDb == -9.0f);
        CHECK(rb.manual != nullptr); // 行上「手动接管」标仍亮(vol 那一维是手动常值)
        CHECK(scvb::output::manualDimOf(afterVol, /*isPan=*/false) != nullptr);
        CHECK(scvb::output::manualDimOf(afterVol, /*isPan=*/true) == nullptr);
    }

    // —— ② 听感:pan 曲线仍在动(前段偏左、后段偏右)——
    const auto balanceAt = [&r](double tSec) {
        r.ph.timeSamples = static_cast<std::int64_t>(tSec * kSr);
        r.runBlocks(40, 0.5f); // 走过切换斜坡
        float l = 0.0f;
        float rr = 0.0f;
        for (int i = 0; i < 12; ++i)
        {
            r.runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/4);
            const auto m = r.out.meterSnapshot();
            l = std::max(l, m.busPeak[0]);
            rr = std::max(rr, m.busPeak[1]);
        }
        REQUIRE(l > 0.0f);
        REQUIRE(rr > 0.0f);
        return l / rr;
    };
    CHECK(balanceAt(2.0) > 1.2f);
    CHECK(balanceAt(8.0) < 0.83f); // ← 修复前整轨硬左,这里 > 1

    // —— 撤销:一步回到拖之前的两段(段值与 flags 逐字节)——
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kTestChannel), before));
    REQUIRE(r.out.redo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kTestChannel), afterVol));

    // —— ③ 镜像:拖 pan 卡箍(pan 未冻结)⇒ 只固定 pan,vol 维逐段保留 ——
    REQUIRE(r.out.undo()); // 回到两维都是曲线的夹具
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 20.0f, replaced, replacedLocked));
    const auto afterPan = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(afterPan.size() == 2);
    for (std::size_t i = 0; i < afterPan.size(); ++i)
    {
        CHECK(afterPan[i].pan == 20.0f);
        CHECK(afterPan[i].volDb == before[i].volDb); // ← 修复前两段都是 -6(后段那格红)
        CHECK((afterPan[i].flags & scvb::state::kSegmentManualMask) == scvb::state::kSegmentManualPanBit);
    }
}

// ---------------------------------------------------------------------------
// [J85] ④(用户现场后半句):解冻之后**再分析**必须能更新该轨曲线。
// 修复前:冻结中调整烘焙出的是 origin=user_edited 段,普通再分析按 ADR-008 不覆盖它 ——
// 于是「重新分析也不动」。修复后段表始终是 auto,再分析照常重算。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J85:冻结→调整→解冻后,再分析可更新该轨曲线", "[host][t37][v53][J85]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCh = 1;
    constexpr float kFrozenPan = -80.0f;
    REQUIRE(allAutoSegments(r.out, kCh)); // 前置:分析产物全是 auto 段

    // 冻结 pan 维,再在冻结态调一个显眼的值(= 用户现场的操作)。
    setFreezeBits(r.out, kCh, 1);
    int replaced = 0;
    int replacedLocked = 0;
    const auto beforeFreeze = segmentsOfTrack(r.out, kCh);
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, kFrozenPan, replaced, replacedLocked));
    // 分析产物一个字节都不许被烘焙掉(修复前:整表变成单段 user_edited 常值)。
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeFreeze));
    CHECK(allAutoSegments(r.out, kCh));

    // 解冻 → 再分析(**普通**分析,不带 clearManual —— 这正是修复前走不通的那条路)。
    setFreezeBits(r.out, kCh, 0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    CHECK(allAutoSegments(r.out, kCh)); // 仍是 auto:没有 user 段挡着重算
    const double after = r.firstPan(kCh);
    REQUIRE(std::isfinite(after));
    // 修复前:段表恒等于那个手动值(user 段被 ADR-008 保留下来),这里永远是 −80。
    CHECK(std::abs(after - static_cast<double>(kFrozenPan)) > 1.0);
}

// ===========================================================================
// v5.4 实测 SL-189 定谳组:「引擎驱动」档到底有没有无视宿主自动化。
//
// 用户现场:「选择跟随引擎模式后,所有声音依旧完全依照自动化来走,而不是根据冻结的数值
// 或者引擎的变化(在手动调整偏离引擎之后)」。
//
// 嫌疑面是「输出开关 → processBlock 的 engineAuthority 实参」这条线断了(恒 false / 被覆盖 /
// 根本没接)。本组不猜,把**同一份宿主自动化**灌进四种配置里对拍 —— 输入逐字节相同,只有
// 档位 / 冻结位不同,所以任何一条的结果都不可能是「凑巧总是读同一个面」:
//   ① 引擎驱动 + 未冻结 → 总线跟**曲线**(自动化写的是曲线的镜像值,跟错了立刻看得出来);
//   ①b 同上,但最后几块**不泵消息循环** —— 打印器的 25Hz Timer 一次都不触发,参数面上
//      就只剩自动化那个值(用例当场读回来对拍),总线仍须偏左 ⇒ 排除「其实是打印器把
//      曲线值又写回参数、DSP 读的还是参数面」这条替代解释;
//   ② 引擎驱动 + 冻结 pan → 总线跟**参数面**(= 宿主自动化。J78 优先级链:宿主自动化 >
//      冻结手动值;打印器对冻结车道只把参数自己的当前值重写成平直线,不采样曲线 —— #68);
//   ③ 跟随宿主(输出开关 OFF)+ 未冻结 → 总线跟**参数面**;
//   ④ 再切回引擎驱动 → 回到曲线(权威能来回切,不是一次性的)。
// ②③ 同时也是 ① 的反向验证:把 engineAuthority 实参改成恒 false,①①b④ 立刻红;改成恒 true,
// ③ 立刻红;把仲裁里的 freeze 分支删掉,② 立刻红。没有哪一个恒定实参能让四条同时绿。
//
// 判据一律取**总线 L/R 峰值比**(真实音频,不看中间量):>1 偏左,<1 偏右。
// 曲线取「全时限常值」而不是分段曲线:本组要断的是「读哪个面」,时间维已由 J85 那组
// 覆盖;不设时间分界就不必跳播放头 —— 大跨度跳播放头会让该轨短暂掉出注入集,量到的静音
// 与「权威读错了」在判据上长得一模一样。
// ===========================================================================
TEST_CASE("HOST SL-189:引擎驱动档下未冻结维度无视宿主自动化,冻结维度让位给它", "[host][t37][v54][SL189]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true); // 引擎驱动(ARMED/PRINT)

    // waitUntilInjected 只保证 claim + 心跳新鲜;[J32] 的 200ms 注入延迟与首块环数据还要再等。
    // 每次改开关 / 冻结位都要在消息线程 runDispatchLoopUntil,那段时间一个音频块都不跑,该轨
    // 会短暂掉出注入集 —— 掉出去时总线是直通静音,和「权威读错了」在电平判据上无法区分。
    // 所以每次状态变更后都先等它真的回来。不等的话整组在**进程里第一个跑**时必红、跟在别的
    // 用例后面又必绿,假绿假红都不要。
    const auto settle = [&r] {
        for (int i = 0; i < 60 && r.out.meterSnapshot().busPeak[0] <= 0.0f; ++i)
        {
            r.runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/8);
        }
        REQUIRE(r.out.meterSnapshot().busPeak[0] > 0.0f);
    };
    settle();

    const int v = r.out.versionActive();
    int replaced = 0;
    int replacedLocked = 0;

    // 曲线真身 = 全时限常值(手动接管通道,J85 ⑤:未冻结的 setTrackManual 照旧写曲线)。
    // 它同时把参数面也写成同一个值 —— 下面的「自动化」再把参数顶成镜像值,两个面就彻底岔开了。
    // 取 ∓70 而不是 ∓100:硬左会让右声道恒 0,L/R 比就成了除零,判据反而不成立。
    // stereo 源 + width=100 → 子声像 = clamp(pan∓100),解析比:pan=−70 → L/R≈1.79,+70 → ≈0.56。
    constexpr float kCurvePan = -70.0f; // 曲线:偏左
    static constexpr float kAutomatedPan = 70.0f; // 宿主已录自动化:偏右,与曲线镜像(static:lambda 里不必捕获)
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, kCurvePan, replaced, replacedLocked));
    REQUIRE(segmentsOfTrack(r.out, kTestChannel).size() == 1);
    CHECK(segmentsOfTrack(r.out, kTestChannel).front().pan == kCurvePan);

    auto* panParam = r.out.getAPVTS().getParameter(scvb::params::panId(v, kTestChannel));
    REQUIRE(panParam != nullptr);

    // 模拟宿主自动化 Read 档把已录值顶进参数。包 gesture 的理由同 setTrackManual 头注:
    // 裸写在 Read 档宿主上会被当场顶回去。
    const auto writeAutomation = [panParam] {
        panParam->beginChangeGesture();
        panParam->setValueNotifyingHost(panParam->convertTo0to1(kAutomatedPan));
        panParam->endChangeGesture();
    };

    // 量一段总线 L/R 峰值比。pumpMessages=false 的那档**全程不泵消息循环** —— 打印器的 25Hz
    // Timer 在那几十块里一次都不会触发,参数面上就只剩自动化写进去的值。
    const auto balanceUnderAutomation = [&r, &writeAutomation](bool pumpMessages) {
        writeAutomation();
        if (pumpMessages)
        {
            r.runBlocks(40, 0.5f); // 走过 30ms 切换斜坡 + 10ms 常规斜坡
        }
        else
        {
            r.runBlocks(16, 0.5f, /*pumpEveryN=*/0);
        }

        float l = 0.0f;
        float rr = 0.0f;
        for (int i = 0; i < 12; ++i)
        {
            if (pumpMessages)
            {
                writeAutomation();
                r.runBlocks(4, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/4);
            }
            else
            {
                r.runBlocks(4, 0.5f, /*pumpEveryN=*/0);
            }
            const auto m = r.out.meterSnapshot();
            l = std::max(l, m.busPeak[0]);
            rr = std::max(rr, m.busPeak[1]);
        }
        REQUIRE(l > 0.0f);
        REQUIRE(rr > 0.0f);
        return l / rr;
    };

    // —— ① 引擎驱动 + 未冻结:自动化说偏右,曲线说偏左,总线必须偏左 ——
    const float engine = balanceUnderAutomation(/*pumpMessages=*/true);
    CHECK(engine > 1.33f); // 用户现场的现象若成立,这一条就是红的(解析值 1.79)

    // —— ①b 排除「打印器把曲线值写回了参数、DSP 读的还是参数面」——
    const float engineNoPump = balanceUnderAutomation(/*pumpMessages=*/false);
    // 这几十块里没有任何 [M] 侧代码跑过,参数面就是自动化那个值 —— 当场读回来钉住。
    CHECK(paramValueOf(r.out, scvb::params::panId(v, kTestChannel)) == Catch::Approx(kAutomatedPan).margin(0.01));
    CHECK(engineNoPump > 1.33f); // 参数偏右、总线偏左 ⇒ 未冻结维度读的确实不是参数面

    // —— ② 引擎驱动 + 冻结 pan:同一份自动化,现在必须**跟得上**(J78 优先级链)——
    setFreezeBits(r.out, kTestChannel, 1); // bit0 = pan
    settle();
    const float frozen = balanceUnderAutomation(/*pumpMessages=*/true);
    CHECK(frozen < 0.75f); // 曲线仍是偏左,总线却偏右 ⇒ 冻结维度读的是参数面(解析值 0.56)
    CHECK(frozen < engine * 0.5f); // 输入一样、只有 freeze 位不同 ⇒ 双源分叉是真的在分叉

    // —— ③ 跟随宿主(输出开关 OFF)+ 未冻结:回到参数面权威 ——
    setFreezeBits(r.out, kTestChannel, 0);
    r.out.setOutputEnabled(false);
    settle();
    const float follow = balanceUnderAutomation(/*pumpMessages=*/true);
    CHECK(follow < 0.75f); // 曲线仍是偏左,总线偏右 ⇒ 开关真的切换了权威
    CHECK(follow < engine * 0.5f);

    // —— ④ 再切回引擎驱动:同一实例、同一份自动化,权威必须能切回去 ——
    r.out.setOutputEnabled(true);
    settle();
    const float backToEngine = balanceUnderAutomation(/*pumpMessages=*/true);
    CHECK(backToEngine > 1.33f);
    CHECK(backToEngine > follow * 2.0f);
}

// ===========================================================================
// [SL-187] setTrackManual 的参数面写入必须带**自写标记**(§3.5 层 2)。
//
// `v{v}_t{t:02d}_pan/_vol` 是打印车道参数,HostEchoListener 挂在 APVTS 上。不置自写位,
// 我们自己这次写入会走到层 1b —— 在引擎权威(ARMED/PRINT)下被当成「宿主自动化正在回写」
// 记进 host echo,`hostEchoActive()` 随即真 600ms,`emitParams` 带 `hostEcho:true`,
// UI 把用户**刚拖完**的那个旋钮灰显掉,提示语还写着「宿主在驱动这条车道」。
// 冻结通道与手动接管通道每一次拖拽都命中(用户 v5.5 必遇)。
//
// 三段断言缺一不可:两条通道各自不得被记 + **对照组**(真正的宿主写入仍然要被记)——
// 少了对照组,把整个 host echo shield 拆掉也能让前两条绿。
// ===========================================================================
TEST_CASE("HOST SL-187:setTrackManual 的自写不得被记成 hostEcho", "[host][t37][v55][SL187]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true); // 引擎权威:层 1b 才是活的(Follow 档不记 host echo)
    r.runBlocks(40, 0.5f);
    Rig::pumpMessages(120); // 等 timerCallback 把 mode 推给打印器

    auto& printer = r.out.getPrinter();
    const int v = r.out.versionActive();
    int replaced = 0;
    int replacedLocked = 0;

    // 前置:此刻没有 host echo(否则下面断言的「没被记」证明不了什么)。
    REQUIRE_FALSE(printer.hostEchoActive());
    const int baseline = printer.hostEchoCount();

    // —— 通道①:冻结中调整 ——
    setFreezeBits(r.out, kTestChannel, 1);
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 55.0f, replaced, replacedLocked));
    CHECK(printer.hostEchoCount() == baseline); // ★ 自写不进 host echo 计数
    CHECK_FALSE(printer.hostEchoActive()); // ★ UI 灰显的直接判据
    // 值确实落到参数面了(别让「没记 hostEcho」是因为压根没写成)。
    CHECK(paramValueOf(r.out, scvb::params::panId(v, kTestChannel)) == Catch::Approx(55.0f).margin(0.01));

    // —— 通道②:未冻结的手动接管 ——
    setFreezeBits(r.out, kTestChannel, 0);
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -6.0f, replaced, replacedLocked));
    CHECK(printer.hostEchoCount() == baseline);
    CHECK_FALSE(printer.hostEchoActive());
    CHECK(paramValueOf(r.out, scvb::params::volId(v, kTestChannel)) == Catch::Approx(-6.0f).margin(0.01));

    // —— 对照组:**真正的**宿主写入(不带自写标记)必须照常被记 ——
    // 这一条保证上面两条不是「shield 整个坏了」换来的绿。
    auto* volP = r.out.getAPVTS().getParameter(scvb::params::volId(v, kTestChannel));
    REQUIRE(volP != nullptr);
    volP->setValueNotifyingHost(volP->convertTo0to1(-12.0f));
    Rig::pumpMessages(20);
    CHECK(printer.hostEchoCount() > baseline);
    CHECK(printer.hostEchoActive());
}

// ===========================================================================
// [SL-188] PR #111 复审【重要】:J85 的「解冻即回引擎分析曲线」在**跨维度**这条路上不成立。
//
// 改前手动接管通道走 `track.segments.assign(1, seg)` —— **整表**换成一段常值,另一维的值只从
// 首段继承。于是「分析出 N 段 → 冻 pan 调值 → 拖 vol(未冻结,接管)」之后,pan 那一维的
// 分析曲线连带被拍平,解冻 pan 读到的仍是常值段,普通再分析按 ADR-008 不覆盖 user 段。
// 症状与 v5.3 A2 现场逐字相同,只是入口从 pan 换成了 vol。
//
// 本用例原先把「会被压平」钉成现行语义(J85 ⑤ 明令不动,留给用户裁;SL-180)。
// **[J131](用户 2026-09-28)裁定改**:只固定被拖的那一维,另一维保留原曲线 —— 本用例随之改成
// 钉「不再压平」(与 `HOST SL-180` 互补:那条从手编两段出发、带听感;本条从**多段 auto 表**出发,
// 经过「冻 pan → 拖 vol → 解冻」这条真实路径)。
//
// 已有的 `HOST J85:冻结中调整只落参数面` 那条跨维断言是从单段表出发的,盖不住多段这一半。
// ===========================================================================
TEST_CASE("HOST SL-188:多段 auto 表上拖未冻结 vol 不再压平 pan([J131])", "[host][t37][v55][SL188][SL180]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采一段足够长的有声/静音交替素材,再**分两个范围各分析一次** —— 这是本 harness 里
    // 拿到「多段 auto 表」的可靠办法(单次全范围分析通常只产出一段;R6 用例同款手法)。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 10; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 4.0);

    const auto runAnalysis = [&r](double a, double b, bool clearManual) {
        REQUIRE(r.out.startAnalysis(0, a, b, clearManual).ok);
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };

    const double half = coveredS * 0.5;
    runAnalysis(half, coveredS, /*clearManual=*/false);
    runAnalysis(0.0, half, /*clearManual=*/false);

    const auto before = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(before.size() >= 2); // 前置:确实是**多段** auto 曲线,不是单段
    REQUIRE(allAutoSegments(r.out, kTestChannel));

    // 冻 pan 并调值 —— [J85] 这一步不碰曲线(已由 J85 用例守住,这里只做前置)。
    setFreezeBits(r.out, kTestChannel, 1);
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, -80.0f, replaced, replacedLocked));
    REQUIRE(sameSegments(segmentsOfTrack(r.out, kTestChannel), before));

    // 拖 **vol**(该维未冻结 → 走手动接管通道)。
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -6.0f, replaced, replacedLocked));

    // ★ [J131] 起的语义:只有 vol 那一维被固定,**pan 那一维的分析曲线逐段保留**(段数、边界、每段 pan)。
    // ⚠ 本夹具来自单声源分析,各段 pan 实际相同(#302 第 2 轮删除式 ND5:「保留边界、另一维压成首段值」
    // 注入下本例不红)。所以本例守的是段数与边界;「另一维逐段保留」由 `HOST SL-180`(两段 pan 相反)守。
    const auto after = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE(after.size() == before.size()); // ← 改前 1(整表换成单段)
    for (std::size_t i = 0; i < after.size(); ++i)
    {
        CHECK(scvb::state::segmentOrigin(after[i].flags) == scvb::state::SegmentOrigin::UserEdited);
        CHECK(after[i].volDb == -6.0f);
        CHECK(after[i].pan == before[i].pan); // ← 改前:全部是首段的 pan
        CHECK(after[i].t0 == before[i].t0);
        CHECK(after[i].t1 == before[i].t1);
    }
    CHECK(replaced == static_cast<int>(before.size())); // 如实回报改写了多少段
    // [SL-548 / J162] 本夹具各段 pan 相同(见上 ⚠)—— 正是「按值推断」会把 pan 一并判成手动常值的
    // 形状(#302 已知近似)。显式标记下只有被拖的 vol 那一维算手动;确定性的判别格在 HOST SL-548。
    CHECK(scvb::output::manualDimOf(after, /*isPan=*/false) != nullptr);
    CHECK(scvb::output::manualDimOf(after, /*isPan=*/true) == nullptr);

    // 于是解冻 pan 之后,pan 仍是那条分析曲线(段表没被这次拖 vol 压平)。
    setFreezeBits(r.out, kTestChannel, 0);
    CHECK(segmentsOfTrack(r.out, kTestChannel).size() == before.size());

    // 出口仍在:重新识别(含手动段)能把它清掉,段表回到 auto(与 HOST P0-3 同一条链路)。
    runAnalysis(0.0, coveredS, /*clearManual=*/true);
    CHECK(allAutoSegments(r.out, kTestChannel));
    // [SL-548 / J162] 重分析产出的段不带手动位 ⇒ 「手动接管」标熄灭(不是只把 origin 洗回 auto)。
    {
        const std::vector<scvb::state::Segment> cleared = segmentsOfTrack(r.out, kTestChannel);
        for (const auto& s : cleared)
        {
            CHECK((s.flags & scvb::state::kSegmentManualMask) == 0u);
        }
        CHECK(scvb::output::manualConstantOf(cleared) == nullptr);
    }
}

// ===========================================================================
// [SL-202] v5.5 实测 P1 回归:冻结一轨 pan → 调整 → 解冻,pan 落**正中**,而且**其他轨也有落正中的**;
// 选中该轨「重新分析选区」无效,只有全量分析才恢复。
//
// 「正中」这个词是本卡最硬的线索:它不是指派算法会给出的值,而是 `DspArbiter` 在
// **曲线指针为空**时的默认(`DspArbiter.cpp` 引擎权威分支:`src.curve != nullptr ? panAt(t) : 0.0f`)。
// 而曲线指针只在一个地方被置空 —— `rebuildAllCurves()` 里 `src.empty() → setCurve(v, t, nullptr)`。
// 所以「pan 正中」等价于「**该轨段表被清空了**」,判据不该看音频(三轨混音的 L/R 比读不准),
// 要直接看 `authority().activeCurves()[t]` 是不是 nullptr —— 那是这条因果链的正下方。
//
// 下面按用户的真实路径逐步复现,每一步都对**全部三轨**的段表与曲线指针拍照对拍,
// 谁在哪一步把段表清掉就当场落到那一步的断言上。
// ===========================================================================
namespace
{
// 该轨当前的活动曲线指针(空 = DspArbiter 会给正中 0)。
const scvb::CurveEvaluator* activeCurveOf(ScvbOutputAudioProcessor& out, int ch)
{
    return out.authority().activeCurves()[static_cast<std::size_t>(ch - 1)];
}

// 全部三轨的「段数 + 曲线在不在」快照,便于一次性对拍。
struct TrackShot
{
    std::size_t segCount = 0;
    bool hasCurve = false;
};

std::array<TrackShot, 3> shotOf(ScvbOutputAudioProcessor& out)
{
    std::array<TrackShot, 3> s{};
    for (int ch = 1; ch <= 3; ++ch)
    {
        s[static_cast<std::size_t>(ch - 1)].segCount = segmentsOfTrack(out, ch).size();
        s[static_cast<std::size_t>(ch - 1)].hasCurve = activeCurveOf(out, ch) != nullptr;
    }
    return s;
}
} // namespace

TEST_CASE("HOST SL-202:冻结→调整→解冻,本轨与他轨曲线都不得被清空", "[host][t37][v55][SL202]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCh = 1;

    // 前置:三轨都有分析产物,曲线都在。
    const auto before = shotOf(r.out);
    for (int ch = 1; ch <= 3; ++ch)
    {
        INFO("track " << ch);
        REQUIRE(before[static_cast<std::size_t>(ch - 1)].segCount > 0);
        REQUIRE(before[static_cast<std::size_t>(ch - 1)].hasCurve);
    }
    const auto beforeSegs = segmentsOfTrack(r.out, kCh);
    const double analysedPan = r.firstPan(kCh);
    REQUIRE(std::isfinite(analysedPan));

    // ① 冻结该轨 pan。冻结本身**不得**触碰任何轨的段表(嫌疑 b:冻结按钮链路里有清段动作)。
    setFreezeBits(r.out, kCh, 1);
    MonoMultiRig::pump(120);
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeSegs));
    for (int ch = 1; ch <= 3; ++ch)
    {
        INFO("freeze step, track " << ch);
        CHECK(activeCurveOf(r.out, ch) != nullptr);
    }

    // ② 冻结态调整(J85:只落参数面)。同样不得触碰段表。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, -80.0f, replaced, replacedLocked));
    MonoMultiRig::pump(120);
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeSegs));

    // ③ 解冻。曲线本来就没被动过,这一步不需要任何恢复动作(J85 ③)。
    setFreezeBits(r.out, kCh, 0);
    MonoMultiRig::pump(200);

    // ★ 核心断言组:解冻后 —— 本轨曲线仍在、段表逐字节不变、pan 回到分析值(不是正中 0)。
    {
        const auto* curve = activeCurveOf(r.out, kCh);
        REQUIRE(curve != nullptr); // ← 空曲线正是「正中」的来源
        CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeSegs));
        CHECK(r.firstPan(kCh) == Catch::Approx(analysedPan));
        // 曲线在该段中点采样应等于分析值,而不是 0(正中)。
        const double sr = r.out.sampleRate();
        REQUIRE(sr > 0.0);
        const double midSec =
            (static_cast<double>(beforeSegs.front().t0) + static_cast<double>(beforeSegs.front().t1)) / (2.0 * sr);
        CHECK(curve->panAt(midSec) == Catch::Approx(analysedPan).margin(0.5));
    }

    // ★ 他轨(嫌疑 ②:多轨曲线被清)。
    const auto after = shotOf(r.out);
    for (int ch = 2; ch <= 3; ++ch)
    {
        INFO("after unfreeze, other track " << ch);
        CHECK(after[static_cast<std::size_t>(ch - 1)].hasCurve);
        CHECK(after[static_cast<std::size_t>(ch - 1)].segCount == before[static_cast<std::size_t>(ch - 1)].segCount);
    }
}

// ---------------------------------------------------------------------------
// [SL-202] 嫌疑 a:#112 让「单轨重新识别」真的发得出去之后,
// analyze({tracksMask}, {clearManual:true}) 会不会波及**他轨**或**范围外**的段?
// 这是解冻提示条那颗按钮的真实调用(tab-tracks.js:1230),用户解冻后最可能点的就是它。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-202:单轨 clearManual 重新识别不得动他轨段表", "[host][t37][v55][SL202]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCh = 1;
    const auto beforeCh2 = segmentsOfTrack(r.out, 2);
    const auto beforeCh3 = segmentsOfTrack(r.out, 3);
    REQUIRE(beforeCh2.size() > 0);
    REQUIRE(beforeCh3.size() > 0);

    // 冻结 + 调整 + 解冻,再走一次「单轨重新识别」(mask 只含该轨,clearManual=true)。
    setFreezeBits(r.out, kCh, 1);
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, -80.0f, replaced, replacedLocked));
    setFreezeBits(r.out, kCh, 0);

    // [SL-393] 掩码**内外**各留一个冻结位,给下面那对断言当正反对照。
    // 计算集放宽之后,`clearManual` 清 freeze 的那个循环会看见上下文轨(它们现在也
    // `anyCovered`),不按写回集筛就会把**别人的**冻结一并解掉 —— 那是带 gesture 的
    // 用户参数面写入,而用户只点了「恢复这一段」。
    setFreezeBits(r.out, kCh, 1); // 掩码内:本轮该被清成 0
    setFreezeBits(r.out, 2, 1); // 掩码外:一位都不许动
    MonoMultiRig::pump(120);
    REQUIRE(paramValueOf(r.out, scvb::params::freezeId(r.out.versionActive(), 2)) == Catch::Approx(1.0f));

    const auto accepted = r.out.startAnalysis(static_cast<std::uint16_t>(1u << (kCh - 1)), 0.0, coveredS,
                                              /*clearManual=*/true);
    REQUIRE(accepted.ok); // #112 之后单轨重新识别必须受理得了
    for (int waited = 0; waited < 20000; waited += 50)
    {
        MonoMultiRig::pump(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    // ★ 他轨:段表与曲线一个字节都不许动(局部重分析只对「轨 × 区间」失效,ADR-008 / §4.4)。
    CHECK(sameSegments(segmentsOfTrack(r.out, 2), beforeCh2));
    CHECK(sameSegments(segmentsOfTrack(r.out, 3), beforeCh3));
    CHECK(activeCurveOf(r.out, 2) != nullptr);
    CHECK(activeCurveOf(r.out, 3) != nullptr);
    // 本轨:重算出了 auto 段,曲线在,不是空表。
    CHECK(activeCurveOf(r.out, kCh) != nullptr);
    CHECK(allAutoSegments(r.out, kCh));

    // ★ [SL-393] 冻结位:掩码外原样保留、掩码内被清 —— 一对正反对照。
    // 只断前者会被「一位都没清」蒙混过去(那样 clearManual 的语义反而被收窄了)。
    CHECK(paramValueOf(r.out, scvb::params::freezeId(r.out.versionActive(), 2)) == Catch::Approx(1.0f));
    CHECK(paramValueOf(r.out, scvb::params::freezeId(r.out.versionActive(), kCh)) == Catch::Approx(0.0f));
}

// ---------------------------------------------------------------------------
// [SL-202] 嫌疑 c:「重新分析选区」在真机上无效,而全量分析能恢复。
// 这里用**子范围**跑一次单轨分析,断言它确实改到了该轨在该范围内的段。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-202:选区重分析对该轨生效(不是只有全量才行)", "[host][t37][v55][SL202]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCh = 1;
    const auto before = segmentsOfTrack(r.out, kCh);
    REQUIRE_FALSE(before.empty());

    // 选区 = 后半段;单轨 mask。
    const double half = coveredS * 0.5;
    const auto accepted =
        r.out.startAnalysis(static_cast<std::uint16_t>(1u << (kCh - 1)), half, coveredS, /*clearManual=*/false);
    REQUIRE(accepted.ok); // 受理得了(#112 修的是「不给范围」那一路,这里显式给了范围)
    CHECK(accepted.tracks >= 1); // ★ 影响面里必须有这条轨,否则「选了等于没选」
    for (int waited = 0; waited < 20000; waited += 50)
    {
        MonoMultiRig::pump(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    // ★ 该轨曲线仍在(选区重分析不得把整轨清空 —— 那正是「变正中」的形态)。
    CHECK(activeCurveOf(r.out, kCh) != nullptr);
    CHECK_FALSE(segmentsOfTrack(r.out, kCh).empty());
    // 范围外的段仍在(局部重分析不碰其他区间)。
    const std::int64_t halfSample = static_cast<std::int64_t>(half * r.out.sampleRate());
    bool keptOutside = false;
    for (const auto& sg : before)
    {
        if (sg.t1 <= halfSample)
        {
            keptOutside = true;
            break;
        }
    }
    if (keptOutside)
    {
        bool stillThere = false;
        for (const auto& sg : segmentsOfTrack(r.out, kCh))
        {
            if (sg.t1 <= halfSample)
            {
                stillThere = true;
                break;
            }
        }
        CHECK(stillThere);
    }
}

// ---------------------------------------------------------------------------
// [SL-202] 唯一能**一次清空全部轨**的代码路径:`setStateInformation` 在「没有 CRVS chunk 或
// 解码失败」时会把 `crvsData_` 整个重置成默认(两个版本 × 15 轨全空段表)。
// 段表一空 → `rebuildAllCurves` 给 `setCurve(v,t,nullptr)` → `DspArbiter` 引擎权威分支拿不到曲线
// → 恒 0 = **正中**。用户报的「其他轨也有落正中的」只有这条路径解释得通(finishAnalysis 结构上
// 清不空:`src.empty()` 直接 continue,非空时 dst = src + kept)。
//
// 所以这条链必须有回归守卫:存档往返一旦丢 CRVS,现象与 SL-202 逐字相同。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-202:state 往返必须保住段表(丢 CRVS = 全部轨落正中)", "[host][t37][v55][SL202]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    // 造一个「有冻结位 + 有手动接管段 + 有分析段」的真实工程态,再往返。
    setFreezeBits(r.out, 1, 1);
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(1, /*isPan=*/true, -80.0f, replaced, replacedLocked));
    REQUIRE(r.out.setTrackManual(2, /*isPan=*/false, -6.0f, replaced, replacedLocked)); // 未冻结 → 接管通道写曲线

    std::array<std::vector<scvb::state::Segment>, 3> before;
    for (int ch = 1; ch <= 3; ++ch)
    {
        before[static_cast<std::size_t>(ch - 1)] = segmentsOfTrack(r.out, ch);
        REQUIRE_FALSE(before[static_cast<std::size_t>(ch - 1)].empty());
    }

    // 宿主保存 → 重新灌回(工程重开 / 预设切换 / 插件重建都走这一对)。
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    MonoMultiRig::pump(200);

    // ★ 三轨段表逐字节还在,曲线指针也重建了(不是 nullptr = 不落正中)。
    for (int ch = 1; ch <= 3; ++ch)
    {
        INFO("round-trip track " << ch);
        CHECK(sameSegments(segmentsOfTrack(r.out, ch), before[static_cast<std::size_t>(ch - 1)]));
        CHECK(activeCurveOf(r.out, ch) != nullptr);
    }
}

// ===========================================================================
// [SL-217] `setStateInformation` 的 CRVS 分支**不得静默清空段表**(§7.3 不得静默丢数据)。
//
// 原实现在「无 CRVS chunk」或「CRVS 解码失败」时把 crvsData_ 整个重置成默认 ——
// 两个版本 × 15 轨的段表一次全清,悄无声息。后果不是「少了点东西」:段表一空 →
// rebuildAllCurves 给 setCurve(nullptr) → DspArbiter 引擎权威分支恒 0 → **每条轨的声像都跳正中**,
// 而 UI 上毫无提示。这正是 SL-202 现场「多轨落正中、只有全量分析才恢复」的形态,
// 也是这条链上唯一能**一次清空所有轨**的代码路径。
//
// 宿主给出不含 CRVS 的 blob 是有正当场合的(轨道预设/参数预设只带 PRMS、别的实例的部分状态、
// 旧版本或被裁剪过的工程数据)——「没有信息」不该被读成「删除全部」。
// ===========================================================================
namespace
{
// 从一份完整 blob 里**剥掉** CRVS chunk,模拟「宿主给了一份不含段表的状态」。
// 直接在容器层解开→删→重编,不手搓字节(与生产同一套编解码,免得测的是我自己的假容器)。
std::vector<std::uint8_t> blobWithoutCrvs(const juce::MemoryBlock& src)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    REQUIRE(chunks.find(scvb::state::kFourccCrvs) != nullptr); // 前置:原 blob 确实带 CRVS
    chunks.chunks.erase(
        std::remove_if(chunks.chunks.begin(), chunks.chunks.end(),
                       [](const scvb::state::Chunk& c) { return c.fourcc == scvb::state::kFourccCrvs; }),
        chunks.chunks.end());
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}
} // namespace

TEST_CASE("HOST SL-217:缺 CRVS chunk 的 state 不得清空段表", "[host][t37][v55][SL217]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    std::array<std::vector<scvb::state::Segment>, 3> before;
    for (int ch = 1; ch <= 3; ++ch)
    {
        before[static_cast<std::size_t>(ch - 1)] = segmentsOfTrack(r.out, ch);
        REQUIRE_FALSE(before[static_cast<std::size_t>(ch - 1)].empty());
        REQUIRE(activeCurveOf(r.out, ch) != nullptr);
    }

    juce::MemoryBlock full;
    r.out.getStateInformation(full);
    REQUIRE(full.getSize() > 0);
    const auto stripped = blobWithoutCrvs(full);

    // ★ 灌一份**不含 CRVS** 的 state:段表必须原样保留,曲线必须还在。
    r.out.setStateInformation(stripped.data(), static_cast<int>(stripped.size()));
    MonoMultiRig::pump(200);

    for (int ch = 1; ch <= 3; ++ch)
    {
        INFO("track " << ch);
        CHECK(sameSegments(segmentsOfTrack(r.out, ch), before[static_cast<std::size_t>(ch - 1)]));
        CHECK(activeCurveOf(r.out, ch) != nullptr); // ← 空表会让它变 nullptr = 正中
    }
    // 诊断位:如实标记「这一轮没恢复段真身」(供上桥告警/现场判别)。
    CHECK(r.out.hasCrvsNotRestored());
}

TEST_CASE("HOST SL-217:CRVS 解码失败同样不得清空段表", "[host][t37][v55][SL217]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    const auto before = segmentsOfTrack(r.out, 1);
    REQUIRE_FALSE(before.empty());

    // 把 CRVS chunk 的 payload 换成一段解不开的垃圾(容器本身仍然合法 —— 走的是
    // 「chunk 在、decodeCrvs 失败」那一支,而不是 Corrupt 整体拒载那一支)。
    juce::MemoryBlock full;
    r.out.getStateInformation(full);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    for (auto& c : chunks.chunks)
    {
        if (c.fourcc == scvb::state::kFourccCrvs)
        {
            c.payload.assign(16, std::uint8_t{0xEE}); // 解不开的载荷
        }
    }
    std::vector<std::uint8_t> broken;
    REQUIRE(scvb::state::encodeContainer(chunks, broken));

    r.out.setStateInformation(broken.data(), static_cast<int>(broken.size()));
    MonoMultiRig::pump(200);

    // ★ 段表保留、曲线还在、诊断位置起。
    CHECK(sameSegments(segmentsOfTrack(r.out, 1), before));
    CHECK(activeCurveOf(r.out, 1) != nullptr);
    CHECK(r.out.hasCrvsNotRestored());
}

TEST_CASE("HOST SL-217:正常往返仍照常恢复段表且不置诊断位", "[host][t37][v55][SL217]")
{
    // 对照组:别让「保留」把正常加载也一并跳过了 —— 完整 blob 必须真的把段表换成 blob 里那一份。
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    juce::MemoryBlock full;
    r.out.getStateInformation(full); // 这一份里带着分析结果
    const auto analysed = segmentsOfTrack(r.out, 1);
    REQUIRE_FALSE(analysed.empty());

    // 把段表改掉(手动接管通道改写每段的 pan),再灌回那份 blob:必须被换回分析结果。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(1, /*isPan=*/true, -70.0f, replaced, replacedLocked));
    REQUIRE_FALSE(sameSegments(segmentsOfTrack(r.out, 1), analysed));

    r.out.setStateInformation(full.getData(), static_cast<int>(full.getSize()));
    MonoMultiRig::pump(200);

    CHECK(sameSegments(segmentsOfTrack(r.out, 1), analysed)); // ★ 正常路径照旧生效
    CHECK_FALSE(r.out.hasCrvsNotRestored()); // 诊断位只在真没恢复时才亮
}

// ---------------------------------------------------------------------------
// [SL-217 / SL-202 追查] 宿主在**冻结 gesture 中途**拍 state 快照,CRVS 是否完整?
//
// 统筹的嫌疑:Cubase 这类宿主可能在参数 gesture 期间回写 preset 快照,若那一刻 CRVS
// 不完整,随后回灌就正好命中「缺 CRVS → 清空」那条路。
// 结论(本例钉死):**不成立**。冻结只写 APVTS 参数,压根不碰 crvsData_;
// getStateInformation 持 lifecycleMutex_ 整体编码段真身,gesture 开着与否与它无关。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-217:冻结 gesture 中途取 state,CRVS 仍完整", "[host][t37][v55][SL217]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));
    const auto before = segmentsOfTrack(r.out, 1);
    REQUIRE_FALSE(before.empty());

    // 打开一个**未闭合**的 freeze gesture,并在中途取快照(模拟宿主此刻拍 preset)。
    auto* frz = r.out.getAPVTS().getParameter(scvb::params::freezeId(r.out.versionActive(), 1));
    REQUIRE(frz != nullptr);
    frz->beginChangeGesture();
    frz->setValueNotifyingHost(frz->convertTo0to1(1.0f));

    juce::MemoryBlock mid;
    r.out.getStateInformation(mid); // ← gesture 仍开着
    frz->endChangeGesture();
    MonoMultiRig::pump(120);

    // ★ 这份快照里 CRVS chunk 在、且解得开、且段表就是分析结果。
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(mid.getData()), mid.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    const scvb::state::Chunk* crvs = chunks.find(scvb::state::kFourccCrvs);
    REQUIRE(crvs != nullptr); // ← gesture 中途取的快照**不缺** CRVS
    scvb::state::CrvsData decoded;
    REQUIRE(scvb::state::decodeCrvs(crvs->payload.data(), crvs->payload.size(), decoded));
    CHECK(
        sameSegments(decoded.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[0].segments, before));

    // 回灌这份快照:段表照常恢复,诊断位不亮。
    r.out.setStateInformation(mid.getData(), static_cast<int>(mid.getSize()));
    MonoMultiRig::pump(200);
    CHECK(sameSegments(segmentsOfTrack(r.out, 1), before));
    CHECK_FALSE(r.out.hasCrvsNotRestored());
}

// ---------------------------------------------------------------------------
// [SL-483] 段 pan 为 NaN 的工程:setStateInformation 整份拒载 CRVS,段表与曲线原样。
//
// core 的 STATE-CRVS-4c 钉的是 decodeCrvs 的判据原子;这一格钉**接线**:坏字节从宿主
// 回灌进真 processor 时走的是「CRVS 解不开」那一支(SL-217 的保留旧表 + 诊断位),
// 而不是把 NaN 装进 crvsData_ 再一路进混音。构造坏 blob 用真 codec:先取一份合法
// state,解出 CRVS、往当前版本 ch1 放一段、重编码;坏版本只把那一段的 pan 换成 NaN。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-483:段 pan 为 NaN 的 CRVS 整份拒载,段表与曲线原样", "[host][sl483]")
{
    Rig r;

    juce::MemoryBlock full;
    r.out.getStateInformation(full);
    scvb::state::StateChunks base;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), base).status ==
            scvb::state::StateLoadStatus::Ok);

    const auto blobWithPan = [&](float pan) {
        auto chunks = base;
        bool found = false;
        for (auto& c : chunks.chunks)
        {
            if (c.fourcc != scvb::state::kFourccCrvs)
            {
                continue;
            }
            scvb::state::CrvsData d;
            REQUIRE(scvb::state::decodeCrvs(c.payload.data(), c.payload.size(), d));
            auto& segs = d.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[0].segments;
            segs.clear();
            segs.push_back(scvb::state::Segment{
                0, 480000, pan, -6.0f, scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::UserEdited, false)});
            c.payload.clear();
            REQUIRE(scvb::state::encodeCrvs(d, c.payload));
            found = true;
        }
        REQUIRE(found);
        std::vector<std::uint8_t> blob;
        REQUIRE(scvb::state::encodeContainer(chunks, blob));
        return blob;
    };

    // 前提:合法的那份照常装上(否则下面「原样」比的是空表对空表)。
    const auto good = blobWithPan(30.0f);
    r.out.setStateInformation(good.data(), static_cast<int>(good.size()));
    Rig::pumpMessages(100);
    const auto before = segmentsOfTrack(r.out, 1);
    REQUIRE(before.size() == 1u);
    REQUIRE(before[0].pan == 30.0f);
    REQUIRE_FALSE(r.out.hasCrvsNotRestored());

    const auto bad = blobWithPan(std::numeric_limits<float>::quiet_NaN());
    r.out.setStateInformation(bad.data(), static_cast<int>(bad.size()));
    Rig::pumpMessages(100);

    // ★ 拒载:段表逐字段不变(pan 仍是 30,不是 NaN)、曲线在、诊断位亮。
    CHECK(sameSegments(segmentsOfTrack(r.out, 1), before));
    CHECK(activeCurveOf(r.out, 1) != nullptr);
    CHECK(r.out.hasCrvsNotRestored());
}

// ---------------------------------------------------------------------------
// [SL-524][J122] CRVS 拒载后保存不得用 live 表覆盖原字节。
//
// 缺陷:拒载时 live 表是「保留下来的旧表」(新开实例 = 空表),而保存一律从 live 表重编码 ⇒
// 打开一份段值损坏的工程、什么都不做就保存,用户原来的段表与版本永久丢失。
// 裁定:拒载后保存原样写回原字节(不重编码),直到用户做了改变段表/版本的操作;之后写新表。
// 下面几格分别钉:原样写回、改过就写新表、minor 更高同样写回、只带 PRMS 的预设不解除保留、成功载入解除。
// ---------------------------------------------------------------------------
namespace
{
// 取一份 state 里 CRVS chunk 的原始载荷。
std::vector<std::uint8_t> crvsPayloadOf(const juce::MemoryBlock& blob)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    const scvb::state::Chunk* crvs = chunks.find(scvb::state::kFourccCrvs);
    REQUIRE(crvs != nullptr);
    return crvs->payload;
}

// 把 base 里的 CRVS 载荷换成 payload(容器层解开→换→重编,与生产同一套编解码)。
std::vector<std::uint8_t> blobWithCrvsPayload(const juce::MemoryBlock& base, const std::vector<std::uint8_t>& payload)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    bool found = false;
    for (auto& c : chunks.chunks)
    {
        if (c.fourcc == scvb::state::kFourccCrvs)
        {
            c.payload = payload;
            found = true;
        }
    }
    REQUIRE(found);
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

// 一份会被 [SL-483] 拒收的 CRVS:ch1 两段合法(用户的数据),ch2 一段 pan=NaN。
std::vector<std::uint8_t> rejectedCrvsPayload(const juce::MemoryBlock& base, int versionActive)
{
    scvb::state::CrvsData d;
    const auto basePayload = crvsPayloadOf(base);
    REQUIRE(scvb::state::decodeCrvs(basePayload.data(), basePayload.size(), d));
    auto& v = d.versions[static_cast<std::size_t>(versionActive - 1)];
    const auto flags = scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::UserEdited, false);
    v.tracks[0].segments = {scvb::state::Segment{0, 480000, 30.0f, -6.0f, flags},
                            scvb::state::Segment{480000, 960000, -40.0f, -3.0f, flags}};
    v.tracks[1].segments = {scvb::state::Segment{0, 480000, std::numeric_limits<float>::quiet_NaN(), -6.0f, flags}};
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeCrvs(d, payload));
    return payload;
}
} // namespace

TEST_CASE("HOST SL-524:CRVS 拒载后保存原样写回原字节,改段后写新表", "[host][sl524]")
{
    Rig r; // 新开实例:live 段表为空,正是「打开损坏工程」的现场

    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    const auto badPayload = rejectedCrvsPayload(base, r.out.versionActive());
    const auto bad = blobWithCrvsPayload(base, badPayload);

    r.out.setStateInformation(bad.data(), static_cast<int>(bad.size()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.hasCrvsNotRestored()); // 前提:确实走了拒载那一支
    REQUIRE(segmentsOfTrack(r.out, 1).empty()); // 前提:live 表是空的(不空的话下面比不出覆盖)

    // ★ 前半:什么都不做,连存两次,CRVS 都是原字节逐字节相同(不是空表,也不是重编码)。
    for (int i = 0; i < 2; ++i)
    {
        INFO("save #" << (i + 1));
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) == badPayload);
    }

    // ★ 后半:用户改了段表(设为手动 = 一条撤销事务)→ 保存写新表。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(1, /*isPan=*/true, -70.0f, replaced, replacedLocked));
    const auto live = segmentsOfTrack(r.out, 1);
    REQUIRE(live.size() == 1u);
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        const auto p = crvsPayloadOf(saved);
        CHECK(p != badPayload);
        scvb::state::CrvsData decoded;
        REQUIRE(scvb::state::decodeCrvs(p.data(), p.size(), decoded));
        CHECK(sameSegments(decoded.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[0].segments,
                           live));
    }

    // 保留态一旦解除就不再恢复:撤销回空表后保存,写的是 live(空表),不是原字节。
    REQUIRE(r.out.undo());
    REQUIRE(segmentsOfTrack(r.out, 1).empty());
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) != badPayload);
    }
}

TEST_CASE("HOST SL-524:CRVS minor 更高(新版本写的段表)拒载后保存原样写回", "[host][sl524]")
{
    // 不能让旧插件抹掉新版曲线(StateCodec.h 挂账第 2 条)。载荷首 2 字节是 u16 小端 minor。
    Rig r;

    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    // 一份合法 CRVS(ch1 一段),之后只改 minor —— 确保拒收只因 minor 更高。
    std::vector<std::uint8_t> newer;
    {
        scvb::state::CrvsData d;
        const auto basePayload = crvsPayloadOf(base);
        REQUIRE(scvb::state::decodeCrvs(basePayload.data(), basePayload.size(), d));
        d.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[0].segments = {scvb::state::Segment{
            0, 480000, 30.0f, -6.0f, scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::UserEdited, false)}};
        REQUIRE(scvb::state::encodeCrvs(d, newer));
        scvb::state::CrvsData check;
        REQUIRE(scvb::state::decodeCrvs(newer.data(), newer.size(), check)); // 前提:只改 minor 之前是合法的
    }
    REQUIRE(newer.size() >= 2u);
    const std::uint16_t minor = static_cast<std::uint16_t>(scvb::state::kCrvsMinorVersion + 1u);
    newer[0] = static_cast<std::uint8_t>(minor & 0xFFu);
    newer[1] = static_cast<std::uint8_t>(minor >> 8);
    const auto blob = blobWithCrvsPayload(base, newer);

    r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.hasCrvsNotRestored()); // 前提:因 minor 更高被拒
    REQUIRE(segmentsOfTrack(r.out, 1).empty());

    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    CHECK(crvsPayloadOf(saved) == newer); // ★ 新版本的字节逐字节带回去
}

TEST_CASE("HOST SL-524:CRVS 字节损坏同样原样写回;只带 PRMS 的预设不解除保留;成功载入解除", "[host][sl524]")
{
    Rig r;

    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    const std::vector<std::uint8_t> garbage(16, std::uint8_t{0xEE}); // 解不开的载荷
    const auto broken = blobWithCrvsPayload(base, garbage);

    r.out.setStateInformation(broken.data(), static_cast<int>(broken.size()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.hasCrvsNotRestored());
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) == garbage);
    }

    // 灌一份不带 CRVS 的 blob(轨道/参数预设):段表什么都没说 ⇒ 保留态不动。
    const auto stripped = blobWithoutCrvs(base);
    r.out.setStateInformation(stripped.data(), static_cast<int>(stripped.size()));
    Rig::pumpMessages(100);
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) == garbage); // ★ 不能指望 loadedChunks_:它此刻已不含 CRVS
    }

    // 对照:成功载入一份合法 CRVS ⇒ 保留态解除,保存写回的是那份合法表的编码。
    r.out.setStateInformation(base.getData(), static_cast<int>(base.getSize()));
    Rig::pumpMessages(100);
    REQUIRE_FALSE(r.out.hasCrvsNotRestored());
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) == crvsPayloadOf(base));
    }
}

// ---------------------------------------------------------------------------
// [SL-219][SL-218][J134][J135] 「没恢复」诊断位图的三个来路 + 更高 CRVS minor 原样带走。
//
// ① 更高 minor([SL-219]①):未来构建写的 CRVS,本构建解不开 ⇒ 按 [SL-524][J122] 原样写回,
//    保存两次都逐字节相同。载荷故意带一段本构建不认识的尾部,证明写回的不是重编码。
// ② CFGS 缺失 / 解不开([SL-219]②):setStateInformation 在读 CRVS 之前早退,此前诊断位
//    停在上一次载入的值上(先载一份完整工程把它清成 0,正是这一格要比出来的差别)。
//    blob 带着 CRVS 时,那份 CRVS 同样原样带走(不然横幅那句「原数据会原样保留」是假话)。
// ③ 位图的值逐一核对(上桥 detail 的 missing / rejected 两张表就从它算)。
// ---------------------------------------------------------------------------
namespace
{
// 一份**合法**、带用户段的 CRVS 载荷(ch1 两段),与 live 表(新开实例 = 空表)不同。
std::vector<std::uint8_t> userCrvsPayload(const juce::MemoryBlock& base, int versionActive)
{
    scvb::state::CrvsData d;
    const auto basePayload = crvsPayloadOf(base);
    REQUIRE(scvb::state::decodeCrvs(basePayload.data(), basePayload.size(), d));
    const auto flags = scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::UserEdited, false);
    d.versions[static_cast<std::size_t>(versionActive - 1)].tracks[0].segments = {
        scvb::state::Segment{0, 480000, 30.0f, -6.0f, flags},
        scvb::state::Segment{480000, 960000, -40.0f, -3.0f, flags}};
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeCrvs(d, payload));
    return payload;
}

// 在 base 的容器上改 chunk:dropCfgs = 删掉 CFGS;cfgsPayload 非空 = 换成它;crvsPayload 非空 = 换成它。
std::vector<std::uint8_t> blobEdited(const juce::MemoryBlock& base, bool dropCfgs,
                                     const std::vector<std::uint8_t>& cfgsPayload,
                                     const std::vector<std::uint8_t>& crvsPayload)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    if (dropCfgs)
    {
        chunks.chunks.erase(
            std::remove_if(chunks.chunks.begin(), chunks.chunks.end(),
                           [](const scvb::state::Chunk& c) { return c.fourcc == scvb::state::kFourccCfgs; }),
            chunks.chunks.end());
    }
    for (auto& c : chunks.chunks)
    {
        if (c.fourcc == scvb::state::kFourccCfgs && !cfgsPayload.empty())
            c.payload = cfgsPayload;
        if (c.fourcc == scvb::state::kFourccCrvs && !crvsPayload.empty())
            c.payload = crvsPayload;
    }
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

// 只留 PRMS:轨道 / 参数预设的形态(没有 CFGS、没有 CRVS)。
std::vector<std::uint8_t> blobPrmsOnly(const juce::MemoryBlock& base)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    chunks.chunks.erase(
        std::remove_if(chunks.chunks.begin(), chunks.chunks.end(),
                       [](const scvb::state::Chunk& c) { return c.fourcc != scvb::state::kFourccPrms; }),
        chunks.chunks.end());
    REQUIRE(chunks.chunks.size() == 1u);
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}
} // namespace

TEST_CASE("HOST SL-219①:更高 CRVS minor 的载荷原样带走,保存逐字节相同", "[host][sl219]")
{
    Rig r;
    juce::MemoryBlock base;
    r.out.getStateInformation(base);

    // 未来构建的 CRVS:minor = 当前 +1,后面多一段本构建不认识的字节。
    auto future = userCrvsPayload(base, r.out.versionActive());
    REQUIRE(future.size() >= 2u);
    const std::uint16_t newerMinor = static_cast<std::uint16_t>(scvb::state::kCrvsMinorVersion + 1u);
    future[0] = static_cast<std::uint8_t>(newerMinor & 0xFFu);
    future[1] = static_cast<std::uint8_t>(newerMinor >> 8);
    for (std::uint8_t b : {std::uint8_t{0xA5}, std::uint8_t{0x5A}, std::uint8_t{0x01}, std::uint8_t{0x02}})
        future.push_back(b);
    scvb::state::CrvsData probe;
    REQUIRE_FALSE(scvb::state::decodeCrvs(future.data(), future.size(), probe)); // 前提:本构建确实不收

    const auto blob = blobEdited(base, false, {}, future);
    r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    Rig::pumpMessages(100);
    CHECK(r.out.hasCrvsNotRestored());
    CHECK(r.out.stateNotRestoredMask() == scvb::output::kNotRestoredCrvsRejected);

    for (int i = 0; i < 2; ++i)
    {
        INFO("save #" << (i + 1));
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        CHECK(crvsPayloadOf(saved) == future); // ★ 不是空表,也不是按本构建布局重编码
    }
}

TEST_CASE("HOST SL-219②:CFGS 缺失的早退点也置诊断位(只带 PRMS 的预设)", "[host][sl219]")
{
    Rig r;
    juce::MemoryBlock base;
    r.out.getStateInformation(base);

    // 先载一份完整工程:位图清成 0。不先清的话,下面比不出「早退点没置位、停在旧值上」。
    r.out.setStateInformation(base.getData(), static_cast<int>(base.getSize()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.stateNotRestoredMask() == 0);

    const auto preset = blobPrmsOnly(base);
    r.out.setStateInformation(preset.data(), static_cast<int>(preset.size()));
    Rig::pumpMessages(100);
    CHECK(r.out.hasCrvsNotRestored()); // ★ 改前:停在 false
    CHECK(r.out.stateNotRestoredMask() ==
          (scvb::output::kNotRestoredCfgsMissing | scvb::output::kNotRestoredCrvsMissing));

    // 对照:再载完整工程 ⇒ 清回 0(横幅撤下的条件源)。
    r.out.setStateInformation(base.getData(), static_cast<int>(base.getSize()));
    Rig::pumpMessages(100);
    CHECK(r.out.stateNotRestoredMask() == 0);
}

TEST_CASE("HOST SL-219②:CFGS 缺失但带 CRVS ⇒ 置位且 CRVS 原样带走", "[host][sl219]")
{
    Rig r;
    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    const auto user = userCrvsPayload(base, r.out.versionActive());

    const auto blob = blobEdited(base, /*dropCfgs=*/true, {}, user);
    r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    Rig::pumpMessages(100);
    REQUIRE(segmentsOfTrack(r.out, 1).empty()); // 前提:CRVS 确实没被采用(早退在读它之前)
    CHECK(r.out.stateNotRestoredMask() ==
          (scvb::output::kNotRestoredCfgsMissing | scvb::output::kNotRestoredCrvsRejected));

    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    CHECK(crvsPayloadOf(saved) == user); // ★ 改前:写的是 live 空表
}

TEST_CASE("HOST SL-219②:CFGS 解不开的早退点也置诊断位,CRVS 原样带走", "[host][sl219]")
{
    Rig r;
    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    r.out.setStateInformation(base.getData(), static_cast<int>(base.getSize()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.stateNotRestoredMask() == 0);

    const auto user = userCrvsPayload(base, r.out.versionActive());
    const std::vector<std::uint8_t> badCfgs(12, std::uint8_t{0xEE}); // 解不开的 CFGS
    const auto blob = blobEdited(base, false, badCfgs, user);
    r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    Rig::pumpMessages(100);
    REQUIRE(segmentsOfTrack(r.out, 1).empty());
    CHECK(r.out.stateNotRestoredMask() ==
          (scvb::output::kNotRestoredCfgsRejected | scvb::output::kNotRestoredCrvsRejected));

    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    CHECK(crvsPayloadOf(saved) == user);
}

// [SL-218 #307 复审第 1 轮] 横幅⑪ 的清位 / 不清位时机,各一格:
//   E1 用户改过段表后的那次保存 ⇒ 清(「原样保留」从此不成立);没改之前保存不清;
//   E2 载入更高 abi 的工程 ⇒ 清(上一份工程的留底不再写出);
//   E3 容器损坏 ⇒ 不动(什么都没载入,上一份工程仍是当前工程)。
TEST_CASE("HOST SL-218:横幅条件的清位时机(改段后保存 / 更高 abi / 容器损坏)", "[host][sl219][sl218]")
{
    Rig r;
    juce::MemoryBlock base;
    r.out.getStateInformation(base);
    const auto rejected = rejectedCrvsPayload(base, r.out.versionActive());
    const auto bad = blobWithCrvsPayload(base, rejected);
    r.out.setStateInformation(bad.data(), static_cast<int>(bad.size()));
    Rig::pumpMessages(100);
    REQUIRE(r.out.stateNotRestoredMask() == scvb::output::kNotRestoredCrvsRejected);

    SECTION("E1 改段后保存 ⇒ 清;没改之前保存不清")
    {
        juce::MemoryBlock untouched;
        r.out.getStateInformation(untouched);
        CHECK(r.out.stateNotRestoredMask() == scvb::output::kNotRestoredCrvsRejected); // 原样写回期间照旧亮
        int replaced = 0;
        int replacedLocked = 0;
        REQUIRE(r.out.setTrackManual(1, /*isPan=*/true, -70.0f, replaced, replacedLocked));
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        REQUIRE(crvsPayloadOf(saved) != rejected); // 前提:这次确实写了新表
        CHECK(r.out.stateNotRestoredMask() == 0);
    }
    SECTION("E2 载入更高 abi 的工程 ⇒ 清")
    {
        std::vector<std::uint8_t> newer(static_cast<const std::uint8_t*>(base.getData()),
                                        static_cast<const std::uint8_t*>(base.getData()) + base.getSize());
        const std::uint32_t abi = scvb::state::kCurrentAbi + 1u;
        for (int i = 0; i < 4; ++i)
            newer[static_cast<std::size_t>(4 + i)] = static_cast<std::uint8_t>((abi >> (8 * i)) & 0xFFu);
        r.out.setStateInformation(newer.data(), static_cast<int>(newer.size()));
        Rig::pumpMessages(100);
        REQUIRE(r.out.hasStateAbiMismatch()); // 前提:确实走了更高 abi 那一支
        CHECK(r.out.stateNotRestoredMask() == 0);
    }
    SECTION("E3 容器损坏 ⇒ 不动")
    {
        std::vector<std::uint8_t> corrupt(static_cast<const std::uint8_t*>(base.getData()),
                                          static_cast<const std::uint8_t*>(base.getData()) + base.getSize());
        corrupt[0] ^= 0xFFu; // magic 坏
        r.out.setStateInformation(corrupt.data(), static_cast<int>(corrupt.size()));
        Rig::pumpMessages(100);
        REQUIRE_FALSE(r.out.hasStateAbiMismatch());
        CHECK(r.out.stateNotRestoredMask() == scvb::output::kNotRestoredCrvsRejected);
    }
}

// ===========================================================================
// [J87] 局部重采集布防的引擎侧实装(04 §4.2;用户 2026-08-27 三裁)。
//
// #114 定谳查出的洞:`recaptureArm` 的五个 runtime 字段在引擎侧**零消费方** —— 布防只把
// badge 点亮,采集通路一个字节都没改,`autoStop` 更是连实现方都没有。而 USER_GUIDE 已经把
// 行为写出去了。本组按三条裁定逐条钉死,判据全部取**引擎侧可观测量**(采集开关真值 /
// coverage / waveformOf 内容),不看 UI:
//   ① 布防即自动打开 01 采集;
//   ② 布防期间采集收窄到「工作选区 × 选中轨掩码」,区外与未选轨的既有特征逐字节不动;
//   ③ 勾了「播放结束自动停止」时,播放头越过选区右边界 → 自动撤防 + 把采集恢复成布防前的值。
// ===========================================================================

namespace
{

// waveformOf 的内容对拍(= 卡里说的「哈希比对」;直接比数组,失败时看得见是哪一列变了)。
// 比 min/max/covered 三列:它们是 FrameStore 里 kw/peak 的直接投影,特征被改写必然反映过来。
bool sameWaveform(const ScvbOutputAudioProcessor::WaveformTile& a, const ScvbOutputAudioProcessor::WaveformTile& b)
{
    if (a.minDb.size() != b.minDb.size() || a.maxDb.size() != b.maxDb.size() || a.covered.size() != b.covered.size())
        return false;
    for (std::size_t i = 0; i < a.minDb.size(); ++i)
    {
        if (a.minDb[i] != b.minDb[i] || a.maxDb[i] != b.maxDb[i] || a.covered[i] != b.covered[i])
            return false;
    }
    return true;
}

} // namespace

TEST_CASE("HOST J87①③:布防自动开采集,撤防恢复布防前的原值", "[host][t37][j87]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);

    // —— ① 布防前采集是关的 → 布防即自动打开(裁定①)——
    r.out.setCaptureEnabled(false);
    REQUIRE_FALSE(r.out.captureEnabled());
    r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
    CHECK(r.out.runtime().recaptureArmed);
    CHECK(r.out.captureEnabled()); // ← 修复前:布防只亮 badge,这里恒 false

    // 中途改选区 = 再布防一次(04 §4.2 ②)。**不能**因此把「布防前采集是关的」这笔账冲掉 ——
    // 冲掉了撤防就再也关不回去。这一条是 armRecapture 里那个 if (!recaptureArmed) 的用例。
    r.out.armRecapture(kMask, 1.5, 3.0, /*autoStop=*/false);
    CHECK(r.out.runtime().recaptureStartS == 1.5);
    CHECK(r.out.captureEnabled());

    // —— ③ 撤防 → 采集恢复成布防前的值(这里是 OFF)——
    r.out.disarmRecapture();
    CHECK_FALSE(r.out.runtime().recaptureArmed);
    CHECK_FALSE(r.out.captureEnabled());

    // —— ③ 反向:布防前采集**本来就开着** → 撤防后必须保持开 ——
    r.out.setCaptureEnabled(true);
    r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
    CHECK(r.out.captureEnabled());
    r.out.disarmRecapture();
    CHECK_FALSE(r.out.runtime().recaptureArmed);
    CHECK(r.out.captureEnabled()); // ← 一律关掉的写法在这里红:用户自己开的采集被我们私自关了

    // 撤防是幂等的:UI 侧「开关关掉」会重复发 recaptureArm(0,0,0),第二发不许再动采集。
    r.out.disarmRecapture();
    CHECK(r.out.captureEnabled());

    // —— 用户在布防期间**自己**拧过采集开关 = 这把闸他接管了,撤防不许再替他动 ——
    // 裁定③恢复的是「布防前的原值」,不是「盖掉用户中途的决定」。
    r.out.setCaptureEnabled(false);
    r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
    REQUIRE(r.out.captureEnabled()); // 我们替他开的
    r.out.setCaptureEnabled(false); // 用户手动关掉
    r.out.setCaptureEnabled(true); // 又自己开回来 —— 从这一刻起是他的决定
    r.out.disarmRecapture();
    CHECK(r.out.captureEnabled()); // ← 不清 autoEnabled 位的写法在这里红:用户开的采集被关掉
}

TEST_CASE("HOST J87②:布防期采集收窄到「选区 × 选中轨」,区外与未选轨逐字节不动", "[host][t37][j87]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // —— 第一遍:全局采集,把 3 条轨的 [0, ~6.4s] 全采一遍 ——
    const double coveredS = r.capture();
    REQUIRE(coveredS > 4.0);

    constexpr int kArmedCh = 2; // 只重采第 2 轨
    constexpr double kSelStartS = 2.0;
    constexpr double kSelEndS = 3.0;
    constexpr int kCols = 128;

    // 三轨各自的「选区内 / 选区外」两段基线内容。
    const auto beforeInside = r.out.waveformOf(kArmedCh, kSelStartS, kSelEndS, kCols);
    const auto beforeOutside = r.out.waveformOf(kArmedCh, kSelEndS, coveredS, kCols);
    const auto beforeCh1 = r.out.waveformOf(1, 0.0, coveredS, kCols);
    const auto beforeCh3 = r.out.waveformOf(3, 0.0, coveredS, kCols);
    REQUIRE(beforeInside.covered.size() == static_cast<std::size_t>(kCols));

    // —— 第二遍:只对「第 2 轨 × [2s,3s)」布防,回到 0 用**明显不同的幅度**重播全程 ——
    // 布防会自动打开采集(裁定①),所以这里不再手动开;这也顺带证明了那条链是通的。
    r.out.setCaptureEnabled(false);
    r.ph.timeSamples = 0;
    r.out.armRecapture(static_cast<std::uint16_t>(1u << (kArmedCh - 1)), kSelStartS, kSelEndS,
                       /*autoStop=*/false);
    REQUIRE(r.out.captureEnabled());
    MonoMultiRig::pump(400);
    for (int burst = 0; burst < 6; ++burst)
    {
        r.runBlocks(60, 0.12f); // 第一遍是 0.5f —— 差一个数量级,特征必然不同
        r.runBlocks(40, 0.0f);
    }
    MonoMultiRig::pump(400);

    // ★ 选区内:被新素材覆盖(否则这一组测的是「什么都没发生」)。
    const auto afterInside = r.out.waveformOf(kArmedCh, kSelStartS, kSelEndS, kCols);
    CHECK_FALSE(sameWaveform(beforeInside, afterInside));

    // ★ 选区外(同一条轨):逐字节不动 —— 04 §4.1「绝不触碰其他区间已有结果」。
    //   修复前:布防不改门控,整条时间线按 global.range(follow=全域)重录,这里必红。
    const auto afterOutside = r.out.waveformOf(kArmedCh, kSelEndS, coveredS, kCols);
    CHECK(sameWaveform(beforeOutside, afterOutside));

    // ★ 未选轨:整轨逐字节不动 —— 布防范围的轨维硬约束(04 §4.2「未选轨的写入被拉取侧丢弃」)。
    //   这一条同时守住 pullTick 的「排空而不是跳过」:若未选轨只是 continue,撤防后那段积压
    //   会被补拉进来,ch1/ch3 就变了。
    CHECK(sameWaveform(beforeCh1, r.out.waveformOf(1, 0.0, coveredS, kCols)));
    CHECK(sameWaveform(beforeCh3, r.out.waveformOf(3, 0.0, coveredS, kCols)));

    // 撤防后再跑一段:未选轨的积压不许在这时候补拉进来(排空的后半段证据)。
    r.out.disarmRecapture();
    MonoMultiRig::pump(400);
    r.runBlocks(40, 0.0f);
    MonoMultiRig::pump(400);
    CHECK(sameWaveform(beforeCh1, r.out.waveformOf(1, 0.0, coveredS, kCols)));
    CHECK(sameWaveform(beforeCh3, r.out.waveformOf(3, 0.0, coveredS, kCols)));
}

TEST_CASE("HOST J87③:越过选区右边界自动撤防 + 恢复采集原值", "[host][t37][j87]")
{
    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);
    constexpr double kSelStartS = 1.0;
    constexpr double kSelEndS = 2.0;

    // 把播放头从选区左侧一路推过右边界;回报是否还布防。
    const auto playAcross = [](Rig& r) {
        r.ph.timeSamples = static_cast<std::int64_t>(0.5 * kSr);
        for (int i = 0; i < 40 && r.out.runtime().recaptureArmed; ++i)
        {
            r.runBlocks(8, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/12);
        }
        return r.out.runtime().recaptureArmed;
    };

    SECTION("勾了自动停 + 布防前采集是关的 → 越界后撤防并把采集关回去")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(false);
        r.out.armRecapture(kMask, kSelStartS, kSelEndS, /*autoStop=*/true);
        REQUIRE(r.out.captureEnabled());

        CHECK_FALSE(playAcross(r)); // ← 修复前 autoStop 无实现方,这里恒 true
        CHECK_FALSE(r.out.captureEnabled());
    }

    SECTION("勾了自动停 + 布防前采集本来就开着 → 撤防但采集保持开")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        r.out.armRecapture(kMask, kSelStartS, kSelEndS, /*autoStop=*/true);

        CHECK_FALSE(playAcross(r));
        CHECK(r.out.captureEnabled()); // 裁定③的括号:恢复原值,不是一律关掉
    }

    SECTION("没勾自动停 → 越界不撤防(门控自己挡住区外记账就够了)")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(false);
        r.out.armRecapture(kMask, kSelStartS, kSelEndS, /*autoStop=*/false);

        CHECK(playAcross(r)); // 仍布防 —— 这一条是上面两节的反向验证
        CHECK(r.out.captureEnabled());
    }

    SECTION("布防时播放头已在选区右侧 → 不当场自撤防(边沿判定,不是电平判定)")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(false);
        r.ph.timeSamples = static_cast<std::int64_t>(5.0 * kSr); // 已经在选区右边
        r.out.armRecapture(kMask, kSelStartS, kSelEndS, /*autoStop=*/true);
        r.runBlocks(20, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/12);
        // 电平判定("此刻在右侧就撤防")在这里会当场撤防,用户一按布防就自己关掉。
        CHECK(r.out.runtime().recaptureArmed);
    }
}

// ---------------------------------------------------------------------------
// [J87] 排空 vs 跳过(pullTick 里那一支)。
//
// 上一组用「回到 0 重播」构造重采集,那条路上宿主会 startRun 重锚,读游标被 run 切换守卫
// 顺手重置了 —— 于是「跳过」与「排空」两种写法在那里表现一致,测不出差别。真正暴露它的是
// **不回卷、原地往前播**的那条路:布防期间未选轨的读游标停在原地,撤防后 pullIncremental
// 从旧游标接着拉,把布防期写进环里的那一段补进 FrameStore —— 未选轨凭空多出一段覆盖,
// 而按 04 §4.2 那一段本该被丢弃。环容量 2^17 hop ≈ 21.8 分钟,这里两秒的积压离回绕很远,
// 所以「补拉」是必然发生而不是碰运气。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J87②b:布防期未选轨的积压不得在撤防后被补拉", "[host][t37][j87]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    REQUIRE(r.capture() > 4.0); // 先把 [0, t0) 采满,顺带把采集开关留在 ON

    // 布防前采集就是 ON —— 撤防后它必须保持 ON(裁定③),补拉才有机会发生。
    REQUIRE(r.out.captureEnabled());
    const double t0 = static_cast<double>(r.ph.timeSamples) / kSr;
    const double selS = t0 + 0.5;
    const double selE = t0 + 1.5;

    // **不回卷**,原地往前布防第 2 轨的一小段。
    r.out.armRecapture(/*tracksMask=*/1u << 1, selS, selE, /*autoStop=*/false);
    MonoMultiRig::pump(200);
    r.runBlocks(240, 0.3f); // ≈2.56s,整段跨过选区
    MonoMultiRig::pump(400);

    r.out.disarmRecapture();
    MonoMultiRig::pump(400);
    r.runBlocks(60, 0.3f); // 撤防后继续播:这一段是允许被记的
    MonoMultiRig::pump(400);

    // ★ 未选轨在**布防那一段**里必须一片空白。
    //   「跳过而不是排空」的写法在这里红:撤防后那一拍会把 [t0, t0+2.5] 整段补拉进来。
    CHECK(r.out.coverageOf(1, t0 + 0.05, t0 + 2.4).coveredS < 0.05);
    CHECK(r.out.coverageOf(3, t0 + 0.05, t0 + 2.4).coveredS < 0.05);

    // 对照组:选中轨在选区内确实采到了(否则上面两条是「什么都没发生」的假绿)。
    CHECK(r.out.coverageOf(2, selS, selE).coveredS > 0.3);
    // 而选中轨在选区**外**同样空白 —— 时间维门控(与上一组的内容对拍互为佐证)。
    CHECK(r.out.coverageOf(2, selE + 0.1, t0 + 2.4).coveredS < 0.05);
}

// ---------------------------------------------------------------------------
// [SL-210] 同组同 bus 的第二个 Output —— 只读观察者,不是第二个主实例。
//
// 真机症状:同一条总线上挂第二个 Output,总线输出塌成单声道、采集与分析跟着单声道,
// 第一个 Output 正常,删掉第二个立刻恢复,全程无任何提示。
//
// 根因在 claim 层而不在 processBlock:两个实例同在一个 DAW 进程里、pid 相同,而
// Registry::claimOutput 的「同 pid 重认领」分支只比 pid,于是第二个实例也拿到 kActive。
// 两个主实例都替换总线,后挂的那个是全新实例、15 轨 pan 全在默认居中位,它的求和 L==R
// 盖掉了前一个按用户 pan 值铺开的声像 —— 用户听到的「单声道」就是这么来的。
//
// 本用例必须在 harness 里做:两个 processor 真实同进程,pid 天然相同,in-process 单测
// 里要手工传同一个 pid 才复现得出来(tests/core/test_output_session.cpp 的同名用例)。
// ---------------------------------------------------------------------------
// [SL-481] Input 侧的同一个洞:兄弟实例接手同一通道后,原实例析构把它的 slot 释放掉。
//
// 与 SL-210 一样,这条必须在 harness 里做 —— 两个 Input processor 真实同进程,pid 天然
// 相同(GetCurrentProcessId),而 `releaseInput` 从前只比 pid,于是 `s.pid == pid` 对任何
// 兄弟实例都恒真;in-process 单测里要手工传同一个 pid 才复现得出来
// (tests/core/test_ipc_lifecycle.cpp 的 [SL-481] 四条)。
//
// 真机症状:一条 Input 轨被删掉(或改组)之后,同一个工程里另一条 Input 轨突然从 Output
// 总线上消失,而它自己的界面仍显示「已连接」—— 因为它的 InputSession 状态没变,
// 只是共享内存里的 slot 被别人释放成了 Free。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-481:兄弟 Input 接手同一通道后,原实例析构不得释放它的 slot", "[host][v56][SL481]")
{
    juce::ScopedJuceInitialiser_GUI juceInit; // MessageManager(25Hz Timer 要它)

    scvb::PlatformSegmentBackend backend;
    scvb::Registry probe(backend, kTestGroup);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.inputSlot(kTestChannel) != nullptr);

    auto second = std::make_unique<ScvbInputAudioProcessor>();
    {
        auto first = std::make_unique<ScvbInputAudioProcessor>();
        first->setGroupId(kTestGroup);
        first->setChannelId(kTestChannel);
        // [SL-324] 读回断言(Input 侧没有 groupId() getter,经桥快照读回)。
        REQUIRE(first->bridgeTickSnapshot().groupId == kTestGroup);
        first->prepareToPlay(kSr, kBlock);
        Rig::pumpMessages(300);
        REQUIRE(probe.inputSlot(kTestChannel)->state.load() == scvb::kSlotActive);

        // 宿主停用第一条轨(旁通 / 删除前的那一步):InputSession::release() 是 releaseInput
        // 直调,**绕开**唯一会清属主位的 releaseOwnedSlot()。
        first->releaseResources();
        Rig::pumpMessages(100);
        REQUIRE(probe.inputSlot(kTestChannel)->state.load() == scvb::kSlotFree);

        // 同一个 DAW 里的另一条轨用同一个通道号接手这个空槽。
        second->setGroupId(kTestGroup);
        second->setChannelId(kTestChannel);
        REQUIRE(second->bridgeTickSnapshot().groupId == kTestGroup); // [SL-324] 读回断言
        second->prepareToPlay(kSr, kBlock);
        Rig::pumpMessages(300);
        REQUIRE(probe.inputSlot(kTestChannel)->state.load() == scvb::kSlotActive);
    } // first 析构 → ~InputSession → ~Registry → releaseOwnedSlot:陈旧属主位在这里发作

    Rig::pumpMessages(200);
    // 兄弟的 slot 必须原样活着。删掉 releaseInput 里清属主位那两行 → 这里当场红
    // (槽被 first 的析构释放成 kSlotFree,而 second 的 25Hz Timer 不做 claim 重试,
    //  所以它不会自己好起来 —— 与真机「重开工程前无法恢复」对上)。
    CHECK(probe.inputSlot(kTestChannel)->state.load() == scvb::kSlotActive);

    second->releaseResources();
    Rig::pumpMessages(50);
}

// ---------------------------------------------------------------------------
// [SL-463 / J156] Input setChannelId / setGroupId 的**非冲突**失败要报成失败(契约 §3.2/§3.3 返回并集)。
// 真 Processor + 真命名段:用一个「magic 已发布、abi 不符」的同名段(= 另一版本的 SCVB 建的段)
// 把失败造出来,每格钉两件事 ——
//   ① Processor 的返回值是**这次请求本身**的结果,不是会话此刻的 state();
//   ② 这个结果经 claimRequestResponse() 映射成 {ok:false, reason}(桥面回执)。InputEditor 把
//      返回值交给它的那一行,由 tests/webview/test_input_bridge.cpp 的源码级判据钉。
// 组号用 4/5(测试专用组,见文件头「组号纪律」;不碰 g1/g2 与保留组 8)。坏段在用例结束前把 abi
// 改回并解映射,不给同进程后面的用例留坏段。
// ---------------------------------------------------------------------------
namespace
{
template<typename Header>
struct Sl463PoisonedSegment
{
    scvb::PlatformSegmentBackend& backend;
    scvb::SegmentView view;
    Header* header = nullptr;

    Sl463PoisonedSegment(scvb::PlatformSegmentBackend& b, const std::wstring& fullName, std::size_t size,
                         std::size_t dataOffset)
        : backend(b)
    {
        REQUIRE(backend.createOrOpen(fullName, size, view) == scvb::InitResult::kOk);
        header = static_cast<Header*>(view.base);
        if (view.created)
        {
            REQUIRE(backend.initHeader(view, &header->magic, &header->abi, nullptr, dataOffset) ==
                    scvb::InitResult::kOk);
        }
        // 已存在(上一格留下、还没随句柄归零销毁)也照样能用:只要 magic 已发布,改 abi 就是坏段。
        REQUIRE(header->magic.load(std::memory_order_acquire) == scvb::kScvbMagic);
        header->abi.store(scvb::kScvbAbi + 1, std::memory_order_release);
    }
    ~Sl463PoisonedSegment()
    {
        header->abi.store(scvb::kScvbAbi, std::memory_order_release);
        backend.unmap(view);
    }
    Sl463PoisonedSegment(const Sl463PoisonedSegment&) = delete;
    Sl463PoisonedSegment& operator=(const Sl463PoisonedSegment&) = delete;
};

constexpr std::size_t kSl463AudioSegmentSize =
    sizeof(scvb::AudioRingHeader) + static_cast<std::size_t>(scvb::kDefaultRingFrames) * 2 * sizeof(float);

void checkClaimFailedResponse(scvb::input::InputClaimState result, const char* reason)
{
    const juce::var resp = scvb::input::bridge::claimRequestResponse(result);
    auto* o = resp.getDynamicObject();
    REQUIRE(o != nullptr);
    CHECK(o->hasProperty("ok"));
    CHECK(static_cast<bool>(o->getProperty("ok")) == false);
    CHECK(o->getProperty("reason").toString() == juce::String(reason));
}
} // namespace

TEST_CASE("HOST SL-463:首次选通道时 registry abi 不符 → 请求结果 abiMismatch,回执不再是成功", "[host][input][sl463]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr int kGroup = 4;
    constexpr int kCh = 5;

    scvb::PlatformSegmentBackend backend;
    scvb::Registry probe(backend, kGroup);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    probe.header()->abi.store(scvb::kScvbAbi + 1, std::memory_order_release); // 本组 registry 由另一 abi 的 SCVB 建
    {
        ScvbInputAudioProcessor in;
        in.setGroupId(kGroup);
        REQUIRE(in.bridgeTickSnapshot().groupId == kGroup); // [SL-324] 读回断言
        in.prepareToPlay(kSr, kBlock);

        const auto result = in.setChannelId(kCh);
        CHECK(result == scvb::input::InputClaimState::kAbiMismatch);
        checkClaimFailedResponse(result, "abiMismatch");

        const auto snap = in.bridgeTickSnapshot();
        CHECK(snap.claimState == scvb::input::InputClaimState::kAbiMismatch);
        CHECK(snap.channelId == 0); // 一个 slot 也没持住

        in.releaseResources();
    }
    probe.header()->abi.store(scvb::kScvbAbi, std::memory_order_release);
}

TEST_CASE("HOST SL-463:换通道时目标 audio 段打不开 → 会话回滚到原通道,回执仍是 unavailable", "[host][input][sl463]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr int kGroup = 4;
    constexpr int kFrom = 5;
    constexpr int kTo = 6;

    scvb::PlatformSegmentBackend backend;
    Sl463PoisonedSegment<scvb::AudioRingHeader> poisoned(backend, scvb::segmentAudioName(kGroup, kTo),
                                                         kSl463AudioSegmentSize, sizeof(scvb::AudioRingHeader));
    {
        ScvbInputAudioProcessor in;
        in.setGroupId(kGroup);
        REQUIRE(in.bridgeTickSnapshot().groupId == kGroup); // [SL-324] 读回断言
        in.prepareToPlay(kSr, kBlock);
        REQUIRE(in.setChannelId(kFrom) == scvb::input::InputClaimState::kActive);

        const auto result = in.setChannelId(kTo);
        CHECK(result == scvb::input::InputClaimState::kUnavailable);
        checkClaimFailedResponse(result, "unavailable");

        // 补偿式回滚成功:会话回到原通道、仍活跃。正因如此回执认返回值不认 state() ——
        // 此刻 state() 是 kActive,按它回执就又是 {ok:true},用户点了卡却什么都没发生。
        const auto snap = in.bridgeTickSnapshot();
        CHECK(snap.claimState == scvb::input::InputClaimState::kActive);
        CHECK(snap.channelId == kFrom);
        CHECK(snap.configuredChannelId == kFrom);

        in.releaseResources();
    }
}

TEST_CASE("HOST SL-463:改组时新组 ctrl 段 abi 不符 → 组号不变,请求结果 abiMismatch(此前回成功)", "[host][input][sl463]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr int kFromGroup = 5;
    constexpr int kToGroup = 4;
    constexpr int kCh = 5;

    scvb::PlatformSegmentBackend backend;
    Sl463PoisonedSegment<scvb::CtrlHeader> poisoned(backend, scvb::segmentCtrlName(kToGroup), scvb::kCtrlSegmentSize,
                                                    scvb::kCtrlBroadcastOffset);
    {
        ScvbInputAudioProcessor in;
        in.setGroupId(kFromGroup);
        REQUIRE(in.bridgeTickSnapshot().groupId == kFromGroup); // [SL-324] 读回断言
        in.prepareToPlay(kSr, kBlock);
        REQUIRE(in.setChannelId(kCh) == scvb::input::InputClaimState::kActive);

        const auto result = in.setGroupId(kToGroup);
        CHECK(result == scvb::input::InputClaimState::kAbiMismatch);
        checkClaimFailedResponse(result, "abiMismatch");

        // 这一支改组**没有生效**:组号、会话都留在旧组。此前回的是 session_.state()(= kActive)⇒ {ok:true}。
        const auto snap = in.bridgeTickSnapshot();
        CHECK(snap.groupId == kFromGroup);
        CHECK(snap.claimState == scvb::input::InputClaimState::kActive);
        CHECK(snap.channelId == kCh);

        in.releaseResources();
    }
}

TEST_CASE("HOST SL-463:改组后新组 audio 段打不开 → 组号已换,请求结果 unavailable", "[host][input][sl463]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    constexpr int kFromGroup = 5;
    constexpr int kToGroup = 4;
    constexpr int kCh = 5;

    scvb::PlatformSegmentBackend backend;
    Sl463PoisonedSegment<scvb::AudioRingHeader> poisoned(backend, scvb::segmentAudioName(kToGroup, kCh),
                                                         kSl463AudioSegmentSize, sizeof(scvb::AudioRingHeader));
    {
        ScvbInputAudioProcessor in;
        in.setGroupId(kFromGroup);
        REQUIRE(in.bridgeTickSnapshot().groupId == kFromGroup); // [SL-324] 读回断言
        in.prepareToPlay(kSr, kBlock);
        REQUIRE(in.setChannelId(kCh) == scvb::input::InputClaimState::kActive);

        const auto result = in.setGroupId(kToGroup);
        CHECK(result == scvb::input::InputClaimState::kUnavailable);
        checkClaimFailedResponse(result, "unavailable");

        // 与上一格相反:ctrl 段换过去了,组号**已经**是新组;失败发生在新组里的 claim(建段)。
        const auto snap = in.bridgeTickSnapshot();
        CHECK(snap.groupId == kToGroup);
        CHECK(snap.claimState == scvb::input::InputClaimState::kUnavailable);
        CHECK(snap.channelId == 0);

        in.releaseResources();
    }
}

TEST_CASE("HOST SL-210:同 bus 第二个 Output 进只读观察,不抢主实例", "[host][v56][SL210]")
{
    Rig r; // r.out = 第一个 Output(主实例)
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 主实例:非只读(观察者横幅不该显示),且确实在注入。
    REQUIRE_FALSE(r.out.connSnapshot().readOnly);

    // 同一条总线上再挂一个 Output:同组、同进程(pid 相同)。
    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setGroupId(kTestGroup);
    REQUIRE(second->groupId() == kTestGroup); // [SL-324] 读回断言
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    Rig::pumpMessages(300);

    // ① 第二个实例进只读观察 —— readOnly 正是桥面 §1.1 驱动观察者横幅的那一位,
    //    修复前它恒 false,横幅逻辑在也永远不显示(用户报的「无任何提示」)。
    REQUIRE(second->connSnapshot().readOnly);
    // ② 主实例不受影响,没被挤下去。
    REQUIRE_FALSE(r.out.connSnapshot().readOnly);

    // ③ 观察者的音频严格逐样本直通:按位相等,一个样本都不许改。
    //    (这是「零写入」纪律的音频面,对齐 Monitor 三铁律。)
    juce::AudioBuffer<float> probe{2, kBlock};
    Rig::fillSine(probe, 0.31f, r.ph.timeSamples);
    juce::AudioBuffer<float> expected;
    expected.makeCopyOf(probe);

    juce::MidiBuffer midi;
    for (int b = 0; b < 8; ++b)
    {
        second->processBlock(probe, midi);
        for (int c = 0; c < 2; ++c)
        {
            const float* got = probe.getReadPointer(c);
            const float* want = expected.getReadPointer(c);
            for (int i = 0; i < kBlock; ++i)
            {
                // 按位相等,不是 Approx:观察者做的任何增益/淡入淡出都会在这里露出来。
                REQUIRE(got[i] == want[i]);
            }
        }
    }

    // ④ 观察者绝不是单声道源:上面按位相等已经保证 L≠R 的输入原样出去。
    //    再直接断言一次「左右没有被折叠成同一路」,把用户症状钉死在用例里。
    juce::AudioBuffer<float> stereo{2, kBlock};
    for (int i = 0; i < kBlock; ++i)
    {
        stereo.getWritePointer(0)[i] = 0.5f; // L
        stereo.getWritePointer(1)[i] = -0.5f; // R(与 L 反相 —— 折叠成单声道就会归零)
    }
    second->processBlock(stereo, midi);
    for (int i = 0; i < kBlock; ++i)
    {
        REQUIRE(stereo.getReadPointer(0)[i] == 0.5f);
        REQUIRE(stereo.getReadPointer(1)[i] == -0.5f);
    }

    // ⑤ 反向验证:删掉观察者,主实例仍是主实例(slot 没被同 pid 的观察者释放掉)。
    second->releaseResources();
    second.reset();
    Rig::pumpMessages(300);
    REQUIRE_FALSE(r.out.connSnapshot().readOnly);
    r.runBlocks(4, 0.25f, 1, 20);
    REQUIRE(r.injected());
}

// ---------------------------------------------------------------------------
// [SL-381] 用户 v5.6.11 实测 B22:同组第二个 Output 之后**改到别的组**这条出口。
//
// 用户原话:「B22 第二个组打开之后,GROUP · 分组 / 本实例只属于一个组 / A B C D E F G H
// 会警告,但是所有界面都被锁死导致无法切换成别的组,这个要修。」
//
// 缺陷本体在 web 侧(`tab-master.js` 的组卡把 `isWriteBlocked()` 也算进 disabled 面),
// 由页面级冒烟 `smoke-group-lock-page.mjs` 钉。本用例钉的是它下面那一层:**native 这条
// 出口本来就是通的,而且改组之后只读观察态真的会解除** —— 修 web 那一刀才有落点。
// 两半分开钉的理由:web 那一刀绿了但 native 若不解除只读,用户点完组还是全灰,
// 症状一模一样、根因换了一层(SL-381 定谳时把这两条当成两个独立假设各查了一遍)。
//
// 契约依据:§1.4 `setGroupId` 的「拒绝态」行只列 PRINT,C++ 侧不新增 `rejected` 码;
// §5.6 把 `{observer:true}` 的两种出处并列写(「Output setGroupId(新组已有主 Output)」
// 与「只读观察态下的一切写函数」)—— 前者是结果播报,所以 `handleSetGroupId` 不查
// `isReadOnly()`,而是先落地再按**新组**的 claim 结果回值。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-381:只读观察的第二个 Output 改到空组后只读即解除,改回即恢复", "[host][v56][SL381]")
{
    // kTestGroup(7)= 主实例占着的组;kFreeGroup(6)= 本文件里没有别的 Output 在的组。
    // 不用 kNoWriterGroup(8):本文件恒不在那一组建任何段([SL-231] 保留组),
    // 而这里要真让一个 Output 在目标组 claim 成主实例、真建段。
    constexpr int kFreeGroup = 6;

    Rig r; // r.out = 第一个 Output(主实例,kTestGroup)
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE_FALSE(r.out.connSnapshot().readOnly);

    // ---- B22 步骤①:同一组里再开第二个 Output ⇒ 只读观察 ----------------------
    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setGroupId(kTestGroup);
    REQUIRE(second->groupId() == kTestGroup); // [SL-324] 读回断言
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    Rig::pumpMessages(300);

    // 两个读点都要断:`connSnapshot().readOnly` 是**桥面 §2.3 `outputReadOnly` 的数据源**
    // (横幅② 与 web 侧写控件闸读的是它),`isReadOnly()` 是**桥函数回 `{observer:true}`
    // 的判据**。同一个 claim 态的两个出口,漏一个就分不清「横幅对了但回执错」。
    REQUIRE(second->connSnapshot().readOnly);
    REQUIRE(second->isReadOnly());
    REQUIRE_FALSE(r.out.connSnapshot().readOnly); // 主实例没被挤下去

    // ---- B22 步骤②:把其中一个 Output 改到别的组 ⇒ 只读解除 -------------------
    // 这一步在**只读观察态里**调 setGroupId —— 它必须照走(§1.4 拒绝态只列 PRINT)。
    second->setGroupId(kFreeGroup);
    REQUIRE(second->groupId() == kFreeGroup); // 读回:改组真的落地了,不是被拒掉
    Rig::pumpMessages(300);

    // 解除是**同步**的:`setGroupId` 里 `changeGroup()` 当场重走 `claimOutput`,
    // 不等心跳。所以这里不是「等到了就算过」——上面那一次 pump 只是给 Timer 一个
    // 机会把桥面刷一遍,判据本身不依赖它。
    CHECK_FALSE(second->connSnapshot().readOnly); // ← 用户报的「冲突不解除」若成立,这条红
    CHECK_FALSE(second->isReadOnly());
    CHECK(second->connSnapshot().readOnly == second->isReadOnly()); // 两个出口不许各说一套
    // 「两者互不干扰」(B22 预期后半):主实例仍是主实例。
    CHECK_FALSE(r.out.connSnapshot().readOnly);

    // ---- 反向:再改回主实例那一组 ⇒ 重新进只读观察 ---------------------------
    // 少了这一格,「改组后恒为主实例」这种错实现也能让上面全绿。
    second->setGroupId(kTestGroup);
    REQUIRE(second->groupId() == kTestGroup);
    Rig::pumpMessages(300);
    CHECK(second->connSnapshot().readOnly);
    CHECK(second->isReadOnly());
    CHECK_FALSE(r.out.connSnapshot().readOnly);

    // ---- 收尾:观察者退场,主实例不受影响(slot 没被同 pid 的观察者释放掉)-----
    second->releaseResources();
    second.reset();
    Rig::pumpMessages(300);
    CHECK_FALSE(r.out.connSnapshot().readOnly);
    r.runBlocks(4, 0.25f, 1, 20);
    CHECK(r.injected());
}

// ---------------------------------------------------------------------------
// [SL-215] 会话 GUID:非全零、随工程往返稳定。
// 修复前桥面快照里是一串写死的全零字面量,设置页恒显示
// 「session 00000000-0000-0000-0000-000000000000」;GUID 是 sidecar 文件名隔离的根基,
// 全零等于所有工程共用一个身份。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-215:会话 GUID 非全零且随 state 往返稳定", "[host][v56][SL215]")
{
    constexpr const char* kAllZero = "00000000-0000-0000-0000-000000000000";

    ScvbOutputAudioProcessor a;
    const juce::String guidA = a.sessionGuid();

    // ① 非全零、形状合法(36 字符 dashed UUID)。
    REQUIRE(guidA.isNotEmpty());
    REQUIRE(guidA != juce::String(kAllZero));
    REQUIRE(scvb::state::isValidSessionGuid(guidA.toStdString()));

    // ② 同一实例内稳定(不是每次读都重生成)。
    REQUIRE(a.sessionGuid() == guidA);

    // ③ 往返:存进 state → 新实例加载 → 拿到同一串。
    juce::MemoryBlock blob;
    a.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);

    ScvbOutputAudioProcessor b;
    const juce::String guidBFresh = b.sessionGuid();
    REQUIRE(guidBFresh != guidA); // 前置:全新实例本来是另一串,否则往返断言没有意义

    b.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    REQUIRE(b.sessionGuid() == guidA); // 沿用工程里的那一个

    // ④ 二次往返不漂移。
    juce::MemoryBlock blob2;
    b.getStateInformation(blob2);
    ScvbOutputAudioProcessor c;
    c.setStateInformation(blob2.getData(), static_cast<int>(blob2.getSize()));
    REQUIRE(c.sessionGuid() == guidA);

    // ⑤ 反向验证:工程里没存过 GUID(老工程)→ 保留自己生成的那一个,不退回全零。
    ScvbOutputAudioProcessor d;
    const juce::String guidD = d.sessionGuid();
    d.setStateInformation(nullptr, 0); // 空 state = 从未落过盘
    REQUIRE(d.sessionGuid() == guidD);
    REQUIRE(d.sessionGuid() != juce::String(kAllZero));

    // ⑥ 未采集过 → 特征 0 字节且落点是「内嵌」(设置页据此显示「内嵌于工程(0.0 MB)」,
    //    而不是修复前那句凭空的「已保存为外部文件」)。
    REQUIRE(a.featureBytes() == 0);
    REQUIRE_FALSE(a.featuresInSidecar());
}

// ---------------------------------------------------------------------------
// [J150] 宿主标识:桥面 §1.1 快照的 `host` 取 processor 的 hostId()(03 §4.2 REAPER / §4.4 Live
// 的宿主专属提示据此只在对应宿主上出)。OutputEditor::buildSnapshot 里那一行 put 不在本目标里
// (那个 TU 拖 WebView2),由 web-preview/tests/smoke-host-hints.mjs 的源码钉子锁。
//
// 本用例钉的是**构造期判定 → hostId()** 这一段,逐支注入(REAPER / Live 两种枚举 /
// Cubase 两种枚举 / Nuendo / Studio One / pluginval / 未知宿主),每一支都是「先注入、再构造」。
// ⚠ 钉不住的那一半照实说:**真实判定**(`juce::PluginHostType().type`,按本进程可执行文件名)
//   在这里只测得到 "other" —— harness 自己不是任何 DAW。把那半句换成常量 UnknownHost,
//   ① 照样绿;它靠的是 JUCE 自己的识别表,不是本仓代码。
// 用 CHECK 不用 REQUIRE:一支红了要看得到其余各支仍绿还是一起红(REQUIRE 会掐断后面的支)。
// 出口一律复位注入,免得一支红了把注入漏给后面的用例。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J150:宿主标识在构造期判定并经 hostId() 发布(§1.1 快照 host)", "[host][J150]")
{
    struct ResetHostOverride
    {
        ~ResetHostOverride() { ScvbOutputAudioProcessor::setHostTypeForTesting(std::nullopt); }
    } resetHostOverride;

    // ① 不注入:走真实判定;本进程不是 DAW ⇒ "other"。
    ScvbOutputAudioProcessor::setHostTypeForTesting(std::nullopt);
    {
        ScvbOutputAudioProcessor real;
        CHECK(std::string(real.hostId()) == "other");
    }

    // ② 逐支注入。
    struct HostCase
    {
        juce::PluginHostType::HostType type;
        const char* want;
    };
    const HostCase cases[] = {
        {juce::PluginHostType::Reaper, "reaper"},
        {juce::PluginHostType::AbletonLiveGeneric, "live"}, // Live 12 走这一支(文件名不带 6..11)
        {juce::PluginHostType::AbletonLive11, "live"},
        {juce::PluginHostType::SteinbergCubaseGeneric, "cubase"}, // Cubase 12+ 走这一支
        {juce::PluginHostType::SteinbergCubase10_5, "cubase"},
        {juce::PluginHostType::SteinbergNuendoGeneric, "other"}, // 本卡不给 Nuendo 出提示
        {juce::PluginHostType::StudioOne, "other"},
        {juce::PluginHostType::pluginval, "other"},
        {juce::PluginHostType::UnknownHost, "other"},
    };
    for (const auto& c : cases)
    {
        ScvbOutputAudioProcessor::setHostTypeForTesting(c.type);
        ScvbOutputAudioProcessor p;
        INFO("PluginHostType::HostType = " << static_cast<int>(c.type) << " -> want " << c.want);
        CHECK(std::string(p.hostId()) == c.want);
    }

    // ③ 注入只影响**之后构造**的实例:复位后新构造的回到真实判定。
    ScvbOutputAudioProcessor::setHostTypeForTesting(juce::PluginHostType::Reaper);
    ScvbOutputAudioProcessor before;
    ScvbOutputAudioProcessor::setHostTypeForTesting(std::nullopt);
    ScvbOutputAudioProcessor after;
    CHECK(std::string(before.hostId()) == "reaper");
    CHECK(std::string(after.hostId()) == "other");
}

// ---------------------------------------------------------------------------
// [SL-208] 缩放档位记忆:「保持」过的档位,换实例(= 重开窗 / 重开工程)必须还在。
//
// 用户报「重开不记住上次档位」。这条链路有两段,本用例把两段都钉住:
//   ① 系统级全局默认(UiDefaultsStore)—— 新工程 / 新实例的起始档;
//   ② 工程 state(CFGS.uiScale)—— 同一工程再打开时的档。
// 两段都通了,「记不住」就只可能来自**没走「保持」确认**:Ctrl+- 是 WebView2 自带的浏览器
// 缩放,插件既收不到也存不了(web/output/app.js 里没有任何 Ctrl +/- 处理,档位只经页脚下拉
// 与设置页 select 进 setUiScale,再由「保持」走 commitUiScale 落盘)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-208:「保持」过的缩放档位换实例仍在(全局默认 + 工程 state)", "[host][v56][SL208]")
{
    namespace ud = scvb::uidefaults;

    // 独享临时落盘目录,结束即删(含异常路径),不碰开发机上的真实全局默认。
    struct TempStore
    {
        juce::File dir = juce::File::createTempFile("scvb-sl208")
                             .getSiblingFile("scvb-sl208-" + juce::String(juce::Random::getSystemRandom().nextInt64()));
        TempStore()
        {
            dir.createDirectory();
            ud::setStorageDirForTesting(dir);
        }
        ~TempStore()
        {
            ud::setStorageDirForTesting({});
            dir.deleteRecursively();
        }
    } store;

    REQUIRE(ud::uiScalePercent() == 0); // 干净起点:从未「保持」过

    // ① 全局默认:一个实例「保持」125%,下一个**全新实例**构造时就该起在 125%。
    {
        ScvbOutputAudioProcessor a;
        // [Z1] 未设置过 → 出厂档。mac 上 Output 默认 80,其它平台 100;全局默认与工程 state 的优先级见下面 ① ②。
#if JUCE_MAC
        STATIC_REQUIRE(ScvbOutputAudioProcessor::kFactoryUiScalePercent == 80);
#else
        STATIC_REQUIRE(ScvbOutputAudioProcessor::kFactoryUiScalePercent == 100);
#endif
        REQUIRE(a.uiScalePercent() == ScvbOutputAudioProcessor::kFactoryUiScalePercent);

        // persistUiScaleAsDefault() 的两件事(editor 侧走 commitUiScale 时的等价动作)。
        a.bridgeSetUiScalePercent(125);
        ud::setUiScalePercent(125);
        REQUIRE(a.uiScalePercent() == 125);
    }
    {
        ScvbOutputAudioProcessor b; // 换实例 = 重开窗 / 新工程
        REQUIRE(b.uiScalePercent() == 125);
    }

    // ② 工程 state:同一工程存下的档位,加载时压过全局默认(工程 > 全局默认)。
    juce::MemoryBlock blob;
    {
        ScvbOutputAudioProcessor c;
        c.bridgeSetUiScalePercent(200);
        c.getStateInformation(blob);
        REQUIRE(c.uiScalePercent() == 200);
    }
    {
        ScvbOutputAudioProcessor d;
        REQUIRE(d.uiScalePercent() == 125); // 先取到全局默认
        d.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
        REQUIRE(d.uiScalePercent() == 200); // 工程里的档位赢
    }

    // ③ 反向验证:越界档位既不落盘也不被读成「已设置」,不会把用户档位冲掉。
    ud::setUiScalePercent(5000);
    REQUIRE(ud::uiScalePercent() == 125);
}

// ---------------------------------------------------------------------------
// 先插好、后选语言:构造那会儿全局默认还是空的,等在别的插件里选了中文再打开本实例的编辑器,语言卡已因
// 「选过」不再弹 —— 所以 createEditor() 建编辑器之前要再读一次全局默认(followGlobalUiLanguage)。
// 载入过工程的实例保持工程里的语言,在本实例选过的保持自己选的。Monitor 那一份在 scvb_monitor_tests;
// 「createEditor() 真的先调它」由 scvb_plugin_common_tests 的源码判据守(本目标的 createEditor 是桩)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST:先插好后选语言,打开编辑器时跟随全局;工程里的和自己选的不变", "[host][uidefaults]")
{
    namespace ud = scvb::uidefaults;
    struct TempStore
    {
        juce::File dir = juce::File::getSpecialLocation(juce::File::tempDirectory)
                             .getChildFile("scvb-lang-" + juce::String(juce::Random::getSystemRandom().nextInt64()));
        TempStore()
        {
            dir.createDirectory();
            ud::setStorageDirForTesting(dir);
        }
        ~TempStore()
        {
            ud::setStorageDirForTesting({});
            dir.deleteRecursively();
        }
    } store;

    const auto verifyFor = [](auto makeProcessor, auto languageOf) {
        // 全局还空着时插好三个实例:一个什么都不做,一个载入工程(存的是 en),一个自己选过 en。
        const auto fresh = makeProcessor();
        const auto restored = makeProcessor();
        const auto chosen = makeProcessor();
        juce::MemoryBlock blob;
        makeProcessor()->getStateInformation(blob);
        restored->setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
        chosen->bridgeSetUiLanguage("en");
        fresh->followGlobalUiLanguage();
        CHECK(languageOf(*fresh) == "en"); // 全局没选过:保持出厂默认

        ud::setLangGlobal("zh");
        CHECK(languageOf(*fresh) == "en"); // 只在打开编辑器时读
        // 选了语言之后没开过窗口就存盘:存的是选的语言,重开工程仍是它;存盘不改当前实例。
        juce::MemoryBlock savedUnopened;
        fresh->getStateInformation(savedUnopened);
        CHECK(languageOf(*fresh) == "en");
        const auto reopened = makeProcessor();
        reopened->setStateInformation(savedUnopened.getData(), static_cast<int>(savedUnopened.getSize()));
        CHECK(languageOf(*reopened) == "zh");
        fresh->followGlobalUiLanguage();
        restored->followGlobalUiLanguage();
        chosen->followGlobalUiLanguage();
        CHECK(languageOf(*fresh) == "zh");
        CHECK(languageOf(*restored) == "en");
        CHECK(languageOf(*chosen) == "en");

        ud::setLangGlobal("fr"); // 还没定的实例再次打开时继续跟随
        fresh->followGlobalUiLanguage();
        CHECK(languageOf(*fresh) == "fr");

        // state 被拒载不算载入过。
        const auto rejected = makeProcessor();
        const char junk[] = "not a scvb state chunk at all";
        rejected->setStateInformation(junk, static_cast<int>(sizeof(junk)));
        ud::setLangGlobal("zh");
        rejected->followGlobalUiLanguage();
        CHECK(languageOf(*rejected) == "zh");
    };

    SECTION("Input")
    {
        verifyFor([] { return std::make_unique<ScvbInputAudioProcessor>(); },
                  [](const ScvbInputAudioProcessor& p) { return p.bridgeUiLanguage(); });
    }
    SECTION("Output")
    {
        verifyFor([] { return std::make_unique<ScvbOutputAudioProcessor>(); },
                  [](const ScvbOutputAudioProcessor& p) { return p.uiLanguage(); });
    }
}

// ---------------------------------------------------------------------------
// [J87] PR #124 评审补的两道守卫。
//
// ① 工程恢复(setStateInformation)必须复位布防运行时态。布防是纯运行时态(04 §4.2 ③
//    「工作选区不落 state」),此前不复位无害 —— 那几个字段没有消费方;J87 之后它们直接决定
//    记账门控与采集开关,残留的陈旧布防会让新工程一开就按上一个工程的选区收窄采集,
//    甚至在越界那一拍把刚从 state 恢复出来的 capture_enabled 关掉。
// ② `tracksMask` 的保留位:§9.2 是 u16、bit15 保留 0,processor 侧存 `& 0x7FFF`。桥面若拿
//    **未掩码**的值判 noTracks,`0x8000` 一类只点了保留位的入参会通过校验、落进 processor 时
//    变成 0 —— 而 0 在记账侧是「不限轨」,轨维门控整个退化。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J87:工程恢复复位布防运行时态", "[host][t37][j87]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);

    // 先存一份工程态。**注意**:[J91] 之后采集态根本不落盘(`getStateInformation` 恒写 0),
    // 所以这里开不开采集对存下来的 blob 毫无影响 —— 留着这一行只是为了让本用例的
    // 前后对照与改判前逐字可比(见末尾那条 CHECK_FALSE 的说明)。
    r.out.setCaptureEnabled(true);
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);

    // —— 把**十个字段逐个弄脏** ——
    // 这一段不是铺垫,是本用例的一半:只断「载回之后是零」而不先把它们弄脏,那些本来就是
    // 零的字段(autoEnabled / prevPlayhead / range 三个)不复位也照样绿 —— 十条断言里五条
    // 是空的,护栏只有一半真的存在(PR #140 评审重要)。所以每一项都先弄脏、再 REQUIRE
    // 确认脏成功,最后才谈复位。
    r.out.setCaptureEnabled(false); // 让下面那发布防去「替用户开」,autoEnabled 才会是 true
    r.out.runtime().rangeMode = 2; // manual 档
    r.out.runtime().rangeStartS = 3.0;
    r.out.runtime().rangeEndS = 9.0;
    // endS 取得远一点:autoStop=true 时播放头越过右边界会自动撤防,那样就不是「载回 state
    // 才复位」而是被自动撤防顺手清了 —— 会把本用例测的东西掉包。
    r.out.armRecapture(kMask, 1.0, 60.0, /*autoStop=*/true);
    // 播几块让 25Hz tick 把 recapturePrevPlayheadS 填成非负(它只在 tick 里被写)。
    r.ph.timeSamples = static_cast<std::int64_t>(1.2 * kSr);
    r.runBlocks(24, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/12);

    // 前置:十个字段确实都不是复位值(弄脏成功),否则下面的断言测不出任何东西。
    REQUIRE(r.out.runtime().recaptureArmed);
    REQUIRE(r.out.runtime().recaptureTracksMask == kMask);
    REQUIRE(r.out.runtime().recaptureStartS == 1.0);
    REQUIRE(r.out.runtime().recaptureEndS == 60.0);
    REQUIRE(r.out.runtime().recaptureAutoStop);
    REQUIRE(r.out.runtime().recaptureAutoEnabledCapture);
    REQUIRE(r.out.runtime().recapturePrevPlayheadS >= 0.0);
    REQUIRE(r.out.runtime().rangeMode == 2);
    REQUIRE(r.out.runtime().rangeStartS == 3.0);
    REQUIRE(r.out.runtime().rangeEndS == 9.0);

    // 载回工程 = 换工程 / 撤销加载:两组字段必须整块复位。
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));

    // 十个字段逐个回读(评审建议②:别只断一半,剩下的靠「行为面间接覆盖」说不清)。
    CHECK_FALSE(r.out.runtime().recaptureArmed); // ← 不复位的写法在这里红
    CHECK(r.out.runtime().recaptureTracksMask == 0);
    CHECK(r.out.runtime().recaptureStartS == 0.0);
    CHECK(r.out.runtime().recaptureEndS == 0.0);
    CHECK_FALSE(r.out.runtime().recaptureAutoStop);
    CHECK_FALSE(r.out.runtime().recaptureAutoEnabledCapture);
    CHECK(r.out.runtime().recapturePrevPlayheadS < 0.0);
    // range 三字段同属「不随工程走」,一并归零到 §1.8 默认档(统筹指定①)。
    CHECK(r.out.runtime().rangeMode == 0);
    CHECK(r.out.runtime().rangeStartS == 0.0);
    CHECK(r.out.runtime().rangeEndS == 0.0);
    // ⚠ [J91] **本行的期望在 2026-08-30 反转过,这不是回归**。
    //
    // 改判前:采集态随工程走,所以载回「采集 ON」的工程后这里断的是 `CHECK(captureEnabled())`
    // ——「state 里的采集态照常恢复,没被布防残留顺手关掉」。
    // 改判后([J91],用户批准):采集是**录制动作**不是工程设置,`getStateInformation` 恒写 0、
    // `setStateInformation` 一律忽略,重开工程一律为**关**。于是这里必然是 false。
    //
    // 本用例真正守的东西**一个字没变** —— 「陈旧布防不得在载入后顺手改采集开关」。那条不变量
    // 现在由紧随其后的姊妹用例(「陈旧布防不得把恢复出来的采集关掉」)以**加载后手动开采集**
    // 的方式继续守着;这里只剩「加载后恒为关」这一条 J91 的口径断言。
    // 后来人若看到这行觉得别扭想改回 CHECK():先读 docs/contract-changes/20260830-j91-capture-not-persisted.md。
    CHECK_FALSE(r.out.captureEnabled());
}

// 上一条断的是「字段有没有复位」;这一条断的是**那个复位到底挡住了什么**。
// 构造必须同时满足三件事,少一件就测不出来(PR #131 评审重要-2①指出原构造三件全缺):
//   ① 布防**前**采集是 OFF —— 这样 `recaptureAutoEnabledCapture` 才会是 true,
//      也才存在「撤防会去关采集」这个动作;
//   ② 载入的 state 里采集是 **ON** —— 这样「被误关」才有可观测的落差;
//   ③ 播放头必须**真的越过**旧的 endS —— 边沿判定要求上一拍在左、这一拍在右。
// 不复位的实现在这里:载回 state 之后 armed 仍是 true、autoEnabled 仍是 true,
// 播过旧右边界那一拍就把刚恢复出来的 capture_enabled 关掉了。
TEST_CASE("HOST J87:工程恢复后,陈旧布防不得把恢复出来的采集关掉", "[host][t37][j87]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);
    constexpr double kOldEndS = 2.0;

    // 先做一份工程存档(② 的来源)。[J91] 之后采集态不落盘,这份 blob 里没有采集态。
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);

    // ① 布防前采集 OFF → 布防替用户开(autoEnabled = true),且勾了自动停。
    r.out.setCaptureEnabled(false);
    r.out.armRecapture(kMask, 1.0, kOldEndS, /*autoStop=*/true);
    REQUIRE(r.out.captureEnabled());
    REQUIRE(r.out.runtime().recaptureAutoEnabledCapture);

    // ② 载回工程。复位这一步若缺席,布防与 autoEnabled 位都会活下来。
    //
    // ⚠ [J91] **本段的构造手法换过一次,被测不变量一个字没变**。改判前采集态随工程走,
    // 所以这里靠「载回一份采集 ON 的工程」来制造「载入后采集是开的」这个前提;改判后采集
    // 恒不落盘、加载恒为关,那条路没了 —— 改用**用户自己手动开采集**制造同一个落差。
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    REQUIRE_FALSE(r.out.captureEnabled()); // [J91] 加载后恒为关

    r.out.setCaptureEnabled(true); // 用户自己把采集打开
    REQUIRE(r.out.captureEnabled());
    // `setCaptureEnabled` 会把 autoEnabled 清零(§1.23「用户接管」语义)。而本用例要制造的
    // 敌对前提恰恰是「陈旧布防仍以为采集是它开的」—— 在**不复位**的实现里,那一位本来就从
    // ① 一路活到现在。所以手动按回去:正确实现里它无害(armed 已复位,越界那一拍什么都不会
    // 触发),不复位的实现里它与那边的真实状态一致。**少了这一行,不复位的实现也不会去关
    // 采集,本用例就测不出任何东西了**(反向验证实跑确认过:注掉七字段复位 ⇒ 本条转红)。
    r.out.runtime().recaptureAutoEnabledCapture = true;

    // ③ 从旧选区左侧一路播过旧的 endS —— 每拍推进 512/48000≈10.7ms,这里给足 4 秒。
    r.ph.timeSamples = static_cast<std::int64_t>(0.5 * kSr);
    for (int i = 0; i < 24; ++i)
    {
        r.runBlocks(16, 0.5f, /*pumpEveryN=*/4, /*pumpMs=*/10);
    }
    REQUIRE(static_cast<double>(r.ph.timeSamples) / kSr > kOldEndS + 1.0); // 前置:真的越过去了

    // ★ 采集必须还开着 —— 不复位的实现在这里红:陈旧布防在越界那一拍把它关了。
    CHECK(r.out.captureEnabled());
    CHECK_FALSE(r.out.runtime().recaptureArmed);
}

// [J87] 排空必须**不受 kMaxBurstHops 限速**(PR #131 修 ②;评审重要-2② 指出原用例测不出来)。
//
// J87②b 的积压只有 ≈2.56s ≈ 256 hop,恰好等于一拍的 burst 上限 —— 空 gate 与 drainOnly
// 在那里表现一致,两种写法都能过。要把二者分开,得让**单拍积压远大于 256 hop**:
// 这里用「跑一大段块但一次都不泵消息循环」制造离线快渲染的形状(不泵 = 25Hz tick 不触发 =
// 读方不拉),写头一口气推出 ~32 秒 ≈ 3200 hop。随后只给几拍的泵:
//   · 受限速的空 gate —— 每拍最多追 256 hop,几拍下来还剩两千多 hop 没排掉,
//     撤防后被补拉进来,未选轨凭空多出十几秒覆盖;
//   · drainOnly —— 一拍就把游标推到写头,撤防后干干净净。
TEST_CASE("HOST J87:排空不受每拍 burst 上限约束(单拍积压远超 256 hop)", "[host][t37][j87]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    REQUIRE(r.capture() > 4.0); // 采集留在 ON:撤防后要靠它把积压补进来才看得见差别
    REQUIRE(r.out.captureEnabled());
    const double t0 = static_cast<double>(r.ph.timeSamples) / kSr;

    // 只对第 2 轨布防一小段;第 1/3 轨在整个布防期都该是空白。
    r.out.armRecapture(/*tracksMask=*/1u << 1, t0 + 0.5, t0 + 1.5, /*autoStop=*/false);
    MonoMultiRig::pump(200);

    // 关键:**一次都不泵**。3000 块 × 512 / 48000 ≈ 32s ≈ 3200 hop 全压成一拍的积压。
    r.runBlocks(3000, 0.3f, /*pumpEveryN=*/0);
    const double t1 = static_cast<double>(r.ph.timeSamples) / kSr;
    REQUIRE(t1 - t0 > 25.0); // 前置:积压确实远超 256 hop(2.56s)

    // 只给几拍 —— 受限速的写法在这几拍里追不完 3200 hop。
    MonoMultiRig::pump(200);
    r.out.disarmRecapture();
    MonoMultiRig::pump(600);
    r.runBlocks(40, 0.0f);
    MonoMultiRig::pump(600);

    // ★ 未选轨在整个布防期一片空白。空 gate + burst 限速的写法在这里红:
    //   残留的两千多 hop 会在撤防后被补拉进来,变成十几秒凭空多出的覆盖。
    CHECK(r.out.coverageOf(1, t0 + 0.05, t1 - 0.5).coveredS < 0.5);
    CHECK(r.out.coverageOf(3, t0 + 0.05, t1 - 0.5).coveredS < 0.5);
    // 对照组:选中轨在选区内确实采到了(否则上面两条是「什么都没发生」的假绿)。
    CHECK(r.out.coverageOf(2, t0 + 0.5, t0 + 1.5).coveredS > 0.3);
}

TEST_CASE("HOST J87:tracksMask 只点保留位不得退化成「不限轨」", "[host][t37][j87]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    REQUIRE(r.capture() > 4.0);
    const double t0 = static_cast<double>(r.ph.timeSamples) / kSr;

    // ⚠ 下面这行是**编译期恒真式**,不触达 handleRecaptureArm —— 它只是把「0x8000 掩完为 0,
    // 与本来就传 0 不可区分」这个前提写在案发现场,**不是守卫**(评审建议③:免得后人当它是)。
    // 桥面那条真正的拒绝路径(recaptureArm(0x8000,…) ⇒ reason:"noTracks")由
    // web-preview/tests/smoke-tab3-interactions.mjs 覆盖 —— handleRecaptureArm 要 WebView 才能
    // 构造,harness 够不着,与 P1-F/SL-190 抽纯函数是同一类结构性限制。
    CHECK((0x8000 & 0x7FFF) == 0);

    // 而合法掩码必须真的收窄:只点第 2 轨,第 1/3 轨在布防期一片空白。
    r.out.armRecapture(/*tracksMask=*/1u << 1, t0 + 0.5, t0 + 1.5, /*autoStop=*/false);
    MonoMultiRig::pump(200);
    r.runBlocks(200, 0.3f);
    MonoMultiRig::pump(400);
    r.out.disarmRecapture();

    CHECK(r.out.coverageOf(2, t0 + 0.5, t0 + 1.5).coveredS > 0.3);
    CHECK(r.out.coverageOf(1, t0 + 0.05, t0 + 2.0).coveredS < 0.05);
    CHECK(r.out.coverageOf(3, t0 + 0.05, t0 + 2.0).coveredS < 0.05);
}

// ===========================================================================
// [SL-225] v5.6 实测 P1 回归:**重采提醒不见了**。
// 用户现场:把上游 EQ 改狠 → 本该出「该轨上游音频与已采集特征不一致,建议重新采集」的
// ⚠(04 §4.5 fingerprint watchdog,#107 实装),v5.5 还在,v5.6 没了。
//
// #107 之后碰过这条链的只有 J87 的三个 PR(#124/#131/#140),所以先立一条**不变量**用例:
// **未布防的常规采集必须完全不受 J87 影响**。这条链很长而此前只有单测(FingerprintWatch /
// TileFingerprint)与 IPC 层用例,**没有任何端到端回归** —— 这正是它能悄悄断掉的原因。
// 本用例把整条链在真 harness 里跑通:
//
//   Input[A] 逐 hop 算 kw → 攒满 100 hop 一个 tile → FNV-1a 打包 → [A] SPSC 队列
//     → Input[M] 25Hz drainFpReports → 本 slot ctrl 命令环
//     → Output[M] drainCtrl 收 kFpReport → FingerprintWatch::onReport
//     → 拿 FrameStore 里**已采集**的 kw 重算同一 tile 的基线 → 比对 → 滞回 3 条 + >10%
//     → channelStale → 桥面 §2.8 channels[].stale
//
// 判据取 `captureStale`(引擎侧真值),不看 UI。
//
// 两个必须踩准的前提,踩不准这条用例会「绿得毫无意义」:
//   ① **fp_report 只在采集 OFF 时发**(FeatRing::accumulateFp 末尾那道上报闸里的 capturing 条件)——
//      采集 ON 时这一秒的特征正在被写成新基线,拿它跟自己比毫无意义;
//   ② 第二遍必须回到**同一段时间线**,否则 tile 号对不上、基线不存在(baselineTileFingerprint
//      在 coverage 不全时返回 false),那些上报会被「无基线」分支整条跳过,分母都进不去。
// ===========================================================================
TEST_CASE("HOST SL-225:常规采集(未布防)下上游改动仍须翻出 stale", "[host][t37][v56][SL225]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // ★ 不变量:本用例**全程不布防**。J87 的门控只在布防期改口径,常规采集这条路必须原样。
    REQUIRE_FALSE(r.out.runtime().recaptureArmed);

    // —— 第一遍:常规采集,录下「上游改动前」的素材,它就是基线 ——
    r.out.setCaptureEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.5f); // ≈8.1s
    Rig::pumpMessages(400);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0); // 前置:基线确实存在
    REQUIRE_FALSE(r.out.runtime().recaptureArmed);

    // —— 采集 OFF:这是 fp 上报的**开关**(前提①),不是可有可无的一步 ——
    r.out.setCaptureEnabled(false);
    Rig::pumpMessages(200);
    REQUIRE_FALSE(r.out.captureStale(kTestChannel)); // 前置:此刻还没有任何失配定谳

    // —— 第二遍:回到同一段时间线(前提②),喂**明显不同**的素材 = 用户把上游 EQ 改狠了 ——
    // 幅度差一个数量级 ⇒ kw 差远超 0.5dB 的量化桶 ⇒ 每个 tile 的 FNV 都不同。
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.05f);
    Rig::pumpMessages(600);

    // ★ 上游改动必须被认出来(滞回 3 条 + >10%,8 秒足够攒够)。
    CHECK(r.out.captureStale(kTestChannel));
}

// [SL-225] 上一条(纯常规路径)在 feature/v1 tip 上是**绿**的 —— 那条链本身没断。
// 于是把嫌疑面推到 J87 真正改过的地方:布防/撤防走一遭之后,这条链还在不在。
// 三种走法分别对应用户可能的操作序列;判据同上,取引擎侧 captureStale。
TEST_CASE("HOST SL-225:布防→撤防之后,上游改动仍须翻出 stale", "[host][t37][v56][SL225]")
{
    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);

    // 采一段基线(采集 ON),回报采到的秒数。
    const auto layBaseline = [](Rig& r) {
        r.out.setCaptureEnabled(true);
        r.ph.timeSamples = 0;
        r.runBlocks(760, 0.5f);
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);
    };
    // 回到同一段时间线喂不同素材(= 改狠了上游 EQ),再问 stale。
    const auto upstreamChangedThenAsk = [](Rig& r, float amplitude = 0.05f) {
        r.ph.timeSamples = 0;
        r.runBlocks(760, amplitude);
        Rig::pumpMessages(600);
        return r.out.captureStale(kTestChannel);
    };

    SECTION("布防前采集 OFF:撤防把采集关回去 ⇒ fp 上报恢复,stale 照常翻出")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        layBaseline(r);

        r.out.setCaptureEnabled(false);
        r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false); // 替用户开了采集
        REQUIRE(r.out.captureEnabled());
        r.out.disarmRecapture(); // 裁定③:恢复成布防前的 OFF
        REQUIRE_FALSE(r.out.captureEnabled());
        Rig::pumpMessages(200);

        CHECK(upstreamChangedThenAsk(r));
    }

    SECTION("布防期间用户自己把采集关掉:撤防不再替他动 ⇒ 采集是 OFF,stale 照常翻出")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        layBaseline(r);

        r.out.setCaptureEnabled(false);
        r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
        r.out.setCaptureEnabled(false); // 用户接管:布防期间自己关掉
        r.out.disarmRecapture();
        REQUIRE_FALSE(r.out.captureEnabled());
        Rig::pumpMessages(200);

        CHECK(upstreamChangedThenAsk(r));
    }

    SECTION("撤防后采集仍是 ON(布防前就开着):**按 §4.5 本就不该有 stale** —— 采集 ON 期间不上报")
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        layBaseline(r); // 这一步之后采集是 ON

        r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
        r.out.disarmRecapture(); // 布防前本来就开着 ⇒ 保持开(裁定③)
        REQUIRE(r.out.captureEnabled());
        Rig::pumpMessages(200);

        // 这一条**期望为假**,而且不是缺陷:采集 ON 时这一秒的特征正被写成新基线,
        // 拿它跟自己比毫无意义(FeatRing::accumulateFp 末尾那道上报闸里的 capturing 条件)。
        // 钉住它是为了把「采集 ON 所以没提示」与「链断了所以没提示」两件事分开 ——
        // 用户看到的都是「提示不见了」,但只有后者是 bug。
        CHECK_FALSE(upstreamChangedThenAsk(r, 0.05f));

        // ⚠ 但**只有上面那条负向断言是空的**:链整个断掉它也照样绿。所以紧接着在**同一个
        // 配置上**把链跑活一次 —— 只关掉采集,别的都不动,⚠ 必须出现。两条合起来才说明
        // 「刚才没提示是因为采集 ON,不是因为链死了」(PR #146 评审建议:负向断言可空转)。
        //
        // 素材要换第三种:上一段是在**采集 ON** 下播的,它已经把基线重写成 0.05 那一版了,
        // 再拿 0.05 去比会匹配上 —— 那就又成了一条自证其说的假绿。
        r.out.setCaptureEnabled(false);
        Rig::pumpMessages(200);
        CHECK(upstreamChangedThenAsk(r, 0.3f));
    }
}

// [SL-225] 定谳落点:布防替用户开的采集会**被存进工程**。
//
// 前两条用例说明链本身没断。真正能让用户「提示莫名其妙没了」的是这条:
//   ① 用户点「重采集选区」→ [J87] 裁定① 替他打开 01 采集;
//   ② 用户此时保存工程(或宿主自动保存)→ CFGS 里 capture_enabled 落成 1;
//   ③ 重开工程 → 采集是 ON,而**布防位不持久化**(04 §4.2 ③,工作选区不落 state),
//      于是界面上没有任何「正在布防」的线索,用户也从没自己开过采集;
//   ④ 采集 ON 期间 Input 一条 fp_report 都不发(FeatRing::accumulateFp 末尾那道上报闸里的 capturing 条件)
//      —— 于是改多狠的 EQ 都不会再有 ⚠。
//
// 用户看到的就是「重采提醒消失了」,而且查不出原因:采集开关确实开着,但那不是他开的。
// 布防是**临时接管**,它替用户开的那一下不该越过一次保存活到下一个工程会话去。
TEST_CASE("HOST SL-225:布防替用户开的采集不得被存进工程", "[host][t37][v56][SL225]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);

    // 先采一段基线(⚠ 的比对对象),再由用户自己把采集关掉 —— 关着才是他要存进工程的状态。
    r.out.setCaptureEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.5f);
    Rig::pumpMessages(400);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

    r.out.setCaptureEnabled(false);
    REQUIRE_FALSE(r.out.captureEnabled());

    // 点「重采集选区」:布防替他把采集打开(裁定①)。
    r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
    REQUIRE(r.out.captureEnabled());
    REQUIRE(r.out.runtime().recaptureAutoEnabledCapture); // 确实是我们开的,不是他

    // 此刻保存工程。
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);

    // 载回这份工程(= 重开工程)。用同一个实例载回,好让 FrameStore 里的基线还在 ——
    // 下面那半条断言要靠它把整条 ⚠ 链跑到底。
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));

    // ★ 载回来的采集态必须是**用户自己选的那个**(OFF),不是布防替他开的那个。
    //   修复前:CFGS 里存的是 1,这里回 true —— 而布防位不持久化,用户完全看不出为什么。
    CHECK_FALSE(r.out.captureEnabled());
    // 布防位本来就不持久化,顺带钉住(04 §4.2 ③)。
    CHECK_FALSE(r.out.runtime().recaptureArmed);

    // ★★ 而且要真的把用户看得见的那件事跑通:改狠上游 → ⚠ 必须回来。
    //    这半条才是 SL-225 的正题 —— 上面那条只说明「开关值对了」,这条说明「提醒又出现了」。
    //    修复前:采集载回来是 ON,Input 一条 fp_report 都不发,这里恒 false。
    Rig::pumpMessages(200);
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.05f);
    Rig::pumpMessages(600);
    CHECK(r.out.captureStale(kTestChannel));
}

// ---------------------------------------------------------------------------
// [SL-226] 采集特征随工程往返 —— 重开工程泳道波形不得消失。
//
// 用户 v5.6 实测:保存 → 重开,**分段标记与分析内容都在,泳道波形全没**。
// 根因是特征持久化整条从未接通:段表走 CRVS(编解码都真接了),波形来自 FrameStore,
// 而 FEAT 节此前没有任何生产写点/读点 —— FrameStore 是纯内存,一关工程就没了。
// 两条持久化路径一条接了一条没接,所以只丢一半。
//
// 本用例走真 processor 的 get/setStateInformation,把「采集 → 存 → 毁内存 → 载 → 出图」
// 整条钉住;搬运层本身的逐 hop 往返在 tests/core/test_features_snapshot.cpp。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-226:采集特征随工程往返,重开后泳道波形仍在", "[host][v56][SL226]")
{
    juce::MemoryBlock blob;
    double coveredS = 0.0;
    std::vector<int> beforeCovered;
    std::vector<double> beforeMax;
    std::vector<double> beforeMin;

    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(200, 0.5f);
        Rig::pumpMessages(400);

        coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
        REQUIRE(coveredS > 0.0); // 前置:确实采到了东西,否则往返断言没有意义

        const auto tile = r.out.waveformOf(kTestChannel, 0.0, coveredS, 64);
        beforeCovered.assign(tile.covered.begin(), tile.covered.end());
        beforeMax.assign(tile.maxDb.begin(), tile.maxDb.end());
        beforeMin.assign(tile.minDb.begin(), tile.minDb.end());
        REQUIRE(std::count(beforeCovered.begin(), beforeCovered.end(), 0) < 64); // 存前有波形

        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // Rig 析构 = 内存里的 FrameStore 连同实例一起没了(等价于关工程)

    // 全新实例 = 重开工程。加载前必须是空的,否则下面的断言证明不了任何事。
    Rig r2;
    REQUIRE(r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);

    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(200);

    // ① 覆盖回来了。
    const double after = r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    CHECK(after == Catch::Approx(coveredS));

    // ② 波形逐列与存前对拍 —— 这一条修复前恒红:整条泳道 covered 全 0。
    const auto tile2 = r2.out.waveformOf(kTestChannel, 0.0, coveredS, 64);
    REQUIRE(tile2.covered.size() == beforeCovered.size());
    int coveredCols = 0;
    for (std::size_t i = 0; i < beforeCovered.size(); ++i)
    {
        INFO("col=" << i);
        CHECK(tile2.covered[i] == beforeCovered[i]);
        if (beforeCovered[i] != 0)
        {
            ++coveredCols;
            // 落盘存的就是量化值(int16 dB×100),回灌不再二次量化,所以包络应当原样回来。
            CHECK(tile2.maxDb[i] == Catch::Approx(beforeMax[i]));
            CHECK(tile2.minDb[i] == Catch::Approx(beforeMin[i]));
            CHECK(tile2.maxDb[i] > -160.0); // 不是哨兵
        }
    }
    CHECK(coveredCols > 0);

    // ③ 没采过的远端仍如实回「未覆盖」:回灌不许把空洞填平。
    // (变量名别用 far —— windows.h 把 far/near 定义成宏了。)
    const auto distant = r2.out.waveformOf(kTestChannel, 600.0, 610.0, 16);
    for (const int c : distant.covered)
    {
        CHECK(c == 0);
    }
}

// [SL-226] 反向①:没采集过的工程存下去不带 FEAT,读回来也不该凭空长出波形。
TEST_CASE("HOST SL-226:反向 —— 未采集的工程往返后仍无波形", "[host][v56][SL226]")
{
    juce::MemoryBlock blob;
    {
        Rig r;
        r.out.getStateInformation(blob); // 从没开过采集
        REQUIRE(blob.getSize() > 0);
    }

    Rig r2;
    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(200);

    CHECK(r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);
    const auto tile = r2.out.waveformOf(kTestChannel, 0.0, 10.0, 32);
    for (const int c : tile.covered)
    {
        CHECK(c == 0);
    }
}

// ---------------------------------------------------------------------------
// [J152] 停着也推覆盖率的两个例外(契约 §0.4 / §2.7):mBridgeReady 后首帧、clearCoverage 受理后,
// 各补发一次全量 `scvb.captureProgress`,不看走带。
//
// 用户面症状:重开一个「采过、还没分析」的工程,停着打开 Output,Tab1 一直是「当前范围内无采集
// 数据」—— 覆盖率只在播放中推,段表又是空的,分析行「覆盖 ∪ 段表」的判空两边都空;停着清除覆盖,
// 数字也不动。
//
// OutputEditor 编不进任何 C++ 测试目标(要真 WebView2);帧内容在 processor 的
// `captureProgressFrame` 里。本用例走「真采集 → 真存盘 → 新实例重开 → 停带」,按 editor 的
// 调用序列逐拍断言帧内容:周期帧 forceFull=false,首帧 / 清除后 forceFull=true。
// editor 那几跳(首帧置闩锁、清除置闩锁、闩锁传进来、出过帧才清、不可见不算)由
// `web-preview/tests/smoke-tab2-interactions.mjs` 的 [J152] 源码钉子钉。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J152:停着重开已采未析的工程 —— 就绪首帧补一次全量覆盖率,清除受理后再补一次", "[host][J152]")
{
    juce::MemoryBlock blob;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(200, 0.5f);
        Rig::pumpMessages(400);
        REQUIRE(r.out.capturedExtentSeconds() > 0.0); // 前置:确实采到了东西
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // 关工程

    // 新实例 = 重开工程。走带停着、播放头在 0(FakePlayHead 的初值),先推几块让 playhead 快照落地。
    Rig r2;
    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(200);
    r2.runBlocks(4, 0.0f);
    Rig::pumpMessages(120);

    const double extent = r2.out.capturedExtentSeconds();
    REQUIRE(extent > 0.0); // 前置:覆盖随工程回来了
    const auto pod = r2.out.playheadSnapshot();
    REQUIRE((pod.flags & scvb::engine::kPlayheadIsPlaying) == 0); // 前置:停着
    REQUIRE(pod.timeSamples == 0); // 前置:播放头在 0 —— 只取播放头的话分母窗口为空
    REQUIRE(r2.out.runtime().rangeMode == 0); // 前置:follow 档(默认)

    constexpr std::size_t kMine = static_cast<std::size_t>(kTestChannel - 1);
    constexpr std::size_t kOther = 0; // ch1:本工程从没采过
    static_assert(kOther != kMine, "对照轨必须是另一条");

    // 与 editor 的初值同形(pct 全 0,不是 reset() 的 −1 哨兵)。
    ScvbOutputAudioProcessor::CaptureProgressBaseline base;

    // ① 周期帧:停着不发(§2.7 周期档口径不变)。
    CHECK(r2.out.captureProgressFrame(base, /*forceFull=*/false).empty());

    // ② 就绪首帧(例外①):不看走带,15 轨全带,按 ch 升序。
    const auto first = r2.out.captureProgressFrame(base, /*forceFull=*/true);
    REQUIRE(first.size() == 15u);
    for (std::size_t i = 0; i < first.size(); ++i)
    {
        CHECK(first[i].ch == static_cast<int>(i) + 1);
    }
    // 分母 = [0, max(播放头 0, 已采集末端))。
    const float firstPct = first[kMine].pct;
    CHECK(firstPct > 0.0f); // ← 修复前:停着一帧都不出,Tab1 拿不到这个数
    CHECK(firstPct == Catch::Approx(r2.out.coverageOf(kTestChannel, 0.0, extent).pct));
    CHECK_FALSE(first[kMine].added.empty()); // 首帧基线为空 ⇒ 增量 = 窗口内全部覆盖
    // 没采过的轨照样在帧里(「全量」),报 0 —— 不是缺席。
    CHECK(first[kOther].pct == 0.0f);
    CHECK(first[kOther].added.empty());

    // ③ 只补一次:下一拍回到周期档,停着不发。
    CHECK(r2.out.captureProgressFrame(base, false).empty());

    // ④ 播放头停在已采集末端之后:分母跟到播放头(max 的另一半)。
    const double farS = extent * 2.0;
    r2.ph.timeSamples = static_cast<std::int64_t>(farS * kSr);
    r2.runBlocks(4, 0.0f);
    Rig::pumpMessages(60);
    {
        const auto far2 = r2.out.captureProgressFrame(base, true);
        REQUIRE(far2.size() == 15u);
        const double phS = static_cast<double>(r2.out.playheadSnapshot().timeSamples) / kSr;
        CHECK(far2[kMine].pct == Catch::Approx(r2.out.coverageOf(kTestChannel, 0.0, phS).pct));
        CHECK(far2[kMine].pct < firstPct); // 分母变大了
    }
    r2.ph.timeSamples = 0;
    r2.runBlocks(4, 0.0f);
    Rig::pumpMessages(60);
    base = ScvbOutputAudioProcessor::CaptureProgressBaseline{};
    REQUIRE_FALSE(r2.out.captureProgressFrame(base, true).empty()); // 复位到「首帧已报」的基线
    REQUIRE(r2.out.captureProgressFrame(base, false).empty());

    // ⑤ clearCoverage 受理(例外②):清掉本轨覆盖的前半 —— editor 作废基线 + 补一次全量。
    const auto covBefore = r2.out.coverageOf(kTestChannel, 0.0, extent);
    REQUIRE_FALSE(covBefore.ranges.empty());
    const double hopS = ScvbOutputAudioProcessor::featHopSeconds();
    const double coveredFromS = static_cast<double>(covBefore.ranges.front().begin) * hopS;
    const double midS = (coveredFromS + extent) * 0.5;
    REQUIRE(r2.out.clearCoverage(static_cast<std::uint16_t>(1u << kMine), 0.0, midS) > 0.0);
    base.reset();
    const auto afterClear = r2.out.captureProgressFrame(base, true);
    REQUIRE(afterClear.size() == 15u);
    // 已采集末端没动(清的是前半),分母仍是 [0, extent);数字跟着清除往下走。
    CHECK(afterClear[kMine].pct < firstPct); // ← 修复前:停着清完数字不动
    CHECK(afterClear[kMine].pct > 0.0f);
    CHECK(afterClear[kMine].pct == Catch::Approx(r2.out.coverageOf(kTestChannel, 0.0, extent).pct));
    CHECK(afterClear[kOther].pct == 0.0f);

    // ⑥ 又只补一次。
    CHECK(r2.out.captureProgressFrame(base, false).empty());

    // ⑥b 清掉本轨覆盖的**尾部**:已采集末端跟着缩短,停着的分母 = [0, 新末端) —— 与 §1.6 follow 档
    //     「分析全部」的范围是同一个量,数字答的是「分析会作用的那段里有多少已采」。所以只剩一段、
    //     清掉它后半的工程可能仍显示 100%(#322 第 1 轮复审【建议】2 举的例子),这是有意的口径。
    //     钉在这里,免得被当成回归去「修」成别的分母。
    {
        const double tailFromS = (midS + extent) * 0.5;
        REQUIRE(r2.out.clearCoverage(static_cast<std::uint16_t>(1u << kMine), tailFromS, extent + 1.0) > 0.0);
        const double newExtent = r2.out.capturedExtentSeconds();
        REQUIRE(newExtent > 0.0);
        REQUIRE(newExtent < extent);
        base.reset();
        const auto tail = r2.out.captureProgressFrame(base, true);
        REQUIRE(tail.size() == 15u);
        CHECK(tail[kMine].pct == Catch::Approx(r2.out.coverageOf(kTestChannel, 0.0, newExtent).pct));
        // 对照:分母若停在旧末端,会是另一个数 —— 这一格分得出两种口径。
        CHECK_FALSE(tail[kMine].pct == Catch::Approx(r2.out.coverageOf(kTestChannel, 0.0, extent).pct));
    }

    // ⑦ 清光全部覆盖:已采集末端归 0、播放头在 0 ⇒ 分母窗口为空。例外帧**照发**,各轨报 0 ——
    //    否则「清空了全部覆盖」那一下界面上的数字永远等不到归零。
    REQUIRE(r2.out.clearCoverage(static_cast<std::uint16_t>(1u << kMine), 0.0, extent + 1.0) > 0.0);
    REQUIRE(r2.out.capturedExtentSeconds() == 0.0);
    base.reset();
    const auto emptied = r2.out.captureProgressFrame(base, true);
    REQUIRE(emptied.size() == 15u);
    CHECK(emptied[kMine].pct == 0.0f);
    CHECK(emptied[kMine].added.empty());
    // 周期帧在空窗口下不发(既有口径)。
    CHECK(r2.out.captureProgressFrame(base, false).empty());
}

// [SL-226] 反向②:特征被清空后再保存,必须把 FEAT 一并删掉 —— 留着上一版会让重开时
// 把已经不存在的波形又捞回来。清空走**改组**这条真实用户路径([J66]:frameStore 按 channel
// 索引存、没有 group 维度,改组必须整店作废)。
TEST_CASE("HOST SL-226:反向 —— 特征清空后保存,重开不得捞回旧波形", "[host][v56][SL226]")
{
    juce::MemoryBlock withFeat;
    juce::MemoryBlock cleared;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(200, 0.5f);
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS > 0.0);
        r.out.getStateInformation(withFeat);

        r.out.setGroupId(6); // 改组 → frameStore 整店作废
        REQUIRE(r.out.groupId() == 6); // [SL-324] 读回断言
        Rig::pumpMessages(300);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);
        r.out.getStateInformation(cleared);
    }

    // 带 FEAT 的那份照常恢复(前置:证明这两份 blob 确实不同)。
    {
        Rig a;
        a.out.setStateInformation(withFeat.getData(), static_cast<int>(withFeat.getSize()));
        Rig::pumpMessages(200);
        CHECK(a.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS > 0.0);
    }
    // 清空后保存的那份,重开必须仍是空的。
    {
        Rig b;
        b.out.setStateInformation(cleared.getData(), static_cast<int>(cleared.getSize()));
        Rig::pumpMessages(200);
        CHECK(b.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);
    }
}

// [SL-226] 回归①(#147 审查【重要】①):**工程组 ≠ 当前组**时,回灌不得被 changeGroup 抹掉。
// setStateInformation 末尾会在「已 prepared 且组不同」时走 session_.changeGroup(),而它第一件事
// 就是 frameStore_.reset()。本卡初版把回灌排在它前面 —— 同组的用例全绿,换组的工程照样一片空白,
// 而「宿主先 prepareToPlay(默认组)再灌工程 chunk」正是真机常规时序(v5 实测 P0-5 同款)。
TEST_CASE("HOST SL-226:回归 —— 换组加载时波形不被 changeGroup 抹掉", "[host][v56][SL226]")
{
    juce::MemoryBlock blob;
    double coveredS = 0.0;
    {
        Rig r; // Rig 用 kTestGroup(7)
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(200, 0.5f);
        Rig::pumpMessages(400);
        coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
        REQUIRE(coveredS > 0.0);
        r.out.getStateInformation(blob); // 工程记的是组 7
    }

    // 新实例**先 prepareToPlay 在另一个组**,再灌工程 chunk —— 于是加载末尾必然走 changeGroup。
    ScvbOutputAudioProcessor out2;
    out2.setGroupId(4); // 与工程里的组 7 不同
    REQUIRE(out2.groupId() == 4); // [SL-324] 读回断言
    FakePlayHead ph;
    out2.setPlayHead(&ph);
    out2.prepareToPlay(kSr, kBlock);
    Rig::pumpMessages(200);
    REQUIRE(out2.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);

    out2.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(300);

    // ← 修复前这里恒 0:回灌完又被 changeGroup 的 frameStore_.reset() 抹掉了。
    CHECK(out2.coverageOf(kTestChannel, 0.0, 30.0).coveredS == Catch::Approx(coveredS));
    const auto tile = out2.waveformOf(kTestChannel, 0.0, coveredS, 32);
    CHECK(std::count(tile.covered.begin(), tile.covered.end(), 0) < 32);

    out2.releaseResources();
}

// [SL-226] 回归②(#147 审查【重要】②):只带 PRMS 的部分 blob(轨道预设/参数预设)不得清空已采特征。
// SL-217(#126)为 CRVS 立的规矩:「没有信息」不能读成「删除全部」。特征这条路同理 ——
// 加载一个参数预设把波形静默清光、且不可撤销,正是 SL-226 症状的镜像。
TEST_CASE("HOST SL-226:回归 —— 只带 PRMS 的预设不得清空已采波形", "[host][v56][SL226]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 0.0);

    // 造一份**只含 PRMS** 的容器(宿主的轨道预设/参数预设就是这个形状:没有 CFGS、没有 FEAT)。
    juce::MemoryBlock full;
    r.out.getStateInformation(full);
    scvb::state::StateChunks loaded;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), loaded).status ==
            scvb::state::StateLoadStatus::Ok);

    scvb::state::StateChunks presetOnly;
    presetOnly.abi = scvb::state::kCurrentAbi;
    const scvb::state::Chunk* prms = loaded.find(scvb::state::kFourccPrms);
    REQUIRE(prms != nullptr);
    presetOnly.set(scvb::state::kFourccPrms, prms->payload);
    REQUIRE(presetOnly.find(scvb::state::kFourccCfgs) == nullptr); // 前置:确实是部分 blob
    REQUIRE(presetOnly.find(scvb::state::kFourccFeat) == nullptr);

    std::vector<std::uint8_t> presetBlob;
    REQUIRE(scvb::state::encodeContainer(presetOnly, presetBlob));

    r.out.setStateInformation(presetBlob.data(), static_cast<int>(presetBlob.size()));
    Rig::pumpMessages(200);

    // ← 修复前:readFeaturesChunk 排在 CFGS 早退之前,缺 FEAT 即 reset,波形被静默清空。
    CHECK(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == Catch::Approx(coveredS));
    const auto tile = r.out.waveformOf(kTestChannel, 0.0, coveredS, 32);
    CHECK(std::count(tile.covered.begin(), tile.covered.end(), 0) < 32);
}

// [SL-226] 回归③(#147 复审【重要】③):**CFGS 损坏 ≠ 部分 blob**。
// 这是一份完整工程,只是配置节坏了 —— 特征仍必须按本工程的 FEAT 处理。不处理的话上一个工程的
// 波形会留在 FrameStore 里冒充本工程的,而 loadedChunks_ 已经换成本工程的了,
// **下次保存就把上一个工程的特征写进这个工程**。
TEST_CASE("HOST SL-226:回归 —— CFGS 损坏的完整工程不得留下上一工程的波形", "[host][v56][SL226]")
{
    // 工程 A:采过一段,存下来(带 FEAT)。
    juce::MemoryBlock blobA;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(200, 0.5f);
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS > 0.0);
        r.out.getStateInformation(blobA);
    }

    // 工程 B:**没有 FEAT**(没采过),但 CFGS 被打坏。
    juce::MemoryBlock blobBFull;
    {
        Rig r;
        r.out.getStateInformation(blobBFull);
    }
    scvb::state::StateChunks b;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(blobBFull.getData()), blobBFull.getSize(), b).status ==
        scvb::state::StateLoadStatus::Ok);
    REQUIRE(b.find(scvb::state::kFourccFeat) == nullptr); // 前置:B 确实没有特征
    // 把 CFGS 换成一段长度合法但内容过短的垃圾 → decodeOutputState 必失败。
    b.set(scvb::state::kFourccCfgs, std::vector<std::uint8_t>{0x01, 0x02, 0x03});
    std::vector<std::uint8_t> blobB;
    REQUIRE(scvb::state::encodeContainer(b, blobB));

    // 同一个实例:先载 A(有波形),再载 CFGS 损坏的 B(无波形)。
    Rig r2;
    r2.out.setStateInformation(blobA.getData(), static_cast<int>(blobA.getSize()));
    Rig::pumpMessages(200);
    REQUIRE(r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS > 0.0); // A 的波形在

    r2.out.setStateInformation(blobB.data(), static_cast<int>(blobB.size()));
    Rig::pumpMessages(200);

    // ← 修复前:CFGS 早退把回灌一并跳过,A 的波形留在 FrameStore 里冒充 B 的。
    CHECK(r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0);

    // 而且下次保存不得把 A 的特征写进 B。
    juce::MemoryBlock resaved;
    r2.out.getStateInformation(resaved);
    scvb::state::StateChunks out;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(resaved.getData()), resaved.getSize(), out).status ==
        scvb::state::StateLoadStatus::Ok);
    CHECK(out.find(scvb::state::kFourccFeat) == nullptr);
}

// [SL-226] 回归④(#147 三轮复审【重要】):「原样带走」的纪律不能挂在 loadedChunks_ 上。
//
// 三步序列:① 开一份 FEAT 是**高 codecVer**(本构建解不开)的工程 → 置 featCodecNewer_,
// 该节必须原样带走;② 载一个只带 PRMS 的预设 → loadedChunks_ 被整个换成 {PRMS},而这条路
// 不走 readFeaturesChunk、标志位不复位;③ 保存 → 若「原样回写」靠的是「chunks 从 loadedChunks_
// 拷来、什么都不做即可」,此刻 chunks 里根本没有 FEAT —— 那份不认识的字节就永久消失了。
// 修法是自己留底(preservedFeatChunk_)并在早退处**显式写回**。
TEST_CASE("HOST SL-226:回归 —— 高 codecVer 的 FEAT 经 PRMS-only 预设后仍原样带走", "[host][v56][SL226]")
{
    // 造一份 FEAT payload 为「高 codecVer」的工程:拿真实容器,把 FEAT 换成 codecVer=99 的节。
    juce::MemoryBlock baseBlob;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        r.runBlocks(120, 0.5f);
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS > 0.0);
        r.out.getStateInformation(baseBlob);
    }

    scvb::state::StateChunks base;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(baseBlob.getData()), baseBlob.getSize(), base).status ==
        scvb::state::StateLoadStatus::Ok);
    REQUIRE(base.find(scvb::state::kFourccFeat) != nullptr);

    // 高 codecVer 的 FEAT 节:tag + codecVer=99 + 其余头字段(gzip 后放进 chunk)。
    std::vector<std::uint8_t> raw;
    const auto put32 = [&raw](std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            raw.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    };
    const auto put16 = [&raw](std::uint16_t v) {
        for (int i = 0; i < 2; ++i)
            raw.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    };
    put32(scvb::state::kFeatTag);
    put16(99); // codecVer 远高于本构建
    put16(scvb::state::kFeatFlagEmbedded);
    put32(48000u);
    put32(10u);
    raw.push_back(0); // channelCount = 0
    const auto futureFeat = scvb::state::gzipCompress(raw.data(), raw.size());
    REQUIRE_FALSE(futureFeat.empty());

    base.set(scvb::state::kFourccFeat, futureFeat);
    std::vector<std::uint8_t> futureBlob;
    REQUIRE(scvb::state::encodeContainer(base, futureBlob));

    // 只带 PRMS 的预设 blob。
    scvb::state::StateChunks presetOnly;
    presetOnly.abi = scvb::state::kCurrentAbi;
    presetOnly.set(scvb::state::kFourccPrms, base.find(scvb::state::kFourccPrms)->payload);
    std::vector<std::uint8_t> presetBlob;
    REQUIRE(scvb::state::encodeContainer(presetOnly, presetBlob));

    Rig r2;
    // ① 载入高 codecVer 工程。
    r2.out.setStateInformation(futureBlob.data(), static_cast<int>(futureBlob.size()));
    Rig::pumpMessages(200);
    CHECK(r2.out.featureBytes() == static_cast<std::int64_t>(futureFeat.size())); // 解不开也如实报大小

    // ② 载入只带 PRMS 的预设(loadedChunks_ 被换成 {PRMS})。
    r2.out.setStateInformation(presetBlob.data(), static_cast<int>(presetBlob.size()));
    Rig::pumpMessages(200);

    // ③ 保存:那份解不开的 FEAT 必须**逐字节还在**。
    juce::MemoryBlock resaved;
    r2.out.getStateInformation(resaved);
    scvb::state::StateChunks out;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(resaved.getData()), resaved.getSize(), out).status ==
        scvb::state::StateLoadStatus::Ok);
    const scvb::state::Chunk* kept = out.find(scvb::state::kFourccFeat);
    REQUIRE(kept != nullptr); // ← 修复前:这里是 nullptr,用户的高版本特征被静默丢弃
    CHECK(kept->payload == futureFeat); // 逐字节相等,不是"重编了一份空的"
}

// [SL-226] 回归⑤(#147 四轮复审【建议】②):高 codecVer 的工程里**重新采集**,新数据必须存得进去。
// 「原样带走」对**没动过**的工程是对的;但若早退排在 snapshot 之前,用户「开一份读不出来的工程 →
// 泳道空 → 重新采集 → 保存」会把刚采的新数据静默丢掉,重开还是空 —— 正是本卡要治的症状换了个入口。
TEST_CASE("HOST SL-226:回归 —— 高 codecVer 工程里重新采集,新数据不得被静默丢弃", "[host][v56][SL226]")
{
    // 造一份 FEAT 为高 codecVer 的工程(手法同回归④)。
    juce::MemoryBlock baseBlob;
    {
        Rig r;
        r.out.getStateInformation(baseBlob);
    }
    scvb::state::StateChunks base;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(baseBlob.getData()), baseBlob.getSize(), base).status ==
        scvb::state::StateLoadStatus::Ok);

    std::vector<std::uint8_t> raw;
    const auto put32 = [&raw](std::uint32_t v) {
        for (int i = 0; i < 4; ++i)
            raw.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    };
    const auto put16 = [&raw](std::uint16_t v) {
        for (int i = 0; i < 2; ++i)
            raw.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    };
    put32(scvb::state::kFeatTag);
    put16(99);
    put16(scvb::state::kFeatFlagEmbedded);
    put32(48000u);
    put32(10u);
    raw.push_back(0);
    const auto futureFeat = scvb::state::gzipCompress(raw.data(), raw.size());
    REQUIRE_FALSE(futureFeat.empty());
    base.set(scvb::state::kFourccFeat, futureFeat);
    std::vector<std::uint8_t> futureBlob;
    REQUIRE(scvb::state::encodeContainer(base, futureBlob));

    Rig r;
    r.out.setStateInformation(futureBlob.data(), static_cast<int>(futureBlob.size()));
    Rig::pumpMessages(200);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == 0.0); // 解不开 → 泳道空

    // 用户重新采集。
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(150, 0.5f);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 0.0);

    juce::MemoryBlock resaved;
    r.out.getStateInformation(resaved);

    scvb::state::StateChunks out;
    REQUIRE(
        scvb::state::loadState(static_cast<const std::uint8_t*>(resaved.getData()), resaved.getSize(), out).status ==
        scvb::state::StateLoadStatus::Ok);
    const scvb::state::Chunk* kept = out.find(scvb::state::kFourccFeat);
    REQUIRE(kept != nullptr);
    CHECK(kept->payload != futureFeat); // ← 修复前:早退在 snapshot 之前,原样带走旧的、丢掉新的

    // 重开:新采的波形必须回得来。
    Rig r2;
    r2.out.setStateInformation(resaved.getData(), static_cast<int>(resaved.getSize()));
    Rig::pumpMessages(200);
    CHECK(r2.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS == Catch::Approx(coveredS));
}

// [SL-206] VAD 后验(vadP)必须有**生产者**。
//
// 定谳(ui-r2):泳道绿线的渲染侧齐全、`EnergyVad` 早就支持 `posteriorOut`、`FrameStore` 早就有
// `setVadP`、`waveformOf` 早就按 `vadP(h) > 127` 给瓦片算 vad 列 —— 唯独中间那一段没人接:
// 管线调 `runEnergyVad` 时第五参传 `nullptr`,后验算完就扔。于是 vadP 全仓**恒 0**,
// 真机绿线一次都没画出来过;而 web-preview 的 mock 自己算了一份,preview 里一直看得见 ——
// 这是「mock 盖住真机」的第三次(用户两次被它误导),所以本组用例断的是**真机数据面**。
// ===========================================================================
TEST_CASE("HOST SL-206:分析后 vadP 非全零,且与能量形状相关", "[host][t37][v55][SL206]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采一段**有声有静**交替的素材:后验若真接上了,它必须跟着这个形状走。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(60, 0.5f, 4, 4); // 有声
        r.runBlocks(40, 0.0f, 4, 4); // 静音
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 2.0);

    // 分析前:vadP 恒 0(生产者只有分析这一条路)。
    {
        const auto tile = r.out.waveformOf(kTestChannel, 0.0, coveredS, 64);
        int voicedBefore = 0;
        for (const auto v : tile.vad)
        {
            voicedBefore += v ? 1 : 0;
        }
        REQUIRE(voicedBefore == 0); // 前置:分析前没有任何有声列
    }

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    for (int waited = 0; waited < 20000; waited += 50)
    {
        Rig::pumpMessages(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    // ★ 分析后:瓦片的 vad 列**不再全零**(修复前这里恒 0 —— 绿线画不出来的直接判据)。
    constexpr int kCols = 96;
    const auto tile = r.out.waveformOf(kTestChannel, 0.0, coveredS, kCols);
    int voiced = 0;
    int coveredCols = 0;
    double kwVoiced = 0.0;
    double kwSilent = 0.0;
    int nVoiced = 0;
    int nSilent = 0;
    for (int i = 0; i < kCols; ++i)
    {
        const auto k = static_cast<std::size_t>(i);
        if (!tile.covered[k])
        {
            continue;
        }
        ++coveredCols;
        if (tile.vad[k])
        {
            ++voiced;
            kwVoiced += tile.maxDb[k];
            ++nVoiced;
        }
        else
        {
            kwSilent += tile.maxDb[k];
            ++nSilent;
        }
    }
    REQUIRE(coveredCols > 0);
    CHECK(voiced > 0); // ★ 核心:有声列存在
    CHECK(voiced < coveredCols); // 且不是「全判有声」——那等于没判

    // ★ 与能量形状相关:被判有声的列,包络峰值应显著高于被判静音的列。
    REQUIRE(nVoiced > 0);
    REQUIRE(nSilent > 0);
    CHECK(kwVoiced / nVoiced > kwSilent / nSilent + 6.0); // 至少 6dB 的差
}

TEST_CASE("HOST SL-206:后验只写本次范围,范围外的 hop 不被动", "[host][t37][v55][SL206]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 10; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 4.0);
    const double half = coveredS * 0.5;

    // 只分析后半段。
    REQUIRE(r.out.startAnalysis(0, half, coveredS).ok);
    for (int waited = 0; waited < 20000; waited += 50)
    {
        Rig::pumpMessages(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    const auto front = r.out.waveformOf(kTestChannel, 0.0, half, 48);
    const auto back = r.out.waveformOf(kTestChannel, half, coveredS, 48);
    int voicedFront = 0;
    int voicedBack = 0;
    for (std::size_t i = 0; i < 48; ++i)
    {
        voicedFront += front.vad[i] ? 1 : 0;
        voicedBack += back.vad[i] ? 1 : 0;
    }
    CHECK(voicedBack > 0); // 分析过的那一半:有声列出现
    CHECK(voicedFront == 0); // 没分析的那一半:后验没被写过,仍是 0
}

// ---------------------------------------------------------------------------
// [SL-206 复审重要②] 后验一有生产者,就同时激活了一条**以前不可能出现**的陈旧数据路径:
// `ChannelFrames::write()` 只覆写 kw/peak,**不动 vadP**;`invalidate()` 也只打洞、页留着。
// 于是「采集 → 分析 → 清除该区间 → 重采一遍别的音频」之后,kw/peak 是新的、vadP 还是上一份
// 素材的判决 —— 泳道照着**旧素材**画绿线,直到用户再分析一次。
// 修法:write() 里 O(1) 清 vadP(新特征进来 = 旧判决作废)。本例钉死它。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-206:清覆盖后重采,旧绿线不得残留", "[host][t37][v55][SL206]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // ① 采一段有声有静的素材并分析 → vadP 有值。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    const std::int64_t t0 = r.ph.timeSamples;
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(60, 0.5f, 4, 4);
        r.runBlocks(40, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 2.0);

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    for (int waited = 0; waited < 20000; waited += 50)
    {
        Rig::pumpMessages(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    const auto voicedCols = [&r](double a, double b, int cols) {
        const auto tile = r.out.waveformOf(kTestChannel, a, b, cols);
        int v = 0;
        for (int i = 0; i < cols; ++i)
        {
            v += tile.vad[static_cast<std::size_t>(i)] ? 1 : 0;
        }
        return v;
    };
    REQUIRE(voicedCols(0.0, coveredS, 64) > 0); // 前置:绿线确实出来了

    // ② 清除该区间的覆盖,再**重采一段纯静音**(与第一次完全不同的素材)。
    r.out.clearCoverage(static_cast<std::uint16_t>(1u << (kTestChannel - 1)), 0.0, coveredS);
    Rig::pumpMessages(200);
    r.ph.timeSamples = t0; // 回到原处重采
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(100, 0.0f, 4, 4); // 全静音
    }
    Rig::pumpMessages(400);

    // 前置:重采**确实落账**了(#151 复审【重要】1)。`waveformOf` 对未覆盖的列一律返回
    // covered=0/vad=0(哨兵纪律),所以下面那个 0 有**两条**通过路径:想断的那条是
    // `write()` 里 `page->vadP[idx]=0` 生效;不想要的那条是重采根本没落账
    // (FeatPuller 的 lastPulled 单调推进,playhead 回跳后这批 hop 会被整批跳过)——
    // 那时该区间自始至终没有覆盖列,断言同样为 0 而 write() 一次都没被调用,
    // 这一例就再也钉不住那行。加这条硬前置把第 2 条路堵死。
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, coveredS).coveredS > 0.0);

    // ★ 重采之后**没有再分析**:该区间的绿线必须已经作废(而不是照着旧素材继续画)。
    CHECK(voicedCols(0.0, coveredS, 64) == 0);
}

// ===========================================================================
// [SL-209] 分析结果可撤销(用户新需求)。
//
// 分析回落整轮包成**一次** CRVS 事务压进既有 UndoManager(与段编辑同栈):
// Ctrl+Z 恢复分析前的段表,Ctrl+Y 重放分析结果。
//
// 「与『分析不覆盖 user 段』共存」这条是自动成立的:事务快照的是**整个 CrvsData**,
// undo 还原的是「分析前的那一刻」—— 那一刻本来就含着这一轮会被保留的用户段与范围外
// auto 段,不需要另算「实际被替换面」。下面第二例就是拿一条用户段把这一点钉死。
//
// 契约 §1.6「撤销」行已随本卡改判为「是」([J89],2026-08-28 用户批准),§0.9 撤销表左列
// 亦已登记 analyze;变更文档 20260827-sl209-analyze-undoable.md 与改动同 PR(§5)。
// ===========================================================================
TEST_CASE("HOST SL-209:分析可撤销 —— 撤销回分析前,重做回分析结果", "[host][t37][v55][SL209]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    constexpr int kCh = 1;
    const auto beforeAnalyze = segmentsOfTrack(r.out, kCh); // 分析前(通常是空表)

    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));
    const auto afterAnalyze = segmentsOfTrack(r.out, kCh);
    REQUIRE_FALSE(afterAnalyze.empty()); // 前置:确实分析出东西了
    REQUIRE_FALSE(sameSegments(afterAnalyze, beforeAnalyze));

    // ★ 撤销:回到分析前的段表(一次分析 = 一条撤销步)。
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeAnalyze));
    // 曲线也跟着回退(撤销走的是 commitCrvsTransaction 的 rebuild 回调)。
    // 分析前是空表 → 曲线指针应为空;非空表则应有曲线。
    CHECK((activeCurveOf(r.out, kCh) != nullptr) == !beforeAnalyze.empty());

    // ★ 重做:重放分析结果(逐字节相同)。
    REQUIRE(r.out.redo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), afterAnalyze));
    CHECK(activeCurveOf(r.out, kCh) != nullptr);

    // 一次分析只压**一条**步:再撤一次应当又回到分析前,而不是停在中间态。
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeAnalyze));
}

TEST_CASE("HOST SL-209:撤销与「分析不覆盖 user 段」共存", "[host][t37][v55][SL209]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    constexpr int kCh = 2;
    // 先造一条用户段(未冻结 → 手动接管通道写曲线真身,origin=user_edited)。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, -55.0f, replaced, replacedLocked));
    const auto withUserSeg = segmentsOfTrack(r.out, kCh);
    REQUIRE(withUserSeg.size() == 1);
    REQUIRE(scvb::state::segmentOrigin(withUserSeg.front().flags) == scvb::state::SegmentOrigin::UserEdited);

    // 普通分析(不带 clearManual):ADR-008 —— 用户段必须原样保留。
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));
    {
        bool stillHasUser = false;
        for (const auto& sg : segmentsOfTrack(r.out, kCh))
        {
            if (scvb::state::segmentOrigin(sg.flags) == scvb::state::SegmentOrigin::UserEdited)
            {
                stillHasUser = true;
            }
        }
        CHECK(stillHasUser); // 前置:共存语义本身没坏
    }
    const auto afterAnalyze = segmentsOfTrack(r.out, kCh);

    // ★ 撤销:回到**分析前那一刻** —— 那一刻的表里就有这条用户段,所以它当然还在。
    //    这正是「整表快照」口径的好处:不需要另算「这一轮实际替换了哪几段」。
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), withUserSeg));

    // ★ 重做:回到分析结果(用户段仍在其中)。
    REQUIRE(r.out.redo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), afterAnalyze));
}

TEST_CASE("HOST SL-209:局部(选区)分析同样可撤销,且不碰范围外的段", "[host][t37][v55][SL209]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 10; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 4.0);

    const auto runAnalysis = [&r](double a, double b) {
        REQUIRE(r.out.startAnalysis(0, a, b).ok);
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };

    runAnalysis(0.0, coveredS); // 打底:全范围
    const auto base = segmentsOfTrack(r.out, kTestChannel);
    REQUIRE_FALSE(base.empty());

    runAnalysis(coveredS * 0.5, coveredS); // 只重分析后半段
    const auto afterPartial = segmentsOfTrack(r.out, kTestChannel);

    // ★ 撤销局部分析:整表回到打底那一轮的样子(范围外的段本来就没动,撤销后当然一致)。
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kTestChannel), base));
    REQUIRE(r.out.redo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kTestChannel), afterPartial));
}

// ---------------------------------------------------------------------------
// [#152 复审【建议】1] **空转分析不得压撤销步、不得清空重做栈**。
//
// `applyAnalysisSegments` 的每轨循环开头是 `if (src.empty()) continue;` —— 15 轨全无产出时
// 它是恒等变换。照压不误的后果:用户按一次 Ctrl+Z 段表纹丝不动,而 juce 的「新事务入栈必清
// redo 栈」语义已经把攒着的重做历史吃掉了 —— 一次什么都没发生的操作毁掉真实的重做面。
// 与本仓既有口径一致:editSegmentTransactional 判失败不进 undo(PR#55 缺陷3)、
// setVersionName 名字未变则短路不产生空事务。
//
// ★ 反向验证:把 finishAnalysis 里的 `if (tableChanged)` 守卫去掉(无条件 commit),
//   下面「redo 仍可用」与「undo 弹回的是编辑前」两条立刻红。
//   ([SL-255] 起该守卫由 `producedAny`(15 轨零产出)升级为 `tableChanged`(段表五个
//   字段全等)—— 后者是前者的真超集:零产出 ⇒ 恒等 ⇒ tableChanged 为假,本例行为不变。)
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-209:空转分析(零产出)不压撤销步、不吃掉重做栈", "[host][t37][v55][SL209]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    constexpr int kCh = 1;

    // ① 先做一笔**真实**的 CRVS 变更(setTrackManual 走 commitCrvsTransaction,§0.9 左列),
    //    攒出一条货真价实的撤销步。
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, 25.0f, replaced, replacedLocked));
    const auto afterEdit = segmentsOfTrack(r.out, kCh);
    REQUIRE_FALSE(afterEdit.empty());

    // ② 撤销再重做一次 —— 现在重做栈是空的、撤销栈有一条,状态回到 afterEdit。
    REQUIRE(r.out.undo());
    const auto beforeEdit = segmentsOfTrack(r.out, kCh);
    REQUIRE(r.out.redo());
    REQUIRE(sameSegments(segmentsOfTrack(r.out, kCh), afterEdit));

    // ③ 再撤一次,把这条步挪到**重做**侧 —— 这就是空转分析将要吃掉的那份历史。
    REQUIRE(r.out.undo());
    REQUIRE(sameSegments(segmentsOfTrack(r.out, kCh), beforeEdit));

    // ④ 采一段纯静音后分析:覆盖区有(分析受理),但一句都检不出 ⇒ 零产出。
    const auto silent = r.captureSilence();
    REQUIRE(silent.coveredS > 0.0);
    REQUIRE(r.runAnalysisIn(silent.fromS, silent.fromS + silent.coveredS, /*clearManual=*/false));
    // 前置:确实零产出。判据要盖**全 15 轨 × 两版本** —— `producedAny` 看的是整份 result,
    // 只查一轨会让「别的轨检出了一段」偷偷把前提蒙混过去(那时事务照压,本例断言的就不是守卫了)。
    {
        const auto snap = r.out.crvsSnapshot();
        std::size_t total = 0;
        for (const auto& v : snap.versions)
        {
            for (const auto& t : v.tracks)
            {
                total += t.segments.size();
            }
        }
        REQUIRE(total == 0);
    }

    // ★ 重做栈没被吃掉:那条段编辑仍重做得回来。
    CHECK(r.out.redo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), afterEdit));

    // ★ 也没多压一条空步:一次 undo 就该弹回编辑前,而不是先弹掉一条恒等步。
    CHECK(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, kCh), beforeEdit));
}

// ===========================================================================
// SL-231 长链端到端护栏(盘点矩阵见 docs/testing/long-chain-e2e-map.md)
//
// 立卡背景:04 §4.5 的指纹链在 v5.6 之前**零端到端护栏**,于是 J87 那个「布防替用户开的
// 采集态泄漏进工程」的洞一路睡到用户手里才被发现(#146 定谳)。盘点六条跨进程/跨线程长链后,
// 只有两处仍是「每一跳都有单测、整条链没人走」——本节各补一条,判据一律落在**链末端的
// 可观测量**上,不看被测物自己的内部计数器。
// ===========================================================================

// ---------------------------------------------------------------------------
// SL-231 ①:viz 发布链 —— 真 Output 的配置/曲线 → viz 段 → 只读方读回。
//
// 既有覆盖为什么不够:viz 段的读写语义有 tests/core/test_viz_plane.cpp 守着,跨进程一致性
// 有 tests/ipc/test_ipc_viz.cpp(VIZ-1/3/4)与 tests/core/test_monitor_harness.cpp 守着 ——
// 但**那三处的写方全是手搓 VizPublishInput 的 peer 或裸 VizPublisher**。真 Output 里
// `publishVizFrame()` 的那段装配(轨名 toStdString、leadMask/stereoMask 逐位、widthPct 取
// 活动版本的参数句柄、versionActive、playheadSnapshot、metaRevision 哈希)**没有任何用例
// 走过**。装配错一位——leadMask 取错字段、label 差一个下标、version 差一——段里就是错值,
// Monitor 画的就是错图,而上面那三处照样全绿。这正是 T37「数据面从未接线」那一族的形状。
//
// 判据落点 = 只读方 `VizPlane::attachReadOnly()` + `read()` 读回的帧,不碰 publisher 内部。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-231:真 Output 的配置与曲线经 viz 段发布,只读方逐字段读回", "[host][sl231][viz][e2e]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // **先切到版本 2**:`VizPublishInput::versionActive` 与 `VizSnapshot::versionActive` 的结构体
    // 默认值都是 1,而 Rig 恒在版本 1 —— 不切版本的话,把装配里那行 `in.versionActive = ...`
    // 整行删掉,断言照样绿(PR #155 复审【重要】①)。切版本还会走 rebindVersion,
    // 顺带把「切版本 → 车道/句柄重绑」这一跳一起串上。
    // [SL-484] setVersionActive 返回 false = PRINT 拒绝;这里是前提,切不过去就当场红,
    // 不能静默留在 V1 让后面的 versionActive 断言变空真。
    REQUIRE(r.out.setVersionActive(2));

    // 被观察轨:改配置 —— 这一份 runtime 就是 publishVizFrame 的输入。
    auto& cfg = r.out.runtime().channels[kTestChannel - 1];
    cfg.label = juce::String::fromUTF8("\xE4\xB8\xBB\xE5\x94\xB1 A"); // "主唱 A":走 toStdString 这一跳
    cfg.leadLock = true; // → leadMask 的 bit{ch-1}
    // 注:viz 装配**不读** configSeq(那是 ctrl 广播那一路的变化检测真源),故此处不动它。

    // 对照轨:除了**关掉 enabled** 之外一个字段都不动。没有它,「装配把同一份值填满所有轨」
    // 这类错误照样全绿。关 enabled 是为了让 onlineMask 那一格可证伪 —— Channel::enabled 默认
    // 全 true(`OutputRuntimeState::Channel::enabled` 的成员初始化),15 位恒满的话装配错位根本
    // 抓不到(复审【建议】1)。
    constexpr int kQuietCh = 10;
    REQUIRE(kQuietCh != kTestChannel);
    r.out.runtime().channels[kQuietCh - 1].enabled = false;

    // 给**版本 2** 的 width 一个和默认值不同的取值(默认 100)。装配取的是
    // `handles_.rawTrkW[v-1][ch]` —— **版本下标错一**就会读回版本 1 的 100,
    // 只断言「不是哨兵」抓不住那一位,断到具体数值才抓得住。
    constexpr float kWidthV2 = 42.0f;
    {
        auto* wp = r.out.getAPVTS().getParameter(scvb::params::widthId(2, kTestChannel));
        REQUIRE(wp != nullptr);
        wp->setValueNotifyingHost(wp->convertTo0to1(kWidthV2));
    }

    // 给被观察轨一条曲线真身(落在**刚切过去的版本 2** 上):没有曲线时车道恒哨兵,
    // 那样的断言证明不了装配跑通了。
    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 55.0f, replaced, locked));

    // source_channels 的检测是**最终一致**的:refreshSourceChannels 要等音频段头写出来才回填,
    // waitUntilInjected 之后它可能还停在 0(未检测)或 1。这里尽力等它稳定 —— 但**不作硬前提**,
    // 下面的 stereoMask 断言与 runtime 当前值耦合,不管检测到哪一步都成立。
    for (int waited = 0; waited < 3000 && r.out.runtime().channels[kTestChannel - 1].sourceChannels != 2; waited += 60)
    {
        r.runBlocks(4, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/12);
    }

    // **在最后一轮发布之前**取检测值:放在 read() 之后取的话,万一等待循环超时后它才翻成 2,
    // 「最后一次发布 → read」之间就错开一拍,等式两侧对不上(复审【建议】3)。检测是单向落定的,
    // 所以下面用**单向蕴含**断言:已经检测成 stereo ⇒ 段里那一位必须置起。
    const bool srcIsStereo = (r.out.runtime().channels[kTestChannel - 1].sourceChannels == 2);

    // 让 Output 的 viz timer 真实发布若干帧(30Hz 闸门,400ms 足够十余帧)。
    r.runBlocks(60, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    Rig::pumpMessages(400);

    scvb::PlatformSegmentBackend backend;
    scvb::VizPlane probe(backend, static_cast<scvb::u32>(kTestGroup));
    REQUIRE(probe.attachReadOnly() == scvb::InitResult::kOk);

    auto frame = std::make_unique<scvb::VizSnapshot>();
    REQUIRE(probe.read(*frame));

    // ── 帧身份与全局字段 ──
    CHECK(frame->sampleRate == static_cast<scvb::u32>(kSr));
    CHECK(frame->versionActive == 2u); // ← 不切版本的话两侧默认值都是 1,这条就没牙齿了

    // ── 逐轨装配:被观察轨 ──
    const auto bit = [](int ch) { return 1u << (ch - 1); };
    CHECK(frame->label[kTestChannel - 1] == std::string("\xE4\xB8\xBB\xE5\x94\xB1 A"));
    CHECK((frame->leadMask & bit(kTestChannel)) != 0u);

    // 车道:该轨有曲线 ⇒ 至少一列不是哨兵(全哨兵 = 车道这一跳没接上)。
    const auto& lane = frame->pan[kTestChannel - 1];
    const auto realCols = static_cast<std::size_t>(
        std::count_if(lane.begin(), lane.end(), [](std::int16_t v) { return v != scvb::kVizPanNone; }));
    CHECK(realCols > 0);

    // width:断到**具体数值**。句柄没接上 → NaN → 哨兵;版本下标错一 → 读回版本 1 的默认 100。
    // 两种都与 42 不等,一条断言同时挡住(这正是复审【重要】② 点名的那一族)。
    CHECK(frame->widthPct[kTestChannel - 1] ==
          scvb::vizPackFixed(static_cast<double>(kWidthV2), scvb::kVizWidthMin, scvb::kVizWidthMax));
    // stereo 检测值 → stereoMask;enabled 位 → onlineMask(见 VizPublisher::tick 里
    // `s.onlineMask = in.enabledMask` / `s.stereoMask = in.stereoMask` 两行)。
    // stereoMask **不硬写 true**:source_channels 由 refreshSourceChannels 从音频段头最终一致
    // 回填,硬写会把一条护栏变成时序炸弹(实测 —— 单独跑本用例时它停在 1,跟着 [analyze]
    // 一起跑就是 2)。用单向蕴含 + 下面对照轨那一位,两个错位方向都留着牙齿。
    INFO("sourceChannels(ch" << kTestChannel << ") = " << r.out.runtime().channels[kTestChannel - 1].sourceChannels);
    if (srcIsStereo)
    {
        CHECK((frame->stereoMask & bit(kTestChannel)) != 0u);
    }
    else
    {
        // 降级必须**留痕**:单向蕴含在 srcIsStereo 为假时一条断言都不执行,而 INFO 只在同
        // scope 有失败时才打印 —— 不留痕的话,「等待超时、这颗牙没咬上」的那次运行在 ctest
        // 输出里和完整跑过一模一样。这是本卡那条纪律(只认真的断言到的字段)的**运行期**版本。
        WARN("stereo 检测未在等待窗口内落定(sourceChannels != 2):本轮 stereoMask 未被断言");
    }
    CHECK((frame->onlineMask & bit(kTestChannel)) != 0u); // 该轨 enabled

    // ── 反向①:一个字段都没动的对照轨,不得被装配顺手填上 ──
    CHECK(frame->label[kQuietCh - 1].empty());
    CHECK((frame->leadMask & bit(kQuietCh)) == 0u);
    CHECK((frame->stereoMask & bit(kQuietCh)) == 0u); // 没有 Input 的轨不该被检测成 stereo
    CHECK((frame->onlineMask & bit(kQuietCh)) == 0u); // ← 刚把它 enabled 关掉了
    const auto& quietLane = frame->pan[kQuietCh - 1];
    CHECK(std::all_of(quietLane.begin(), quietLane.end(), [](std::int16_t v) { return v == scvb::kVizPanNone; }));

    // ── 播放头这一跳:帧里的 playheadSamples 随走带推进(装配读的是真 playheadSnapshot)──
    const std::int64_t firstPlayhead = frame->playheadSamples;
    r.runBlocks(60, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    Rig::pumpMessages(300);
    auto later = std::make_unique<scvb::VizSnapshot>();
    REQUIRE(probe.read(*later));
    CHECK(later->playheadSamples > firstPlayhead);
    // 发布器确实**在持续发帧**,不是两次都读到同一帧(与 MON-CHAIN「写方停摆」同口径)。
    // 注:`seq % 2 == 0` 是 read() 自己的不变量,装配错成什么样它都绿,故不拿它当判据。
    CHECK(later->seq > frame->seq);

    // ── 反向②:段是**按组**开的。邻组没有写方 ⇒ 只读方拿空态,绝不建段(VIZ-2 同口径)。
    //    没有这一条,上面所有断言在「publisher 发错组」时也可能因残段而恰好成立。
    scvb::VizPlane wrongGroup(backend, static_cast<scvb::u32>(kNoWriterGroup));
    CHECK(wrongGroup.attachReadOnly() != scvb::InitResult::kOk);
}

// ---------------------------------------------------------------------------
// SL-231 ②:自动化打印链的末跳 —— **真 processor 的权威仲裁** → 打印器 → 宿主 gesture。
//
// 既有覆盖到哪一步:「gesture 该不该开」的**决策**有 tests/core/test_authority.cpp(对
// AuthorityMode 返回的标志位做的纯结构体单测);「打印器开不开 gesture」有
// tests/core/test_printer.cpp 的 PRINTER-GUARD 系列 —— 那里已经挂了真 JUCE 参数监听器
// (CountingListener::gestureBegins),所以**这一跳不是零覆盖**。
//
// 缺的是把它们串起来的那一段:test_printer.cpp 是直接 `printer.setMode(...)` + `printer.tick()`
// 驱动一个**独立的 AutomationPrinter fixture**,从不经过 ScvbOutputAudioProcessor 自己的
// 权威仲裁(`outputEnabled_ && playing && inRange` → Print/Armed/Follow,
// ScvbOutputAudioProcessor::timerCallback 里那段 `printer_.setMode(mode)` 之前的判定)、
// 车道绑定(bindVersion/setCurves)与 25Hz 真驱动。
// 于是「仲裁算错档 → 打印器根本没进 Print → 宿主自动化车道整条是空的」这一族,
// 两边的单测都照样全绿。
//
// 这一跳漏了会怎样:裸 setValueNotifyingHost 在 Cubase 这类宿主看来是一次没有起止的孤立
// 写入,要么被记成孤立自动化点,要么在 Read 档下当场把值顶回去(那样写入根本不生效)——
// 参数值断言全绿,用户那边自动化车道却是空的。这条真机现象记在
// docs/contract-changes/20260826-j85-freeze-param-plane.md。
//
// 判据落点 = 挂在**真 processor** 上的 juce::AudioProcessorListener 收到的回调,
// 不看打印器自己的 numGesturesOpen()。
// ---------------------------------------------------------------------------
namespace
{

// 宿主替身:只记 gesture 事件,并就地做配对校验。
struct GestureSpy final : juce::AudioProcessorListener
{
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override {}
    void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails&) override {}

    void audioProcessorParameterChangeGestureBegin(juce::AudioProcessor*, int index) override
    {
        ++begins;
        if (!open.insert(index).second)
        {
            ++doubleBegin; // 同一参数连开两次 = 不配对(JUCE 侧 debug 也会 jassert)
        }
    }

    void audioProcessorParameterChangeGestureEnd(juce::AudioProcessor*, int index) override
    {
        ++ends;
        if (open.erase(index) == 0)
        {
            ++orphanEnd; // 没 begin 就 end
        }
    }

    int begins = 0;
    int ends = 0;
    int doubleBegin = 0;
    int orphanEnd = 0;
    std::set<int> open;
};

} // namespace

TEST_CASE("HOST SL-231:打印器的 gesture 真的到达宿主且 begin/end 成对", "[host][sl231][print][e2e]")
{
    // **spy 必须比 rig 活得久**:~MonoMultiRig → releaseResources() → printer_.endAllGestures()
    // 会回调监听器。spy 声明在 rig 之后的话它先析构,一旦中途抛异常跳过 removeListener,
    // 那次回调就打在已析构对象上(UAF,表现成无法解释的崩溃而不是可读的失败)。
    GestureSpy spy;

    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采集**从 0 开始**:打印区间起点 lo = 首个段的起点 ≈ 采集开始时的播放头位置。不归零的话
    // lo ≈ waitUntilInjected 推过的距离,机器越慢它越大;一旦超过正向段跑的 1.28s,
    // 区间判定全程为假、begins 恒 0 —— 那是测试自己的时序没给够,不是被测物坏。
    r.ph.timeSamples = 0;

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    // **先关输出再挂监听器**,原因有二:
    //   ① 让起点不依赖 `outputEnabled_` 的成员初值。[J169] 起新插实例的初值已经是关;这里仍显式
    //      关一次,是因为初值一旦是开,分析一出段表、走带一进区间,打印器当场就进 Print 并把
    //      gesture 全开了 —— 不先清干净,下面「重新 begin」的计数会因为 gesture 早就开着
    //      (begin 是幂等的)而恒为 0;
    //   ② 关输出会走 Follow 分支的 endAllGestures,正好给出一个干净起点。
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(300);

    r.out.addListener(&spy);

    // ── 反向:输出关着(Follow 档,host 参数是权威)⇒ 仲裁不该给出 Print,一条都不该开 ──
    //    没有这一段,下面的 begins>0 证明不了是**仲裁 + 打印器**开的。
    r.ph.timeSamples = 0;
    r.runBlocks(60, 0.5f);
    MonoMultiRig::pump(300);
    CHECK(spy.begins == 0);

    // ── 正向:开输出 + 走带回到已分析区间 ⇒ 仲裁给出 Print,打印器包 gesture 写参数 ──
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);

    CHECK(spy.begins > 0); // ← 仲裁没进 Print、或末跳裸写不包 gesture,都停在 0
    CHECK(spy.doubleBegin == 0); // ← 同一参数连开两次(JUCE debug 侧也会 jassert)
    CHECK(spy.orphanEnd == 0); // ← 没 begin 就 end

    // ── 收尾:再关输出 ⇒ endAllGestures 必须把开着的全部闭合,不给宿主留悬空 gesture ──
    const int beginsBeforeClose = spy.begins;
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(400);

    CHECK(spy.open.empty());
    CHECK(spy.ends == spy.begins);
    CHECK(spy.begins == beginsBeforeClose); // 关输出不该再开新的

    r.out.removeListener(&spy);
}

// 把走带放到 seconds,轮询到打印态变成 want。打印态是消息线程上的定时器判的,mac runner 上它的节拍不够细
// (tests/CMakeLists.txt 记的 p90 179 ms),固定时长的 pump 会偶发赶不上。判错时等满上界后返回实际状态,断言照红。
static scvb::engine::AuthorityMode printModeAt(MonoMultiRig& r, double seconds, scvb::engine::AuthorityMode want)
{
    for (int tries = 0; tries < 40; ++tries)
    {
        r.ph.timeSamples = static_cast<std::int64_t>(seconds * kSr);
        r.runBlocks(4, 0.5f);
        MonoMultiRig::pump(50);
        if (r.out.getPrinter().mode() == want)
        {
            break;
        }
    }
    return r.out.getPrinter().mode();
}

// 进到 PRINT 的共同前提:分析过、输出开着、走带在跑、播放头在段里。
static void printFromStart(MonoMultiRig& r)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.ph.timeSamples = 0;
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(300);
    r.out.setOutputEnabled(true);
    REQUIRE(printModeAt(r, 0.0, scvb::engine::AuthorityMode::Print) == scvb::engine::AuthorityMode::Print);
}

// 契约 §1.3:ON 且「播放中 ∧ 在 range 内」才是 PRINT。以前打印只看段包络:手动范围限制不了写入,界面却显示没在写。
// 反向 = 去掉 playheadInUserRange 那一条 ⇒ 范围外还是 Print。
TEST_CASE("HOST 打印:用户选的范围之外不写", "[host][print][printguard]")
{
    MonoMultiRig r;
    printFromStart(r);
    using Mode = scvb::engine::AuthorityMode;
    const auto modeAt = [&](double seconds, Mode want) { return printModeAt(r, seconds, want); };
    REQUIRE(modeAt(0.5, Mode::Print) == Mode::Print);

    int rangeMode = 2; // manual
    SECTION("手动")
    {
        rangeMode = 2;
    }
    SECTION("DAW 循环")
    {
        rangeMode = 1;
    }
    r.out.runtime().rangeMode = rangeMode;
    r.out.runtime().rangeStartS = 1.0;
    r.out.runtime().rangeEndS = 1.5;
    CHECK(modeAt(0.5, Mode::Armed) == Mode::Armed); // 范围之前
    CHECK(modeAt(1.2, Mode::Print) == Mode::Print); // 范围里
    CHECK(modeAt(2.0, Mode::Armed) == Mode::Armed); // 范围之后

    r.out.runtime().rangeMode = 0; // 跟随:不限
    CHECK(modeAt(0.5, Mode::Print) == Mode::Print);
}

// DAW 循环档的范围只有编辑器开着时才同步到 runtime。这里没有编辑器:挪了循环区,打印要跟着这一拍的循环区走,
// 读不到循环区时沿用上次的范围。反向 = 打印改回只看 runtime ⇒ 新循环区里不写、旧循环区里照写。
TEST_CASE("HOST 打印:窗口关着时挪 DAW 循环区,范围跟着走", "[host][print][printguard]")
{
    MonoMultiRig r;
    printFromStart(r);
    using Mode = scvb::engine::AuthorityMode;
    const auto modeAt = [&](double seconds, Mode want) { return printModeAt(r, seconds, want); };
    r.ph.bpm = 120.0; // 1 拍 = 0.5 秒
    r.ph.haveLoop = true;
    r.out.runtime().rangeMode = 1;
    r.out.runtime().rangeStartS = 0.0; // 编辑器上次同步到的范围
    r.out.runtime().rangeEndS = 0.5;

    r.ph.haveLoop = false; // 一次都没读到过:只能用编辑器那份
    CHECK(modeAt(0.2, Mode::Print) == Mode::Print);
    CHECK(modeAt(1.2, Mode::Armed) == Mode::Armed);

    r.ph.haveLoop = true;
    r.ph.loopStartPpq = 2.0; // 1.0–1.5 秒
    r.ph.loopEndPpq = 3.0;
    CHECK(modeAt(0.2, Mode::Armed) == Mode::Armed);
    CHECK(modeAt(1.2, Mode::Print) == Mode::Print);

    // 这一拍读不到(空循环区):沿用刚才读到的 1.0–1.5,不退回编辑器那份 0–0.5。
    // 反向 = 读不到时用 runtime_ ⇒ 这两条都翻。
    r.ph.loopStartPpq = 3.0;
    CHECK(modeAt(0.2, Mode::Armed) == Mode::Armed);
    CHECK(modeAt(1.2, Mode::Print) == Mode::Print);
}

// 以前旁路路径不发布播放头:快照冻在旁路前,停走带之后打印态卡在 Print,gesture 一直开着。
// 反向 = 去掉 publishPlayhead ⇒ 时间不动、停走带也退不出来;去掉 kPlayheadHostBypassed 那条判据 ⇒ 旁路中还在 Print。
TEST_CASE("HOST 打印:被旁路时不写,播放头照走", "[host][print][printguard]")
{
    MonoMultiRig r;
    printFromStart(r);

    juce::AudioBuffer<float> bus(2, kBlock);
    const auto runBypassed = [&](int blocks) {
        for (int b = 0; b < blocks; ++b)
        {
            for (auto& in : r.ins)
            {
                Rig::fillSine(r.inBuf, 0.25f, r.ph.timeSamples);
                in->processBlock(r.inBuf, r.midi);
            }
            bus.clear();
            r.out.processBlockBypassed(bus, r.midi);
            if (r.ph.playing)
            {
                r.ph.timeSamples += kBlock;
            }
            if ((b % 4) == 3)
            {
                MonoMultiRig::pump(8);
            }
        }
    };
    const auto runBypassedUntilArmed = [&]() {
        for (int tries = 0; tries < 40 && r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Armed; ++tries)
        {
            runBypassed(4);
            MonoMultiRig::pump(50);
        }
        return r.out.getPrinter().mode();
    };

    r.ph.timeSamples = static_cast<std::int64_t>(0.5 * kSr);
    CHECK(runBypassedUntilArmed() == scvb::engine::AuthorityMode::Armed);
    runBypassed(4);
    const auto moving = r.out.playheadSnapshot();
    CHECK((moving.flags & scvb::engine::kPlayheadIsPlaying) != 0);
    CHECK(moving.timeSamples == r.ph.timeSamples - kBlock); // 不是旁路前冻住的那一刻

    r.ph.playing = false;
    runBypassed(10);
    MonoMultiRig::pump(300);
    const auto stopped = r.out.playheadSnapshot();
    CHECK((stopped.flags & scvb::engine::kPlayheadIsPlaying) == 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Armed);

    // 解除旁路再播:回到 Print。
    r.ph.playing = true;
    CHECK(printModeAt(r, 0.5, scvb::engine::AuthorityMode::Print) == scvb::engine::AuthorityMode::Print);
}

// 硬约束 6:同组第二个 Output 只读观察。以前三态求值不看 claim:工程里存着输出开、守卫确认之后它照样进 Print,
// 和主实例抢着写同一组曲线。反向 = 去掉 session_.state() 那条判据 ⇒ 观察实例进 Print。
TEST_CASE("HOST 打印:只读观察实例不写", "[host][print][printguard]")
{
    MonoMultiRig r;
    printFromStart(r);

    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
    second->setGroupId(r.out.groupId());
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    MonoMultiRig::pump(300);
    REQUIRE(second->isReadOnly());
    second->confirmPrintGuard();
    REQUIRE_FALSE(second->printGuardPending());

    juce::AudioBuffer<float> bus(2, kBlock);
    r.ph.timeSamples = static_cast<std::int64_t>(0.5 * kSr);
    for (int b = 0; b < 16; ++b)
    {
        for (auto& in : r.ins)
        {
            Rig::fillSine(r.inBuf, 0.25f, r.ph.timeSamples);
            in->processBlock(r.inBuf, r.midi);
        }
        r.out.processBlock(r.outBuf, r.midi);
        bus.clear();
        second->processBlock(bus, r.midi);
        r.ph.timeSamples += kBlock;
        if ((b % 4) == 3)
        {
            MonoMultiRig::pump(12);
        }
    }
    MonoMultiRig::pump(300);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print); // 主实例照写
    CHECK(second->getPrinter().mode() != scvb::engine::AuthorityMode::Print);

    second->releaseResources();
    second.reset();
}

// [SL-536 / #311 复审【重要】] PRINT 区间里打印器替每条车道开着 gesture(AutomationPrinter::tick
// 「冻结 / 未冻结车道在区间内都保持打开」)。冻结通道的手动写入与它的撤销 / 重做都在同一参数上
// 写宿主,若各自再 begin/end 就会嵌套(GestureSpy 记 doubleBegin),而自己那一下 end 会替打印器
// 把宿主那边的 gesture 提前关掉(之后打印写入落在 gesture 之外)。本格断:整个过程配对不乱,
// 且撤销 / 重做之后打印器那条车道的 gesture 在宿主侧**仍然开着**。
TEST_CASE("HOST SL-536:PRINT 中冻结通道写入与撤销 / 重做不与打印器的 gesture 嵌套", "[host][sl536][print][e2e]")
{
    GestureSpy spy; // 须比 rig 活得久(理由见 SL-231 那格)
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.ph.timeSamples = 0;
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    constexpr int kCh = 1;
    const int v = r.out.versionActive();
    const juce::String panId = scvb::params::panId(v, kCh);
    auto* pan = r.out.getAPVTS().getParameter(panId);
    REQUIRE(pan != nullptr);
    const int panIdx = pan->getParameterIndex();

    // 先冻 pan(非车道参数,自己的 gesture 不与打印器相干),再从干净起点开输出进 PRINT。
    REQUIRE(r.out.uiBeginParamGesture(scvb::params::freezeId(v, kCh)));
    REQUIRE(r.out.uiSetParam(scvb::params::freezeId(v, kCh), 1.0f));
    REQUIRE(r.out.uiEndParamGesture(scvb::params::freezeId(v, kCh)));
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(300);
    r.out.addListener(&spy);
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(40, 0.5f);
    MonoMultiRig::pump(300);
    REQUIRE(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);
    REQUIRE(spy.open.count(panIdx) == 1); // 前提:打印器此刻确实替这条车道开着 gesture

    const float before = pan->convertFrom0to1(pan->getValue());
    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kCh, /*isPan=*/true, 42.0f, replaced, locked)); // 冻结通道
    CHECK(r.out.undo());
    CHECK(pan->convertFrom0to1(pan->getValue()) == Catch::Approx(before).margin(0.01));
    CHECK(r.out.redo());
    CHECK(pan->convertFrom0to1(pan->getValue()) == Catch::Approx(42.0f).margin(0.01));

    CHECK(spy.doubleBegin == 0); // 嵌套 begin
    CHECK(spy.orphanEnd == 0);
    CHECK(spy.open.count(panIdx) == 1); // 打印器那一对没被我们的 end 提前关掉

    r.runBlocks(20, 0.5f);
    MonoMultiRig::pump(200);
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(400);
    CHECK(spy.open.empty());
    CHECK(spy.ends == spy.begins);
    r.out.removeListener(&spy);
}

// ---------------------------------------------------------------------------
// [SL-489] releaseResources 之后打印器不得再开 gesture;prepareToPlay 之后照常恢复。
//
// 宿主停用 / 冻结 Output 所在轨时只调 releaseResources,不再推 processBlock ⇒ 播放头快照
// 冻在最后一次 playing 的那一帧,打印器的三道防护(非 Print / 非 playing / 无时间线)对它
// 全不开火。修前 releaseResources 只 endAllGestures、不停打印 Timer,下一拍 tick 就把
// gesture 重新打开(且再也没人闭合)。
// ⚠ [SL-527] 之后 releaseResources 还会补发一帧清掉 playing 位的快照,「非 playing」那道
// 防护从此也会开火 ⇒ 本格对「只删 stopPrinting」或「只删那次补发」都**不敏感**(两层各自
// 兜得住),只在两层同时失效时红。补发那一层由下面 SL-527 那格单独钉。
//
// 进 Print 档不走「采集 + 分析」:setTrackManual 在当前版本写一条覆盖全时间线的常值段
// (§1.16 手动接管通道),打印区间据此成立,Rig 单轨几百毫秒就进档。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-489:releaseResources 后打印器不再开 gesture,prepareToPlay 后恢复", "[host][sl489][print]")
{
    GestureSpy spy; // 须比 rig 活得久(理由见 SL-231 那格的头注)

    Rig r;
    r.ph.playing = true;
    r.runBlocks(8);

    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 40.0f, replaced, locked));
    // 先关输出再挂监听器(理由同 SL-231 那格的 ①②:[J169] 起新插实例的输出初值已经是关,仍显式关一次,
    // 让起点不依赖那个初值 —— 初值若是开,gesture 早已开着,begin 幂等 ⇒ 下面的 begins 恒 0;
    // 关输出走 endAllGestures 给出干净起点)。
    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    r.out.addListener(&spy);
    r.out.setOutputEnabled(true);

    // 前提:确实进了 Print 并开了 gesture —— 否则下面「release 后不再开」恒真。
    r.runBlocks(40);
    Rig::pumpMessages(300);
    REQUIRE(spy.begins > 0);
    REQUIRE_FALSE(spy.open.empty());

    // ★ 停用:只 release,不再推块(宿主停用轨的真实形态)。
    r.out.releaseResources();
    CHECK(spy.open.empty()); // endAllGestures 当场闭合
    const int beginsAtRelease = spy.begins;
    Rig::pumpMessages(400); // 10 拍打印 tick 的时长
    CHECK(spy.begins == beginsAtRelease); // ← 修前:冻结快照仍判 Print,下一拍重开
    CHECK(spy.open.empty());

    // 恢复:prepareToPlay 重启打印 Timer,续推块后照常开 gesture(stopPrinting 不是单程票)。
    r.out.prepareToPlay(kSr, kBlock);
    r.runBlocks(40);
    Rig::pumpMessages(300);
    CHECK(spy.begins > beginsAtRelease);

    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    r.out.removeListener(&spy);
}

// ---------------------------------------------------------------------------
// [加载守卫] 重开 output_enabled=ON 的工程:确认前打印器止于 ARMED(04 §5.3 / 契约 §1.3、§1.34)。
//
// 修前 `printGuardPending` 没有任何写 true 的地方:横幅⑦与「继续写入自动化」钮都在,三态求值
// 却不看它 —— 工程一重开、一按播放就进 PRINT,把 DAW 车道(常留在 Latch)上已录的自动化盖掉。
//
// 两个落点各有一格删除式:
//   ① setStateInformation 里「恢复 ON ⇒ 置待确认」—— 删掉则 `CHECK(printGuardPending())` 与
//      「确认前零写入」两格都红;
//   ② timerCallback 三态求值里的 `!guardPending` —— 删掉则只有「确认前零写入」那几格红,
//      `CHECK(printGuardPending())` 仍绿(故那一格必须是 CHECK 不是 REQUIRE,否则分不开)。
// 判据落点 = 挂在真 processor 上的 AudioProcessorListener(宿主替身),不看打印器内部计数。
// 进 Print 档不走「采集 + 分析」:setTrackManual 写一条覆盖全时间线的常值段(同 SL-489 那格)。
// ---------------------------------------------------------------------------
namespace
{
struct HostWriteSpy final : juce::AudioProcessorListener
{
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override { ++writes; }
    void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails&) override {}
    void audioProcessorParameterChangeGestureBegin(juce::AudioProcessor*, int) override { ++begins; }
    void audioProcessorParameterChangeGestureEnd(juce::AudioProcessor*, int) override { ++ends; }

    std::atomic<int> writes{0};
    std::atomic<int> begins{0};
    std::atomic<int> ends{0};
};
} // namespace

TEST_CASE("HOST 加载守卫:恢复 output=ON 的工程,确认前播放零写入,确认后恢复打印", "[host][loadguard][print]")
{
    HostWriteSpy spy; // 须比 rig 活得久(理由见 SL-231 那格的头注)

    Rig r;
    r.ph.playing = true;
    r.runBlocks(8);

    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 40.0f, replaced, locked));

    // 造一份「输出 ON」的工程 blob。先关一次让打印器走 endAllGestures 回到干净起点;
    // 开 → 存 → 关 三步之间**不泵消息**:25Hz tick 在消息线程,不泵就不会插进来进 PRINT。
    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    r.out.setOutputEnabled(true);
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    REQUIRE_FALSE(r.out.printGuardPending()); // 前置:本会话里没被恢复过,不该有守卫

    // ★ 宿主重开工程。
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    REQUIRE(r.out.outputEnabled()); // 前置:blob 里确实是 ON
    CHECK(r.out.printGuardPending()); // ← 落点①删掉即红

    r.out.addListener(&spy);

    // 确认前:播放中 ∧ 播放头在区间内(常值段覆盖全时间线),满足 PRINT 三与条件 —— 仍须零写入。
    r.runBlocks(40);
    Rig::pumpMessages(300);
    CHECK(spy.begins.load() == 0); // ← 落点①或②删掉即红
    CHECK(spy.writes.load() == 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Armed);

    // 确认(契约 §1.34,幂等)⇒ 下一拍起恢复正常 PRINT。这一段同时证明上面的「零写入」
    // 不是因为区间/走带条件本来就不满足 —— 条件一点没变,只多了这一次确认。
    r.out.confirmPrintGuard();
    r.out.confirmPrintGuard();
    CHECK_FALSE(r.out.printGuardPending());
    r.runBlocks(40);
    Rig::pumpMessages(300);
    CHECK(spy.begins.load() > 0);
    CHECK(spy.writes.load() > 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);

    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    r.out.removeListener(&spy);
}

// ---------------------------------------------------------------------------
// [加载守卫] 守卫的其余写点:恢复 OFF 不设守卫(且清掉上一个工程残留的);关输出即解除
// (桥面 OFF 与 [J92a] 手动开采集连带关输出两条路都走 applyOutputEnabled);
// 守卫在时再发 setOutputEnabled(true) **不算确认**(契约 P-1 候选②「复用 setOutputEnabled(true)
// 作确认信号」已被 A-29 否决,确认入口只有 §1.34);确认过后宿主再灌 ON ⇒ 重新置位([J154])。
// 删除式:删掉 applyOutputEnabled 里的清除 ⇒ 「桥面 OFF」与「J92a」两格红。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 加载守卫:恢复 OFF 不设守卫;关输出解除;开输出不算确认", "[host][loadguard]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;

    juce::MemoryBlock onBlob;
    juce::MemoryBlock offBlob;
    {
        ScvbOutputAudioProcessor donor;
        donor.setOutputEnabled(true);
        donor.getStateInformation(onBlob);
        donor.setOutputEnabled(false);
        donor.getStateInformation(offBlob);
    }

    ScvbOutputAudioProcessor out;
    // 新建实例:[J169] 起输出初值是关(跟随宿主),也不是「随工程恢复」—— 不该有守卫。
    CHECK_FALSE(out.outputEnabled());
    CHECK_FALSE(out.printGuardPending());

    // 恢复 ON ⇒ 待确认;再载一个 OFF 工程 ⇒ 清掉。
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    CHECK(out.printGuardPending());
    out.setStateInformation(offBlob.getData(), static_cast<int>(offBlob.getSize()));
    CHECK_FALSE(out.outputEnabled());
    CHECK_FALSE(out.printGuardPending());

    // 守卫在时开输出(已经是 ON)不算确认。
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    REQUIRE(out.printGuardPending());
    out.setOutputEnabled(true);
    CHECK(out.printGuardPending());

    // 桥面关输出 ⇒ 解除;不带 requireConfirm 再开回来不重新设守卫(要不要守卫由调用方决定:
    // UI 的首次开输出带 requireConfirm,见下面 [J166] 两个用例)。
    out.setOutputEnabled(false);
    CHECK_FALSE(out.printGuardPending()); // ← applyOutputEnabled 的清除删掉即红
    out.setOutputEnabled(true);
    CHECK_FALSE(out.printGuardPending());

    // [J92a] 手动开采集连带关输出 ⇒ 同样解除。
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    REQUIRE(out.printGuardPending());
    out.setCaptureEnabled(true);
    REQUIRE_FALSE(out.outputEnabled()); // 前置:互斥确实把输出关了
    CHECK_FALSE(out.printGuardPending()); // ← 同上

    out.setCaptureEnabled(false);

    // [J154] 契约 §1.34「本工程会话」的边界:确认过之后,宿主对同一实例再灌一次输出=开的状态
    // (带插件状态的撤销 / A/B 对比 / 载入预设)算新的一次会话 ⇒ 守卫重新置位。
    // 放在本用例最后:J154 未取的选项 (b)「同一实例确认过就不再重置」会让这个实例此后每次重灌都
    // 不再置位,放在前面会连带把后面各段的前置 REQUIRE 一起弄红,分不出是哪一格钉住了它。
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    REQUIRE(out.printGuardPending());
    out.confirmPrintGuard();
    REQUIRE_FALSE(out.printGuardPending());
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    CHECK(out.printGuardPending()); // ← 改成 (b) 即红
}

// ---------------------------------------------------------------------------
// [J166] 首次开输出:确认条点「知道了,开始」之前**不写**宿主自动化(用户 rc.1 实测 B69 附带:
// 「没点知道了开始，自动化还是写入了」)。
//
// 修前:UI 首次 OFF→ON 只是 `setOutputEnabled(true)` + 就地展开确认条,「知道了,开始」只把条收起,
// 引擎当拍就按「播放中 ∧ 在区间内」进 PRINT —— 确认条挂着、谁都没点,车道已经在写。
// 修法:复用加载守卫同一个判据(timerCallback 三态求值里的 `!guardPending`),首次开输出由 UI 带
// `opts.requireConfirm`,C++ 在同一次调用里把守卫置成 FirstEnable;确认入口同 §1.34。
//
// 删除式落点 = `setOutputEnabled` 里 `if (on && requireConfirm)` 那段置位:删掉 ⇒ 本格
// `CHECK(printGuardPending())`、★确认前零写入、ARMED 三格红;下一格的 FirstEnable 各格红。
// 判据落点同上面加载守卫那格 = 挂在真 processor 上的 AudioProcessorListener(宿主替身)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 首次开输出(J166):点开始之前播放零写入,点开始后恢复打印", "[host][loadguard][print][J166]")
{
    HostWriteSpy spy; // 须比 rig 活得久(理由见 SL-231 那格的头注)

    Rig r;
    r.ph.playing = true;
    r.runBlocks(8);

    int replaced = 0;
    int locked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 40.0f, replaced, locked));

    // 起点:输出关、无守卫。[J169] 起新建实例的输出初值已经是关;这里仍显式关一次,让起点不依赖那个
    // 初值(打印器也走一遍 endAllGestures 回到干净起点)。
    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    REQUIRE_FALSE(r.out.printGuardPending());

    r.out.addListener(&spy);

    // ★ UI 首次 OFF→ON:带 requireConfirm。播放中 ∧ 播放头在区间内(常值段覆盖全时间线)。
    r.out.setOutputEnabled(true, /*requireConfirm=*/true);
    REQUIRE(r.out.outputEnabled());
    CHECK(r.out.printGuardPending()); // ← 删除式落点删掉即红
    CHECK(r.out.printGuardReason() == scvb::output::PrintGuardReason::FirstEnable);

    r.runBlocks(40);
    Rig::pumpMessages(300);
    CHECK(spy.begins.load() == 0); // ★ 确认前零写入 —— 删除式落点删掉即红
    CHECK(spy.writes.load() == 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Armed);

    // 确认条挂着时切版本:ARMED 下允许切(§1.9),守卫不因此解除,仍零写入。
    REQUIRE(r.out.setVersionActive(2));
    REQUIRE(r.out.setVersionActive(1));
    r.runBlocks(20);
    Rig::pumpMessages(200);
    CHECK(r.out.printGuardPending());
    CHECK(spy.begins.load() == 0);
    CHECK(spy.writes.load() == 0);

    // 点「知道了,开始」(§1.34)⇒ 下一拍起恢复正常 PRINT。条件一点没变,只多了这一次确认 ——
    // 同时证明上面的「零写入」不是因为区间/走带条件本来就不满足。
    r.out.confirmPrintGuard();
    CHECK_FALSE(r.out.printGuardPending());
    r.runBlocks(40);
    Rig::pumpMessages(300);
    CHECK(spy.begins.load() > 0);
    CHECK(spy.writes.load() > 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);

    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    r.out.removeListener(&spy);
}

// ---------------------------------------------------------------------------
// [J166] 首次开输出守卫的其余边界(不跑音频,只看守卫位):
//   · 「撤销(回溯到跟随宿主)」= setOutputEnabled(false) ⇒ 解除;
//   · 不带 requireConfirm 的开(非首次)⇒ 不设守卫;requireConfirm 配 on=false ⇒ 不设;
//   · 已有加载守卫(Restore)时再发 requireConfirm ⇒ 来由保持 Restore(横幅⑦就是那次确认);
//   · 确认条挂着时宿主存盘 / 重灌 ⇒ 存下的是输出开,重灌后来由换成 Restore,**仍待确认**;
//   · 确认条挂着时手动开采集([J92a] 连带关输出)⇒ 解除;
//   · 上桥字面量:"restore" / "firstEnable"(web 按它分横幅⑦与确认条)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 首次开输出(J166):守卫的置位、解除与来由", "[host][loadguard][J166]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    using scvb::output::PrintGuardReason;

    juce::MemoryBlock onBlob;
    {
        ScvbOutputAudioProcessor donor;
        donor.setOutputEnabled(true);
        donor.getStateInformation(onBlob);
    }

    ScvbOutputAudioProcessor out;
    out.setOutputEnabled(false);
    REQUIRE_FALSE(out.printGuardPending());

    // 首次开 ⇒ FirstEnable;点开始 ⇒ 解除。
    out.setOutputEnabled(true, true);
    CHECK(out.printGuardReason() == PrintGuardReason::FirstEnable); // ← 删除式落点删掉即红
    out.confirmPrintGuard();
    CHECK_FALSE(out.printGuardPending());

    // 撤销 ⇒ 解除。
    out.setOutputEnabled(false);
    out.setOutputEnabled(true, true);
    REQUIRE(out.printGuardReason() == PrintGuardReason::FirstEnable);
    out.setOutputEnabled(false);
    CHECK_FALSE(out.printGuardPending());

    // 非首次(不带 requireConfirm)⇒ 不设;on=false 带 requireConfirm ⇒ 不设。
    out.setOutputEnabled(true);
    CHECK_FALSE(out.printGuardPending());
    out.setOutputEnabled(false, true);
    CHECK_FALSE(out.printGuardPending());

    // 已有加载守卫 ⇒ requireConfirm 不改来由。
    out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
    REQUIRE(out.printGuardReason() == PrintGuardReason::Restore);
    out.setOutputEnabled(true, true);
    CHECK(out.printGuardReason() == PrintGuardReason::Restore);
    out.setOutputEnabled(false);

    // 确认条挂着时存盘 → 重灌:存下的是「输出开」,重灌后来由换成 Restore,仍待确认。
    out.setOutputEnabled(true, true);
    REQUIRE(out.printGuardReason() == PrintGuardReason::FirstEnable);
    juce::MemoryBlock pendingBlob;
    out.getStateInformation(pendingBlob);
    out.setStateInformation(pendingBlob.getData(), static_cast<int>(pendingBlob.getSize()));
    CHECK(out.outputEnabled());
    CHECK(out.printGuardReason() == PrintGuardReason::Restore);
    out.setOutputEnabled(false);

    // 确认条挂着时手动开采集 ⇒ [J92a] 连带关输出 ⇒ 解除。
    out.setOutputEnabled(true, true);
    REQUIRE(out.printGuardReason() == PrintGuardReason::FirstEnable);
    out.setCaptureEnabled(true);
    REQUIRE_FALSE(out.outputEnabled());
    CHECK_FALSE(out.printGuardPending());
    out.setCaptureEnabled(false);

    // 上桥字面量(契约 §2.1 print_guard.reason 的取值域)。
    CHECK(juce::String(scvb::output::printGuardReasonName(PrintGuardReason::Restore)) == "restore");
    CHECK(juce::String(scvb::output::printGuardReasonName(PrintGuardReason::FirstEnable)) == "firstEnable");
}

// ---------------------------------------------------------------------------
// [J169 / SL-568] 新插的 Output 实例,输出开关默认「跟随宿主」(关)。
//
// 修前:新实例 `outputEnabled_` 初值为开、且不带任何守卫;[J166] 的首次开输出守卫只在桥面 OFF→ON
// 那一下置位。常规流程里打开 01 采集会经 [J92a] 连带关输出,之后再开就一定出确认条;但**局部重采集**
// (`armRecapture`)替用户开采集走的是内部那条路、不触发 J92a,于是「新实例 → 先局部重采集 → 分析 →
// 播放」一路上输出一直是开的,播放一进已分析区间就不经确认写宿主自动化。
//
// 两个落点(删除式为本机实测,跑的是 `[sl568],[loadguard],[J166]` 这 9 格):
//   ① `OutputProcessor.h` 的 `outputEnabled_` 初值 false —— 改回 true ⇒ 5 格 8 条红:下面第一格两条、
//      第二格(构造函数把 true 同步进 session_)、第三格 ★ 三条、第五格后半,以及上面
//      「HOST 加载守卫:恢复 OFF 不设守卫…」那格的新实例断言;
//   ② 构造函数里 `session_.setOutputEnabled(outputEnabled_)` —— 删掉 ⇒ 只有第二格红(DSP 仍按引擎权威
//      取曲线,改宿主参数听不出来)。①② 缺一不可:打印器三态求值读 `outputEnabled_`,音频线程的 DSP
//      权威读 `session_` 那一份。
// 载入路径**不改**(第四、五格钉「行为不变」):CFGS 解得开 ⇒ 按工程里存的值(开 ⇒ 加载守卫 Restore);
// CFGS 缺失 / 解不开 / 整份拒载 ⇒ 不动开关与守卫(保持实例当前值)。CFGS 里没有「缺这一个字段」的形态:
// 它是头部定长必备字段,读不到即整块拒载。
// ---------------------------------------------------------------------------
namespace
{
// 读一份完整 blob 里 CFGS 的 output_enabled(经生产 codec 解,不手搓字节)。
std::uint32_t cfgsOutputEnabledOf(const juce::MemoryBlock& blob)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    const auto* cfgs = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfgs != nullptr);
    scvb::state::OutputState s;
    REQUIRE(scvb::state::decodeOutputState(cfgs->payload.data(), cfgs->payload.size(), s));
    return s.outputEnabled;
}

// 把一份完整 blob 里 CFGS 的 output_enabled 换成指定值(解→改→编,其余字节照旧)。
juce::MemoryBlock blobWithOutputEnabled(const juce::MemoryBlock& src, std::uint32_t on)
{
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    const auto* cfgs = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfgs != nullptr);
    scvb::state::OutputState s;
    REQUIRE(scvb::state::decodeOutputState(cfgs->payload.data(), cfgs->payload.size(), s));
    s.outputEnabled = on;
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeOutputState(s, payload));
    chunks.set(scvb::state::kFourccCfgs, std::move(payload));
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return juce::MemoryBlock(out.data(), out.size());
}
} // namespace

TEST_CASE("HOST SL-568(J169):新插实例的输出开关默认关(跟随宿主),无守卫,存盘写 0", "[host][sl568][J169]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbOutputAudioProcessor out;

    CHECK_FALSE(out.outputEnabled()); // ← 落点① 改回 true 即红(桥面 §1.1 快照的 global.output_enabled 取的就是它)
    CHECK(out.printGuardReason() == scvb::output::PrintGuardReason::None);

    // 不碰开关就存盘:工程里记下的是关。
    juce::MemoryBlock blob;
    out.getStateInformation(blob);
    CHECK(cfgsOutputEnabledOf(blob) == 0u);
}

TEST_CASE("HOST SL-568(J169):新插实例的 DSP 跟随宿主参数(不是引擎曲线)", "[host][sl568][J169][pld]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    // 不碰输出开关:本格测的就是新插实例的初值。对照「HOST P1-D:参数 → DSP 这一跳」那格,
    // 那格是显式 setOutputEnabled(false) 之后测同一件事。
    r.runBlocks(60, 0.5f);

    const float loud = busPeakAfter(r, 12);
    REQUIRE(loud > 0.0f); // 前置:确实有声

    auto& apvts = r.out.getAPVTS();
    auto* vol = apvts.getParameter(scvb::params::volId(r.out.versionActive(), kTestChannel));
    REQUIRE(vol != nullptr);
    vol->beginChangeGesture();
    vol->setValueNotifyingHost(vol->convertTo0to1(-24.0f));
    vol->endChangeGesture();
    Rig::pumpMessages(120);

    const float quiet = busPeakAfter(r, 20);
    // ← 落点② 删掉即红:session_ 停在 OutputSession 自己的缺省(开),DSP 按引擎权威读曲线
    //   (这条轨没有曲线 ⇒ 0 dB),把宿主参数压到 −24 dB 听不出来。
    CHECK(quiet < loud * 0.5f);
}

TEST_CASE("HOST SL-568(J169):新插实例 → 先局部重采集 → 分析 → 播放,宿主参数零写入", "[host][sl568][J169][print]")
{
    HostWriteSpy spy; // 须比 rig 活得久(理由见 SL-231 那格的头注)

    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.addListener(&spy); // 从布防前挂上:整条路上的宿主参数写入都算

    // 局部重采集:三轨 × 整条时间线。armRecapture 替用户开采集走的是内部那条路,不触发 [J92a] 互斥 ——
    // 输出开关原样不动。这正是 SL-568 的洞:输出若是开的,这一路不会把它关掉。
    constexpr std::uint16_t kAllThree = 0x7;
    r.out.armRecapture(kAllThree, 0.0, 600.0, /*autoStop=*/false);
    REQUIRE(r.out.captureEnabled());
    MonoMultiRig::pump(400);
    for (int burst = 0; burst < 6; ++burst)
    {
        r.runBlocks(60, 0.5f);
        r.runBlocks(40, 0.0f);
    }
    MonoMultiRig::pump(400);
    r.out.disarmRecapture();

    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));

    // 前提:分析确实产出了非居中的段 —— 否则下面的「零写入」可能只是没东西可写。
    int pannedCh = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount && pannedCh == 0; ++ch)
    {
        if (std::abs(r.firstPan(ch)) > 1.0)
        {
            pannedCh = ch;
        }
    }
    REQUIRE(pannedCh != 0);

    // ★ 走带回到已分析区间播放。
    const auto startSample = static_cast<std::int64_t>(win.startS * kSr);
    r.ph.timeSamples = startSample;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);
    CHECK(spy.begins.load() == 0); // ← 落点① 改回 true 即红(修前的 SL-568)
    CHECK(spy.writes.load() == 0);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Follow);

    // 对照:同样的条件下把输出打开(不带 requireConfirm = 本窗口已确认过的开法,也就是修前那个默认开的
    // 状态)⇒ 真的写。证明上面的零写入不是因为区间 / 走带条件本来就不满足。
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = startSample;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);
    CHECK(spy.begins.load() > 0);
    CHECK(spy.writes.load() > 0);

    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(200);
    r.out.removeListener(&spy);
}

TEST_CASE("HOST SL-568(J169):载入工程不受新实例初值影响 —— 存的开恢复成开并进加载守卫,存的关恢复成关",
          "[host][sl568][J169][loadguard]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    using scvb::output::PrintGuardReason;

    // 夹具两份都显式写那一位,不借新实例的初值(那一位由第一格钉;这里只钉载入路径)。
    // 1 = 改前构建存下的工程(那时新实例默认开,没人关过就这么存)。
    juce::MemoryBlock base;
    {
        ScvbOutputAudioProcessor donor;
        donor.getStateInformation(base);
    }
    const juce::MemoryBlock offBlob = blobWithOutputEnabled(base, 0u);
    const juce::MemoryBlock onBlob = blobWithOutputEnabled(base, 1u);
    REQUIRE(cfgsOutputEnabledOf(offBlob) == 0u);
    REQUIRE(cfgsOutputEnabledOf(onBlob) == 1u);

    // ★ 全新实例载入存着开的工程 ⇒ 开 + 加载守卫(B69,行为不变)。
    {
        ScvbOutputAudioProcessor out;
        out.setStateInformation(onBlob.getData(), static_cast<int>(onBlob.getSize()));
        CHECK(out.outputEnabled()); // ← 把载入路径改成「一律关」即红
        CHECK(out.printGuardReason() == PrintGuardReason::Restore);
    }
    // 存着关的工程 ⇒ 关、无守卫。输出开着、确认条还挂着的实例载入它也一样:关掉,守卫清掉。
    {
        ScvbOutputAudioProcessor out;
        out.setOutputEnabled(true, /*requireConfirm=*/true);
        REQUIRE(out.printGuardReason() == PrintGuardReason::FirstEnable);
        out.setStateInformation(offBlob.getData(), static_cast<int>(offBlob.getSize()));
        CHECK_FALSE(out.outputEnabled());
        CHECK(out.printGuardReason() == PrintGuardReason::None);
    }
}

TEST_CASE("HOST SL-568(J169):不带 CFGS 的部分状态(只带 PRMS)不动输出开关 —— 开着的仍开,全新实例仍关",
          "[host][sl568][J169][loadguard]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    using scvb::output::PrintGuardReason;

    juce::MemoryBlock base;
    {
        ScvbOutputAudioProcessor donor;
        donor.getStateInformation(base);
    }
    const auto preset = blobPrmsOnly(base);

    // 在用的实例:输出开着、已确认(无守卫)—— 载一份只带 PRMS 的预设,开关与守卫都不动(改前改后同一行为)。
    {
        ScvbOutputAudioProcessor out;
        out.setOutputEnabled(true);
        REQUIRE(out.printGuardReason() == PrintGuardReason::None);
        out.setStateInformation(preset.data(), static_cast<int>(preset.size()));
        CHECK(out.outputEnabled()); // ← 在 CFGS 缺失那一支加一句「一律关」即红
        CHECK(out.printGuardReason() == PrintGuardReason::None);
    }
    // 全新实例:「没有信息」不读成「开」—— 停在新实例的初值(关),不出守卫。
    // 修前这一格是「开且无守卫」:新实例载一份不带 CFGS 的状态,同样能不经确认就写。
    {
        ScvbOutputAudioProcessor out;
        out.setStateInformation(preset.data(), static_cast<int>(preset.size()));
        CHECK_FALSE(out.outputEnabled()); // ← 落点① 改回 true 即红
        CHECK(out.printGuardReason() == PrintGuardReason::None);
    }
}

// ===========================================================================
// [SL-233] owner.lock 的 10s 周期刷新(STATE_SCHEMA §4.3)—— 生产接线那一段。
//
// 契约的判活是「pid 存在 ∧ 心跳 < 30s」,而在这张卡之前,写 owner.lock 的地方只有
// 「保存工程」与「copy-on-write」两处。后果:一个开着工程但没再保存的实例,在它上次保存
// 30s 后就被判死 —— 后开的第二个实例读到死锁,于是**不**走 copy-on-write 而直接共享同一份
// sidecar,正是 CoW 要防的那一幕(用户「另存为」出两个工程、两个都开着,重采集互相覆盖)。
//
// SidecarStore 那一层的正反向在 FEAT-SIDECAR-7/8(注入时钟)。本用例只钉**接线**:
// 25Hz tick 到底有没有把这件事做起来 —— 那正是「实现里根本没有周期刷新点」漏掉的一环。
// ===========================================================================
namespace
{
// 独享临时 sidecar 根目录,结束即恢复(含异常路径),不碰开发机上真实的 %APPDATA% 会话目录。
struct TempSidecarRoot
{
    std::filesystem::path path;
    TempSidecarRoot()
    {
        path =
            std::filesystem::temp_directory_path() / ("scvb-sl233-" + std::to_string(scvb::state::epochMsNow()) + "-" +
                                                      std::to_string(juce::Random::getSystemRandom().nextInt(1000000)));
        std::filesystem::create_directories(path);
        ScvbOutputAudioProcessor::setSidecarBaseDirForTesting(path);
    }
    ~TempSidecarRoot()
    {
        ScvbOutputAudioProcessor::setSidecarBaseDirForTesting({});
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// 最小可解的特征夹具(2 通道 × 少量 hop);内容无关紧要,要的是「有一份能过 sha256 的 sidecar」。
scvb::state::FeaturesData makeTinyFeatures()
{
    scvb::state::FeaturesData d;
    d.sampleRate = 48000;
    d.hopMs = 10;
    d.vadPresent = false;
    for (std::uint8_t ch = 1; ch <= 2; ++ch)
    {
        scvb::state::ChannelFeatures c;
        c.channelId = ch;
        constexpr std::uint32_t kHops = 32;
        c.coverage.push_back(scvb::state::HopRange{0, kHops});
        for (std::uint32_t i = 0; i < kHops; ++i)
        {
            c.kwDbq.push_back(static_cast<std::int16_t>(-3000 + static_cast<int>(i)));
            c.peakDbq.push_back(static_cast<std::int16_t>(-2000 + static_cast<int>(i)));
        }
        d.channels.push_back(std::move(c));
    }
    return d;
}

// 把一份完整 blob 的 FEAT chunk 换成「指向 guid 的 sidecar 引用节」,让加载后的实例进入
// sidecar 模式(featuresInSidecar()==true)。与生产同一套编解码,不手搓字节。
std::vector<std::uint8_t> blobWithSidecarRef(const juce::MemoryBlock& src, const std::string& guid,
                                             const std::vector<std::uint8_t>& gz, const scvb::state::FeaturesData& data)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);

    scvb::state::SidecarRef ref;
    ref.sessionGuid = guid;
    ref.sha256 = scvb::state::sha256(gz.data(), gz.size());
    ref.sidecarBytes = static_cast<std::uint64_t>(gz.size());
    auto refSection =
        scvb::state::encodeReference(ref, data.sampleRate, data.hopMs, static_cast<std::uint8_t>(data.channels.size()));
    REQUIRE_FALSE(refSection.empty());
    chunks.set(scvb::state::kFourccFeat, std::move(refSection));

    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

// 读 owner.lock 的心跳(不存在则返回 0)。
std::uint64_t heartbeatOf(const std::filesystem::path& base, const std::string& guid)
{
    scvb::state::OwnerLock lock;
    if (!scvb::state::SidecarStore(base).readOwnerLock(guid, lock))
    {
        return 0;
    }
    return lock.heartbeatEpochMs;
}
} // namespace

TEST_CASE("HOST SL-233:sidecar 模式下 25Hz tick 周期刷新 owner.lock", "[host][v56][SL233]")
{
    TempSidecarRoot root;
    scvb::state::SidecarStore store(root.path);
    const auto data = makeTinyFeatures();
    const auto gz = scvb::state::encodeFeatures(data);
    REQUIRE_FALSE(gz.empty());

    const auto self = scvb::state::currentProcessIdentity();
    REQUIRE(self.pid != 0u); // 前置:Windows 上拿得到进程身份,否则续租按设计一律拒绝

    // ---- 造一份「本进程持有」的 sidecar;心跳随后倒拨,验证 tick 有没有把它续回来。----
    std::string guid;
    juce::MemoryBlock baseBlob;
    {
        ScvbOutputAudioProcessor seed;
        guid = seed.sessionGuid().toStdString();
        seed.getStateInformation(baseBlob);
    }
    REQUIRE(store.write(guid, gz.data(), gz.size(), static_cast<std::uint32_t>(data.channels.size()),
                        scvb::state::kFeatCodecVer, self));

    const auto backdate = [&](std::int64_t agoMs) {
        scvb::state::OwnerLock lock;
        REQUIRE(store.readOwnerLock(guid, lock));
        lock.heartbeatEpochMs = static_cast<std::uint64_t>(scvb::state::epochMsNow() - agoMs);
        REQUIRE(store.writeOwnerLock(guid, lock));
        return lock.heartbeatEpochMs;
    };

    const std::vector<std::uint8_t> sidecarBlob = blobWithSidecarRef(baseBlob, guid, gz, data);

    // ---- ① 反向验证:**不在** sidecar 模式的实例不去碰 owner.lock。----
    //      关键是这个实例的 sessionGuid_ 必须**就是** guid 且锁**归它自己** —— 否则
    //      「没刷新」也可能只是因为它指着别的 guid、或者闸②「无锁不新建」拦下的,
    //      把 featuresSidecar_ 门控整个删掉用例照样过,反向验证就是空的(PR #154 复审【建议】1)。
    {
        const std::uint64_t before = backdate(20000);
        Rig r;
        // baseBlob 的 PRMS 带着 guid、FEAT 是内嵌(0 字节)→ 同一个 guid,但不在 sidecar 模式。
        r.out.setStateInformation(baseBlob.getData(), static_cast<int>(baseBlob.getSize()));
        REQUIRE(r.out.sessionGuid().toStdString() == guid); // 前置:指的就是这把锁
        REQUIRE_FALSE(r.out.featuresInSidecar()); // 前置:确实不在 sidecar 模式
        scvb::state::OwnerLock owned;
        REQUIRE(store.readOwnerLock(guid, owned));
        REQUIRE(owned.pid == self.pid); // 前置:锁归本进程,唯一拦得住它的只有 sidecar 门控
        Rig::pumpMessages(400); // 远超一拍 40ms;首拍就该做完决定
        CHECK(heartbeatOf(root.path, guid) == before); // 一个字节都没动
    }

    // ---- ② 正向:加载一份走 sidecar 的工程 → tick 把心跳续到「刚刚」。----
    std::uint64_t refreshed = 0;
    {
        const std::uint64_t before = backdate(20000);
        Rig r;
        r.out.setStateInformation(sidecarBlob.data(), static_cast<int>(sidecarBlob.size()));
        REQUIRE(r.out.featuresInSidecar()); // 前置:引用节确实解开了(sha256 过)
        REQUIRE(r.out.sessionGuid().toStdString() == guid);

        Rig::pumpMessages(400);
        refreshed = heartbeatOf(root.path, guid);
        CHECK(refreshed > before); // 续上了

        scvb::state::OwnerLock lock;
        REQUIRE(store.readOwnerLock(guid, lock));
        CHECK(scvb::state::isOwnerLockAlive(lock, scvb::state::epochMsNow()));
        CHECK(lock.pid == self.pid); // 续租只动时间戳,持有者原样
        CHECK(lock.processStartEpochMs == self.processStartEpochMs);

        // 契约效果:此刻第二个实例(别的 pid)来开同一份工程,判活 → 走 copy-on-write。
        scvb::state::ProcessIdentity other;
        other.pid = self.pid + 1u;
        other.processStartEpochMs = self.processStartEpochMs + 1u;
        other.hostName = "other";
        std::string newGuid;
        CHECK(store.copyOnWriteIfNeeded(guid, other, scvb::state::epochMsNow(), newGuid));
        CHECK(newGuid != guid);
    }

    // ---- ③ 反向验证:锁归他人时,tick 绝不把它抢过来(CoW 的判据不能被自己刷掉)。----
    {
        scvb::state::OwnerLock foreign;
        foreign.pid = self.pid + 4242u;
        foreign.processStartEpochMs = self.processStartEpochMs + 4242u;
        foreign.heartbeatEpochMs = static_cast<std::uint64_t>(scvb::state::epochMsNow() - 20000);
        foreign.heartbeatIso8601 = "1970-01-01T00:00:00Z";
        REQUIRE(store.writeOwnerLock(guid, foreign));

        Rig r;
        r.out.setStateInformation(sidecarBlob.data(), static_cast<int>(sidecarBlob.size()));
        REQUIRE(r.out.featuresInSidecar());
        Rig::pumpMessages(400);

        scvb::state::OwnerLock after;
        REQUIRE(store.readOwnerLock(guid, after));
        CHECK(after.pid == foreign.pid); // 持有者没被改
        CHECK(after.heartbeatEpochMs == foreign.heartbeatEpochMs); // 心跳没被刷
        CHECK(after.heartbeatIso8601 == foreign.heartbeatIso8601);
    }

    // ---- ③b 加载期认领:盘上是**上一会话留下的死锁**(最常见的一幕 —— 打开一份昨天存的工程)。
    //      本实例加载后认领它、tick 续上,第二份副本再打开时才判活并走 CoW。
    //      没有这一步,「只有写过 sidecar 的实例才持锁」会让续租的所有权前提永远不成立。----
    {
        scvb::state::OwnerLock dead;
        dead.pid = self.pid + 9999u; // 上一会话的进程,早已退出
        dead.processStartEpochMs = self.processStartEpochMs + 9999u;
        dead.heartbeatEpochMs =
            static_cast<std::uint64_t>(scvb::state::epochMsNow() - scvb::state::kOwnerLockAliveHeartbeatMs - 60000);
        dead.heartbeatIso8601 = "1970-01-01T00:00:00Z";
        REQUIRE(store.writeOwnerLock(guid, dead));
        REQUIRE_FALSE(scvb::state::isOwnerLockAlive(dead, scvb::state::epochMsNow())); // 前置:确实是死锁

        // 反向验证(修复前的行为):死锁摆在那儿,第二实例判死 → 不 CoW,直接共享。
        scvb::state::ProcessIdentity other;
        other.pid = self.pid + 1u;
        other.processStartEpochMs = self.processStartEpochMs + 1u;
        other.hostName = "other";
        std::string shared;
        REQUIRE_FALSE(store.copyOnWriteIfNeeded(guid, other, scvb::state::epochMsNow(), shared));

        Rig r;
        r.out.setStateInformation(sidecarBlob.data(), static_cast<int>(sidecarBlob.size()));
        REQUIRE(r.out.featuresInSidecar());

        scvb::state::OwnerLock claimed;
        REQUIRE(store.readOwnerLock(guid, claimed));
        CHECK(claimed.pid == self.pid); // 加载期就认领下来了(sha256 过之后才认)
        CHECK(scvb::state::isOwnerLockAlive(claimed, scvb::state::epochMsNow()));

        Rig::pumpMessages(400); // tick 继续续租
        scvb::state::OwnerLock afterTick;
        REQUIRE(store.readOwnerLock(guid, afterTick));
        CHECK(afterTick.pid == self.pid);
        CHECK(scvb::state::isOwnerLockAlive(afterTick, scvb::state::epochMsNow()));

        // 正向:此刻第二实例来开同一份工程 → 判活 → 走 CoW(这正是 SL-233 要根治的那一幕)。
        std::string newGuid;
        CHECK(store.copyOnWriteIfNeeded(guid, other, scvb::state::epochMsNow(), newGuid));
        CHECK(newGuid != guid);
    }

    // ---- ④ 实例关掉后不再有人续租 → 30s 后按契约判死(租约不是永久的)。----
    scvb::state::OwnerLock lease;
    lease.pid = self.pid;
    lease.processStartEpochMs = self.processStartEpochMs;
    lease.heartbeatEpochMs = refreshed;
    CHECK_FALSE(scvb::state::isOwnerLockAlive(lease, static_cast<std::int64_t>(refreshed) +
                                                         scvb::state::kOwnerLockAliveHeartbeatMs));
}

// ===========================================================================
// [SL-395 R10] **老工程(embedded=0)保存一次 ⇒ 特征收回内嵌 + 外部目录回收** —— 钉**生产那一跳**。
//
// 为什么不能只靠 core 的 `FEAT-SIDECAR-11`:那一格把 `OutputProcessor.cpp:1545-1571` 的分支
// **复刻**了一遍(`store.remove` 是用例自己调的),把生产里那句
// `store.remove(sessionGuid_.toStdString())`(`OutputProcessor.cpp:1569`)整行删掉,它**照样全绿** ——
// 而那一段注释防的正是「工程里一份、sidecar 里另一份」的双源分叉(gates 复审第 2 轮的 inline 指出)。
// 本用例走**真** `setStateInformation` / `getStateInformation`:删掉生产那行会红在「目录仍在」
// (删除式 **D6**)。core 那一格降为「同形复刻」:不依赖 JUCE、断言面窄、失败定位快。
//
// 夹具全部是现成的:`TempSidecarRoot`(`:5819`)/ `makeTinyFeatures` / `blobWithSidecarRef`(`:5863`),
// 与上面 `HOST SL-233` 的 ② 段同一条链(那份已经在做「加载一份走 sidecar 的工程」)。
// ===========================================================================
TEST_CASE("HOST SL395:老工程(embedded=0)保存一次 ⇒ 特征收回内嵌 + 外部目录回收", "[host][v56][SL395]")
{
    TempSidecarRoot root;
    scvb::state::SidecarStore store(root.path);
    const auto data = makeTinyFeatures();
    const auto gz = scvb::state::encodeFeatures(data);
    REQUIRE_FALSE(gz.empty());

    const auto self = scvb::state::currentProcessIdentity();
    REQUIRE(self.pid != 0u); // 前置:Windows 上拿得到进程身份(与 HOST SL-233 同;否则第三道闸行为不同)

    std::string guid;
    juce::MemoryBlock baseBlob;
    {
        ScvbOutputAudioProcessor seed;
        guid = seed.sessionGuid().toStdString();
        seed.getStateInformation(baseBlob);
    }
    REQUIRE(store.write(guid, gz.data(), gz.size(), static_cast<std::uint32_t>(data.channels.size()),
                        scvb::state::kFeatCodecVer, self));
    const std::vector<std::uint8_t> sidecarBlob = blobWithSidecarRef(baseBlob, guid, gz, data);
    REQUIRE(std::filesystem::exists(store.sessionDir(guid)));

    Rig r;
    // ---- ① 读路径:老工程载入 ⇒ 特征来自外部文件(设置页此刻显示「外置」)----
    r.out.setStateInformation(sidecarBlob.data(), static_cast<int>(sidecarBlob.size()));
    REQUIRE(r.out.sessionGuid().toStdString() == guid);
    REQUIRE(r.out.featuresInSidecar()); // 前置:引用节解开了(sha256 过)
    REQUIRE(std::filesystem::exists(store.sessionDir(guid)));

    // ---- ② 保存一次 ⇒ 装内嵌载荷 + 回收外部副本(生产:`writeFeaturesChunk` 的 `wasSidecar` 支)----
    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    // ★ D6 锚点:注掉生产 `OutputProcessor.cpp:1569` 的 `store.remove(...)` ⇒ **下面第二条**红
    //   (第一条不受影响:`featuresSidecar_` 由 `:1548` 的 installFeat 置假,在三道闸之前)。
    //   两条都用 CHECK 而非 REQUIRE:一次把「收回内嵌」与「目录回收」的实得都照出来。
    CHECK_FALSE(r.out.featuresInSidecar()); // 收回内嵌
    CHECK_FALSE(std::filesystem::exists(store.sessionDir(guid))); // 外部目录已回收

    // ---- ③ 存下来的这一份**自足**:再开一次、不碰外部目录也拿得到特征 ----
    {
        Rig r2;
        r2.out.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
        CHECK(r2.out.sessionGuid().toStdString() == guid);
        CHECK_FALSE(r2.out.featuresInSidecar());
        CHECK(r2.out.featureBytes() > 0); // 特征体来自工程内嵌那一节,不是空载荷
    }
}

// ===========================================================================
// [SL-234] CFGS 的 ui.scale 在**加载期**也要夹取。
//
// §7.3:setStateInformation 处理的是用户工程文件里的不可信字节,范围字段必须先校验再用。
// 此前夹取只在桥面 setUiScale 那一处 —— 手改过 / 被别的工具写坏 / 跨版本的工程带一个
// 0 或几万的 uiScale,会被原样吃进去,再由「设计盒 × 档位」算出一个 0 像素或几万像素的窗口。
// 两个插件同一处缺口,一并钉住。
// ===========================================================================
namespace
{
// 把一份完整 blob 里的 CFGS.uiScale 换成指定值(经生产 codec 解→改→编,不手搓字节)。
std::vector<std::uint8_t> blobWithOutputUiScale(const juce::MemoryBlock& src, std::uint32_t percent)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    const auto* cfgs = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfgs != nullptr);

    scvb::state::OutputState s;
    REQUIRE(scvb::state::decodeOutputState(cfgs->payload.data(), cfgs->payload.size(), s));
    s.uiScale = percent;
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeOutputState(s, payload));
    chunks.set(scvb::state::kFourccCfgs, std::move(payload));

    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

std::vector<std::uint8_t> blobWithInputUiScale(const juce::MemoryBlock& src, std::uint32_t percent)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    const auto* cfgs = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfgs != nullptr);

    scvb::state::InputState s;
    REQUIRE(scvb::state::decodeInputState(cfgs->payload.data(), cfgs->payload.size(), s));
    s.uiScale = percent;
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeInputState(s, payload));
    chunks.set(scvb::state::kFourccCfgs, std::move(payload));

    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}
} // namespace

TEST_CASE("HOST SL-234:加载期 CFGS.uiScale 越界值夹到边界", "[host][v56][SL234]")
{
    const int lo = juce::roundToInt(scvb::bridge::plugin::MinUiScale * 100.0f);
    const int hi = juce::roundToInt(scvb::bridge::plugin::MaxUiScale * 100.0f);

    // 不碰开发机真实全局默认:构造期会读它,而本用例要的是「工程里那个值走完加载路径」。
    struct TempStore
    {
        juce::File dir = juce::File::createTempFile("scvb-sl234")
                             .getSiblingFile("scvb-sl234-" + juce::String(juce::Random::getSystemRandom().nextInt64()));
        TempStore()
        {
            dir.createDirectory();
            scvb::uidefaults::setStorageDirForTesting(dir);
        }
        ~TempStore()
        {
            scvb::uidefaults::setStorageDirForTesting({});
            dir.deleteRecursively();
        }
    } store;

    juce::MemoryBlock outBase;
    juce::MemoryBlock inBase;
    {
        ScvbOutputAudioProcessor a;
        a.getStateInformation(outBase);
        ScvbInputAudioProcessor b;
        b.getStateInformation(inBase);
    }

    // ---- ① Output:越界值分别夹到上/下界。0xFFFFFFFF 是**大**值,必须夹到上界 ——
    //      先 static_cast<int> 再夹会把它折成 -1、"恰好"落到下界,那是溢出撞对的。----
    const std::vector<std::pair<std::uint32_t, int>> outOfRange{{0u, lo}, {1u, lo}, {5000u, hi}, {0xFFFFFFFFu, hi}};
    for (const auto& [stored, expect] : outOfRange)
    {
        const auto blob = blobWithOutputUiScale(outBase, stored);
        ScvbOutputAudioProcessor a;
        a.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(a.uiScalePercent() == expect);
    }

    // ---- ② 反向验证:区间内的值原样加载(不是「一律夹成边界」把用户档位吃掉)。----
    for (const int ok : {lo, 100, 125, hi})
    {
        const auto blob = blobWithOutputUiScale(outBase, static_cast<std::uint32_t>(ok));
        ScvbOutputAudioProcessor a;
        a.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(a.uiScalePercent() == ok);
    }

    // ---- ③ Input 侧同一处缺口(加载期不夹取,只在桥面夹),正反向同款。----
    const std::vector<std::pair<std::uint32_t, int>> inOutOfRange{{0u, lo}, {5000u, hi}, {0xFFFFFFFFu, hi}};
    for (const auto& [stored, expect] : inOutOfRange)
    {
        const auto blob = blobWithInputUiScale(inBase, stored);
        ScvbInputAudioProcessor b;
        b.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(b.bridgeUiScalePercent() == expect);
    }
    for (const int ok : {lo, 100, hi})
    {
        const auto blob = blobWithInputUiScale(inBase, static_cast<std::uint32_t>(ok));
        ScvbInputAudioProcessor b;
        b.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        CHECK(b.bridgeUiScalePercent() == ok);
    }
}

// ===========================================================================
// [SL-240] 泳道绿线「有时有有时没,而且**播放到哪消失到哪**」(用户 v5.6.2 实测,
// Cubase 15 Pro)。
//
// 定谳:`FeatRing` 写侧的 hop 是**时间线序号**(`FeatRunState::nextHop`,回卷 seek 起
// 新 run 时按播放头重算),所以「采集开着又放一遍同一段」= 拿同样的 hop 号再写一遍。
// 而 SL-206 在 `ChannelFrames::write()` 里**无条件**清 vadP(「新特征进来 = 旧判决
// 作废」),于是每重播一次,已分析段的绿线就被播放头一路抹过去 —— 「有时有有时没」
// = 分析完之后有没有再播过。
//
// 修法见 `FrameStore.cpp` 里那段注释:只在数据**真被换掉**时作废(该 hop 还没覆盖 /
// 布防重采集期)。下面两例分守两边 —— 一例守「重播不许抹」,一例守「布防重采要抹」。
// 两例都断**真机数据面**(waveformOf 的 vad 列),不碰 mock:vadP 正是 mock 说谎的
// 前科之一(SL-206 头注记的第三次)。
// ===========================================================================
namespace
{
/** 该轨 [a,b) 上被判有声的瓦片列数(泳道绿线的直接判据)。 */
int voicedColsOf(ScvbOutputAudioProcessor& out, double a, double b, int cols)
{
    const auto tile = out.waveformOf(kTestChannel, a, b, cols);
    int v = 0;
    for (int i = 0; i < cols; ++i)
    {
        v += tile.vad[static_cast<std::size_t>(i)] ? 1 : 0;
    }
    return v;
}

/** 采一段有声有静交替的素材(两例共用同一份素材形状)。 */
void captureBursts(Rig& r, int bursts = 8)
{
    for (int i = 0; i < bursts; ++i)
    {
        r.runBlocks(60, 0.5f, 4, 4); // 有声
        r.runBlocks(40, 0.0f, 4, 4); // 静音
    }
}

/** 等分析跑完(与本文件其余分析用例同一等法)。 */
void waitAnalysis(Rig& r)
{
    for (int waited = 0; waited < 20000; waited += 50)
    {
        Rig::pumpMessages(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
}
} // namespace

TEST_CASE("HOST SL-240:分析完再放一遍,已分析段的绿线不许被播放抹掉", "[host][t37][v56][SL240]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // ① 采集 → 分析 → 绿线出来。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    const std::int64_t t0 = r.ph.timeSamples;
    captureBursts(r);
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    REQUIRE_FALSE(r.out.analysisRunning());

    const double half = coveredS * 0.5;
    const int voicedBefore = voicedColsOf(r.out, 0.0, half, 64);
    REQUIRE(voicedBefore > 0); // 前置:绿线确实画出来了

    // ② 在**尾巴**上打个洞。这个洞与断言区(前半段)不相交,它只有一个用途:
    //    给下面「重播确实落账了」一条**不依赖 vadP** 的硬证据 —— 洞被重新填上,
    //    就说明 FeatPuller 真的把这一段的 hop 又拉了一遍、write() 真的跑过。
    //    没有它的话,「绿线还在」有两条通过路径:想断的那条是 write() 保住了判决,
    //    不想要的那条是重播压根没落账(playhead 回跳后整批被跳过)—— 后者同样绿,
    //    这一例就再也钉不住那几行。同一个坑 SL-206 那例记过一次。
    const double holeStartS = coveredS * 0.9;
    const auto mask = static_cast<std::uint16_t>(1u << (kTestChannel - 1));
    REQUIRE(r.out.clearCoverage(mask, holeStartS, coveredS) > 0.0);
    Rig::pumpMessages(200);
    REQUIRE(r.out.coverageOf(kTestChannel, holeStartS, coveredS).coveredS == Catch::Approx(0.0));

    // ③ 回到原处,**采集仍开着**,把同一段再放一遍(= 用户按下播放)。
    //    不清覆盖、不布防重采 —— 这就是「又听了一遍」而已。
    r.ph.timeSamples = t0;
    captureBursts(r);
    Rig::pumpMessages(400);

    // 硬前置:洞被填回来了 ⇒ 这一段的 write() 确实又跑了一遍。
    REQUIRE(r.out.coverageOf(kTestChannel, holeStartS, coveredS).coveredS > 0.0);

    // ★ 核心:前半段(没打洞、没重采)的绿线必须原样还在。
    //   修复前这里是 0 —— 播放头走到哪,vadP 就被抹到哪。
    CHECK(voicedColsOf(r.out, 0.0, half, 64) == voicedBefore);
}

TEST_CASE("HOST SL-240:布防重采集期重采,旧绿线仍须作废", "[host][t37][v56][SL240]")
{
    // 上一例把「无条件清」摘掉之后,布防重采这一路会跟着丢 —— §1.23 明写布防
    // **保留既有覆盖**(门控只挡写入),所以 write() 里那条「没覆盖才清」看不见它。
    // 这一例守住那条显式支路(OutputProcessor → OutputSession → ChannelFrames)。
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    const std::int64_t t0 = r.ph.timeSamples;
    captureBursts(r);
    Rig::pumpMessages(400);

    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 30.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    REQUIRE_FALSE(r.out.analysisRunning());
    // 断言窗口整段前移 0.2s,理由见文末那条 CHECK 的注释(回放装置的 run 起点边)。
    constexpr double kEdgeS = 0.2;
    REQUIRE(voicedColsOf(r.out, kEdgeS, coveredS, 64) > 0); // 前置:绿线出来了

    // 布防整段重采(覆盖按契约原样留着),回到原处重放一段**纯静音**。
    //
    // 布防右界给 2s 余量:`coveredS` 是「覆盖了多少秒」而不是「覆盖到几秒」,而布防门是
    // `toHop(endS)` 截断的**半开**区间 —— 正好卡在右界上的那个 hop 会落在门外、旧判决
    // 留着,于是瓦片最后一列仍判有声。本机实测没撞上(唯一的残留在**左**边界,见文末),
    // 这 2s 是不让它在别的机器上变成偶发红。
    const auto mask = static_cast<std::uint16_t>(1u << (kTestChannel - 1));
    r.out.armRecapture(mask, 0.0, coveredS + 2.0, /*autoStop=*/false);
    Rig::pumpMessages(200);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, coveredS).coveredS > 0.0); // 布防不清覆盖

    r.ph.timeSamples = t0;
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(100, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);

    // ★ 换了素材:重采到的那一整段绿线必须已经作废(没再分析过,不该照着旧素材继续画)。
    //
    // 窗口从 0.2s 起、不从 0 起:回卷 seek 起的**新 run** 与第一遍「采集开关翻 ON」起的那个
    // run,hop 栅格对齐点不一样(`pendingSkip` 各自吃掉一段不足一 hop 的余数),于是开头
    // 有几个 hop 这一遍压根没被重写,旧判决自然留着。实测**就 1 个 hop**(853 列的瓦片里
    // 第 3 列,≈30ms)。那是**用例这个回放装置**的边,不是产品的边 —— 真机里用户按停再播,
    // 两个 run 的起点本来就不必对齐。kEdgeS = 20 个 hop 的余量,把它整个让出去。
    CHECK(voicedColsOf(r.out, kEdgeS, coveredS, 64) == 0);
}

// ===========================================================================
// [SL-242] 段级「恢复自动」的作用域 —— 只动选中那一段。
//
// 用户实测(v5.6.2 终验 A7,Cubase 15 Pro):点一个**小片段**的「恢复自动」,结果
// 整个大片段被合并、全部回了自动。定谳两条独立成因:
//   ① web 侧:检查器那枚钮发的是**轨级** scope(`{tracksMask}`,不带范围)——
//      整轨的手动段一次清光(修在 tab-wave.js 的 segmentRestoreScope);
//   ② native 侧:范围 → hop 窗**截断**取整,`cfg.rangeStartSample` 会落到 startS
//      之前最多一个 hop(10ms)。applyAnalysisSegments 判 `outsideRange` 读的就是
//      这个数,于是紧贴范围左边、`t1 == startS` 的那一段被判成「与范围相交」而删掉;
//      本次分析只产出 [rangeStart, rangeEnd) 内的段,补不回它 ⇒ **左邻段整段消失**。
//      10ms 的重叠毁掉一个任意长的段,用户看到的就是「大片段被合并」。
//
// 本用例守的是 ②(①在 web 冒烟侧守)。够得着 ② 的前提是段边界**非 hop 对齐** ——
// 那正是用户编辑过的边界(split / move_boundary,§5.4),所以这里先切一刀。
// split 的后置是两子段 locked=true(锁定段本就免疫),故还要显式解锁,把「origin
// 这层保护被 clearManual 放开、锁那层不在」这个真正暴露的形状造出来。
//
// 反向验证:把 AnalyzeScopeMath.h 的 `analyzeHopWindow` 改回截断
// (`std::floor(... / hopS)` 取 firstHop),③ 的左邻段断言必红。
// ===========================================================================
TEST_CASE("HOST [SL-242] 段级 clearManual 不得吃掉左邻段", "[host][t37][analyze][SL242]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int burst = 0; burst < 8; ++burst)
    {
        r.runBlocks(50, 0.5f, 4, 4);
        r.runBlocks(30, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 0.0);

    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto waitDone = [&r]() {
        for (int waited = 0; waited < 20000; waited += 50)
        {
            Rig::pumpMessages(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return;
            }
        }
        FAIL("analysis did not finish");
    };
    // 「一个字节都没变」的判据:五个字段全等(t0/t1/flags/pan/volDb)。只比 t0/t1 会漏掉
    // 「边界没动但 origin 被清了」,只比 flags 会漏掉「段还在但被挪了」,不比值会漏掉
    // 「段还在、origin 也对,但 pan/vol 被本轮产出改写了」。
    const auto sameSeg = [](const scvb::state::Segment& a, const scvb::state::Segment& b) {
        return a.t0 == b.t0 && a.t1 == b.t1 && a.flags == b.flags && std::abs(a.pan - b.pan) < 1e-6f &&
               std::abs(a.volDb - b.volDb) < 1e-6f;
    };

    // ---- ① 全量分析一遍,拿一张 auto 段表(边界都是 hop 对齐的)。----
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/false).ok);
    waitDone();
    REQUIRE(segsOf().size() >= 1);

    // ---- ② 在首段里切一刀,造出「大自动段内的小手动段」。----
    // 切点刻意 **+7 样本**:非 hop 对齐(48k 下一个 hop = 480 样本)。对齐的切点
    // 走不到本用例的靶子 —— 那正是这个缺陷在 DAW 里难现形的原因。
    const auto seed = segsOf();
    const std::int64_t span = seed[0].t1 - seed[0].t0;
    REQUIRE(span > 4800); // 至少 100ms,切完两半都还够一个 hop
    const std::int64_t cut = seed[0].t0 + span / 2 + 7;
    REQUIRE(cut % 480 != 0); // 门槛本身要成立,否则这条用例什么都没证明

    scvb::state::SegmentEditArgs split;
    split.op = scvb::state::SegmentEditOp::Split;
    split.segIdx = 0;
    split.tSamples = cut;
    // ⚠ editSegment 的 track 是 0 基(桥面也是 `ch - 1` 再进来),与 1 基的
    //   setTrackManual(ch) 不同口径 —— 传错不报错,只静默改到隔壁轨。
    REQUIRE(r.out.editSegment(kTestChannel - 1, split) == scvb::state::SegmentEditResult::Ok);

    // 两子段都解锁:split 的后置是 locked=true,而锁定段对 clearManual 免疫(§1.6),
    // 锁着就走不到「origin 保护被放开」那条真正会删段的路。
    for (int idx : {0, 1})
    {
        scvb::state::SegmentEditArgs unlock;
        unlock.op = scvb::state::SegmentEditOp::SetLocked;
        unlock.segIdx = idx;
        unlock.locked = false;
        REQUIRE(r.out.editSegment(kTestChannel - 1, unlock) == scvb::state::SegmentEditResult::Ok);
    }

    const auto before = segsOf();
    REQUIRE(before.size() >= 2);
    REQUIRE(before[0].t1 == cut);
    REQUIRE(before[1].t0 == cut);
    REQUIRE_FALSE(scvb::state::segmentLocked(before[0].flags));
    REQUIRE_FALSE(scvb::state::segmentLocked(before[1].flags));

    // ---- ③ 只对**右边那个小段**做「恢复自动」。----
    const double segStartS = static_cast<double>(before[1].t0) / kSr;
    const double segEndS = static_cast<double>(before[1].t1) / kSr;
    const std::uint16_t mask = static_cast<std::uint16_t>(1u << (kTestChannel - 1));
    REQUIRE(r.out.startAnalysis(mask, segStartS, segEndS, /*clearManual=*/true).ok);
    waitDone();

    const auto after = segsOf();

    // ③-a 左邻段(以及一切完全落在范围外的段)必须**逐字节**还在。
    //      ← 修复前左邻段被整段删掉:hop 窗左沿落在 cut 之前,它被判成「相交」。
    for (const auto& b : before)
    {
        if (!(b.t1 <= before[1].t0 || b.t0 >= before[1].t1))
        {
            continue; // 与范围相交的段本就该被本次重算取代
        }
        const bool survived =
            std::any_of(after.begin(), after.end(), [&](const scvb::state::Segment& x) { return sameSeg(x, b); });
        INFO("范围外的段被动了:t0=" << b.t0 << " t1=" << b.t1);
        CHECK(survived);
    }

    // ③-b 范围内那一段真的回了自动:范围里不许再留 origin≠auto 的段。
    //      (本次产出可能是 0 段 —— VAD 判静音时段表就该空着,故不断言段数。)
    for (const auto& x : after)
    {
        if (x.t1 <= before[1].t0 || x.t0 >= before[1].t1)
        {
            continue;
        }
        CHECK(scvb::state::segmentOrigin(x.flags) == scvb::state::SegmentOrigin::Auto);
    }

    // ③-c 反向:段数不许塌成「整轨一段」。用户报的现象是「整个大片段被合并」,
    //      这条钉的就是那个观感 —— 范围外的段一个不少。
    const std::size_t outsideBefore =
        static_cast<std::size_t>(std::count_if(before.begin(), before.end(), [&](const scvb::state::Segment& b) {
            return b.t1 <= before[1].t0 || b.t0 >= before[1].t1;
        }));
    const std::size_t outsideAfter =
        static_cast<std::size_t>(std::count_if(after.begin(), after.end(), [&](const scvb::state::Segment& x) {
            return x.t1 <= before[1].t0 || x.t0 >= before[1].t1;
        }));
    CHECK(outsideAfter == outsideBefore);
}

// ===========================================================================
// [SL-239] v5.6.2 实测 P1 仍在:#146 合入后,用户「改狠上游 EQ → ⚠ 重采提醒」**依旧
// 不出现**。本组两条把定谳钉住 —— **指纹链一条都没断,断的是「01 采集开着时整条功能
// 是哑的」,而用户的自然流程正好把采集留在 ON**。
//
// 为什么 #146 的 e2e 全绿而用户仍不触发(SL-231 盘点要回答的那个问题):
// `HOST SL-225` 三条用例**每一条在问 stale 之前都显式 `setCaptureEnabled(false)`**,
// 唯一留着 ON 的那个 SECTION 断的是 `CHECK_FALSE` —— 它把「采集 ON 所以没提示」
// **当成正确行为钉住了**。于是那批用例覆盖的是「采集已关」这个前提下的链路健康,
// 而用户的前提恰恰是采集没关(终验清单 A1/B13 全文没有一句「先关掉 01 采集」,
// 产品里也没有任何地方提示要关)。
//
// 另有一处**盲区**同批补上:SL-225 的「重开工程」是**同实例 setStateInformation**,
// FrameStore 的基线全程留在内存里,FEAT→FrameStore 那一跳从没被走过。下面第一条改用
// SL-226 那条真路径(Rig 析构 + 全新实例),把「基线真的随工程回来了」也一并钉住。
// ===========================================================================

// ① 用户场景的整链 e2e:采集 → 存 → **关工程** → 重开 → 改狠上游 → ⚠。
//    判据取 `captureStale`(引擎侧真值,链末端),不看内部计数器。
TEST_CASE("HOST SL-239:工程重开(全新实例)后上游改动仍须翻出 stale", "[host][v562][SL239]")
{
    // 采一段基线,由用户自己把采集关掉(= 他要存进工程的状态),再保存。
    const auto layBaselineAndSave = [](juce::MemoryBlock& blob) {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());

        r.out.setCaptureEnabled(true);
        r.ph.timeSamples = 0;
        r.runBlocks(760, 0.5f); // ≈8.1s
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

        r.out.setCaptureEnabled(false);
        Rig::pumpMessages(200);
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    }; // Rig 在这里析构 = 关工程,内存里的 FrameStore 连同两个实例一起没了

    // 重开工程(全新实例)后回到同一段时间线播一遍,问 stale。
    const auto reopenThenPlay = [](const juce::MemoryBlock& blob, float amplitude) {
        Rig r2;
        REQUIRE(r2.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS == 0.0); // 加载前是空的
        r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
        Rig::pumpMessages(200);

        REQUIRE_FALSE(r2.out.captureEnabled()); // 采集态 = 用户自己存的 OFF
        // 基线真的随工程回来了(FEAT → FrameStore)。没有这一条,下面断言不出任何东西:
        // 基线缺席时 baselineTileFingerprint 返回 false,上报会走「无基线」分支整条跳过。
        REQUIRE(r2.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

        r2.ph.playing = true;
        REQUIRE(r2.waitUntilInjected());
        r2.ph.timeSamples = 0;
        r2.runBlocks(760, amplitude);
        Rig::pumpMessages(600);
        return r2.out.captureStale(kTestChannel);
    };

    juce::MemoryBlock blob;
    layBaselineAndSave(blob);

    // ★ 改狠上游 EQ = 同一段时间线上喂差一个数量级的素材 ⇒ ⚠ 必须回来。
    CHECK(reopenThenPlay(blob, 0.05f));

    // ★ 反向:素材一个字节没改(同振幅)⇒ 绝不许报。这一条同时是 FEAT 回灌保真度的判据 ——
    //   落盘存的就是量化后的 int16 dBq,回灌若有任何一位不精确,这里就会整轨误报。
    CHECK_FALSE(reopenThenPlay(blob, 0.5f));
}

// ② 断口本身:**采集 ON 期间整条提示是哑的**,而且机会**一次性消耗**。
//
// 这一条不是在钉「正确行为」,是在钉「用户看不见的那件事真的会发生」—— 它是本卡 web 侧
// 那条提示横幅的存在理由,横幅文案改了就该回来看这里。
//
// ⚠ 三条断言里前两条是 CHECK_FALSE(空转也会绿),所以第三条**必须**留着:同一个 rig 上
// 只把采集关掉、换第三种素材,⚠ 必须出现。三条合起来才说明「刚才没提示是因为采集 ON
// 且基线已被刷新,不是因为链死了」(PR #146 评审立下的负向断言纪律)。
//
// 前两条**没有**配「注入一处断链让它变红」的反向验证,不是漏了,是它不存在:本卡实跑试过
// 把 `accumulateFp` 末尾那道上报闸里的 capturing 条件整个去掉(= 采集 ON 也照发 fp_report),
// 两条**照样绿** —— 报告到达 Output 时基线已被同一遍采集覆写,比出来的是「自己跟自己一样」。
// 也就是说这两条钉的是一条**结构性属性**,不是某一行代码的行为;能证伪它的只有「在覆写前
// 快照基线」那种设计级改动。第三条正向断言就是它们的防空转装置。
TEST_CASE("HOST SL-239:采集 ON 期间提示是哑的,且机会一次性消耗", "[host][v562][SL239]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const auto replay = [&r](float amplitude) {
        r.ph.timeSamples = 0;
        r.runBlocks(760, amplitude);
        Rig::pumpMessages(600);
        return r.out.captureStale(kTestChannel);
    };

    // 基线:采集 ON 播一遍 0.5 的素材。
    r.out.setCaptureEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.5f);
    Rig::pumpMessages(400);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

    // ★① 采集**留在 ON**(用户的自然流程:没有任何地方叫他关)→ 改狠上游再播:
    //     没有 ⚠。按 04 §4.5 这不是缺陷(FeatRing::accumulateFp 末尾那道上报闸里的 capturing 条件
    //     —— 这一秒的特征正被写成新基线,拿它跟自己比毫无意义),但用户看到的就是「提醒没了」。
    CHECK_FALSE(replay(0.05f));

    // ★② 而且**机会已经用掉了**:上面那遍采集 ON 的重播已经把基线刷成改后素材,
    //     此刻再把采集关掉、播**同一段**,⚠ 也不会回来 —— 用户全程没有任何提示,
    //     却已经永久失去了这一次「上游动过」的证据。
    r.out.setCaptureEnabled(false);
    Rig::pumpMessages(200);
    CHECK_FALSE(replay(0.05f));

    // ★③ 正向防空转:同一个 rig、只换第三种素材(基线现在是 0.05 那一版)⇒ ⚠ 必须出现。
    //     没有这一条,上面两条 CHECK_FALSE 在整条链死掉时照样绿。
    CHECK(replay(0.3f));
}

// ===========================================================================
// [SL-247] J91:采集态不落盘,重开工程一律为关。
// [SL-247] J92a:采集 ↔ 跟随引擎手动互斥,**布防豁免**。
//
// 立卡链条:SL-239 定谳「04 §4.5 的上游改动 ⚠ 只在采集 OFF 期间比对,而流程里没有任何
// 地方叫用户把采集关掉」。#146(SL-225)只堵住了「布防替用户开的那一下不许落盘」这**一种**
// 来源;用户自己开着采集保存、或打开一份 v5.6 期间已被污染的旧工程,重开后照样是 ON,
// ⚠ 照样不出现(用户实测两轮)。J91 把口径整个换掉:采集是**录制动作**不是工程设置。
//
// 契约:docs/contract-changes/20260830-j91-capture-not-persisted.md
//       docs/STATE_SCHEMA.md §三 CFGS + [J91] 一条;docs/SCVB_CONTRACT.md §1.2/§1.3/§1.23
// ===========================================================================

// ① J91 正题 = SL-239 探路时实测**红**的那条(E1),现在必须绿:
//    工程里存着「采集 ON」,重开后采集必须是**关**,于是上游改动 ⚠ 照常翻出。
TEST_CASE("HOST SL-247:采集 ON 时存的工程,重开后采集恒为关且 ⚠ 照常翻出", "[host][SL247][j91]")
{
    juce::MemoryBlock blob;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());

        r.out.setCaptureEnabled(true);
        r.ph.timeSamples = 0;
        r.runBlocks(760, 0.5f); // ≈8.1s 基线
        Rig::pumpMessages(400);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

        // ★ 采集**留在 ON** 就保存 —— 改判前这份 blob 会把 ON 带进下一个工程会话,
        //   于是重开后 Input 一条 fp_report 都不发,⚠ 永不出现(SL-239 的 E1 实测红)。
        REQUIRE(r.out.captureEnabled());
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // 析构 = 关工程

    Rig r2; // 全新实例 = 重开工程
    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(200);

    // ★★ J91:不管存的时候采集是什么状态,载回来一律是**关**。
    CHECK_FALSE(r2.out.captureEnabled());
    // 基线仍随工程回来(J91 只改采集态,不碰 FEAT)—— 没有它下面那条断言不出东西。
    REQUIRE(r2.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

    r2.ph.playing = true;
    REQUIRE(r2.waitUntilInjected());
    r2.ph.timeSamples = 0;
    r2.runBlocks(760, 0.05f); // 改狠上游 EQ
    Rig::pumpMessages(600);

    // ★★★ 用户看得见的那件事:⚠ 回来了。改判前这里恒 false。
    CHECK(r2.out.captureStale(kTestChannel));
}

// ② J91 的反向:**存的时候采集是关**,载回来当然也是关 —— 挡住「把断言写成恒真」。
//    这一条单独存在的理由:上面那条若把实现写成「加载后恒为关」以外的任何东西
//    (比如「取反」),它照样绿;两条一起才钉住「恒为关」而不是「跟着存的值走或取反」。
TEST_CASE("HOST SL-247:采集 OFF 时存的工程,重开后同样是关(J91 恒为关,不是取反)", "[host][SL247][j91]")
{
    juce::MemoryBlock blob;
    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        r.out.setCaptureEnabled(false);
        REQUIRE_FALSE(r.out.captureEnabled());
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    }
    Rig r2;
    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(200);
    CHECK_FALSE(r2.out.captureEnabled());
}

// ③ J92a:双向手动互斥 + **布防豁免**。
//
// 判据全取引擎侧真值(`captureEnabled()` / `outputEnabled()`),不看 UI。
// 豁免那一节是本用例的正题 —— 它守的是「点『重采集选区』不会静默关掉用户的输出引擎」,
// 那正是硬互斥若无差别生效时会造成的、用户拍板时不可能预见的连锁。
TEST_CASE("HOST SL-247:采集与跟随引擎手动互斥,布防豁免", "[host][SL247][j92a]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    SECTION("手动开采集 ⇒ 关跟随引擎")
    {
        r.out.setOutputEnabled(true);
        REQUIRE(r.out.outputEnabled());
        r.out.setCaptureEnabled(true);
        CHECK(r.out.captureEnabled());
        CHECK_FALSE(r.out.outputEnabled()); // ★ 互斥
    }

    SECTION("手动开跟随引擎 ⇒ 关采集")
    {
        r.out.setCaptureEnabled(true);
        REQUIRE(r.out.captureEnabled());
        r.out.setOutputEnabled(true);
        CHECK(r.out.outputEnabled());
        CHECK_FALSE(r.out.captureEnabled()); // ★ 反方向互斥
    }

    SECTION("关一个不牵连另一个 —— 互斥只在**开**的那一跳生效")
    {
        r.out.setCaptureEnabled(true);
        REQUIRE(r.out.captureEnabled());
        r.out.setCaptureEnabled(false);
        CHECK_FALSE(r.out.captureEnabled());
        CHECK_FALSE(r.out.outputEnabled()); // 本来就是关的,没被「反向打开」
    }

    SECTION("★ 布防豁免:点「重采集选区」不得关掉用户的输出引擎")
    {
        constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);

        // 用户自己把输出开着、采集关着(布防才会替他开采集,裁定① 的前提)。
        r.out.setOutputEnabled(true);
        REQUIRE(r.out.outputEnabled());
        REQUIRE_FALSE(r.out.captureEnabled());

        r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);

        // 布防替他开了采集(§1.23 裁定①)……
        CHECK(r.out.captureEnabled());
        CHECK(r.out.runtime().recaptureAutoEnabledCapture);
        // ★★ ……但**没有**顺手关掉他的输出引擎。无差别互斥的实现在这里红。
        //     豁免不是靠 if,是靠调用点区分:布防走内部 applyCaptureEnabled,
        //     互斥只写在桥面 setCaptureEnabled 里。
        CHECK(r.out.outputEnabled());
    }

    SECTION("布防期用户手动开输出 ⇒ 采集被关、本次重采集作废,而布防位保留")
    {
        constexpr std::uint16_t kMask = 1u << (kTestChannel - 1);
        r.out.setCaptureEnabled(false);
        r.out.armRecapture(kMask, 1.0, 2.0, /*autoStop=*/false);
        REQUIRE(r.out.captureEnabled());
        REQUIRE(r.out.runtime().recaptureArmed);

        r.out.setOutputEnabled(true); // 用户手动开输出 = 接管

        CHECK(r.out.outputEnabled());
        CHECK_FALSE(r.out.captureEnabled()); // 互斥关掉了采集 ⇒ 这次重采集作废
        // ★ 布防位**保留**(不自动撤防):撤了用户就丢了刚拖出来的工作选区且毫无痕迹。
        //   留着,`armed ∧ !capture_enabled` 本身就是桥面出提示的依据(不新增契约字段)。
        CHECK(r.out.runtime().recaptureArmed);
        // 视为用户接管这把闸,撤防不再替他恢复(与 §1.23 裁定③ 同款)。
        CHECK_FALSE(r.out.runtime().recaptureAutoEnabledCapture);
    }
}

// ④ **读侧那一道单独的护栏** —— 没有它,J91 对**老工程**就是空的。
//
// 为什么必须单独立一条:写侧恒 0 之后,凡是本构建自己存出来的 blob,`capture_enabled` 都是 0
// —— 读侧忽不忽略**看不出差别**。实跑验证过:把读侧退回 `captureEnabled_ = s.captureEnabled != 0`,
// 上面 ①② 两条**照样全绿**。也就是说读侧那行生产代码当时没有任何用例守着,后来人「顺手化简」
// 把它删掉,一切照绿,而 v5.6 期间被污染的老工程从此再也好不了 —— 那恰恰是 J91 对用户最直接的好处。
//
// 所以这里**手工造一份 `capture_enabled = 1` 的 CFGS**(绕开 getStateInformation,模拟旧构建
// 存下的工程),断言载入后仍是关。这条用例是「老工程自愈」这个承诺的唯一护栏。
TEST_CASE("HOST SL-247:老工程里 capture_enabled=1 也必须载成关(读侧护栏)", "[host][SL247][j91]")
{
    // 先拿一份合法的整份工程做底(本构建存的,里面 capture_enabled 已是 0)。
    juce::MemoryBlock base;
    {
        Rig r;
        r.out.getStateInformation(base);
        REQUIRE(base.getSize() > 0);
    }

    // 把 CFGS 里的 capture_enabled 手工改成 1 —— 这就是一份「旧构建存的、被污染的工程」。
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    const auto* cfgs = chunks.find(scvb::state::kFourccCfgs);
    REQUIRE(cfgs != nullptr);
    scvb::state::OutputState s;
    REQUIRE(scvb::state::decodeOutputState(cfgs->payload.data(), cfgs->payload.size(), s));
    REQUIRE(s.captureEnabled == 0u); // 前置:本构建存的确实是 0(写侧恒 0 那一半的旁证)
    s.captureEnabled = 1u; // ← 手工污染
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeOutputState(s, payload));
    chunks.set(scvb::state::kFourccCfgs, std::move(payload));
    std::vector<std::uint8_t> poisoned;
    REQUIRE(scvb::state::encodeContainer(chunks, poisoned));

    // 前置:这份 blob 里那一位**真的是 1**(否则下面断言是空的)。
    {
        scvb::state::StateChunks back;
        REQUIRE(scvb::state::loadState(poisoned.data(), poisoned.size(), back).status ==
                scvb::state::StateLoadStatus::Ok);
        const auto* c2 = back.find(scvb::state::kFourccCfgs);
        REQUIRE(c2 != nullptr);
        scvb::state::OutputState s2;
        REQUIRE(scvb::state::decodeOutputState(c2->payload.data(), c2->payload.size(), s2));
        REQUIRE(s2.captureEnabled == 1u);
    }

    // ★ 载入这份被污染的工程 —— 采集必须是**关**。读侧退回 `s.captureEnabled != 0` 时这条转红。
    ScvbOutputAudioProcessor out;
    out.setStateInformation(poisoned.data(), static_cast<int>(poisoned.size()));
    CHECK_FALSE(out.captureEnabled());
}

// ⑤ [SL-247] 把 SL-239 的 E2 与 web 横幅 ⑨ **接起来**。
//
// SL-239 的 `HOST SL-239:采集 ON 期间提示是哑的` 钉住了引擎侧那一半(采集 ON ⇒ 没有 ⚠);
// `smoke-output-stale-page.mjs` 的 `connected` 档钉住了 web 侧那一半(⑨ 亮)。中间缺一条:
// **引擎在那一刻真的处于 ⑨ 判据所读的那个状态吗?** 不接这一跳,两边各自绿而中间是假设 ——
// 正是本仓 T37 那一族「每一跳单测都绿、跳与跳之间从没接线」的形状。
//
// harness 编不进桥面/页面,所以这里断的是**桥面读什么、引擎就给什么**:⑨ 判据里
// 引擎侧可观测的三项 —— `capture_enabled` 为真、该轨 `stale` 为假(⚠ 确实没出来)、
// 且不在布防期。第四项(已有段表)与 DOM 渲染归 web 冒烟,已在那边断。
//
// 它有牙齿的地方:若日后有人让「采集 ON 期间也能比对」成立(SL-239 已论证那条路走不通,
// 但不排除有人再试),`captureStale` 会在这一刻变真 —— 那时 ⑨ 的文案就成了假话
// (它说「不比对」),本条会红,提醒同批改 web 判据与文案。
TEST_CASE("HOST SL-247:采集 ON 那一刻,引擎侧确实是横幅 ⑨ 判据读到的状态", "[host][SL247][j91]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 与 SL-239 的 E2 同一段构造:采集 ON 采一段基线,改狠上游,**采集不关**再播一遍。
    r.out.setCaptureEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.5f);
    Rig::pumpMessages(400);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 7.0).coveredS > 5.0);

    r.ph.timeSamples = 0;
    r.runBlocks(760, 0.05f); // 改狠上游,采集**留在 ON**
    Rig::pumpMessages(600);

    // ★ ⑨ 判据里引擎侧可观测的三项,必须同时成立 —— 这就是「⑨ 该亮」的引擎侧根据。
    CHECK(r.out.captureEnabled());
    CHECK_FALSE(r.out.captureStale(kTestChannel));
    CHECK_FALSE(r.out.runtime().recaptureArmed);
}

// ===========================================================================
// [SL-254 / J95①] 离线(非实时)渲染的交接。
//
// 立卡:用户 v5.6.3 实测 #48「离线导出前约 10 秒完全静音」,而实时渲染反相可完美抵消。
// 定谳:J32 的注入握手全程按**墙钟**闸控(`steadyNowMs` + [M] 25Hz),与音频时间线解耦 ——
// 「Input 已静音、Output 未注入」那个窗口在离线下按倍速放大。实测折合墙钟恒为一拍 [M]
// ≈40ms,而时间线静音 5x→0.128s / 48x→2.13s / 122x→4.69s(≈250x 即用户的 10s)。
//
// 下面两条**必须成对**:一条防静音、一条防叠加。任一条单独存在,都会被**另一个方向**的
// 错误修法绕过 —— 这正是本卡定谳时先后踩到的两个坑(先以为是 200ms 闸,而只改 Output 侧
// 闸门为样本计会把静音翻成几百块双路叠加)。宪法 ADR.md [J32→ADR-002] 的 J95① 补注
// 已把「不得只改一侧」连同实测数字入册。
//
// 判据都取**引擎侧可观测量**(Input 轨输出 / Output 总线注入),不看内部计数器。
// ===========================================================================

namespace
{
// 以「每泵一次消息循环推多少块」模拟离线渲染倍速:推得越多 = 音频跑在墙钟前面越远。
// 返回 {Input 首个静音块, Output 首个注入块, 两者同时静音的块数}。
struct OfflineHandoverProbe
{
    int firstInputSilent = -1;
    int firstInject = -1;
    int bothSilentBlocks = 0;
    // 「过渡块」= Input 电平严格落在 0 与源电平之间 ⇒ 80ms ramp 正在渐变。
    // 硬切(snapTo)下**不存在**这种块:每块非满即零。这是实时/非实时唯一稳定可分的印记 ——
    // J32 的 200ms 闸会被 muted 确认位抄近路,所以「注入晚 200ms」在 harness 里不可靠。
    int rampBlocks = 0;
};

// 交接所需的**墙钟预算**,以泵次数计(泵数 = totalBlocks / blocksPerPump)。
// 离线那四个调用点共用这一个真源 —— 下次再遇到更慢的 runner 只改这里。
//
// 为什么是 112:本机实测各档交接分别发生在第 11(8 档)/ 19(16 档)/ 17(32 档)泵。
// 原先三档共用 totalBlocks=900,泵数是 112/56/**28**,32 档只剩 1.6× 余量 —— CI runner
// 慢一点就越不过去,整轮**根本没发生交接**(firstInputSilent = -1),已在 CI 上真红过一次。
// 由此可知 CI 需要的泵数 **> 1.6 倍本机**;按同一把尺子,④/⑤ 原先的 37 泵(≈1.9×)同样
// 不安全,而它们的前置断言是**给主断言铺路的 setup** —— 它一挂,真正要测的「Output
// 释放/崩溃后 Input 必须回直通」根本执行不到,变成与被测行为无关的 setup flake。
// 故四处统一到 112 泵(16 档余量 ≈5.9×,32 档 ≈6.6×)。
//
// ⚠ 要加余量就加**泵数**(本常量),**不要**加 pumpMs:倍速比 = 块数/墙钟,
// 加 pumpMs 会把该档的模拟倍速降下去,正好失去「覆盖高倍速」的本意。
constexpr int kHandoverPumps = 112;

// pumpMs:每次泵消息循环的**墙钟**时长。离线用 1(墙钟几乎不走 = 音频跑在墙钟前面);
// 实时用 20(让 J32 的 200ms 墙钟闸真的走得完,否则实时探针量不到注入)。
OfflineHandoverProbe runOfflineHandover(Rig& r, int blocksPerPump, int totalBlocks, int pumpMs = 1)
{
    OfflineHandoverProbe p;
    for (int i = 0; i < totalBlocks; ++i)
    {
        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        r.outBuf.clear();
        r.in.processBlock(r.inBuf, r.midi);
        r.out.processBlock(r.outBuf, r.midi);

        float inPk = 0.0f, outPk = 0.0f;
        for (int c = 0; c < r.inBuf.getNumChannels(); ++c)
            for (int s = 0; s < r.inBuf.getNumSamples(); ++s)
                inPk = std::max(inPk, std::abs(r.inBuf.getReadPointer(c)[s]));
        for (int c = 0; c < r.outBuf.getNumChannels(); ++c)
            for (int s = 0; s < r.outBuf.getNumSamples(); ++s)
                outPk = std::max(outPk, std::abs(r.outBuf.getReadPointer(c)[s]));

        if (p.firstInputSilent < 0 && inPk < 1e-6f)
            p.firstInputSilent = i;
        // 源幅度 0.5:落在 (1e-4, 0.45) 之间 = ramp 中途。硬切不产生这样的块。
        if (inPk > 1e-4f && inPk < 0.45f)
            ++p.rampBlocks;
        if (p.firstInject < 0 && outPk > 1e-6f)
            p.firstInject = i;
        // 「Input 静音 ∧ Output 未注入」= 用户听到的全零。DAW 里直通期总线有声,harness 不
        // 路由,所以必须分开量 —— 合起来量会把直通期误算成静音。
        if (inPk < 1e-6f && outPk < 1e-6f)
            ++p.bothSilentBlocks;

        r.ph.timeSamples += kBlock;
        if ((i % blocksPerPump) == blocksPerPump - 1)
            Rig::pumpMessages(pumpMs);
    }
    return p;
}
} // namespace

// ① 防静音:非实时下,不论音频跑得多快,「Input 静音 ∧ Output 未注入」的重叠窗恒为 0。
//    反向 = 退回墙钟闸(实时路径)⇒ 重叠窗随倍速线性增长。
TEST_CASE("HOST SL-254:非实时渲染不得出现「Input 静音 ∧ Output 未注入」的全零窗", "[host][SL254]")
{
    for (const int blocksPerPump : {8, 16, 32})
    {
        Rig r;
        r.in.setNonRealtime(true); // 宿主宣告离线渲染
        r.out.setNonRealtime(true);
        r.ph.playing = true;

        // 总块数按档位**等比放大**,让每档拿到同样多的泵次数(= 同样的墙钟预算);
        // 取值与理由见 kHandoverPumps 的头注(四个离线调用点共用那一个真源)。
        const auto p = runOfflineHandover(r, blocksPerPump, kHandoverPumps * blocksPerPump);
        INFO("blocksPerPump=" << blocksPerPump << " Input静音@" << p.firstInputSilent << " 注入@" << p.firstInject
                              << " 全零块=" << p.bothSilentBlocks << " ramp块=" << p.rampBlocks);
        // ★ 前置:确实交接过。缺了这两行,「本轮根本没发生交接」会让下面两条 `== 0` **恒真** ⇒
        //   空跑全绿。而 blocksPerPump 越大、泵次数越少、墙钟预算越紧,最该覆盖高倍速的那档
        //   反而最可能一拍 [M] 都没落下来 —— 主防线空跑是最不该出现的假绿。
        REQUIRE(p.firstInputSilent >= 0);
        REQUIRE(p.firstInject >= 0);
        // ★ 核心判据:一块全零都不许有。墙钟闸的实现在这里红,且红的块数随倍速放大。
        CHECK(p.bothSilentBlocks == 0);
        // ★ 与 ③ 成镜像:非实时是**硬切**,不许有 ramp 过渡块(ramp 也是墙钟量,250x 下会摊成 20s
        //   渐变 —— 把「前段静音」换成「前段超长淡入」,同样被倍速放大)。谁把 ramp 放回非实时,这里红。
        CHECK(p.rampBlocks == 0);
        // [A-6] 零误报:离线交接(音频跑在墙钟前面)不得被「持续读不到」判成失准 —— 宽限按样本计。
        CHECK(r.out.misalignCount(kTestChannel) == 0);
    }
}

// ② 防叠加:非实时下,Output 的首个注入块最多比 Input 的首个静音块早一块。
//    这一条专守被 J95① 明令禁用的那个修法(只把 Output 的 200ms 闸改成样本计)——
//    那样注入会跑到 Input 静音之前,几百块双路叠加,而 ① 照样绿。
//    早的那一块不叠加:Input 先于 Output 跑,Output 读到数据才让它静音,这一块它还直通,而 Output 整块替换了总线
//    (⑨ 把 Input 的输出接进总线逐样本钉这件事,这里的 harness 不路由)。
TEST_CASE("HOST SL-254:非实时下注入不得早于 Input 静音(防双路叠加)", "[host][SL254]")
{
    Rig r;
    r.in.setNonRealtime(true);
    r.out.setNonRealtime(true);
    r.ph.playing = true;

    const auto p = runOfflineHandover(r, 16, kHandoverPumps * 16);
    REQUIRE(p.firstInputSilent >= 0); // 前置:确实交接过(否则两条断言都是空的)
    REQUIRE(p.firstInject >= 0);
    INFO("Input静音@" << p.firstInputSilent << " 注入@" << p.firstInject);
    // ★ 这个台子是锁步的:Output 读到之后,Input 自己处理的下一块就静音,最多晚一块。
    //   宿主让写方提前跑一段时,按时间线看还要再晚这一段(IPC_CONTRACT §4),这里不覆盖。
    CHECK(p.firstInputSilent - p.firstInject <= 1);
    CHECK(r.out.misalignCount(kTestChannel) == 0); // [A-6] 零误报
}

// ③ 实时路径逐字不变:J32 的 200ms / muted 确认位 / 80ms ramp 一个都没动。
//    没有这一条,上面两条会诱使后来人把非实时那套直接铺到实时路径上。
//
//    【复审 r1 补强】原形态只断言实时**稳态**(最终注入 + meter>0),而把实时也改成同块硬切之后
//    那两条照样全绿 —— 正是本用例声称要防的事。断言必须落在**过渡期**:实时下那个「Input 已静音
//    ∧ Output 未注入」的窗口是墙钟闸的**可观测投影**,它必须**存在且非零**(实时下它被 80ms ramp
//    盖住、听不见,所以是良性的;离线下它就是本卡的病)。①「非实时恒为 0」与 ③「实时必须 >0」
//    构成一对方向相反的钳子:谁把两条路径搞成同一套,必有一条红。
TEST_CASE("HOST SL-254:实时路径仍走 J32 原协议(注入延迟未被顺手删掉)", "[host][SL254]")
{
    Rig r; // 不宣告非实时 = 实时路径
    r.ph.playing = true;

    // ⚠ 探针必须从**尚未交接**的状态起跑:先 waitUntilInjected() 的话交接早在探针之前就完成了,
    //   量到的 firstInject/firstInputSilent 都只是「稳态第一块」,恒等 ⇒ 断言恒假(已踩过)。
    // pumpMs=20 让 J32 的 200ms 墙钟闸在探针窗口内真的走得完。
    const auto p = runOfflineHandover(r, 4, 600, /*pumpMs=*/20);
    INFO("实时:Input静音@" << p.firstInputSilent << " 注入@" << p.firstInject << " 全零块=" << p.bothSilentBlocks
                           << " ramp块=" << p.rampBlocks);
    REQUIRE(p.firstInputSilent >= 0);
    REQUIRE(p.firstInject >= 0);
    // ★ 80ms ramp 仍在:实时下必有「电平介于 0 与源之间」的过渡块。
    //   把实时也改成同块硬切(snapTo)⇒ 每块非满即零 ⇒ rampBlocks 归 0 ⇒ 本条红,而 ①②④ 照样绿。
    //
    //   为什么不断言「注入晚于静音 200ms」:J32 的注入闸是「muted 确认位 **或** 200ms,先到者」,
    //   实时下 Input 一静音就置确认位,Output 下一拍即注入 —— 200ms 那条几乎从不生效,拿它做断言
    //   会恒假(已实测:实时 Input静音@16 注入@16、全零块=0)。ramp 才是实时路径稳定可观测的印记。
    CHECK(p.rampBlocks > 0);
    //   ⚠ 这里**不能**照搬 ② 的「注入不早于静音」:实时下 [M] 的 muted 确认位取的是 stageMachine
    //   的**目标档**(`InputProcessor.cpp` 的 setMuted 注释写明「以目标档近似」),而 [A] 还在走
    //   80ms ramp,所以注入合法地落在 ramp 中途(实测 注入@16 而全静音@20)—— 那段重叠是**渐弱**
    //   的淡出而不是等幅双路,正是 J32 用 ramp 覆盖掉的部分。非实时没有 ramp,故 ② 在那边才成立。

    // 稳态与改动前一致(原断言保留)。
    REQUIRE(r.waitUntilInjected());
    CHECK(r.injected());
    r.runBlocks(60, 0.5f);
    Rig::pumpMessages(200);
    CHECK(r.out.meterSnapshot().trackPeak[kTestChannel - 1] > 0.0f);
    CHECK(r.out.misalignCount(kTestChannel) == 0); // [A-6] 零误报
}

namespace
{
// 把 Input 的输出接进 Output 的输入,逐样本量总线输出与原始信号的差。runOfflineHandover 不路由、
// 只按块量峰值,淡入第一块的峰值就过了「非零」,所以它量不出 Output 这一侧的 80ms ramp 留下的坑。
struct RoutedBusProbe
{
    int firstInputSilent = -1;
    float maxDiff = 0.0f;
    int worstBlock = -1;
};

RoutedBusProbe runRoutedBus(Rig& r, int blocksPerPump, int totalBlocks)
{
    RoutedBusProbe p;
    juce::AudioBuffer<float> source(2, kBlock);
    for (int i = 0; i < totalBlocks; ++i)
    {
        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        source.makeCopyOf(r.inBuf);
        r.in.processBlock(r.inBuf, r.midi);
        if (p.firstInputSilent < 0 && r.inBuf.getMagnitude(0, kBlock) < 1e-6f)
            p.firstInputSilent = i;
        r.outBuf.makeCopyOf(r.inBuf);
        r.out.processBlock(r.outBuf, r.midi);
        for (int c = 0; c < 2; ++c)
        {
            for (int s = 0; s < kBlock; ++s)
            {
                const float d = std::abs(r.outBuf.getReadPointer(c)[s] - source.getReadPointer(c)[s]);
                if (d > p.maxDiff)
                {
                    p.maxDiff = d;
                    p.worstBlock = i;
                }
            }
        }
        r.ph.timeSamples += kBlock;
        if ((i % blocksPerPump) == blocksPerPump - 1)
            Rig::pumpMessages(1);
    }
    return p;
}

// 比浮点舍入大、比任何听得出的差小(约 -106 dBFS)。段值全是默认(pan 0 / vol 0 dB),混音应当透明。
constexpr float kBusTransparentTolerance = 5e-6f;
} // namespace

// ⑥ 防坑:总线要同块到位。Input 硬切而 Output 还走 80ms ramp 时,交接点上的声音从零淡入。
//    反向 = 去掉 `renderBus` 的 snapTo 或逐轨 fade 的同块到位 ⇒ 差值接近信号幅度,本条红。
TEST_CASE("HOST SL-254:非实时交接前后,总线上的信号逐样本不变", "[host][SL254]")
{
    for (const int blocksPerPump : {8, 16, 32})
    {
        Rig r;
        r.in.setNonRealtime(true);
        r.out.setNonRealtime(true);
        r.ph.playing = true;

        const auto p = runRoutedBus(r, blocksPerPump, kHandoverPumps * blocksPerPump);
        INFO("blocksPerPump=" << blocksPerPump << " Input静音@" << p.firstInputSilent << " 最大差=" << p.maxDiff << " @"
                              << p.worstBlock);
        REQUIRE(p.firstInputSilent >= 0); // 前置:确实交接过
        CHECK(p.maxDiff <= kBusTransparentTolerance);
    }
}

// ⑦ 工程早已连上、再开始导出(用户最常见的走法):宿主 setNonRealtime + prepareToPlay 后,第一块就该是满的。
//    反向 = 去掉 `renderBus` 的 snapTo ⇒ prepareToPlay 把总线交叉放回直通端,导出开头 80ms 从零淡入,本条红。
TEST_CASE("HOST SL-254:已连上的工程开始离线导出,第一块就是满的", "[host][SL254]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.runBlocks(60, 0.5f);

    r.in.setNonRealtime(true);
    r.out.setNonRealtime(true);
    r.in.prepareToPlay(kSr, kBlock);
    r.out.prepareToPlay(kSr, kBlock);

    const auto p = runRoutedBus(r, 16, kHandoverPumps * 16);
    INFO("Input静音@" << p.firstInputSilent << " 最大差=" << p.maxDiff << " @" << p.worstBlock);
    REQUIRE(p.firstInputSilent == 1); // 前置:这一轮的位由 Output 读到才置:第一块 Input 直通,下一块静音
    CHECK(p.maxDiff <= kBusTransparentTolerance);
}

// ⑧ 与 ⑥ 成镜像:实时路径的 Output 一侧仍走 80ms ramp(J32 / ADR-010),首个注入块不是满的。
//    Output 输入不接总线,量到的就是它自己的混音。反向 = 把同块到位铺到实时 ⇒ 首块即满幅,本条红。
TEST_CASE("HOST SL-254:实时路径的 Output 注入仍走 ramp", "[host][SL254]")
{
    Rig r;
    r.ph.playing = true;
    float firstInjectPeak = -1.0f;
    for (int i = 0; i < 600 && firstInjectPeak < 0.0f; ++i)
    {
        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        r.outBuf.clear();
        r.in.processBlock(r.inBuf, r.midi);
        r.out.processBlock(r.outBuf, r.midi);
        const float peak = r.outBuf.getMagnitude(0, kBlock);
        if (peak > 1e-6f)
            firstInjectPeak = peak;
        r.ph.timeSamples += kBlock;
        if ((i % 4) == 3)
            Rig::pumpMessages(20);
    }
    INFO("首个注入块峰值=" << firstInjectPeak);
    REQUIRE(firstInjectPeak > 0.0f);
    CHECK(firstInjectPeak < 0.25f);
}

namespace
{
// 三条 Input 各给一个常数电平、Output 各给一个不同的声像。常数源经恒定增益还是常数:只要交接后哪怕一个样本
// 还是直通、还在淡入、或者少了一轨,这个样本就和实时稳态对不上。声像不是默认值,所以「直通」和「混音」本身
// 就不是同一个数(默认声像下两者相等,⑥⑦ 量不出导出开头这段没平衡的原声)。
constexpr std::array<float, 3> kExportLevels{0.5f, 0.25f, 0.125f};
constexpr std::array<float, 3> kExportPans{-60.0f, 20.0f, 80.0f};
constexpr float kExportDry = 0.875f;
using ExportLevel = std::array<float, 2>;

void fillConstant(juce::AudioBuffer<float>& buf, float value)
{
    for (int c = 0; c < buf.getNumChannels(); ++c)
    {
        juce::FloatVectorOperations::fill(buf.getWritePointer(c), value, buf.getNumSamples());
    }
}

// 整块所有样本离 level 最远多少。只看一个样本量不出来:交叉从直通起步,正弦第 0 个样本又恰好是 0。
float blockDiff(const juce::AudioBuffer<float>& buf, const ExportLevel& level)
{
    float maxDiff = 0.0f;
    for (int c = 0; c < 2; ++c)
    {
        for (int s = 0; s < buf.getNumSamples(); ++s)
        {
            maxDiff = std::max(maxDiff, std::abs(buf.getReadPointer(c)[s] - level[static_cast<std::size_t>(c)]));
        }
    }
    return maxDiff;
}

// 一块:全部 Input 先跑,输出加起来进 Output 的输入。callOutput = false 时宿主没调 Output,bus 里是总线输入。
void exportBlock(MonoMultiRig& r, juce::AudioBuffer<float>& bus, bool callOutput)
{
    bus.clear();
    for (std::size_t i = 0; i < r.ins.size(); ++i)
    {
        fillConstant(r.inBuf, kExportLevels[i]);
        r.ins[i]->processBlock(r.inBuf, r.midi);
        for (int c = 0; c < 2; ++c)
        {
            bus.addFrom(c, 0, r.inBuf, 0, 0, kBlock);
        }
    }
    if (callOutput)
    {
        r.out.processBlock(bus, r.midi);
    }
    r.ph.timeSamples += kBlock;
}

void setExportPans(MonoMultiRig& r)
{
    int replaced = 0;
    int locked = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        REQUIRE(
            r.out.setTrackManual(ch, /*isPan=*/true, kExportPans[static_cast<std::size_t>(ch - 1)], replaced, locked));
    }
}

// 工程已经连好、放过一段、走带停下:用户点导出之前的样子。走带停着时宿主照常给块(REAPER 实测:t0 不动,静止重写),
// 停得比 500 ms 久,写头判成冻结。返回实时路径上三轨齐全的稳态:导出全程都该是这个数。
ExportLevel settleForExport(MonoMultiRig& r)
{
    juce::AudioBuffer<float> bus(2, kBlock);
    setExportPans(r);
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    for (int i = 0; i < 10; ++i) // waitUntilInjected 只管控制面,[J32] 的 200 ms 按真实时间等
    {
        for (int b = 0; b < 4; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/true);
        }
        MonoMultiRig::pump(40);
    }
    for (int b = 0; b < 64; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
    }
    const ExportLevel level{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
    // 前置:声像真的生效了,混音和原声不是同一个数。
    REQUIRE(std::abs(level[0] - level[1]) > 0.05f);
    REQUIRE(std::abs(level[0] - kExportDry) > 0.05f);
    REQUIRE(blockDiff(bus, level) <= kBusTransparentTolerance);

    r.ph.playing = false;
    for (int i = 0; i < 6; ++i)
    {
        for (int b = 0; b < 4; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/true);
            r.ph.timeSamples -= kBlock;
        }
        MonoMultiRig::pump(100);
    }
    return level;
}

enum class ExportStart
{
    kOutputFirst, // REAPER:逐实例 release + prepare,总线轨排在前面
    kInputsFirst, // 同上,总线轨排在后面
    kTickBetweenPrepares,
    kTickBeforeFirstBlock,
};

void restartOffline(juce::AudioProcessor& p)
{
    p.releaseResources();
    p.setNonRealtime(true);
    p.prepareToPlay(kSr, kBlock);
}

// 宿主开始导出。除了 kTick* 两档,这之间一拍 [M] 都不跑。
void startExport(MonoMultiRig& r, ExportStart how, std::int64_t t0 = 0)
{
    const auto restartInputs = [&r] {
        for (auto& in : r.ins)
        {
            restartOffline(*in);
        }
    };
    if (how == ExportStart::kInputsFirst)
    {
        restartInputs();
    }
    restartOffline(r.out);
    if (how == ExportStart::kTickBetweenPrepares)
    {
        MonoMultiRig::pump(60);
    }
    if (how != ExportStart::kInputsFirst)
    {
        restartInputs();
    }
    if (how == ExportStart::kTickBeforeFirstBlock)
    {
        MonoMultiRig::pump(60);
    }
    r.ph.timeSamples = t0;
    r.ph.playing = true;
}

// REAPER 的导出调度:预渲染线程上 Input 先成串地跑几块,Output 再跟上;[M] 的拍子穿插其间。Input 与 Output 不在同一个
// 时间线位置上,所以 Input 换一个播放头。
struct ExportScheduler
{
    MonoMultiRig& r;
    FakePlayHead inHead;
    juce::AudioBuffer<float> bus{2, kBlock};
    std::vector<float> dry; // 每块各 Input 输出之和
    std::array<int, 3> written{};
    int read = 0;
    float worstDiff = 0.0f;
    int worstBlock = -1;
    std::string pattern; // 见 runOutputsAndRecord

    explicit ExportScheduler(MonoMultiRig& rig) : r(rig), dry(4096, 0.0f)
    {
        inHead.playing = true;
        for (auto& in : r.ins)
        {
            in->setPlayHead(&inHead);
        }
    }

    ~ExportScheduler()
    {
        for (auto& in : r.ins)
        {
            in->setPlayHead(&r.ph);
        }
    }

    void runInput(std::size_t i, int blocks)
    {
        for (int b = 0; b < blocks; ++b)
        {
            const int pos = written[i]++;
            inHead.timeSamples = static_cast<std::int64_t>(pos) * kBlock;
            fillConstant(r.inBuf, kExportLevels[i]);
            r.ins[i]->processBlock(r.inBuf, r.midi);
            dry[static_cast<std::size_t>(pos)] += r.inBuf.getReadPointer(0)[kBlock - 1];
        }
    }

    void runInputs(int blocks)
    {
        for (std::size_t i = 0; i < r.ins.size(); ++i)
        {
            runInput(i, blocks);
        }
    }

    // Output 跑下一块,bus 是它的输出。
    void runOutput()
    {
        fillConstant(bus, dry[static_cast<std::size_t>(read)]);
        r.ph.timeSamples = static_cast<std::int64_t>(read) * kBlock;
        r.out.processBlock(bus, r.midi);
        ++read;
    }

    // 同上,Output 被宿主旁路。
    void runOutputBypassed()
    {
        fillConstant(bus, dry[static_cast<std::size_t>(read)]);
        r.ph.timeSamples = static_cast<std::int64_t>(read) * kBlock;
        r.out.processBlockBypassed(bus, r.midi);
        ++read;
    }

    void runOutputAndCompare(const ExportLevel& level)
    {
        runOutput();
        const float d = blockDiff(bus, level);
        if (d > worstDiff)
        {
            worstDiff = d;
            worstBlock = read - 1;
        }
    }

    // 同上,连跑几块,逐块记一个字:M 混音,0 全零,R 没处理的原声,? 都不是(比如少了一轨)。
    void runOutputsAndRecord(int blocks, const ExportLevel& level)
    {
        for (int b = 0; b < blocks; ++b)
        {
            runOutputAndCompare(level);
            const auto matches = [this](const ExportLevel& want) {
                return blockDiff(bus, want) <= kBusTransparentTolerance;
            };
            pattern += matches(level)                      ? 'M'
                       : matches({0.0f, 0.0f})             ? '0'
                       : matches({kExportDry, kExportDry}) ? 'R'
                                                           : '?';
        }
    }
};
} // namespace

// ⑨ 导出的头:evaluateChannels 按墙钟跑,音频跑在它前面 N 倍,等它第一拍才交接,开头就是一段没平衡的原声,
//    长度还随机器快慢变(REAPER 实测从窗口导出 0.25–3.8 s)。从第一块起就该是混音,哪个 Output 都不必等 [M]。
//    中途穿插几拍 [M]:它不能把交接打回去。
//    反向 = renderSpan 退回读 injectMask() ⇒ 第一块就是原声 0.875,本条红。
TEST_CASE("HOST SL-254:导出从第一块起就是混音,不等 [M] 的第一拍", "[host][SL254]")
{
    const auto how = GENERATE(ExportStart::kOutputFirst, ExportStart::kInputsFirst, ExportStart::kTickBetweenPrepares,
                              ExportStart::kTickBeforeFirstBlock);
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = settleForExport(r);
    startExport(r, how);

    float maxDiff = 0.0f;
    int worstBlock = -1;
    for (int b = 0; b < 128; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        const float d = blockDiff(bus, level);
        if (d > maxDiff)
        {
            maxDiff = d;
            worstBlock = b;
        }
        if ((b % 16) == 15)
        {
            MonoMultiRig::pump(50);
        }
    }
    INFO("how=" << static_cast<int>(how) << " 最大差=" << maxDiff << " @块" << worstBlock);
    CHECK(maxDiff <= kBusTransparentTolerance);
}

// ⑮ 命令行导出:工程一载入就开始渲染,一拍 [M] 都没跑过,导出之前的判定无从谈起。
//    反向 = 第一块不由 [A] 判定 ⇒ 第一块原声,本条红。
TEST_CASE("HOST SL-254:载入后一拍都没跑就导出,第一块照样是混音", "[host][SL254]")
{
    const auto how = GENERATE(ExportStart::kOutputFirst, ExportStart::kInputsFirst);
    ExportLevel level{};
    {
        MonoMultiRig reference;
        level = settleForExport(reference);
    }
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    setExportPans(r);
    startExport(r, how);
    for (int b = 0; b < 16; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        INFO("块 " << b);
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
    }
}

// ⑯ REAPER 导出时 Input 成串领先,不是恒定领先:首块锚好之后写头一口气走出去好几块。把量到的提前量当上界用的话,
//    写头第一次动就撤锚重来,接着几块读不到(Input 已静音,总线全零),[M] 下一拍又把这一轨判失准踢出去、Input 回到
//    直通而总线被别的轨替换,这条人声就从文件里没了。REAPER 实测:第 1–4 块全零,某一轨从 1.9 s 起一直没声。
//    反向 = OutputSession::setNonRealtime 不给读方开 setLeadUnbounded ⇒ 首串之后全零,本条红。
TEST_CASE("HOST SL-254:Input 成串领先时,导出全程都是混音", "[host][SL254]")
{
    const auto how = GENERATE(ExportStart::kOutputFirst, ExportStart::kInputsFirst);
    const auto firstBurst = GENERATE(1, 4);
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    startExport(r, how);
    ExportScheduler sched(r);

    constexpr std::array<int, 14> kBursts{1, 5, 2, 9, 1, 1, 17, 3, 1, 33, 2, 1, 65, 2};
    bool first = true;
    int sincePump = 0;
    for (int round = 0; round < 3; ++round)
    {
        for (const int burst : kBursts)
        {
            const int n = first ? firstBurst : burst;
            first = false;
            sched.runInputs(n);
            for (int b = 0; b < n; ++b)
            {
                sched.runOutputAndCompare(level);
            }
            sincePump += n;
            if (sincePump >= 24)
            {
                sincePump = 0;
                MonoMultiRig::pump(50);
            }
        }
    }
    INFO("最大差=" << sched.worstDiff << " @块" << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// ⑰ 导出中途一笔瞬时缺口:[M] 恰好在缺口之后、读到数据之前跑了一拍。失准恢复窗是墙钟 1 s,离线下按倍速放大成几十秒:
//    修前这一轨就退出注入,Input 回到直通而总线被别的轨替换,人声从文件里没了。
//    反向 = evaluateChannels 的 misaligned 不看 readOkSinceLastGap 或离线也踢出 ⇒ 缺口之后这一轨不回来,本条红。
TEST_CASE("HOST SL-254:导出中途一笔缺口,下一块读到就回来", "[host][SL254]")
{
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);
    ExportScheduler sched(r);

    for (int b = 0; b < 32; ++b)
    {
        sched.runInputs(1);
        sched.runOutputAndCompare(level);
    }
    MonoMultiRig::pump(50);
    REQUIRE(sched.worstDiff <= kBusTransparentTolerance);

    // ch1 晚两块:写头在动,读方却连续两块读不到 ⇒ 记一笔缺口。
    for (int b = 0; b < 2; ++b)
    {
        sched.runInput(1, 1);
        sched.runInput(2, 1);
        sched.runOutput();
        REQUIRE(blockDiff(sched.bus, level) > 0.05f);
        sched.runInput(0, 1);
    }
    MonoMultiRig::pump(50);

    sched.worstDiff = 0.0f;
    for (int b = 0; b < 64; ++b)
    {
        sched.runInputs(1);
        sched.runOutputAndCompare(level);
        if ((b % 8) == 7)
        {
            MonoMultiRig::pump(50);
        }
    }
    INFO("最大差=" << sched.worstDiff << " @块" << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// #473 的一种触发:宿主让 Input 先跑出去几块,主线程这时停够 2 秒,缓过来之后 Output 的两拍挨着跑完,Input 的定时器
//    还没轮到。那几块 Input 是静音着写进环里的,Output 不读就没有声音。测试进程里两边共用一个定时器线程,这个先后
//    排不出来,所以直接把心跳拨旧:钉的是心跳陈旧之后文件里的结果,不是触发条件。
//    反向 = 心跳陈旧就把轨撤出离线判定 ⇒ 各轨都陈旧时,先跑出去的那几块全零,再往后是原声,心跳回来才接上;只有 ch1
//    陈旧时,总线被另外两轨替换,这段文件里没有 ch1。两档都红。
TEST_CASE("HOST #473:导出中途心跳陈旧了,文件里照样全程是混音", "[host][SL254][473]")
{
    const int staleCount = GENERATE(MonoMultiRig::kCount, 1); // ch1 起的几条轨陈旧
    const scvb::u32 staleBits = (1u << staleCount) - 1u;
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);
    ExportScheduler sched(r);

    constexpr int kLockstep = 16;
    constexpr int kAhead = 7;
    for (int b = 0; b < kLockstep; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    REQUIRE(sched.worstDiff <= kBusTransparentTolerance);

    sched.runInputs(kAhead);
    for (int b = kLockstep; b < kLockstep + kAhead; ++b)
    {
        INFO("块 " << b);
        REQUIRE(sched.dry[static_cast<std::size_t>(b)] == 0.0f); // 前置:这几块 Input 是静音着写的
    }

    scvb::PlatformSegmentBackend backend;
    scvb::Registry probe(backend, static_cast<scvb::u32>(MonoMultiRig::kGroup));
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.connectedMask() == (1u << MonoMultiRig::kCount) - 1u);
    // Input 每 250 ms 把自己的心跳刷新一次,所以每轮都重新拨旧;连着两拍 Output 都看到旧的,位就撤了。
    for (int waited = 0; waited < 2000 && (probe.connectedMask() & staleBits) != 0; waited += 5)
    {
        // 只拨到刚好陈旧:Output 这次 prepare 时它还是新的。拨成远古,就成了导出之前就没了的 Input,那种轨本来就该退出。
        const scvb::u64 justStale = scvb::steadyNowMs() - scvb::kStaleDisplayMs - 1;
        for (int ch = 1; ch <= staleCount; ++ch)
        {
            scvb::InputSlot* slot = probe.inputSlot(static_cast<scvb::u32>(ch));
            REQUIRE(slot != nullptr);
            slot->heartbeat_ms.store(justStale);
        }
        MonoMultiRig::pump(5);
    }
    REQUIRE((probe.connectedMask() & staleBits) == 0);

    // 主线程又被占住:这一段一拍 [M] 都没有。
    sched.runOutputsAndRecord(kAhead, level);
    for (int b = 0; b < 40; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    MonoMultiRig::pump(300); // Input 的心跳回来
    for (int b = 0; b < 8; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    INFO("陈旧轨数=" << staleCount << " 逐块=" << sched.pattern << " 最大差=" << sched.worstDiff << " @块"
                     << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// #473 的另一种触发:Input 照跑,Output 停调超过 500 ms,看门狗跳闸清掉全部位。跳闸之前 Input 静音着写下的那几块,
//    Output 恢复之后要接着读。恢复之后一拍 [M] 都没有,读的就是跳闸时留下的判定。
//    反向 = 跳闸连判定一起清 ⇒ 静音着写的那几块全零,跳闸之后写的是原声,红。
TEST_CASE("HOST #473:导出中途 Output 停调、看门狗跳闸,文件里照样全程是混音", "[host][SL254][473]")
{
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);
    ExportScheduler sched(r);
    for (int b = 0; b < 16; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    REQUIRE(sched.worstDiff <= kBusTransparentTolerance);

    scvb::PlatformSegmentBackend backend;
    scvb::Registry probe(backend, static_cast<scvb::u32>(MonoMultiRig::kGroup));
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    REQUIRE(probe.connectedMask() == (1u << MonoMultiRig::kCount) - 1u);
    const int stoppedAt = sched.read;
    // 看门狗要看到写头还在走才跳,所以边写边等。
    for (int waited = 0; waited < 5000 && probe.connectedMask() != 0; waited += 40)
    {
        sched.runInputs(1);
        MonoMultiRig::pump(40);
    }
    REQUIRE(probe.connectedMask() == 0);
    REQUIRE(sched.dry[static_cast<std::size_t>(stoppedAt)] == 0.0f); // 前置:停调之后的第一块 Input 是静音着写的
    sched.runInputs(1);
    REQUIRE(sched.dry[static_cast<std::size_t>(sched.written[0] - 1)] != 0.0f); // 前置:跳闸之后 Input 回到直通

    // Output 恢复,主线程一拍都没跑。
    sched.runOutputsAndRecord(sched.written[0] - sched.read, level);
    for (int b = 0; b < 40; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    MonoMultiRig::pump(100);
    for (int b = 0; b < 8; ++b)
    {
        sched.runInputs(1);
        sched.runOutputsAndRecord(1, level);
    }
    INFO("停调在块 " << stoppedAt << " 逐块=" << sched.pattern << " 最大差=" << sched.worstDiff << " @块"
                     << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// ⑱ 接线错误:Output 排在 Input 前面,一块都读不到。没有东西替换总线,Input 不能静音,否则全程无声。
//    反向 = [M] 离线下照旧置 connected_mask ⇒ 第一拍之后 Input 静音,本条红。
TEST_CASE("HOST SL-254:导出时 Output 读不到的 Input 一直直通", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);

    constexpr float kBusLevel = 0.3f;
    float lowestInput = 1.0f;
    float busDiff = 0.0f;
    for (int b = 0; b < 200; ++b)
    {
        fillConstant(bus, kBusLevel);
        r.out.processBlock(bus, r.midi);
        busDiff = std::max(busDiff, blockDiff(bus, {kBusLevel, kBusLevel}));
        fillConstant(r.inBuf, kExportLevels[0]);
        r.ins[0]->processBlock(r.inBuf, r.midi);
        lowestInput = std::min(lowestInput, r.inBuf.getMagnitude(0, kBlock));
        fillConstant(r.inBuf, kExportLevels[1]);
        r.ins[1]->processBlock(r.inBuf, r.midi);
        fillConstant(r.inBuf, kExportLevels[2]);
        r.ins[2]->processBlock(r.inBuf, r.midi);
        r.ph.timeSamples += kBlock;
        if ((b % 8) == 7)
        {
            MonoMultiRig::pump(20);
        }
    }
    CHECK(lowestInput == Catch::Approx(kExportLevels[0]).margin(kBusTransparentTolerance));
    CHECK(busDiff <= kBusTransparentTolerance);
}

// ⑲ 宿主先把所有实例都 release,再逐个 prepare,Output 排在前面:Output prepare 时一条 Input 都不在,读方绑不上。
//    第一块判不了,就整条留在原声,等 [M] 第一拍:开头短一截没平衡的原声,但一个样本都不缺。
//    反向 = offlineStartVerdict 把判不了的轨略过、只注入判得了的 ⇒ 判不了的那轨从第一块起就没了,本条红。
TEST_CASE("HOST SL-254:第一块判不了时留在原声,第一拍接上", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = settleForExport(r);
    const ExportLevel dry{kExportDry, kExportDry};

    r.out.releaseResources();
    r.out.setNonRealtime(true);
    for (std::size_t i = 1; i < r.ins.size(); ++i)
    {
        r.ins[i]->releaseResources();
        r.ins[i]->setNonRealtime(true);
    }
    SECTION("一条都不在")
    {
        r.ins[0]->releaseResources();
        r.ins[0]->setNonRealtime(true);
        r.out.prepareToPlay(kSr, kBlock);
        r.ins[0]->prepareToPlay(kSr, kBlock);
    }
    SECTION("只有一条在")
    {
        restartOffline(*r.ins[0]);
        r.out.prepareToPlay(kSr, kBlock);
    }
    for (std::size_t i = 1; i < r.ins.size(); ++i)
    {
        r.ins[i]->prepareToPlay(kSr, kBlock);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;

    for (int b = 0; b < 8; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        INFO("块 " << b);
        CHECK(blockDiff(bus, dry) <= kBusTransparentTolerance);
    }
    // [M] 第一拍什么时候来看真实时间,mac runner 上 60 ms 等不到:轮询到接上为止。
    // 等的这段每一块要么还是原声,要么已经全接上,不能只接上一部分轨。
    bool connected = false;
    for (int tries = 0; tries < 150 && !connected; ++tries)
    {
        MonoMultiRig::pump(20);
        exportBlock(r, bus, /*callOutput=*/true);
        connected = blockDiff(bus, level) <= kBusTransparentTolerance;
        if (!connected)
        {
            INFO("第 " << tries << " 次轮询");
            REQUIRE(blockDiff(bus, dry) <= kBusTransparentTolerance);
        }
    }
    REQUIRE(connected);
    for (int b = 0; b < 8; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        INFO("接上之后第 " << b << " 块");
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
    }
}

// ⑩ 第一块之后 Input 要跟上:它留着直通的话,总线虽然被 Output 替换了,这条轨的发送和轨道电平还带着原声。
//    反向 = renderSpan 不调 offlineConfirmInjected ⇒ 这里全程不泵,Input 一直直通,本条红。
TEST_CASE("HOST SL-254:导出第一块之后 Input 就静音", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);

    exportBlock(r, bus, /*callOutput=*/true);
    for (int i = 0; i < 2; ++i)
    {
        fillConstant(r.inBuf, kExportLevels[0]);
        r.ins[0]->processBlock(r.inBuf, r.midi);
        INFO("第 " << (i + 2) << " 块");
        CHECK(r.inBuf.getMagnitude(0, kBlock) < 1e-6f);
    }
}

// ⑪ 宿主准备好了 Output 却没调用它(它所在的轨不参与这次导出):没有东西替换总线,Input 不能静音。
//    修前 [M] 照样置位:Input 静音到看门狗跳闸为止,这段墙钟(0.5s)按导出倍速放大成很长一段无声。
//    反向 = [M] 离线下照旧置 connected_mask ⇒ 第一拍之后总线全零,本条红。
TEST_CASE("HOST SL-254:导出时宿主没调 Output,Input 照旧直通", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);

    float lowest = 1.0f;
    for (int b = 0; b < 40; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/false);
        lowest = std::min(lowest, bus.getMagnitude(0, kBlock));
        MonoMultiRig::pump(5);
    }
    INFO("总线最低电平=" << lowest);
    CHECK(lowest == Catch::Approx(kExportDry).margin(kBusTransparentTolerance));
}

// ⑫ 注入轨全都读不到数据(Input 被旁路、宿主没调它):它们的声音还在总线输入上,不能换成一片空的混音,
//    也不能把环里上一次播放留下的音频当成这次的:settle 从 t0 = 0 放起,环里 [0, 写头) 全是旧数据。
//    反向 = 去掉 renderSpan 的 offline && !injectHasData ⇒ 总线全零;Input 的 prepare 不清环 ⇒ 第一节混进旧音频。
//    两种都红。
TEST_CASE("HOST SL-254:离线下注入轨都读不到数据时总线直通", "[host][SL254]")
{
    constexpr float kBusLevel = 0.3f;
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);

    SECTION("导出一开始就读不到")
    {
        startExport(r, ExportStart::kOutputFirst);
    }
    SECTION("导出中途才读不到")
    {
        startExport(r, ExportStart::kOutputFirst);
        for (int b = 0; b < 32; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/true);
        }
    }
    float maxDiff = 0.0f;
    for (int b = 0; b < 32; ++b)
    {
        fillConstant(bus, kBusLevel);
        r.out.processBlock(bus, r.midi);
        maxDiff = std::max(maxDiff, blockDiff(bus, {kBusLevel, kBusLevel}));
        r.ph.timeSamples += kBlock;
    }
    CHECK(maxDiff <= kBusTransparentTolerance);
}

// ⑱ 的旁路版:被旁路的 Output 同样要读到才让 Input 静音。
//    反向 = renderBypassedUnity 用 inject 而不是 readOkMask 置位 ⇒ Input 下一块静音,总线上什么都没有,本条红。
TEST_CASE("HOST SL-254:被旁路的 Output 读不到的 Input 一直直通", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);

    constexpr float kBusLevel = 0.3f;
    float lowestInput = 1.0f;
    float busDiff = 0.0f;
    for (int b = 0; b < 64; ++b)
    {
        fillConstant(bus, kBusLevel);
        r.out.processBlockBypassed(bus, r.midi);
        busDiff = std::max(busDiff, blockDiff(bus, {kBusLevel, kBusLevel}));
        for (std::size_t i = 0; i < r.ins.size(); ++i)
        {
            fillConstant(r.inBuf, kExportLevels[i]);
            r.ins[i]->processBlock(r.inBuf, r.midi);
            if (i == 0)
            {
                lowestInput = std::min(lowestInput, r.inBuf.getMagnitude(0, kBlock));
            }
        }
        r.ph.timeSamples += kBlock;
    }
    CHECK(lowestInput == Catch::Approx(kExportLevels[0]).margin(kBusTransparentTolerance));
    CHECK(busDiff <= kBusTransparentTolerance);
}

// 面板关掉一轨:读方不读它,Input 这一轨也要静音(这是它的发送上能听到的东西),其余轨照常混。
//    反向 = offlineConfirmInjected 不带 eligible & ~enabled ⇒ 这条 Input 一直直通,本条红。
TEST_CASE("HOST SL-254:面板关掉一轨,导出时这一轨的 Input 也静音", "[host][SL254]")
{
    // 总线上是开着的那几轨。电平是线性叠加的:三轨齐全 = 这两轨 + 只开被关的那一轨。
    const auto exportWithPanels = [](std::uint32_t enabledBits, ExportLevel* all, float* input0) {
        MonoMultiRig r;
        juce::AudioBuffer<float> bus(2, kBlock);
        const ExportLevel settled = settleForExport(r);
        if (all != nullptr)
        {
            *all = settled;
        }
        for (int ch = 0; ch < MonoMultiRig::kCount; ++ch)
        {
            r.out.runtime().channels[static_cast<std::size_t>(ch)].enabled = ((enabledBits >> ch) & 1u) != 0;
        }
        ++r.out.runtime().configSeq;
        MonoMultiRig::pump(100);
        startExport(r, ExportStart::kOutputFirst);
        exportBlock(r, bus, /*callOutput=*/true);
        const ExportLevel level{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
        if (input0 != nullptr)
        {
            fillConstant(r.inBuf, kExportLevels[0]);
            r.ins[0]->processBlock(r.inBuf, r.midi);
            *input0 = r.inBuf.getMagnitude(0, kBlock);
        }
        return level;
    };
    ExportLevel all{};
    float input0 = 1.0f;
    const ExportLevel others = exportWithPanels(0b110u, &all, &input0);
    const ExportLevel only0 = exportWithPanels(0b001u, nullptr, nullptr);
    CHECK(input0 == 0.0f);
    REQUIRE(std::abs(only0[0]) + std::abs(only0[1]) > 0.05f);
    CHECK(others[0] == Catch::Approx(all[0] - only0[0]).margin(2e-5f));
    CHECK(others[1] == Catch::Approx(all[1] - only0[1]).margin(2e-5f));
}

// 同上,Output 被宿主旁路:这一轨的发送上同样不该留着原声。
//    反向 = renderBypassedUnity 的确认不带 eligible & ~enabled ⇒ 这条 Input 一直直通,本条红。
TEST_CASE("HOST SL-254:面板关掉一轨又被旁路,这一轨的 Input 也静音", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    r.out.runtime().channels[0].enabled = false;
    ++r.out.runtime().configSeq;
    MonoMultiRig::pump(100);
    startExport(r, ExportStart::kOutputFirst);
    exportBlock(r, bus, /*callOutput=*/false);
    r.ph.timeSamples -= kBlock;
    r.out.processBlockBypassed(bus, r.midi);
    r.ph.timeSamples += kBlock;
    fillConstant(r.inBuf, kExportLevels[0]);
    r.ins[0]->processBlock(r.inBuf, r.midi);
    CHECK(r.inBuf.getMagnitude(0, kBlock) == 0.0f);
}

// 面板全关又被旁路:稳态是没声,第一块同样不能漏原声。
//    反向 = renderBypassedUnity 这条早退不清总线 ⇒ 第一块是原声,本条红。
TEST_CASE("HOST SL-254:面板全关的组,被旁路的 Output 导出第一块也没声", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        r.out.runtime().channels[static_cast<std::size_t>(ch - 1)].enabled = false;
    }
    ++r.out.runtime().configSeq;
    MonoMultiRig::pump(100);
    startExport(r, ExportStart::kOutputFirst);
    exportBlock(r, bus, /*callOutput=*/false);
    r.ph.timeSamples -= kBlock;
    r.out.processBlockBypassed(bus, r.midi);
    r.ph.timeSamples += kBlock;
    CHECK(bus.getMagnitude(0, 0, kBlock) == 0.0f);
    CHECK(bus.getMagnitude(1, 0, kBlock) == 0.0f);
    fillConstant(r.inBuf, kExportLevels[0]);
    r.ins[0]->processBlock(r.inBuf, r.midi);
    CHECK(r.inBuf.getMagnitude(0, kBlock) == 0.0f);
}

// 上一条的实时镜像:实时下被旁路的 Output 面板全关,总线上是什么就留什么。
//    反向 = 清总线那条分支不看 offline ⇒ 实时被旁路时总线被清掉,本条红。
TEST_CASE("HOST SL-254:实时下面板全关又被旁路,总线照旧直通", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        r.out.runtime().channels[static_cast<std::size_t>(ch - 1)].enabled = false;
    }
    ++r.out.runtime().configSeq;
    r.ph.playing = true;
    for (int i = 0; i < 10; ++i) // 走带接着跑,injectMask 重新亮起来;[J32] 按真实时间等
    {
        for (int b = 0; b < 4; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/true);
        }
        MonoMultiRig::pump(40);
    }
    constexpr float kBusLevel = 0.3f;
    for (int b = 0; b < 16; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/false);
        fillConstant(bus, kBusLevel);
        r.ph.timeSamples -= kBlock;
        r.out.processBlockBypassed(bus, r.midi);
        r.ph.timeSamples += kBlock;
        INFO("块 " << b);
        CHECK(blockDiff(bus, {kBusLevel, kBusLevel}) <= kBusTransparentTolerance);
    }
}

// ⑳ 只有一条 Input 这次没被调用(被旁路):别的轨照常混,它留在环里的旧音频不能进文件。
//    settle 与导出是同一个电平,所以旧数据进来就等于三轨齐全的实时稳态。
//    反向 = Input 的 prepare 不清环 ⇒ 第一块就是实时稳态,本条红。
TEST_CASE("HOST SL-254:这次没被调用的 Input,旧音频不进导出", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);
    std::array<float, 2> first{};
    float drift = 0.0f;
    for (int b = 0; b < 64; ++b)
    {
        bus.clear();
        for (std::size_t i = 0; i < 2; ++i)
        {
            fillConstant(r.inBuf, kExportLevels[i]);
            r.ins[i]->processBlock(r.inBuf, r.midi);
            for (int c = 0; c < 2; ++c)
            {
                bus.addFrom(c, 0, r.inBuf, 0, 0, kBlock);
            }
        }
        r.out.processBlock(bus, r.midi);
        r.ph.timeSamples += kBlock;
        if (b == 0)
        {
            first = {bus.getReadPointer(0)[0], bus.getReadPointer(1)[0]};
            CHECK(blockDiff(bus, level) > 0.05f);
        }
        drift = std::max(drift, blockDiff(bus, first));
        if ((b % 16) == 15)
        {
            MonoMultiRig::pump(50);
        }
    }
    CHECK(drift <= kBusTransparentTolerance);
}

// ⑳ 的另一个形状:这条 Input 这一轮从后面才开始写(宿主跳过了开头几块),又赶在 Output 第一块之前写了。读方把起点认在
//    Output 的第一块,开头那几块从环里读到的不能是上一次播放留下的声音。settle 与导出同电平,旧数据进来就是三轨齐全。
//    反向 = resetRingForOfflinePass 不清环体 ⇒ 开头两块是实时稳态,本条红。
TEST_CASE("HOST SL-254:Input 从后面才开始写,开头读到静音而不是旧音频", "[host][SL254]")
{
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);
    ExportScheduler sched(r);
    sched.written[0] = 2;
    sched.runInput(0, 1);
    sched.runInput(1, 3);
    sched.runInput(2, 3);
    sched.runOutput();
    const ExportLevel head{sched.bus.getReadPointer(0)[0], sched.bus.getReadPointer(1)[0]};
    CHECK(blockDiff(sched.bus, level) > 0.05f);
    sched.runOutput();
    CHECK(blockDiff(sched.bus, head) <= kBusTransparentTolerance);
    sched.runOutput();
    CHECK(blockDiff(sched.bus, level) <= kBusTransparentTolerance);
}

// REAPER 渲染对话框可以选和工程不同的采样率:Output 先 prepare 时 Input 还在旧采样率上,绑到的是旧值。
//    反向 = layoutCurrent 比对采样率 ⇒ 第一块原声;离线下照旧重绑 ⇒ [M] 第一拍把锚丢了,Input 已静音,几块全零。本条红。
TEST_CASE("HOST SL-254:按别的采样率导出,第一块起就是混音,[M] 也不打断", "[host][SL254]")
{
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    constexpr double kExportSr = 44100.0;
    const auto restart = [&](juce::AudioProcessor& p) {
        p.releaseResources();
        p.setNonRealtime(true);
        p.prepareToPlay(kExportSr, kBlock);
    };
    restart(r.out);
    for (auto& in : r.ins)
    {
        restart(*in);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;
    ExportScheduler sched(r);
    for (int round = 0; round < 8; ++round)
    {
        sched.runInputs(3);
        for (int b = 0; b < 3; ++b)
        {
            sched.runOutputAndCompare(level);
        }
        MonoMultiRig::pump(50);
    }
    INFO("最大差=" << sched.worstDiff << " @块" << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// 宿主在 prepare 之后才切离线标志(JUCE 的 VST3 / AU 外壳都允许)。Output 这一侧要在块首跟上,不能等 [M]。
//    反向 = 不在块首同步 session ⇒ 读方走离线路径、下锚规则还是实时的,首串之后全零,本条红。
TEST_CASE("HOST SL-254:宿主在 prepare 之后才切离线标志,导出全程都是混音", "[host][SL254]")
{
    MonoMultiRig r;
    const ExportLevel level = settleForExport(r);
    r.out.releaseResources();
    r.out.prepareToPlay(kSr, kBlock);
    for (auto& in : r.ins)
    {
        in->releaseResources();
        in->prepareToPlay(kSr, kBlock);
    }
    r.out.setNonRealtime(true);
    for (auto& in : r.ins)
    {
        in->setNonRealtime(true);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;
    ExportScheduler sched(r);
    for (const int burst : {1, 5, 2, 9, 1, 1, 17, 3})
    {
        sched.runInputs(burst);
        for (int b = 0; b < burst; ++b)
        {
            sched.runOutputAndCompare(level);
        }
    }
    INFO("最大差=" << sched.worstDiff << " @块" << sched.worstBlock);
    CHECK(sched.worstDiff <= kBusTransparentTolerance);
}

// 命令行导出之前一块都没混过:M/S 和宽度的平滑器还在构造值上。平滑是实时路径的东西(J95①),第一块就该是稳态。
//    M、S、宽度各走各的平滑器,所以三个方向都要动一次;稳态要和没动参数时不一样,否则「离线不吃这个参数」也是绿的。
//    反向 = 离线下也走 setTargetValue ⇒ 第一块前 10 ms 是斜坡,本条红。
TEST_CASE("HOST SL-254:命令行导出第一块,M/S 和宽度不走平滑", "[host][SL254]")
{
    struct Result
    {
        ExportLevel first;
        ExportLevel settled;
        float flatness;
    };
    const auto run = [](float msBalance, float width) {
        MonoMultiRig r;
        juce::AudioBuffer<float> bus(2, kBlock);
        setExportPans(r);
        auto* ms = r.out.getAPVTS().getParameter("ms_balance");
        auto* wd = r.out.getAPVTS().getParameter("width");
        REQUIRE(ms != nullptr);
        REQUIRE(wd != nullptr);
        ms->setValueNotifyingHost(ms->convertTo0to1(msBalance));
        wd->setValueNotifyingHost(wd->convertTo0to1(width));
        startExport(r, ExportStart::kOutputFirst);
        exportBlock(r, bus, /*callOutput=*/true);
        Result out{};
        out.first = {bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
        out.flatness = blockDiff(bus, out.first);
        for (int b = 0; b < 3; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/true);
        }
        out.settled = {bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
        return out;
    };
    const Result plain = run(0.0f, 100.0f);
    for (const auto& [msBalance, width] : {std::pair{50.0f, 100.0f}, std::pair{-50.0f, 100.0f}, std::pair{0.0f, 50.0f}})
    {
        const Result got = run(msBalance, width);
        INFO("ms=" << msBalance << " width=" << width);
        CHECK(got.flatness <= kBusTransparentTolerance);
        CHECK(std::max(std::abs(got.first[0] - got.settled[0]), std::abs(got.first[1] - got.settled[1])) <=
              kBusTransparentTolerance);
        CHECK(std::abs(got.settled[0] - plain.settled[0]) + std::abs(got.settled[1] - plain.settled[1]) > 0.01f);
    }
}

// 同「prepare 之后才切离线标志」,Output 被宿主旁路:它走的是另一个入口,也要在块首跟上。
//    反向 = processBlockBypassed 不同步 ⇒ 读方的下锚规则还是实时的,首串之后读不到,这几块全零,本条红。
TEST_CASE("HOST SL-254:宿主在 prepare 之后才切离线标志,被旁路的 Output 也跟上", "[host][SL254]")
{
    MonoMultiRig r;
    settleForExport(r);
    r.out.releaseResources();
    r.out.prepareToPlay(kSr, kBlock);
    for (auto& in : r.ins)
    {
        in->releaseResources();
        in->prepareToPlay(kSr, kBlock);
    }
    r.out.setNonRealtime(true);
    for (auto& in : r.ins)
    {
        in->setNonRealtime(true);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;
    ExportScheduler sched(r);
    ExportLevel first{};
    float worst = 0.0f;
    for (const int burst : {1, 5, 2, 9, 1, 1, 17, 3})
    {
        sched.runInputs(burst);
        for (int b = 0; b < burst; ++b)
        {
            sched.runOutputBypassed();
            if (sched.read == 1)
            {
                first = {sched.bus.getReadPointer(0)[0], sched.bus.getReadPointer(1)[0]};
            }
            worst = std::max(worst, blockDiff(sched.bus, first));
        }
    }
    REQUIRE(std::abs(first[0]) > 0.05f);
    CHECK(worst <= kBusTransparentTolerance);
}

// 导出从负时间线开始(倒计时、pre-roll):这几块 Output 直通,Input 不能照实时路径留下的档位静音。
//    反向 = 无 / 负时间线的分支读 c18Stage_ ⇒ 这几块全零,本条红。
TEST_CASE("HOST SL-254:导出从负时间线开始,Input 不按实时留下的档位静音", "[host][SL254]")
{
    MonoMultiRig r;
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst, -2 * static_cast<std::int64_t>(kBlock));
    fillConstant(r.inBuf, kExportLevels[0]);
    r.ins[0]->processBlock(r.inBuf, r.midi);
    CHECK(r.inBuf.getMagnitude(0, kBlock) == Catch::Approx(kExportLevels[0]).margin(kBusTransparentTolerance));
}

// ⑬ 音频流停着时删掉一轨再导出:第一块不能把它留在环里的旧数据混进来,剩下两轨也不能因为它少了一块。
TEST_CASE("HOST SL-254:流停着时删掉的 Input 不进导出第一块", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = settleForExport(r);
    r.ins.pop_back();
    startExport(r, ExportStart::kOutputFirst);

    exportBlock(r, bus, /*callOutput=*/true);
    const std::array<float, 2> first{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
    CHECK(blockDiff(bus, level) > 0.05f);
    CHECK(blockDiff(bus, first) <= kBusTransparentTolerance);
    for (int b = 0; b < 64; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        CHECK(blockDiff(bus, first) <= kBusTransparentTolerance);
        if ((b % 16) == 15)
        {
            MonoMultiRig::pump(50);
        }
    }
}

// ㉑ 面板把这一组的轨全关了:稳态是这一组没声。导出第一块不能漏原声(Input 这一块还直通,走总线就出去了)。
//    命令行导出那一节 [M] 一拍都没跑:工程里关掉的轨同样不能进第一块。
//    反向 = 走 renderBus(targetMix=false) ⇒ 第一块原声;prepare 不发布 enabledMask_ ⇒ 第二节第一块混音。本条红。
TEST_CASE("HOST SL-254:面板全关的组,导出第一块也没声", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const auto allOff = [&r] {
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            r.out.runtime().channels[static_cast<std::size_t>(ch - 1)].enabled = false;
        }
        ++r.out.runtime().configSeq;
    };
    SECTION("导出之前 [M] 跑过")
    {
        settleForExport(r);
        allOff();
        MonoMultiRig::pump(100);
    }
    SECTION("命令行导出:[M] 一拍都没跑")
    {
        setExportPans(r);
        allOff();
    }
    startExport(r, ExportStart::kOutputFirst);
    for (int b = 0; b < 16; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        INFO("块 " << b);
        CHECK(bus.getMagnitude(0, kBlock) < 1e-6f);
        if (b > 0) // 第一块 Output 还没跑过;exportBlock 之后 inBuf 是最后一条 Input 这一块的输出
        {
            CHECK(r.inBuf.getMagnitude(0, kBlock) == 0.0f);
        }
    }
}

// ㉒ Output 被宿主旁路时走 unity 求和:离线下同样从第一块起,读到了 Input 才静音。
//    反向 = renderBypassedUnity 读 injectMask() ⇒ Input 不静音,本条红。
TEST_CASE("HOST SL-254:被旁路的 Output,离线从第一块起接管", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    startExport(r, ExportStart::kOutputFirst);

    const auto bypassedBlock = [&r, &bus] {
        bus.clear();
        for (std::size_t i = 0; i < r.ins.size(); ++i)
        {
            fillConstant(r.inBuf, kExportLevels[i]);
            r.ins[i]->processBlock(r.inBuf, r.midi);
            for (int c = 0; c < 2; ++c)
            {
                bus.addFrom(c, 0, r.inBuf, 0, 0, kBlock);
            }
        }
        r.out.processBlockBypassed(bus, r.midi);
        r.ph.timeSamples += kBlock;
    };
    for (int b = 0; b < 8; ++b)
    {
        bypassedBlock();
        INFO("块 " << b);
        CHECK(blockDiff(bus, {kExportDry, kExportDry}) <= kBusTransparentTolerance);
        if (b > 0)
        {
            fillConstant(r.inBuf, kExportLevels[0]);
            const auto t = r.ph.timeSamples;
            r.ph.timeSamples = t - kBlock;
            r.ins[0]->processBlock(r.inBuf, r.midi);
            r.ph.timeSamples = t;
            CHECK(r.inBuf.getMagnitude(0, kBlock) < 1e-6f);
        }
    }
}

// ㉓ ㉒ 的镜像:实时下被旁路的 Output 重新 prepare 后仍是直通,等 [M] 判定。总线给一个和各轨之和不同的数才分得出来。
//    反向 = renderBypassedUnity 不分离线实时都读 offlineInjectMask ⇒ 第一块就是 unity 求和,本条红。
TEST_CASE("HOST SL-254:被旁路的 Output,实时重新 prepare 后仍从直通起步", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    r.out.releaseResources();
    r.out.prepareToPlay(kSr, kBlock);
    for (auto& in : r.ins)
    {
        in->releaseResources();
        in->prepareToPlay(kSr, kBlock);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;

    constexpr float kBusLevel = 0.3f;
    float maxDiff = 0.0f;
    for (int b = 0; b < 4; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/false);
        fillConstant(bus, kBusLevel);
        r.ph.timeSamples -= kBlock;
        r.out.processBlockBypassed(bus, r.midi);
        r.ph.timeSamples += kBlock;
        maxDiff = std::max(maxDiff, blockDiff(bus, {kBusLevel, kBusLevel}));
    }
    CHECK(maxDiff <= kBusTransparentTolerance);
}

// ⑭ 与 ⑨ 成镜像:实时路径重新 prepare 后仍从直通起步,不吃离线这条路。
//    反向 = renderSpan 不分离线实时都读 offlineInjectMask ⇒ 第一块就是混音,本条红。
TEST_CASE("HOST SL-254:实时路径重新 prepare 后仍从直通起步", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    r.out.releaseResources();
    for (auto& in : r.ins)
    {
        in->releaseResources();
    }
    r.out.prepareToPlay(kSr, kBlock);
    for (auto& in : r.ins)
    {
        in->prepareToPlay(kSr, kBlock);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;

    // Input 的输出不接:总线上放一个已知的数,才分得出 Output 有没有替换总线。
    constexpr float kBusLevel = 0.3f;
    float maxDiff = 0.0f;
    const auto blocks = [&](int count) {
        for (int b = 0; b < count; ++b)
        {
            exportBlock(r, bus, /*callOutput=*/false);
            fillConstant(bus, kBusLevel);
            r.ph.timeSamples -= kBlock;
            r.out.processBlock(bus, r.midi);
            r.ph.timeSamples += kBlock;
            maxDiff = std::max(maxDiff, blockDiff(bus, {kBusLevel, kBusLevel}));
        }
    };
    blocks(4);
    // [M] 跑过之后读方绑上了、判定也有了,[J32] 的 200 ms 还没到:实时要接着直通。离线那条路这时已经在混音。
    MonoMultiRig::pump(60);
    blocks(96);
    CHECK(maxDiff <= kBusTransparentTolerance);
}

// ---- 起播:按下播放时宿主一口气先算掉前几十块(REAPER 的预先处理实测 0.5 ms 内跑完前 0.2 s),[M] 一拍都来不及跑。
// 停走带不满约 5.5 s 时 Input 还在滞回里静音,Output 这时不接上就是全零。

// 放过一段、停满 500 ms:各轨已掉线,Input 还在静音,总线全零。settleForExport 按固定时长等,mac runner 上 [M] 的节拍
// 不够细(tests/CMakeLists.txt 记的 p90 179 ms),所以这里轮询到总线真的空了,掉线时的淡出也走完。
ExportLevel stopUntilDropped(MonoMultiRig& r, juce::AudioBuffer<float>& bus)
{
    const ExportLevel level = settleForExport(r);
    bool dropped = false;
    for (int tries = 0; tries < 300 && !dropped; ++tries)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        r.ph.timeSamples -= kBlock;
        dropped = bus.getMagnitude(0, 0, kBlock) == 0.0f && bus.getMagnitude(1, 0, kBlock) == 0.0f;
        if (!dropped)
        {
            MonoMultiRig::pump(20);
        }
    }
    REQUIRE(dropped);
    return level;
}

// Input 一块、Output 一块,先量 Input 的输出再过 Output。返回 Input 的输出幅度。
float startBlock(MonoMultiRig& r, juce::AudioBuffer<float>& bus)
{
    exportBlock(r, bus, /*callOutput=*/false);
    const float inputs = bus.getMagnitude(0, 0, kBlock);
    r.ph.timeSamples -= kBlock;
    r.out.processBlock(bus, r.midi);
    r.ph.timeSamples += kBlock;
    return inputs;
}

// [M] 看到走带在跑、把 connected 位置回来为止,这期间声音不能断。
void waitHandedBack(MonoMultiRig& r, juce::AudioBuffer<float>& bus, const ExportLevel& level)
{
    bool healthy = false;
    for (int tries = 0; tries < 300 && !healthy; ++tries)
    {
        MonoMultiRig::pump(20);
        healthy = true;
        for (auto& in : r.ins)
        {
            healthy = healthy && in->bridgeTickSnapshot().healthy;
        }
        CHECK(startBlock(r, bus) == 0.0f);
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
    }
    REQUIRE(healthy);
}

// 反向 = renderSpan 不读 realtimeInjectMask ⇒ 第一块全零。把淡入改成硬切、拖长,或中途读断,都会红。
TEST_CASE("HOST:停走带不满 5 秒再播放,第一块就接上", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = stopUntilDropped(r, bus);

    r.ph.playing = true;
    // 不 pump。第一块有声音,但还在淡入里;80 ms 之后是完整的混音。Input 全程静音,不会和 Output 叠在一起。
    CHECK(startBlock(r, bus) == 0.0f);
    CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    CHECK(bus.getMagnitude(1, 0, kBlock) > 0.0f);
    CHECK(std::abs(bus.getReadPointer(0)[kBlock - 1]) < std::abs(level[0]));
    for (int b = 1; b < 32; ++b)
    {
        CHECK(startBlock(r, bus) == 0.0f);
        CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
        if (b >= 9) // 80 ms = 3840 样本,第 8 块里走完
        {
            CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        }
    }
    waitHandedBack(r, bus, level);
}

// REAPER 实测的形状:Input 先跑到前面二十多块,Output 才算第一块。上一代的提前量是停走带时量的,只有一块。
// 反向 = 不开读方的起播窗口 ⇒ 第一次写头动之前一直读不到,读不到的长度还会把这一轨踢出去。
TEST_CASE("HOST:起播时 Input 领先很多块,Output 也从第一块接上,不报失准", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = stopUntilDropped(r, bus);

    constexpr int kLead = 23;
    constexpr int kBlocks = 64;
    const std::int64_t stoppedAt = r.ph.timeSamples;
    r.ph.playing = true;
    int inputBlocks = 0;
    const auto runInputs = [&](int upTo) {
        for (; inputBlocks < upTo; ++inputBlocks)
        {
            r.ph.timeSamples = stoppedAt + static_cast<std::int64_t>(inputBlocks) * kBlock;
            exportBlock(r, bus, /*callOutput=*/false);
            CHECK(bus.getMagnitude(0, 0, kBlock) == 0.0f);
        }
    };
    const auto runOutput = [&](int block) {
        bus.clear();
        r.ph.timeSamples = stoppedAt + static_cast<std::int64_t>(block) * kBlock;
        r.out.processBlock(bus, r.midi);
    };
    runInputs(kLead);
    runOutput(0);
    CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    for (int b = 1; b < kBlocks; ++b)
    {
        runInputs(b + kLead);
        runOutput(b);
        if (b >= 9)
        {
            CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        }
    }
    bool healthy = false;
    for (int tries = 0; tries < 300 && !healthy; ++tries)
    {
        MonoMultiRig::pump(20);
        runInputs(kBlocks + tries + kLead);
        runOutput(kBlocks + tries);
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        healthy = true;
        for (auto& in : r.ins)
        {
            healthy = healthy && in->bridgeTickSnapshot().healthy;
        }
    }
    REQUIRE(healthy);
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        INFO("channel " << ch);
        CHECK(r.out.misalignCount(ch) == 0u);
        CHECK(r.out.gapCount(ch) == 0u);
    }
}

// REAPER 主轨上的 Output 比各轨晚 8–10 ms 才算第一块,[M] 约五分之一的机会在这中间跑一拍:写头已经离开停着的位置,
// Output 自己还停着。它看到写头在动,把各轨连回来、放行注入,但停着时的证据不能跟着清掉,不然读方没有起播窗口,
// 停走带时量的一块提前量追不上领先的写方,读不到的长度还会把这一轨踢出去约 1 秒。
// [M] 的节拍在 mac runner 上不细,这里最多等 300 ms(Output 一块不算,再久会碰到 0.5 s 的看门狗);等不到也照样往下
// 测,那时测的是没有这一拍的形状。
// 反向 = evaluateChannels 只认「写头正好在这里」⇒ 第一块全零。
TEST_CASE("HOST:起播时 Input 先跑出去、Output 第一块之前 [M] 跑了一拍,也从第一块接上", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = stopUntilDropped(r, bus);

    constexpr int kLead = 23;
    constexpr int kBlocks = 64;
    const std::int64_t stoppedAt = r.ph.timeSamples;
    r.ph.playing = true;
    int inputBlocks = 0;
    const auto runInputs = [&](int upTo) {
        for (; inputBlocks < upTo; ++inputBlocks)
        {
            r.ph.timeSamples = stoppedAt + static_cast<std::int64_t>(inputBlocks) * kBlock;
            exportBlock(r, bus, /*callOutput=*/false);
            CHECK(bus.getMagnitude(0, 0, kBlock) == 0.0f);
        }
    };
    const auto runOutput = [&](int block) {
        bus.clear();
        r.ph.timeSamples = stoppedAt + static_cast<std::int64_t>(block) * kBlock;
        r.out.processBlock(bus, r.midi);
    };
    runInputs(kLead);
    bool reconnected = false;
    for (int tries = 0; tries < 15 && !reconnected; ++tries)
    {
        MonoMultiRig::pump(20);
        reconnected = true;
        for (auto& in : r.ins)
        {
            reconnected = reconnected && in->bridgeTickSnapshot().healthy;
        }
    }
    runOutput(0);
    CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    for (int b = 1; b < kBlocks; ++b)
    {
        runInputs(b + kLead);
        runOutput(b);
        CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
        if (b >= 9)
        {
            CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        }
    }
    bool healthy = false;
    for (int tries = 0; tries < 300 && !healthy; ++tries)
    {
        MonoMultiRig::pump(20);
        runInputs(kBlocks + tries + kLead);
        runOutput(kBlocks + tries);
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        healthy = true;
        for (auto& in : r.ins)
        {
            healthy = healthy && in->bridgeTickSnapshot().healthy;
        }
    }
    REQUIRE(healthy);
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        INFO("channel " << ch);
        CHECK(r.out.misalignCount(ch) == 0u);
        CHECK(r.out.gapCount(ch) == 0u);
    }
}

// 旁路的 Output 走另一条渲染路径(renderBypassedUnity),起播这段一样不能空。
// 反向 = renderBypassedUnity 不读 realtimeInjectMask ⇒ 这一串全零。
TEST_CASE("HOST:Output 被旁路时,停走带不满 5 秒再播放也是第一块就接上", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    stopUntilDropped(r, bus);
    const auto block = [&]() {
        exportBlock(r, bus, /*callOutput=*/false);
        const float inputs = bus.getMagnitude(0, 0, kBlock);
        r.ph.timeSamples -= kBlock;
        r.out.processBlockBypassed(bus, r.midi);
        r.ph.timeSamples += kBlock;
        return inputs;
    };
    r.ph.playing = true;
    CHECK(block() == 0.0f);
    CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    for (int b = 1; b < 32; ++b)
    {
        CHECK(block() == 0.0f);
    }
    // 旁路 = 三条轨等权相加。
    CHECK(blockDiff(bus, {kExportDry, kExportDry}) <= kBusTransparentTolerance);
}

// 有一条 Input 还在直通时起播判定不成立(全有或全无:Output 一读就整条替换总线)。三条这次起播都写过了,所以由先接的判定
// 接上(noteEarlyStart):第 0 个样本起三条都在,直通的那条被替换掉、不叠加,也没有丢。
// 反向 = realtimeStartVerdict 跳过没确认静音的轨 ⇒ 总线被替换成另外两条;不先接 ⇒ 总线上只有直通的那一条。
TEST_CASE("HOST:起播时有一条 Input 没确认静音,三条照样一起接上", "[host][playstart][earlystart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    const ExportLevel level = stopUntilDropped(r, bus);

    // 第 0 条 Input 重新 prepare:回直通,静音确认位也清了。[M] 不跑就一直这样。
    r.ins[0]->releaseResources();
    r.ins[0]->prepareToPlay(kSr, kBlock);
    r.ph.playing = true;
    for (int b = 0; b < 32; ++b)
    {
        CHECK(startBlock(r, bus) > 0.0f); // 它的原声(80 ms 淡回来)一直在 Output 的输入上
        INFO("第 " << b << " 块");
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
    }
}

// Input 停着时全被宿主旁路:写头冻在 Output 停的位置后面一块,原声留在总线上(JUCE 默认的 processBlockBypassed)。
// Input 的 [M] 照跑,静音确认位也在,所以起播判定会通过。环里只有旁路之前写下的那一块,读了就是拿旧块替换原声。
// 反向 = 读方不看「窗口打开之后换过代」⇒ 第一块被替换;renderSpan 不看 startNoData ⇒ 总线往空混音走,等 [M] 才回来。
TEST_CASE("HOST:起播时 Input 全被旁路,原声一块都不动", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    stopUntilDropped(r, bus);

    bool outputBypassed = false;
    SECTION("Output 在跑")
    {
        outputBypassed = false;
    }
    SECTION("Output 也被旁路")
    {
        outputBypassed = true;
    }
    r.ph.playing = true;
    for (int b = 0; b < 32; ++b)
    {
        fillConstant(bus, kExportDry);
        if (outputBypassed)
        {
            r.out.processBlockBypassed(bus, r.midi);
        }
        else
        {
            r.out.processBlock(bus, r.midi);
        }
        r.ph.timeSamples += kBlock;
        INFO("第 " << b << " 块");
        CHECK(blockDiff(bus, {kExportDry, kExportDry}) <= kBusTransparentTolerance);
    }
}

// 同上,但起播的位置不是 Input 写头停的位置:判定不通过,总线一直是原声。
TEST_CASE("HOST:起播时 Input 全被旁路且位置对不上,一块也不读", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    stopUntilDropped(r, bus);

    r.ph.timeSamples = 480000;
    r.ph.playing = true;
    for (int b = 0; b < 32; ++b)
    {
        fillConstant(bus, kExportDry);
        r.out.processBlock(bus, r.midi);
        r.ph.timeSamples += kBlock;
        INFO("第 " << b << " 块");
        CHECK(blockDiff(bus, {kExportDry, kExportDry}) <= kBusTransparentTolerance);
    }
}

// 只读观察实例不接管总线。它走 renderBypassedUnity 时没有 renderSpan 那样的早退,全靠掩码为 0。
TEST_CASE("HOST:起播时被旁路的只读观察实例不动总线", "[host][playstart]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    stopUntilDropped(r, bus);

    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setGroupId(r.out.groupId());
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    MonoMultiRig::pump(100);
    REQUIRE(second->isReadOnly());

    r.ph.playing = true;
    constexpr float kBusLevel = 0.3f;
    for (int b = 0; b < 16; ++b)
    {
        exportBlock(r, bus, /*callOutput=*/true);
        r.ph.timeSamples -= kBlock;
        fillConstant(bus, kBusLevel);
        second->processBlockBypassed(bus, r.midi);
        r.ph.timeSamples += kBlock;
        CHECK(blockDiff(bus, {kBusLevel, kBusLevel}) <= kBusTransparentTolerance);
    }
    second->releaseResources();
}

// ---- 静音即接:Output 的 [M] 置了 connected 位之后卡住,音频照跑(宿主渲染比实时快时,[M] 的一拍就是很多块)。Input 看到
// 位就淡出静音,Output 要是等 [M] 下一拍才接上,这一段就是全零(KI-22、#457)。

namespace
{
// 只停这一个实例的 [M];Timer 是私有基类,C 风格转换才够得着。
void freezeTimer(ScvbOutputAudioProcessor& p)
{
    ((juce::Timer&)p).stopTimer();
}
void freezeTimer(ScvbInputAudioProcessor& p)
{
    ((juce::Timer&)p).stopTimer();
}
void resumeTimer(ScvbOutputAudioProcessor& p)
{
    ((juce::Timer&)p).startTimerHz(25);
}
void resumeTimer(ScvbInputAudioProcessor& p)
{
    ((juce::Timer&)p).startTimerHz(25);
}

constexpr std::array<float, 4> kHandoffLevels{0.5f, 0.25f, 0.125f, 0.0625f};

// 一块:Input 先跑,输出加起来进 bus。返回各 Input 输出之和(都是正的常数,静音了就是 0)。不动播放头。
float handoffInputs(MonoMultiRig& r, juce::AudioBuffer<float>& bus)
{
    bus.clear();
    for (std::size_t i = 0; i < r.ins.size(); ++i)
    {
        fillConstant(r.inBuf, kHandoffLevels[i]);
        r.ins[i]->processBlock(r.inBuf, r.midi);
        for (int c = 0; c < 2; ++c)
        {
            bus.addFrom(c, 0, r.inBuf, 0, 0, kBlock);
        }
    }
    return bus.getMagnitude(0, 0, kBlock);
}

void handoffOutput(MonoMultiRig& r, juce::AudioBuffer<float>& bus, bool outputBypassed)
{
    if (outputBypassed)
    {
        r.out.processBlockBypassed(bus, r.midi);
    }
    else
    {
        r.out.processBlock(bus, r.midi);
    }
    r.ph.timeSamples += kBlock;
}

bool allHealthy(MonoMultiRig& r)
{
    bool healthy = true;
    for (auto& in : r.ins)
    {
        healthy = in->bridgeTickSnapshot().healthy && healthy;
    }
    return healthy;
}

// 起播到 Output 的 [M] 刚置好 connected 位为止,然后把它停住。Input 的 [M] 先不跑,所以还都是直通,总线是原声。
void playUntilConnected(MonoMultiRig& r, juce::AudioBuffer<float>& bus, bool outputBypassed = false)
{
    setExportPans(r);
    for (auto& in : r.ins)
    {
        freezeTimer(*in);
    }
    r.ph.playing = true;
    bool connected = false;
    for (int tries = 0; tries < 300 && !connected; ++tries)
    {
        CHECK(handoffInputs(r, bus) > 0.0f);
        const float raw = bus.getReadPointer(0)[0];
        handoffOutput(r, bus, outputBypassed);
        CHECK(blockDiff(bus, {raw, raw}) <= kBusTransparentTolerance);
        MonoMultiRig::pump(5);
        connected = allHealthy(r);
    }
    freezeTimer(r.out);
    REQUIRE(connected);
}
} // namespace

// 反向 = realtimeInject 不看 mutedHandoff ⇒ Input 淡出完之后全是零,一直到 [M] 恢复。
TEST_CASE("HOST:Input 刚静音、Output 的 [M] 卡住 100 / 300 ms,总线没有一块全零", "[host][playstart][mutedhandoff]")
{
    for (const bool outputBypassed : {false, true})
    {
        for (const int frozenMs : {100, 300})
        {
            MonoMultiRig r;
            juce::AudioBuffer<float> bus(2, kBlock);
            playUntilConnected(r, bus, outputBypassed);

            int block = 0;
            int zeroBlocks = 0;
            int firstZero = -1;
            float quietest = 1.0f;
            const auto run = [&] {
                const float inputs = handoffInputs(r, bus);
                handoffOutput(r, bus, outputBypassed);
                const float peak = std::min(bus.getMagnitude(0, 0, kBlock), bus.getMagnitude(1, 0, kBlock));
                quietest = std::min(quietest, peak);
                if (peak == 0.0f)
                {
                    ++zeroBlocks;
                    firstZero = firstZero < 0 ? block : firstZero;
                }
                ++block;
                return inputs;
            };

            for (auto& in : r.ins)
            {
                resumeTimer(*in);
            }
            bool silent = false;
            for (int tries = 0; tries < 300 && !silent; ++tries)
            {
                silent = run() == 0.0f;
                if (!silent)
                {
                    MonoMultiRig::pump(5);
                }
            }
            REQUIRE(silent);
            const int silentAt = block - 1;

            // [M] 一拍都不来,音频再跑这么久。
            const int frozenBlocks = static_cast<int>(kSr * frozenMs / 1000.0) / kBlock + 1;
            for (int b = 0; b < frozenBlocks; ++b)
            {
                CHECK(run() == 0.0f);
            }
            INFO("旁路=" << outputBypassed << " 卡住 " << frozenMs << " ms;Input 静音@" << silentAt
                         << " 全零块=" << zeroBlocks << " 第一块全零@" << firstZero << " 最低峰值=" << quietest);
            CHECK(zeroBlocks == 0);

            // 三轨都在、淡入走完:旁路 = 等权相加,不旁路 = 按声像混好的(左右不等)。
            const ExportLevel level{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
            CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
            if (outputBypassed)
            {
                CHECK(std::abs(level[0] - kExportDry) <= kBusTransparentTolerance);
            }
            else
            {
                CHECK(std::abs(level[0] - level[1]) > 0.05f);
            }

            // [M] 恢复之后由它接管,电平一个样本都不变。
            resumeTimer(r.out);
            for (int i = 0; i < 20; ++i)
            {
                MonoMultiRig::pump(20);
                CHECK(run() == 0.0f);
                CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
            }
            for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
            {
                CHECK(r.out.misalignCount(ch) == 0u);
            }
        }
    }
}

// Output 一读就整条替换总线,还在直通的那一条的声音会没。所以有一条没确认静音,就照旧等 [M]。
// 反向 = mutedHandoff 跳过没静音的轨 ⇒ 总线被替换成另外三条。
TEST_CASE("HOST:四条 Input 有一条没确认静音,[M] 卡住时总线不被替换", "[host][playstart][mutedhandoff]")
{
    MonoMultiRig r;
    auto fourth = std::make_unique<ScvbInputAudioProcessor>();
    juce::AudioProcessor::BusesLayout mono;
    mono.inputBuses.add(juce::AudioChannelSet::mono());
    mono.outputBuses.add(juce::AudioChannelSet::mono());
    fourth->setBusesLayout(mono);
    fourth->setGroupId(MonoMultiRig::kGroup);
    fourth->setChannelId(4);
    fourth->setPlayHead(&r.ph);
    fourth->prepareToPlay(kSr, kBlock);
    r.ins.push_back(std::move(fourth));

    juce::AudioBuffer<float> bus(2, kBlock);
    playUntilConnected(r, bus);
    for (int i = 0; i < MonoMultiRig::kCount; ++i) // 第四条的 [M] 不跑:位置了,它一直没静音
    {
        resumeTimer(*r.ins[static_cast<std::size_t>(i)]);
    }
    const auto run = [&] {
        const float inputs = handoffInputs(r, bus);
        const ExportLevel raw{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
        handoffOutput(r, bus, /*outputBypassed=*/false);
        CHECK(std::abs(bus.getReadPointer(0)[kBlock - 1] - raw[0]) <= kBusTransparentTolerance);
        CHECK(std::abs(bus.getReadPointer(1)[kBlock - 1] - raw[1]) <= kBusTransparentTolerance);
        return inputs;
    };
    bool onlyFourth = false;
    for (int tries = 0; tries < 300 && !onlyFourth; ++tries)
    {
        MonoMultiRig::pump(5);
        onlyFourth = run() == kHandoffLevels[3];
    }
    REQUIRE(onlyFourth);
    for (int b = 0; b < 32; ++b)
    {
        run();
        CHECK(blockDiff(bus, {kHandoffLevels[3], kHandoffLevels[3]}) <= kBusTransparentTolerance);
    }

    // 它也静音了:当块就接上,四条都在,中间没有全零的块。
    resumeTimer(*r.ins[3]);
    bool silent = false;
    for (int tries = 0; tries < 300 && !silent; ++tries)
    {
        MonoMultiRig::pump(5);
        silent = handoffInputs(r, bus) == 0.0f;
        handoffOutput(r, bus, /*outputBypassed=*/false);
        CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    }
    REQUIRE(silent);
    for (int b = 0; b < 16; ++b)
    {
        CHECK(handoffInputs(r, bus) == 0.0f);
        handoffOutput(r, bus, /*outputBypassed=*/false);
    }
    CHECK(std::abs(bus.getReadPointer(0)[0] - bus.getReadPointer(1)[0]) > 0.05f);
}

// 总线上还有没接 Input 的声源时,[A] 不自己动手换总线(等 [M],和原来一样);静下来的那一块才换,换了就不再退回去。
// 反向 = 去掉 handoffRaw ⇒ 第一段红;去掉其中的 busTargetMix_ ⇒ 最后一段红。
TEST_CASE("HOST:静音即接时总线上还听得见别的声源,就等 [M]", "[host][playstart][mutedhandoff]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    playUntilConnected(r, bus);
    for (auto& in : r.ins)
    {
        resumeTimer(*in);
    }
    constexpr float kOther = 0.3f;
    const auto run = [&](float other) { // Input 的输出不接进来,总线上只有这个声源
        const float inputs = handoffInputs(r, bus);
        fillConstant(bus, other);
        handoffOutput(r, bus, /*outputBypassed=*/false);
        return inputs;
    };
    int silentBlocks = 0;
    for (int b = 0; b < 300 && silentBlocks < 32; ++b)
    {
        silentBlocks += run(kOther) == 0.0f ? 1 : 0;
        CHECK(blockDiff(bus, {kOther, kOther}) <= kBusTransparentTolerance);
        if (silentBlocks == 0)
        {
            MonoMultiRig::pump(5);
        }
    }
    REQUIRE(silentBlocks == 32);

    for (int b = 0; b < 10; ++b)
    {
        run(0.0f);
        CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f);
    }
    const ExportLevel level{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
    CHECK(std::abs(level[0] - level[1]) > 0.05f);
    for (int b = 0; b < 16; ++b)
    {
        run(kOther);
        CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
    }
}

// 已经换到混音之后,有一块整组没读到(宿主这一块没调 Input,或者循环回跳),总线上又正好有别的声源:读回来就接着用混音。
// 反向 = 那一块把 busTargetMix_ 清掉 ⇒ 总线停在别的声源上,一直等到 [M]。
TEST_CASE("HOST:静音即接换过去之后漏读一块,读回来接着用混音", "[host][playstart][mutedhandoff]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    playUntilConnected(r, bus);
    for (auto& in : r.ins)
    {
        resumeTimer(*in);
    }
    int silentBlocks = 0;
    for (int b = 0; b < 300 && silentBlocks < 32; ++b)
    {
        silentBlocks += handoffInputs(r, bus) == 0.0f ? 1 : 0;
        handoffOutput(r, bus, /*outputBypassed=*/false);
        if (silentBlocks == 0)
        {
            MonoMultiRig::pump(5);
        }
    }
    REQUIRE(silentBlocks == 32);
    const ExportLevel level{bus.getReadPointer(0)[kBlock - 1], bus.getReadPointer(1)[kBlock - 1]};
    REQUIRE(std::abs(level[0] - level[1]) > 0.05f); // 已经是混音

    constexpr float kOther = 0.3f;
    fillConstant(bus, kOther); // 这一块 Input 没跑
    handoffOutput(r, bus, /*outputBypassed=*/false);
    REQUIRE(blockDiff(bus, level) > kBusTransparentTolerance); // 前提:这一块确实没读到
    for (int b = 0; b < 32; ++b)
    {
        handoffInputs(r, bus);
        fillConstant(bus, kOther);
        handoffOutput(r, bus, /*outputBypassed=*/false);
        INFO("第 " << b << " 块");
        if (b >= 16) // 80 ms 过渡走完
        {
            CHECK(blockDiff(bus, level) <= kBusTransparentTolerance);
        }
    }
}

// 都确认静音了、环里却读不到(Input 被宿主旁路:[M] 照跑,processBlock 不来)。总线上是它们的原声,不能换成空混音。
// 反向 = [A] 先带进来的轨不算 startOnly ⇒ 总线往空混音走。
TEST_CASE("HOST:静音即接时一条都读不到,总线保持原声", "[host][playstart][mutedhandoff]")
{
    for (const bool outputBypassed : {false, true})
    {
        MonoMultiRig r;
        juce::AudioBuffer<float> bus(2, kBlock);
        playUntilConnected(r, bus, outputBypassed);
        for (auto& in : r.ins)
        {
            resumeTimer(*in);
        }
        MonoMultiRig::pump(300); // Input 的 [M] 看到位、置 muted;音频一块都没跑
        for (int b = 0; b < 48; ++b)
        {
            fillConstant(bus, kExportDry);
            handoffOutput(r, bus, outputBypassed);
            INFO("旁路=" << outputBypassed << " 第 " << b << " 块");
            CHECK(blockDiff(bus, {kExportDry, kExportDry}) <= kBusTransparentTolerance);
        }
    }
}

// 同组的只读观察实例:别人的 Output 正在这样接,它的总线一个样本都不动。
TEST_CASE("HOST:静音即接时只读观察实例不动总线", "[host][playstart][mutedhandoff]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    playUntilConnected(r, bus);
    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setGroupId(r.out.groupId());
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    REQUIRE(second->isReadOnly());
    for (auto& in : r.ins)
    {
        resumeTimer(*in);
    }
    constexpr float kBusLevel = 0.3f;
    juce::AudioBuffer<float> other(2, kBlock);
    int silentBlocks = 0;
    for (int b = 0; b < 300 && silentBlocks < 16; ++b)
    {
        silentBlocks += handoffInputs(r, bus) == 0.0f ? 1 : 0;
        fillConstant(other, kBusLevel);
        if (b % 2 == 0)
        {
            second->processBlock(other, r.midi);
        }
        else
        {
            second->processBlockBypassed(other, r.midi);
        }
        CHECK(blockDiff(other, {kBusLevel, kBusLevel}) <= kBusTransparentTolerance);
        handoffOutput(r, bus, /*outputBypassed=*/false);
        if (silentBlocks == 0)
        {
            MonoMultiRig::pump(5);
        }
    }
    CHECK(silentBlocks == 16);
    CHECK(bus.getMagnitude(0, 0, kBlock) > 0.0f); // 同一时间真正的 Output 已经接上
    second->releaseResources();
}

// 诊断行的接线(拼行与计数的口径由 scvb_tests 的 [streamlog] 钉):启停各一行、离线标志变了一行、每次起播一行。
namespace
{
std::vector<std::string>& streamLogLines()
{
    static std::vector<std::string> lines;
    return lines;
}

void captureStreamLog(const char* line) noexcept
{
    try
    {
        streamLogLines().emplace_back(line);
    }
    catch (...)
    {
    }
}

struct StreamLogCapture
{
    StreamLogCapture()
    {
        streamLogLines().clear();
        scvb::diag::setVizRateSink(&captureStreamLog);
    }
    ~StreamLogCapture() { scvb::diag::setVizRateSink(nullptr); }
};

// 同时含有这几段的行有几条。
int countStreamLog(std::initializer_list<const char*> parts)
{
    return static_cast<int>(
        std::count_if(streamLogLines().begin(), streamLogLines().end(), [&](const std::string& line) {
            return std::all_of(parts.begin(), parts.end(),
                               [&](const char* part) { return line.find(part) != std::string::npos; });
        }));
}
} // namespace

TEST_CASE("HOST:音频流启停、离线标志变化、每次起播各写一行诊断", "[host][streamlog]")
{
    StreamLogCapture capture;
    {
        MonoMultiRig r;
        juce::AudioBuffer<float> bus(2, kBlock);
        CHECK(countStreamLog({"stream output ", " prepare group=3 nrt=0 sr=48000 block=512"}) == 1);
        for (const char* ch : {" ch=1 ", " ch=2 ", " ch=3 "})
        {
            CHECK(countStreamLog({"stream input ", " prepare group=3", ch, "nrt=0 sr=48000 block=512"}) == 1);
        }

        r.out.setNonRealtime(true);
        r.ins[1]->setNonRealtime(true);
        MonoMultiRig::pump(300);
        CHECK(countStreamLog({" nrt-change "}) == 2);
        CHECK(countStreamLog({"stream output ", " nrt-change group=3 nrt=1"}) == 1);
        CHECK(countStreamLog({"stream input ", " nrt-change group=3 ch=2 nrt=1"}) == 1);
        r.out.setNonRealtime(false);
        r.ins[1]->setNonRealtime(false);
        MonoMultiRig::pump(300);
        CHECK(countStreamLog({" nrt-change "}) == 4);
        CHECK(countStreamLog({"play-start "}) == 0);

        // 放到接上为止再多放一会儿:只有一行。停了再放:又一行。
        for (const char* run : {" run=1 ", " run=2 "})
        {
            r.ph.playing = true;
            for (int tries = 0; tries < 300 && countStreamLog({"play-start ", run}) == 0; ++tries)
            {
                handoffInputs(r, bus);
                handoffOutput(r, bus, /*outputBypassed=*/false);
                MonoMultiRig::pump(5);
            }
            for (int i = 0; i < 20; ++i)
            {
                handoffInputs(r, bus);
                handoffOutput(r, bus, /*outputBypassed=*/false);
                MonoMultiRig::pump(10);
            }
            INFO((streamLogLines().empty() ? std::string("-") : streamLogLines().back()));
            CHECK(countStreamLog({"play-start output ", run, " nrt=0 playing=1 sr=48000 block=512 "}) == 1);
            for (const char* missing : {" mix-at=-", " data-at=-", " wall=-"}) // 接上了,位置和时长都有数
            {
                CHECK(countStreamLog({"play-start ", run, missing}) == 0);
            }
            CHECK(countStreamLog({"play-start ", run, " act=0007 bound=0007 reach=0007 "}) == 1); // 起播现场也填了
            r.ph.playing = false;
            handoffInputs(r, bus);
            handoffOutput(r, bus, /*outputBypassed=*/false);
            MonoMultiRig::pump(100);
        }
        CHECK(countStreamLog({"play-start "}) == 2);
        CHECK(countStreamLog({" release "}) == 0);
    }
    CHECK(countStreamLog({"stream output ", " release group=3 nrt=0 sr=48000 block=512"}) == 1);
    CHECK(countStreamLog({"stream input ", " release group=3 "}) == 3);
}

// 写方每次换代加几(契约 §2「实时起播」):走带运行中定位加 1;停着之后从停住的位置或它前面起播加 1,从它后面起播加 2。
// Input 停着时重新 prepare,也记得停在哪:之后第一块就是播放块时,照同一条规则判。
// 反向 = 走带中定位也加 2 ⇒「走带中定位」红;不记停住的位置 ⇒「从停住的位置起播」两节红;
// prepare 清掉「上一块停着」⇒「重新 prepare 之后从后面起播」红;从前面起播也加 2 ⇒「从停住的位置前面起播」红。
TEST_CASE("HOST:Input 换代 —— 走带中定位加 1,停着之后从后面起播加 2", "[host][playstart]")
{
    MonoMultiRig r;
    settleForExport(r); // 放过一段、走带停着:Input 在停住的位置上反复重写
    const std::int64_t stoppedAt = r.ph.timeSamples;

    scvb::PlatformSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.openExisting(scvb::segmentAudioName(MonoMultiRig::kGroup, 1), view) == scvb::InitResult::kOk);
    const auto* ring = static_cast<const scvb::AudioRingHeader*>(view.base);
    // 只调第一条 Input、不 pump:这里看的是写方自己怎么换代。
    const auto inputBlock = [&r] {
        fillConstant(r.inBuf, kExportLevels[0]);
        r.ins[0]->processBlock(r.inBuf, r.midi);
    };
    const auto reprepare = [&r] {
        r.ins[0]->releaseResources();
        r.ins[0]->prepareToPlay(kSr, kBlock);
        MonoMultiRig::pump(200); // 等 [M] 重新接好段:宿主停着时可以不调 Input
    };

    std::int64_t from = stoppedAt;
    scvb::u64 step = 1;
    SECTION("从停住的位置起播") {}
    SECTION("从停住的位置后面起播")
    {
        from = stoppedAt + 48000;
        step = 2;
    }
    SECTION("从停住的位置前面起播")
    {
        REQUIRE(stoppedAt >= 4 * kBlock);
        from = stoppedAt - 4 * kBlock;
    }
    SECTION("走带中定位")
    {
        r.ph.playing = true;
        for (int b = 0; b < 4; ++b)
        {
            inputBlock();
            r.ph.timeSamples += kBlock;
        }
        from = r.ph.timeSamples + 480000;
    }
    SECTION("停着时重新 prepare,再从停住的位置起播")
    {
        reprepare();
    }
    SECTION("停着时重新 prepare,再从后面起播")
    {
        reprepare();
        from = stoppedAt + 48000;
        step = 2;
    }
    const scvb::u64 before = ring->epoch.load(std::memory_order_acquire);
    r.ph.timeSamples = from;
    r.ph.playing = true;
    inputBlock();
    REQUIRE(static_cast<std::int64_t>(ring->write_head_samples.load(std::memory_order_acquire)) == from + kBlock);
    CHECK(ring->epoch.load(std::memory_order_acquire) - before == step);
    backend.unmap(view);
}

// 实时重新 prepare 之后 [M] 还没跑,Input 要回直通,不能留在上一轮的静音:Output 这时还没接上,两边都不出声,开头就没了。
// REAPER 从窗口开始实时渲染时主线程会忙上几百毫秒,实测开头 0.25 s 全零。
// 反向 = releaseResources 不写 c18Stage_ ⇒ 这里一直是 0。
TEST_CASE("HOST:实时重新 prepare 后 [M] 还没跑,Input 不留在上一轮的静音", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);
    constexpr float kLevel = 0.5f;
    const auto inputPeak = [&]() {
        float peak = 0.0f;
        for (auto& in : r.ins)
        {
            fillConstant(r.inBuf, kLevel);
            in->processBlock(r.inBuf, r.midi);
            peak = std::max(peak, r.inBuf.getMagnitude(0, kBlock));
        }
        return peak;
    };
    REQUIRE(inputPeak() == 0.0f); // 前提:Input 在静音(已掉线,还在滞回里)

    r.out.releaseResources();
    for (auto& in : r.ins)
    {
        in->releaseResources();
    }
    r.out.prepareToPlay(kSr, kBlock);
    for (auto& in : r.ins)
    {
        in->prepareToPlay(kSr, kBlock);
    }
    r.ph.timeSamples = 0;
    r.ph.playing = true;

    // 不 pump:[M] 一拍都不跑。80 ms 的 ramp 走完之后是原声。
    float last = 0.0f;
    for (int b = 0; b < 12; ++b)
    {
        last = inputPeak();
        r.ph.timeSamples += kBlock;
    }
    CHECK(last == Catch::Approx(kLevel));
}

// 实时的重新 prepare 不动环:清写头只属于离线的这一轮(旧音频不进导出)。实时下读方还在读,prepare 不该让它看到写头回零。
//    反向 = InputProcessor 不分离线实时都 resetRingForOfflinePass ⇒ 实时这一节写头回零,本条红。
TEST_CASE("HOST SL-254:Input 只在离线 prepare 时清写头", "[host][SL254]")
{
    MonoMultiRig r;
    juce::AudioBuffer<float> bus(2, kBlock);
    settleForExport(r);

    scvb::PlatformSegmentBackend backend;
    scvb::SegmentView view;
    REQUIRE(backend.openExisting(scvb::segmentAudioName(MonoMultiRig::kGroup, 1), view) == scvb::InitResult::kOk);
    const auto* ring = static_cast<const scvb::AudioRingHeader*>(view.base);
    const auto headBefore = ring->write_head_samples.load(std::memory_order_acquire);
    REQUIRE(headBefore > 0);

    r.ins[0]->releaseResources();
    auto* body = reinterpret_cast<float*>(static_cast<char*>(view.base) + sizeof(scvb::AudioRingHeader));
    const std::size_t samples = static_cast<std::size_t>(ring->ring_frames) * 2u;
    std::fill_n(body, samples, 1.0f);
    SECTION("实时")
    {
        r.ins[0]->prepareToPlay(kSr, kBlock);
        CHECK(ring->write_head_samples.load(std::memory_order_acquire) == headBefore);
        CHECK(std::all_of(body, body + samples, [](float v) { return v == 1.0f; }));
    }
    SECTION("离线")
    {
        r.ins[0]->setNonRealtime(true);
        r.ins[0]->prepareToPlay(kSr, kBlock);
        CHECK(ring->write_head_samples.load(std::memory_order_acquire) == 0);
        CHECK(std::all_of(body, body + samples, [](float v) { return v == 0.0f; })); // 整个环,不只开头
    }
    backend.unmap(view);
}

// ④ 【复审 r1 红旗】非实时下健康前提不被豁免:Output 释放后 Input 必须回直通,不得恒静音。
//
//    `Registry::releaseOutput()` 把 OutputSlot.state 置回 kSlotFree 时**不清 connected_mask**
//    (清 mask 只在 claimOutput 的两条路径)。于是「Output 被旁通/删除/宿主调 releaseResources()」
//    之后 mask 位**残留**。若非实时逐块路径只读 mask 一位,就会把「无 Output」渲染成**整条导出
//    全零** —— 与本卡要修的用户症状同类,且正是 [J12] 立条要消除的事故面。
//    宪法 J95① 段末已明写:非实时豁免的只是时间窗与 ramp,**不豁免健康前提**。
TEST_CASE("HOST SL-254:非实时下 Output 释放后必须回直通(健康前提不被豁免)", "[host][SL254]")
{
    Rig r;
    r.in.setNonRealtime(true);
    r.out.setNonRealtime(true);
    r.ph.playing = true;

    // 先跑到交接完成:Input 确实已被接管静音(否则后面的断言是空的)。
    const auto before = runOfflineHandover(r, 16, kHandoverPumps * 16);
    REQUIRE(before.firstInputSilent >= 0);
    REQUIRE(before.firstInject >= 0);
    CHECK(r.out.misalignCount(kTestChannel) == 0); // [A-6] 零误报(退场之前)

    // Output 退场:走宿主真实路径 releaseResources() ⇒ session_.release() ⇒ releaseSlot()
    // ⇒ Registry::releaseOutput():state = kSlotFree,而 connected_mask **位残留**。
    r.out.releaseResources();
    // 让 [M] 跑几拍。注意**不是** outputStale_ 在起作用:state 已 kSlotFree,`outputClaimedButStale()`
    // 按设计提前 return false(不重复否决),真正兜住的是 [A] 的**逐块 state 读**。
    // outputStale_ 那条路(自称 kSlotActive 却心跳陈旧)由 ⑤ 覆盖。
    Rig::pumpMessages(80);

    // ★ 此后 Input 必须回到直通:逐块读到的 mask 位还在,但 state 已 kSlotFree、存活位已落。
    float peak = 0.0f;
    for (int i = 0; i < 200; ++i)
    {
        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        r.in.processBlock(r.inBuf, r.midi);
        for (int c = 0; c < r.inBuf.getNumChannels(); ++c)
            for (int s = 0; s < r.inBuf.getNumSamples(); ++s)
                peak = std::max(peak, std::abs(r.inBuf.getReadPointer(c)[s]));
        r.ph.timeSamples += kBlock;
        if ((i % 16) == 15)
            Rig::pumpMessages(1);
    }
    INFO("Output 释放后 Input 峰值=" << peak);
    // 只读 mask 一位的实现在这里红(peak 恒 0 = 整条导出全零)。
    CHECK(peak > 1e-3f);
}

// ⑤ 【复审 r2】崩溃未释放:Output 停心跳但**不**走释放路径(state 仍 kSlotActive、mask 位仍在)。
//
//    这是 `outputStale_` / `InputSession::outputClaimedButStale()` **存在的唯一理由** ——
//    ④ 走的是 releaseResources ⇒ state=kSlotFree,而该函数在 state 非 kSlotActive 时提前
//    return false,所以 ④ 全程 outputStale_==0、把否决位整条删掉也照样绿(与上一轮回归③ 同形态)。
//    没有这一条,那条判据就是零覆盖的死代码。
TEST_CASE("HOST SL-254:非实时下 Output 崩溃未释放(心跳陈旧)也必须回直通", "[host][SL254]")
{
    Rig r;
    r.in.setNonRealtime(true);
    r.out.setNonRealtime(true);
    r.ph.playing = true;

    const auto before = runOfflineHandover(r, 16, kHandoverPumps * 16);
    REQUIRE(before.firstInputSilent >= 0); // 前置:确实交接过
    REQUIRE(before.firstInject >= 0);

    // 模拟「Output 进程挂死」:**不**调 releaseResources(state 仍 kSlotActive、mask 位仍在),
    // 只把 OutputSlot 的心跳**持续拨旧**。Output 的 [M] 仍在跑、每 250ms 会刷回心跳,所以
    // 必须在每次泵消息**之前**重新拨旧 —— 一次性拨旧会被它刷掉,那样测的就不是这条路了。
    scvb::PlatformSegmentBackend backend;
    scvb::Registry probe(backend, kTestGroup);
    REQUIRE(probe.open() == scvb::Registry::ClaimResult::kClaimed);
    scvb::OutputSlot* os = probe.outputSlot();
    REQUIRE(os != nullptr);
    REQUIRE(os->state.load() == scvb::kSlotActive); // 前置:仍自称活着(没走释放路径)
    REQUIRE((probe.connectedMask() & (1u << (kTestChannel - 1))) != 0); // 前置:mask 位仍在

    const auto backdate = [&os] { os->heartbeat_ms.store(1); }; // 1 = 远古,必然 > kStaleDisplayMs

    // settle 循环(照本文件 waitUntilInjected / heartbeatOf 那两处的既有形态):**每轮都重新拨旧**,
    // 每轮泵满 ≥1 拍 [M],等到否决位真的生效为止。
    //
    // ⚠ 不能写成「拨旧一次 + 泵 60ms + 之后只泵 1ms」(复审 r2 抓出的竞态):Output 的 [M] 仍在跑,
    // 4Hz 心跳会把 heartbeat_ms 刷回新鲜。若那 60ms 里恰好轮到它刷、且排在 Input 的 [M] 之前,
    // Input 读到的就是新鲜心跳 ⇒ outputStale_ 停在 0;而后续每 16 块才泵 1ms、累计仅约 12ms,
    // **不足一拍 [M]**,再没有翻盘机会 ⇒ peak 恒 0 ⇒ **假红**(方向是误报,但仍是不稳定用例)。
    // ⚠ 光断言「回了直通」**不够有牙齿**:settle 循环拉长后,Output 的 [M] 有机会把该轨判下线并
    // `clearConnectedMaskBit`,那样 Input 回直通就与否决位无关了 —— 实测过:只断言 wentPassthrough
    // 时,把否决位删掉该用例**照样绿**。所以必须在**观测到直通的那一轮**同时钉住「mask 位仍在 ∧
    // state 仍 active」——「残留 mask 之下仍回直通」才是否决位独有的效果,别的路径都满足不了。
    bool wentPassthrough = false;
    bool maskStillSetAtPassthrough = false;
    bool sawMaskCleared = false;
    for (int waited = 0; waited < 2000 && !wentPassthrough; waited += 40)
    {
        backdate();
        Rig::pumpMessages(40); // ≥ 一拍 [M],保证 Input 有机会评估
        backdate(); // 泵完再拨一次:这一拍里 Output 可能刚把心跳刷回新鲜

        const bool maskSet = (probe.connectedMask() & (1u << (kTestChannel - 1))) != 0;
        const bool stateActive = os->state.load(std::memory_order_acquire) == scvb::kSlotActive;
        if (!maskSet)
        {
            sawMaskCleared = true;
        }

        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        r.in.processBlock(r.inBuf, r.midi);
        r.ph.timeSamples += kBlock;

        if (r.inBuf.getMagnitude(0, r.inBuf.getNumSamples()) > 1e-3f)
        {
            wentPassthrough = true;
            maskStillSetAtPassthrough = maskSet && stateActive;
        }
    }
    INFO("回直通=" << wentPassthrough << " 直通时 mask 仍在=" << maskStillSetAtPassthrough
                   << " 期间曾观测到 mask 被清=" << sawMaskCleared);
    // ★ 删掉 outputStale_ 否决位 ⇒ 两条里必有一条红:mask 仍在时 Input 恒静音(第一条红),
    //   或 Input 因 mask 被清才直通(第二条红)。两条都绿只可能是否决位真的生效了。
    REQUIRE(wentPassthrough);
    REQUIRE(maskStillSetAtPassthrough);
}

// ===========================================================================
// [SL-255] 松手档 300ms 防抖重分段 —— [W] 流水线实装(J95③)。
//
// 用户实测:「松手 300ms 应用,图上看不出效果」。定谳:那条流水线在 native **根本不存在**,
// 只存在于 preview 的 mock —— `handleSetVadParams` / `handleSetSegmentation` 的全部函数体是
// 「夹取 → 赋值 → ++configSeq → 返回 ok」,`startAnalysis` 全仓只有「点分析」一个调用点,
// 全仓也从不发 `reason:"vad"/"segmentation"` 的 §2.8 事件(web 有消费者、没生产者)。
// 而契约 §1.18 白纸黑字写着「由 **C++ 侧 300ms 防抖**自动跑完整流水线」—— UI 正是据此
// **刻意不自建定时器**的。于是那条「300ms 后应用…」的倒计时条,等的是一个永远不来的事件。
//
// 本组断真机数据面:段表**真的变了**、reason 落对、用户段没被动。
// ===========================================================================
namespace
{
// [SL-255] 这三例要的是「**分得出多段**」的素材。`captureBursts` 的静音只有 40 块,会被
// VAD 的 hangover(180ms)+ 前后 padding 桥接成一整段 —— 实测整轨只出 **1** 个段,于是
// 「重分段前后段数不同」这种判据既测不出东西、又会随机翻车。静音拉到 200 块。
void captureSpacedBursts(Rig& r, int bursts = 6)
{
    for (int i = 0; i < bursts; ++i)
    {
        r.runBlocks(60, 0.5f, 4, 4); // 有声
        r.runBlocks(200, 0.0f, 4, 4); // 长静音:确保切得开
    }
}
} // namespace

TEST_CASE("HOST SL-255:改 VAD 参数松手 → 300ms 后真的重分段并以 reason:\"vad\" 发出", "[host][t37][v57][SL255]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 采一段有声有静的素材并分析出段表。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    REQUIRE_FALSE(r.out.analysisRunning());

    // 段真身按既有用例的读法:crvsSnapshot() → 当前版本 → 该轨。
    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto before = segsOf().size();
    INFO("analyzed segments = " << before);
    REQUIRE(before > 0); // 前置:先得有段表可改
    const auto revBefore = r.out.crvsRevision();

    // ★ 走带停下来:PRINT 态是契约 §1.18 的抑制条件之一,不停的话这一条会被合法地抑制掉。
    r.ph.playing = false;
    Rig::pumpMessages(100);

    // 改 VAD 阈值(等价于用户拖完滑杆松手那一下的整包下发)。
    r.out.runtime().vadThresholdDb = 12.0f; // 与默认差得远,保证分段结果真的不同
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);

    // 防抖 300ms(25Hz tick 分辨率 40ms ⇒ 实际 300~340ms),再等流水线跑完。
    Rig::pumpMessages(600);
    waitAnalysis(r);
    REQUIRE_FALSE(r.out.analysisRunning());

    // ★ 核心判据是**机制**,不是「段数变没变」:`takeAnalysisDone()` 回 Vad ⟺ 防抖真的到点
    // ∧ 流水线真的跑完 ∧ reason 一路带到了 editor 那一层。修前这一整条链根本不存在
    // (setter 只写 config 就返回),这里恒为 None。
    //
    // 为什么不断「段数变了」:段数取决于 VAD 阈值与素材的相互作用,同一份素材换个阈值完全
    // 可能仍是同样多段 —— 那是**分段算法**的性质,不是本卡要证的东西。实测第一版就是这么
    // 翻车的(before=1 after=1),而流水线其实跑了。
    const auto doneReason = r.out.takeAnalysisDone();
    CHECK(doneReason == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    // 且 CRVS 真的动过一次(修订号推进 = 段表被重写并重建了曲线)。
    CHECK(r.out.crvsRevision() != revBefore);
}

TEST_CASE("HOST SL-255:重分段不动 locked 段([J34] / §1.18 逐字)", "[host][t37][v57][SL255]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);

    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };

    // 前置显式化:段表为空时 editSegment 会回 BadArg,而那个报错完全看不出根因
    // (实测栽过一次:`1 == 0`,查了半天才发现是「这一轮根本没分出段」)。
    INFO("analyzed segments = " << segsOf().size());
    REQUIRE_FALSE(segsOf().empty());

    // 把第 0 段锁上并记下它的边界与值。
    {
        scvb::state::SegmentEditArgs a;
        a.op = scvb::state::SegmentEditOp::SetLocked;
        a.segIdx = 0;
        a.locked = true;
        // ⚠ `editSegment` 的 track 是**0 基**的(`editSegmentTransactional` 里
        // `versions[version - 1].tracks[track]` —— 版本 1 基、轨 0 基,同一个表达式里两套口径)。
        // 生产调用点也是 `const int track = ch - 1;`。直接传 1 基的 kTestChannel 会去改**隔壁轨**,
        // 那条轨没段 ⇒ 回 BadArg,而报错只显示 `1 == 0`,根本看不出是索引错了(实测栽过一次)。
        REQUIRE(r.out.editSegment(kTestChannel - 1, a) == scvb::state::SegmentEditResult::Ok);
    }
    const auto locked0 = segsOf().at(0);
    REQUIRE(scvb::state::segmentLocked(locked0.flags));

    r.ph.playing = false;
    Rig::pumpMessages(100);
    r.out.runtime().vadThresholdDb = 12.0f;
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(600);
    waitAnalysis(r);

    // ⚠ 先证「这一轮流水线**真的跑了**」,否则本例是**空绿**的:防抖若压根没起,锁段当然
    // 纹丝不动,断言照样通过 —— 那就成了「什么都没发生」也算数(实测:摘掉防抖后本例仍绿)。
    REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);

    // ★ 锁着的那一段逐字段不动 —— 契约 §1.18「仅改写 origin=auto 且未 locked 的段」。
    const auto segs = segsOf();
    const auto it =
        std::find_if(segs.begin(), segs.end(), [](const auto& s) { return scvb::state::segmentLocked(s.flags); });
    REQUIRE(it != segs.end()); // 锁段还在
    CHECK(it->t0 == locked0.t0);
    CHECK(it->t1 == locked0.t1);
    CHECK(it->pan == locked0.pan);
    CHECK(it->volDb == locked0.volDb);
}

TEST_CASE("HOST SL-255:PRINT 态与分析进行中一律抑制(§1.18 [J47])", "[host][t37][v57][SL255]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    const auto segsOf = [&r]() {
        const auto crvs = r.out.crvsSnapshot();
        return crvs.versions[static_cast<std::size_t>(r.out.versionActive() - 1)].tracks[kTestChannel - 1].segments;
    };
    const auto before = segsOf().size();

    // ⚠ 前置:先把首轮分析的完成位**消费掉**,并确认它就是「点分析」那一档 ——
    // 否则下面那句「没跑」的断言会被首轮的残留喂饱([SL-255] 复审【建议】:
    // 原版只断「段数不变」,而本组自己的核心例已经证明**段数相同不代表没跑**
    // (实测 before=1 after=1),把抑制逻辑整个删掉该例照绿)。
    REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
    const auto revBefore = r.out.crvsRevision();

    // PRINT 态 = 输出 ON ∧ 播放中 ∧ **走带落在已分析区间内**。
    //
    // ⚠ 第三个条件此前漏了([SL-255] 复审【建议】暴露出来的):采完素材后走带停在整条
    // 时间线的**末尾**,而末尾那 200 块是静音、不属任何段 ⇒ printRange 判 false ⇒ 模式落
    // ARMED 而不是 PRINT,「抑制」这条路根本没被走到。旧版只断「段数不变」,于是这一整
    // 例都是空绿。把走带挪进第一段的中点,PRINT 才真的成立。
    const auto segsNow = segsOf();
    REQUIRE_FALSE(segsNow.empty());
    r.out.setCaptureEnabled(false); // 下面要跑几块静音只为推进走带,别把它写回特征面
    r.ph.timeSamples = segsNow.front().t0 + (segsNow.front().t1 - segsNow.front().t0) / 2;
    r.out.setOutputEnabled(true);
    r.ph.playing = true;
    r.runBlocks(8, 0.0f); // 让处理器采到新的走带位置(playheadSnapshot 只在音频块里更新)
    Rig::pumpMessages(200);

    r.out.runtime().vadThresholdDb = 12.0f;
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(800); // 远超防抖窗
    waitAnalysis(r);

    // ★ 抑制的判据是**机制**,不是「段数不变」:完成位仍为 None ⇒ 这一轮流水线压根没跑;
    //   CRVS 修订号没推进 ⇒ 段表没被重写过。删掉 armResegment / tickResegmentDebounce
    //   里任意一处抑制判据,这两条立刻红。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None);
    CHECK(r.out.crvsRevision() == revBefore);
    CHECK(segsOf().size() == before);

    // ★ 反向对照(canary):**只**把 PRINT 这个条件撤掉(停走带),同样一次布防必须跑起来。
    // 没有这一段的话,「抑制成立」与「防抖整条链根本没接上」在本例里长得一模一样 ——
    // 那正是本组核心例的立卡形态(有消费者、没生产者),不能自己再犯一次。
    //
    // ⚠ 改 `r.ph.playing` 之后必须再跑几块音频:处理器读的是**自己缓存的那份走带快照**,
    // 而它只在 processBlock 里更新 —— 只 pumpMessages 的话 timerCallback 求出来的还是
    // 「在播放」,模式仍是 PRINT,这一段就会连同前一段一起「成功」,canary 反而失效。
    r.ph.playing = false;
    r.runBlocks(8, 0.0f);
    Rig::pumpMessages(200);
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(600);
    waitAnalysis(r);
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
}

// ---------------------------------------------------------------------------
// [SL-255 复审②] 防抖的对象是**调用流**,不是变化流:重复下发要把到点时刻**往后推**。
//
// 这是把 `armResegment` 从 `if (changed)` 里提出来之后必须钉住的语义 —— mock 的
// `debounceAnalysisPipeline` 对每一次 setVadParams 都无条件 clearTimeout + 重排,
// native 现在同款。若哪天把重排改成「只在第一次布防」,本例的第一段会提前变红。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-255:防抖窗内重复布防 → 到点时刻从**最后一次**算起", "[host][t37][v57][SL255]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);

    r.ph.playing = false; // 离开 PRINT,否则合法抑制
    Rig::pumpMessages(100);

    // t=0 布防;t≈200ms 再布一次(**同值也要重排** —— 这正是复审②要的语义)。
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    Rig::pumpMessages(200);
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);

    // 再等 200ms:距**第一次**布防已 400ms(早过 300ms 窗),距**第二次**才 200ms。
    // 重排生效 ⇒ 此刻必须还没跑。
    Rig::pumpMessages(200);
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None);

    // 再给足时间 ⇒ 从第二次算起也到点了,必须跑完并落 Vad。
    Rig::pumpMessages(600);
    waitAnalysis(r);
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
}

// ---------------------------------------------------------------------------
// [SL-255 复审①] 取消一次重分段,不许污染**下一次**分析的 reason。
//
// 缺陷形态(改前):触发档记在成员 `pendingResegmentReason_` 上,而清位只写在
// `finishAnalysis` 里 —— 取消那条路根本不经过它(handleAsyncUpdate 代号不符就整份丢弃)。
// 于是「拖 VAD 松手 → 取消分析 → 再点分析」,后面那次**点分析**会以 reason:"vad" 发出:
// Tab4 的「结果陈旧」基线认不到(只认 analyze|vad|segmentation 里对应的那个语义面)、
// undo 钮白名单按松手档处理、Tab3 把一次点分析错记成松手档。
//
// 改法:reason 随作业走(PendingAnalysis),代号一丢它跟着丢。
// ★ 反向验证:把 reason 挪回成员、清位只留在 finishAnalysis ⇒ 末尾那条 == Analyze 立刻红。
//
// [B 线 M12b-fix] 「在飞行中取消」的抓法从「两次泵之间看一眼」改成「消息之间看一眼」:
//   · 起跑与收尾都是消息线程上的一条消息:起跑 = 25Hz 定时器那条消息里 tickResegmentDebounce → startAnalysis
//     置 running;收尾 = 工作线程算完 triggerAsyncUpdate,那条消息里 handleAsyncUpdate → finishAnalysis 清 running。
//     原写法每次 pumpMessages(1) 之后看 analysisRunning():只要起跑、整趟分析、收尾都落进同一次泵,running
//     一真一假全在泵里,两次查看都是 false。泵准时的机器上(Windows:U3(b)-ii 那格 pump(10) 一块实测 ~10.4 ms)
//     一次 pump(1) 短于一趟分析,看得到;mac CI 上 runDispatchLoopUntil 被拉长(U3(b)-ii 那格「一块 + pump(10)」
//     实测平均 40–44 ms,run 38198202147 / 38194842347;SL-488 那格「三块 Input + pump(20)」~59 ms),一次泵就
//     装得下整条链,8 轮 × 1200 次全落空过(run 38195854472 红在 REQUIRE(cancelledInFlight))。判据本身没问题,
//     是抓手的粒度随泵变粗了。
//   · 现在往队列里放一个自我重投的探针(callAsync):每次派发看一眼 running,真就当场 cancelAnalysis(),假就把
//     自己重新排到队尾。JUCE 的消息队列是 FIFO(Windows 整批换出按序派发,mac 每次取下标 0),定时器回调与
//     AsyncUpdater 走的都是这一个队列。起跑那条消息开始派发时,队列里恰好有一份探针,它是在起跑之前投的,
//     所以排在收尾那条消息之前 ⇒ 起跑与收尾之间必有一次探针派发,它看到的一定是 running。抓手不再看泵的粒度。
//     ⚠ 这两条(队列 FIFO、Timer 回调走 CallTimersMessage 进同一个队列)是 .juce-version 当前版本(8.0.8)在 Windows /
//     mac 上的**实现细节**,不是公开 API 的保证。升 JUCE、加别的平台后端时要复核;这一格要是又退化成偶发红,先查这里。
//     探针在泵里自旋(每轮几万次派发),只占消息线程;别把它挪进要求消息线程空闲的用例。
//   · 重试轮数、取消之后的两条判据都不变;墙钟 3 s 内没抓到(= 这一轮根本没起跑)就进下一轮,8 轮都没有就红在
//     REQUIRE(cancelledInFlight)。
// ---------------------------------------------------------------------------
namespace
{
struct InFlightCancelProbe
{
    bool stop = false; // 测试体置位:队列里残留的那一份不再碰 Output(Output 可能已析构)
    bool caught = false; // 在 analysisRunning() 为真的那次派发里调过 cancelAnalysis()
    int dispatches = 0; // 派发次数(只记录,不判)
};

// 只在消息线程上投、也只在消息线程上跑,三个字段不需要原子。
bool postInFlightCancelProbe(const std::shared_ptr<InFlightCancelProbe>& probe, ScvbOutputAudioProcessor& out)
{
    return juce::MessageManager::callAsync([probe, &out] {
        if (probe->stop)
        {
            return;
        }
        ++probe->dispatches;
        if (out.analysisRunning())
        {
            out.cancelAnalysis();
            probe->caught = true;
            return;
        }
        (void)postInFlightCancelProbe(probe, out);
    });
}
} // namespace

TEST_CASE("HOST SL-255:取消松手档重分段后,下一次「点分析」的 reason 仍是 analyze", "[host][t37][v57][SL255]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);

    r.ph.playing = false; // 离开 PRINT
    Rig::pumpMessages(100);

    // 布防松手档,然后**在它正跑着的时候**取消。抓「正在跑」用消息之间的探针(见头注 [B 线 M12b-fix]):
    // finishAnalysis 只从消息循环里跑,探针看到 running 就意味着收尾那条消息还没派发。
    bool cancelledInFlight = false;
    int attempts = 0;
    scvb::u64 waitedMs = 0;
    int dispatches = 0;
    for (int attempt = 0; attempt < 8 && !cancelledInFlight; ++attempt)
    {
        ++attempts;
        auto probe = std::make_shared<InFlightCancelProbe>();
        r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
        REQUIRE(postInFlightCancelProbe(probe, r.out));
        const scvb::u64 startMs = scvb::steadyNowMs();
        while (!probe->caught && scvb::steadyNowMs() - startMs < 3000)
        {
            Rig::pumpMessages(10);
        }
        probe->stop = true;
        waitedMs = scvb::steadyNowMs() - startMs;
        dispatches = probe->dispatches;
        cancelledInFlight = probe->caught;
        if (!cancelledInFlight)
        {
            waitAnalysis(r); // 这一轮没抓到:清干净再试
            (void)r.out.takeAnalysisDone();
        }
    }
    INFO("attempts " << attempts << ", last attempt waited " << waitedMs << " ms wall, probe dispatched " << dispatches
                     << " times");
    REQUIRE(cancelledInFlight); // 前置:确实在飞行中取消了(否则本例什么都没测)

    Rig::pumpMessages(300);
    waitAnalysis(r);
    // 取消 = 结果整份丢弃 ⇒ 完成位不置(§1.6 取消语义,顺带守住)。
    REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None);

    // 现在走「点分析」那条路。
    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    waitAnalysis(r);
    // ★ 必须是 Analyze。改前这里拿到的是 Vad(上一轮被取消的 reason 留在成员里没人清)。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
}

// ---------------------------------------------------------------------------
// [SL-263] 端到端:`analysis.loudness_mode` 必须真的走到平衡产出。
//
// 补的是 SL-252 复审点名、当时**没能钉住**的那一档:删掉 `OutputProcessor.cpp` 里
// `cfg.balance.loudnessMode = parseLoudnessMode(...)` 那一行(= 完全回到断链状态),
// core 侧的流水线用例照样全绿 —— 它们自己装配 `PipelineConfig`,整条路径不经
// `startAnalysis`。判例:`OutputEditor.cpp` 的 HOST R4 注释「否则测试照绿而 bug 回归」。
//
// **必须多轨**:平衡层的 z 只在轨与轨之间才有意义(`zHat = z / zSum`),单轨时 zSum
// 就是它自己 ⇒ zHat ≡ 1,换任何档产出都一样,那样的用例永远绿。
//
// 用**既有的** `MonoMultiRig`(3 轨),不另造机台 —— #171 复审【重要】:本文件早就有它、
// ~25 条用例在用,真正缺的只有「`setAnalysisConfig` 那一跳没人调」与「全轨全段展平快照」
// 两样,已就地补成 `pansOf()` / `volsOf()`。
//
// ---------------------------------------------------------------------------
// [SL-273] **本用例此前测的是浮点噪声,改的就是这一处。**
//
// 旧版的机理注释写着:「三轨幅度不同,而均值 ∝ amp²、峰值 ∝ amp —— 两种基准给出的
// 相对能量排序不同,指派结果因此分叉」。**两句都错**:
//   · `peak_dbfs` 档返回的是 `max(peak)²`(`BalanceBasis.h` 该分支逐字),与均值一样
//     ∝ amp²。三轨互为标量倍时,三档 z 全都正比于同一个 c_i²,换档 = **共模缩放**,
//     而平衡解对共模缩放严格不变 ⇒ 换档本应**逐位不变**。幅度差多大都不产生分歧。
//   · 变的也不是「指派结果」:指派代价 `baseCost()` 一个字都不读 z(见
//     tests/core/test_analysis_pipeline.cpp 里 [SL252/SL-273] 那条的头注)。
// 旧版实测到的 maxDiff ≈ 0.0011 是每轨 K 加权 IIR 在 float 下各自舍入的残差,
// 于是阈值只好一路调到 1e-6 —— 那是拿浮点噪声当判据,断链时它同样可能非零。
//
// 改法:开 `variedCrest`,让三轨**峰值因数**差一个数量级(正弦 / 窄脉冲串 / 方波,
// 见 `MonoMultiRig::fillVaried` 头注)。峰值因数一离散,`max(peak)²` 与 `mean(kw)`
// 的比就真的按轨不同,换档才有**设计出来的**信号。断言随之分成两路:
//   · **volDb 必须真变**,且幅度要够大(阈值按 UI 显示步长 0.1 dB 定,不是按噪声定);
//   · **pan 逐位不动** —— 指派代价不读 z 的直接推论,也是「vol 真变」不是随机抖动的
//     旁证:真要是数值噪声在动,pan 不会一位不差地对上。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL263:换 loudness_mode → 重分析产出真变(钉住 startAnalysis 那一跳)", "[host][analyze][loudness][SL263]")
{
    MonoMultiRig r;
    // [SL-273] 三轨波形各异(峰值因数拉开一个数量级)。**必须在采集之前置位** ——
    // `capture()` 内部就在跑 `runBlocks`,晚一步这份素材就进不了特征环。
    r.variedCrest = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 1.0);

    // 分析窗取**真实覆盖区间**,不能拿 `coveredS`(它是覆盖**时长**)当结束时刻 ——
    // 采集是在播放头已经走出去一段之后才打开的,`[0, coveredS)` 与真实覆盖区只是部分相交,
    // 相交多少取决于机器负载(#171 复审【重要】)。
    // [SL-292] 这七行原本写在这儿,现已抽成 `MonoMultiRig::coverageWindow()` ——
    // 抽出来的当轮就把这里回填掉,否则同一口径两个落点,改 helper 时这边不会跟着走。
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    const double startS = win.startS;
    const double endS = win.endS;

    // [SL-284] 连 fallback level 一起带回来:下面要**先断前提再断推论**。
    struct Run
    {
        std::vector<double> pans;
        std::vector<double> vols;
        int level = 0;
    };
    const auto analyze = [&r, startS, endS](const char* mode) {
        r.out.setAnalysisConfig(mode, "", /*hasLoudness=*/true, /*hasCenter=*/false);
        REQUIRE(r.runAnalysisIn(startS, endS, /*clearManual=*/true));
        return Run{r.pansOf(), r.volsOf(), r.fallbackLevel()};
    };

    // 用具名 vector 而不是结构化绑定:Catch2 的 INFO/CAPTURE 宏会把表达式塞进
    // 内部对象里,而 C++17 的结构化绑定名在有些捕获形态下不可用 —— 换个写法就没这事。
    const Run runK = analyze("kw_integrated");
    const std::vector<double> panK = runK.pans;
    const std::vector<double> volK = runK.vols;
    REQUIRE_FALSE(panK.empty()); // 没段就什么都测不出来 —— 素材不够时这里先红

    const Run runP = analyze("peak_dbfs");
    const std::vector<double> panP = runP.pans;
    const std::vector<double> volP = runP.vols;
    REQUIRE(panP.size() == panK.size());
    REQUIRE(volP.size() == volK.size());

    // ---- 前提:两次分析的**每个区间**首趟 solveBalance 都收敛(level 1)----------
    //
    // [SL-284] 这条必须在下面 pan 那条**之前**断,而且是 `== 1` 不是 `<= 1`:
    //   · 掉到 level 2 ⇒ `balHint->zHat` 进了指派代价 ⇒ pan **本来就允许跟着 z 动**,
    //     那时下面「pan 逐位不动」失效是**预期**,不是回归 —— 红在这一条才说得清原因;
    //   · 读到 0 ⇒ 这次压根没跑过平衡(没有区间参与),下面两条断言全是空过,
    //     必须显式红,不能把「没跑」当成「收敛」。
    // 换句话说:下面 pan 那条断的是**推论**,这条断的是它赖以成立的**前提**。
    // 前提断了才轮得到推论;前提破了直接在这里说清「首趟未收敛」,不必让人从 pan 差值倒推。
    INFO("kw 档最坏回退级 = " << runK.level << ",peak 档 = " << runP.level
                              << "(1 = 每个区间首趟都收敛;>=2 = 首趟未收敛,z 已进指派代价;"
                                 "0 = 本次没有区间跑过平衡)");
    REQUIRE(runK.level == 1);
    REQUIRE(runP.level == 1);

    // ---- volDb:必须真变,阈值按**用户看得见**定 -----------------------------
    // 旧版这里是 `> 1e-6`。那个数是被机台逼出来的:三轨互为标量倍时换档本该逐位不变,
    // 实测到的 1e-3 只是 float 舍入残差,阈值只能贴着噪声定。素材换成峰值因数各异之后,
    // 信号是**设计出来的**,于是阈值也回到有物理意义的那把尺:0.1 dB = UI 显示步长
    // (`fmtSigned(x, 1)`),比它小的差用户根本读不出来,不配当「换档真的传到了」的证据。
    // **将来这里变红,先查机台素材的峰值因数还在不在,不是把阈值调小。**
    double maxVolDiff = 0.0;
    for (std::size_t i = 0; i < volP.size(); ++i)
    {
        maxVolDiff = std::max(maxVolDiff, std::abs(volP[i] - volK[i]));
    }
    INFO("换档前后 volDb 最大差 = " << maxVolDiff);
    CHECK(maxVolDiff > 0.1); // 删掉 startAnalysis 那行赋值 / 把 balanceBasisZ 换回 meanKw ⇒ 必红

    // ---- pan:逐位不动 --------------------------------------------------------
    // 指派代价不读 z 的直接推论。它同时是上面那条的**对照**:若 volDb 的差来自数值噪声
    // 而非换档,pan 不可能一位不差地对上。
    //
    // 「pan 不动」成立的前提是**首趟 `solveBalance` 收敛**(level 1)—— 只有落到
    // `solveBalanceWithFallback` 的 level 2,`balHint->zHat` 才进 `entryCost`,pan 才会
    // 跟着 z 动。core 侧 `[SL252/SL-273]` 那条正因为这个理由**拒绝**把 rms 档的 pan 写成
    // 断言(「取决于收不收敛、素材一动就可能翻面」);host 侧 peak 档吃的是同一个条件。
    //
    // ⚠ [SL-284] **那个前提现在由上面 `runK.level == 1` / `runP.level == 1` 直接断着**,
    // 不再靠这里的注释提醒人去查。所以本条红 = 前提成立(首趟收敛)**却**出现了 pan 变动,
    // 那就是真回归:有人把 z 引进了 `baseCost()`。
    // **不要放宽成近似比较** —— 放宽等于把这条断言钉的那件事(指派代价不读 z)整个放掉。
    // (改素材/换编译器把解推进 level 2 时,红的是上面那条前提,不是这一条。)
    for (std::size_t i = 0; i < panP.size(); ++i)
    {
        INFO("段 " << i << ":pan " << panK[i] << " -> " << panP[i]
                   << "(前提已断:两档均 level 1 ⇒ 此处变动是 baseCost 读了 z 的真回归)");
        CHECK(panP[i] == panK[i]);
    }
}

// ---------------------------------------------------------------------------
// [SL-284] fallback level 这条前提断言**必须有牙**:它得报得出 ≠1。
//
// 为什么单开一条:上面 `HOST SL263` 现在先断 `level == 1` 再断「pan 逐位不动」。
// 但**如果 `lastMaxFallbackLevel()` 因为哪天接线断了而恒返回 1(或恒返回 0 被写成 <=1),
// 那条前提就永远成立、永远绿** —— 一条恒真的判据比没有判据更坏,因为它看起来在守。
// 所以这里把回退链**真的推到 level ≥ 2**,证明这条通路报得出「首趟没收敛」。
// 这就是那条前提断言的删之即红通路:把 `finishAnalysis` 里那行记账删掉、或把管线里
// `result.maxFallbackLevel` 的赋值删掉 ⇒ 本条立刻红(读到 0 或 1)。
//
// 怎么把它推下去(配方照搬 core 侧 `tests/core/test_balance.cpp` 的「回退链 level 2」):
// **一条高能量轨被冻结在硬左**,剩下的轨没有足够杠杆把 D 拉回容差内 ⇒ 首趟 solveBalance
// 不收敛 ⇒ 进 level 2 的平衡感知重指派。本机台 ch3 幅度最大(`0.4+0.3*i`,i=2 ⇒ 1.0),
// 所以冻结 ch3 造成的不平衡最大。
//
// ⚠ 分析必须走 `clearManual=false`:`true` 会**清掉冻结位**(见 `HOST P0-3`),
// 那样冻结轨在分析时又变回自由轨,不平衡消失、level 掉回 1,本条就成了空过。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL284:高能量轨冻结硬左 → 首趟不收敛,回退级报得出 >=2", "[host][analyze][balance][SL284]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    // [SL-292] 分析窗取**真实覆盖区间**,不能拿 `capture()` 的返回值当结束时刻 ——
    // 它是覆盖**时长**,而本 rig 的采集在播放头走出去之后才打开,覆盖区不从 0 起。
    // `[0, coveredS)` 与真实覆盖区只是部分相交,相交多少取决于机器负载:慢机 corner 下
    // 窗口可能几乎不含素材 ⇒ 下面那条基线 `REQUIRE(level == 1)` 会红在 0(压根没跑分析),
    // **红错原因**。与 `HOST SL263` 那段逐字同款(#171 复审【重要】)。
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    // [SL-292] **把「时长 ≠ 时刻」这件事本身钉成断言**,而不是只写在注释里。
    // 造不出慢机 corner(本机台素材充足,拿错窗口照样能跑出 level 1),所以退一层,
    // 钉住让旧写法出错的那个**前提**:采集在播放头走出去之后才开 ⇒ 覆盖区不从 0 起
    // ⇒ `startS > 0` ⇒ `endS`(时刻)必然大于 `coveredS`(时长)。
    // 这两条一旦不成立,说明 rig 的采集时序变了,那时 `[0, coveredS)` 与真实覆盖区的
    // 关系也跟着变,本条注释与上面的取窗都要重新想一遍 —— 所以它们是判据不是装饰。
    // `startS > 0` 的余量只有**一个 hop 出头**,它依赖这个前提:
    //   `waitUntilInjected()` 每轮至少跑一次 `runBlocks(2, …)` ⇒ 开采集前播放头已走
    //   `2 × kBlock / kSr = 2 × 512 / 48000 ≈ 21.3 ms`,而 `featHopSeconds() = 10 ms`
    //   ⇒ 首个覆盖 hop 索引 ≥ 2 ⇒ `startS ≥ 0.02`。
    // **`kBlock` 若降到 128,2 块只有 5.3 ms < 10 ms,首个覆盖 hop 落在索引 0,这条直接红**
    // —— 而红出来看着像「rig 采集时序变了」,其实只是块长变了。红在这里先看这个前提。
    INFO("覆盖区 = [" << win.startS << ", " << win.endS << ") 秒;coveredS(时长)= " << coveredS);
    REQUIRE(win.startS > 0.0);
    REQUIRE(win.endS > coveredS);

    // ① 基线:不动任何东西,本机台素材首趟就收敛。
    //    这一半同样重要 —— 它证明下面的 >=2 是**冻结造成的**,不是这台机台本来就不收敛。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
    INFO("基线(无冻结)回退级 = " << r.fallbackLevel());
    REQUIRE(r.fallbackLevel() == 1);

    // ② 把**两条较响的轨**(ch2/ch3)一起手动钉到硬左并冻结 pan 维。
    //
    // 为什么是两条不是一条:本机台幅度是 `amp*(0.4+0.3*i)`,能量比 ≈ 0.16 : 0.49 : 1.0。
    // **只冻 ch3 实测仍收敛(level 1)** —— 它占约 6 成能量,剩下两条自由轨往右摆再加上
    // ±4 dB 的 u 杠杆,足够把 D 拉回 0.3 LU 的容差内。冻住 ch2+ch3 ⇒ 约 9 成能量钉死在
    // 硬左,只剩最弱的 ch1(约 1 成)可动,杠杆不够 ⇒ 首趟必不收敛。
    // 这个数字是**实测出来的**,不是估的:一条不够就是一条不够。
    constexpr float kHardLeft = -100.0f;
    auto& apvts = r.out.getAPVTS();
    for (const int ch : {2, 3})
    {
        int replaced = 0;
        int replacedLocked = 0;
        REQUIRE(r.out.setTrackManual(ch, /*isPan=*/true, kHardLeft, replaced, replacedLocked));
        const juce::String frzId = scvb::params::freezeId(r.out.versionActive(), ch);
        auto* frz = apvts.getParameter(frzId);
        REQUIRE(frz != nullptr);
        frz->beginChangeGesture();
        frz->setValueNotifyingHost(frz->convertTo0to1(1.0f)); // bit0 = pan 维冻结
        frz->endChangeGesture();
        MonoMultiRig::pump(100);
        REQUIRE(juce::roundToInt(apvts.getRawParameterValue(frzId)->load()) == 1);
    }

    // ③ 保留手动/冻结重分析 ⇒ 首趟解被那两条硬左的响轨拽偏,收不进容差。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));

    // ⚠ **先证明冻结真的进了管线**:若冻结没生效,那两条轨会被当自由轨重新指派,
    // 不平衡根本不存在 —— 那样下面的 level 断言即使红也是**红错了原因**。
    // 冻结维度的 pan 必须原样是手动值(见 `HOST P0-3`:冻结维读参数面)。
    for (const int ch : {2, 3})
    {
        INFO("ch" << ch << " 分析后的 pan = " << r.firstPan(ch) << "(应仍是冻结的手动值)");
        REQUIRE(r.firstPan(ch) == Catch::Approx(static_cast<double>(kHardLeft)));
    }
    const int level = r.fallbackLevel();
    INFO("冻结 ch2/ch3 到 " << kHardLeft << " 后的最坏回退级 = " << level
                            << "(1 = 首趟收敛;>=2 = 首趟未收敛,已进平衡感知重指派)");
    // 断 `>= 2` 而不是 `== 2`:落 2/3/4 取决于剩余杠杆够不够,那是回退链自己的分级,
    // 本条要钉的只是「这条通路报得出『首趟没收敛』」。钉死某一级会让它随素材翻面。
    CHECK(level >= 2);
}

// ---------------------------------------------------------------------------
// [SL-263] `segmentLoudnessLufs` 的三个早退分支(SL-257 那一支此前零用例)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL263:segmentLoudnessLufs 早退分支回 −120 且不越界", "[host][analyze][loudness][SL263]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    const double kSilent = -120.0; // lufsFromMeanKw(0.0) 的静音替身

    // ① 空窗 / 倒序窗(t1 <= t0)
    CHECK(r.out.segmentLoudnessLufs(kTestChannel, 0, 0) == kSilent);
    CHECK(r.out.segmentLoudnessLufs(kTestChannel, 48000, 0) == kSilent);

    // ② 越界 channel(合法域 1..15)—— 不得越界读 frameStore
    CHECK(r.out.segmentLoudnessLufs(0, 0, 48000) == kSilent);
    CHECK(r.out.segmentLoudnessLufs(16, 0, 48000) == kSilent);
    CHECK(r.out.segmentLoudnessLufs(-1, 0, 48000) == kSilent);

    // ③ 整段未覆盖(远端窗口,没有任何采集数据)⇒ 均值 0 ⇒ 静音替身
    CHECK(r.out.segmentLoudnessLufs(kTestChannel, 48000LL * 3600, 48000LL * 3601) == kSilent);

    // 采一段真素材后,覆盖窗口应当给出**有限且高于静音替身**的值(证明它不是恒回 −120)。
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(300);
    r.runBlocks(200, 0.5f, 4, 6);
    Rig::pumpMessages(400);
    // ⚠ 窗口必须取**真实覆盖区间**,不能用 `[0, coveredS]`:`coveredS` 是覆盖**时长**,
    // 而播放头在开采集之前就已经走了一段,`[0, 时长]` 未必与实际被覆盖的 hop 区间相交
    // (第一版就是这么写的,拿到 −120 差点误判成实现回归)。
    const auto cov = r.out.coverageOf(kTestChannel, 0.0, 600.0);
    REQUIRE(cov.coveredS > 0.0);
    REQUIRE_FALSE(cov.ranges.empty());
    // 换算走 `analysis/HopMath.h` 的**唯一口径**(#171 复审【重要】):这里原本是
    // `static_cast<int64_t>(featHopSeconds() * kSr)` —— **截断**,而实现侧走 `llround`。
    // 48k/10ms 下两者都是 480 所以当时是绿的,但那等于把 SL-262 刚还掉的债又欠回来
    // (HopMath.h 头注逐字写着它是「采样点 → hop 的唯一换算口径」);哪天乘积落成
    // 479.9999,用例会去问错的 hop 区间、红在一个指不到真因的地方。
    const std::int64_t hopSamples = scvb::analysis::hopSamplesFor(ScvbOutputAudioProcessor::featHopSeconds(), kSr);
    REQUIRE(hopSamples > 0);
    const auto& cr = cov.ranges.front();
    const double real = r.out.segmentLoudnessLufs(kTestChannel, static_cast<std::int64_t>(cr.begin) * hopSamples,
                                                  static_cast<std::int64_t>(cr.end) * hopSamples);
    CHECK(std::isfinite(real));
    CHECK(real > kSilent); // 恒回静音替身(例如整型换算写错成恒 0 窗)时必红
}

// ===========================================================================
// [SL-363] Monitor 的 viz 段每轨当前值 ↔ Output 分布图的读回值:**接线**格
// ===========================================================================
// 口径本身的判据在 `tests/core/test_viz_plane.cpp` 的 `[SL-363]` 两个用例里(纯函数 +
// 发布器)。本用例守的是那三条输入**真的被 OutputProcessor 填进去了** —— 段表、
// `outputEnabled`、`freezeParam` 任缺一条,纯函数用例照样全绿而真机上两页仍对不上
// (「测接线不只测零件」)。
//
// 手法:拿 processor 自己的 state 出来,只把 CRVS 那一块换成手工造的两段带空隙的段表,
// 再灌回去 —— 于是段的位置由用例说了算(走分析拿不到可控的空隙),而链路是真的:
// state → rebuildAllCurves → publishVizFrame → viz 段 → Monitor 侧读到的就是这份。
//
// ★ 删除式(本机实测;数是**实得** FAIL 条数):
//   · `in.freezeParam[...]` 恒填 0(接线拆掉)     ⇒ 1 条 —— 只有 (b) 的 pan 那格
//   · `in.outputEnabled` 恒填 true(接线拆掉)     ⇒ 2 条 —— 只有 (c) 两格
//   · 发布器改回 `curve->panAt/volAt`(整卡撤掉)  ⇒ 7 条 —— (a)(b)(c) 全族
// ---------------------------------------------------------------------------
namespace
{
std::int64_t sl363Samples(double sec)
{
    return static_cast<std::int64_t>(sec * kSr);
}

scvb::state::Segment sl363Seg(double t0Sec, double t1Sec, float pan, float volDb)
{
    scvb::state::Segment s;
    s.t0 = sl363Samples(t0Sec);
    s.t1 = sl363Samples(t1Sec);
    s.pan = pan;
    s.volDb = volDb;
    s.flags = scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::Auto, false);
    return s;
}

// 只读 attach 本组 viz 段并读一帧;段不在 / 撕裂读满次数 ⇒ false。
bool sl363ReadViz(scvb::u32 group, scvb::VizSnapshot& out)
{
    scvb::PlatformSegmentBackend backend;
    scvb::VizPlane probe(backend, group);
    if (probe.attachReadOnly() != scvb::InitResult::kOk)
    {
        return false;
    }
    return probe.read(out);
}

// 把该轨的段表换成 segs(其余 state 原样回灌)。
void sl363LoadSegments(ScvbOutputAudioProcessor& out, int ch, const std::vector<scvb::state::Segment>& segs)
{
    juce::MemoryBlock blob;
    out.getStateInformation(blob);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::decodeContainer(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks) ==
            scvb::state::DecodeStatus::Ok);

    // **在现有 CRVS 上改**,不是造一份新的:版本名 / 另一版的曲线 / pan 曲线点都要留着,
    // 否则灌回去的是一份「只有这一轨有东西」的工程,红起来会指向与本卡无关的地方。
    scvb::state::CrvsData crvs;
    if (const auto* prev = chunks.find(scvb::state::kFourccCrvs); prev != nullptr && !prev->payload.empty())
    {
        REQUIRE(scvb::state::decodeCrvs(prev->payload.data(), prev->payload.size(), crvs));
    }
    const auto v = static_cast<std::size_t>(out.versionActive() - 1);
    crvs.versions[v].tracks[static_cast<std::size_t>(ch - 1)].segments = segs;
    std::vector<std::uint8_t> payload;
    REQUIRE(scvb::state::encodeCrvs(crvs, payload));
    chunks.set(scvb::state::kFourccCrvs, payload);

    std::vector<std::uint8_t> blob2;
    REQUIRE(scvb::state::encodeContainer(chunks, blob2));
    out.setStateInformation(blob2.data(), static_cast<int>(blob2.size()));
    juce::MessageManager::getInstance()->runDispatchLoopUntil(300);
}

// 一次性写一个参数(gesture 三段式,同 setFreezeBits)。
void sl363SetParam(ScvbOutputAudioProcessor& out, const juce::String& id, float engineering)
{
    auto* p = out.getAPVTS().getParameter(id);
    REQUIRE(p != nullptr);
    p->beginChangeGesture();
    p->setValueNotifyingHost(p->convertTo0to1(engineering));
    p->endChangeGesture();
    juce::MessageManager::getInstance()->runDispatchLoopUntil(120);
}
} // namespace

TEST_CASE("HOST SL-363:viz 段的每轨当前值走 Output 的读回链(段值/冻结维/输出档)", "[host][t37][v56][SL363]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected()); // 参数回落只对**已连接轨**生效([SL-361] 那道闸)
    r.out.setOutputEnabled(true);

    // 段表:[0,10) pan=-60/vol=-3,**空隙 [10,20)**,[20,30) pan=+60/vol=+6。
    const std::vector<scvb::state::Segment> segs = {sl363Seg(0.0, 10.0, -60.0f, -3.0f),
                                                    sl363Seg(20.0, 30.0, 60.0f, 6.0f)};
    sl363LoadSegments(r.out, kTestChannel, segs);
    REQUIRE(segmentsOfTrack(r.out, kTestChannel).size() == 2); // 前置:段表真的换了

    // 播放头钉在空隙里的 16s(playing=false ⇒ runBlocks 不再推进它,但 processBlock
    // 仍在发布 playhead 快照 —— 那才是发布器读的那一份)。
    r.ph.playing = false;
    r.ph.timeSamples = sl363Samples(16.0);
    r.runBlocks(24, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    REQUIRE(r.out.playheadSnapshot().timeSamples == sl363Samples(16.0));
    REQUIRE(r.waitUntilInjected());

    const std::size_t idx = static_cast<std::size_t>(kTestChannel - 1);
    auto viz = std::make_unique<scvb::VizSnapshot>();

    // ---- (a) 空隙:两侧都保持**前一段** ----------------------------------
    REQUIRE(sl363ReadViz(static_cast<scvb::u32>(kTestGroup), *viz));
    {
        // Output 那一页此刻会显示什么:同一条读回链,吃的是 processor 自己的段表。
        // ⚠ 段表必须**具名持有**:`readbackSegsOf` 回的是指进这个 vector 的裸指针,而
        // `segmentsOfTrack` 是**按值返回**的 —— 直接把它的临时量传进去,`rb.pan`/`rb.vol`
        // 在本条完整表达式结束时就悬垂,下面三次解引用全是释放后读取(#245 第 1 轮复审
        // 【重要】1;现在同一个误用已被 DistReadback.h 的 `= delete` 右值重载挡在编译期)。
        const std::vector<scvb::state::Segment> live = segmentsOfTrack(r.out, kTestChannel);
        const auto rb = scvb::output::readbackSegsOf(live, /*freezeBits=*/0,
                                                     /*outputOn=*/true, sl363Samples(16.0));
        REQUIRE(rb.pan != nullptr);
        REQUIRE(rb.vol != nullptr);
        CHECK(rb.pan->pan == -60.0f);
        CHECK(viz->panNow[idx] == scvb::vizPackPan(static_cast<double>(rb.pan->pan))); // 两侧相等
        CHECK(viz->volDb[idx] ==
              scvb::vizPackFixed(static_cast<double>(rb.vol->volDb), scvb::kVizVolDbMin, scvb::kVizVolDbMax));
    }
    // 反向:曲线求值在 16s 给的是**后一段**(+60)。改回曲线求值时这一格红。
    CHECK(viz->panNow[idx] != scvb::vizPackPan(60.0));

    // ---- (b) 冻结 pan ⇒ 该维读参数面,vol 仍读段 -------------------------
    setFreezeBits(r.out, kTestChannel, 1);
    sl363SetParam(r.out, scvb::params::panId(r.out.versionActive(), kTestChannel), 25.0f);
    r.runBlocks(12, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    REQUIRE(sl363ReadViz(static_cast<scvb::u32>(kTestGroup), *viz));
    CHECK(viz->panNow[idx] == scvb::vizPackPan(25.0)); // ← freezeParam 没接线时红(仍是 -60)
    CHECK(viz->volDb[idx] == scvb::vizPackFixed(-3.0, scvb::kVizVolDbMin, scvb::kVizVolDbMax));

    // ---- (c) 输出 OFF(跟随宿主)⇒ 两维都读参数面 ------------------------
    setFreezeBits(r.out, kTestChannel, 0);
    r.out.setOutputEnabled(false);
    sl363SetParam(r.out, scvb::params::panId(r.out.versionActive(), kTestChannel), -40.0f);
    sl363SetParam(r.out, scvb::params::volId(r.out.versionActive(), kTestChannel), 4.0f);
    r.runBlocks(12, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    REQUIRE(sl363ReadViz(static_cast<scvb::u32>(kTestGroup), *viz));
    CHECK(viz->panNow[idx] == scvb::vizPackPan(-40.0)); // ← outputEnabled 没接线时红(仍是 -60)
    CHECK(viz->volDb[idx] == scvb::vizPackFixed(4.0, scvb::kVizVolDbMin, scvb::kVizVolDbMax));
}

// ---------------------------------------------------------------------------
// [SL-548] / J162 接线格:「哪一维是手动」改成段上的显式手动位(flags bit3 = pan / bit4 = vol)之后,
// 走一遍真 `setTrackManual` → CRVS → `publishVizFrame` → viz 段(Monitor 的 panNow / volDb)整条链。
//
// 夹具是两段 auto、**pan 全等**(都是 0)—— 单声源分析的典型形状(HOST SL-188 的分析夹具各段 pan
// 就相同,#302 删除式 ND5 实测)。改前按值推断:拖了 vol 之后 pan 也被判成手动常值,输出 OFF 时
// panNow 停在段值 0、不跟宿主参数面(#302「已知近似」)。
//
// 钉的是「位在生产路径上真的被置 / 被保留 / 被清 / 被存回」,每一步都拿 viz 段读数判:
//   ① 拖 vol ⇒ 每段只带 vol 位;② 输出 OFF ⇒ panNow 跟参数面、volDb 仍是手动常值(参数面另给一个数);
//   ③ set_locked ⇒ 位保留、vol 仍是手动常值;④ 存盘重开 ⇒ 位原样;⑤ set_values(**同值**)⇒ 位清、
//   vol 回落参数面(同值是为了让「按值推断」在这一步分不出来,只有清位能让它变);⑥ 撤销 ⇒ 位回来;
//   ⑦ 旧工程(单段 user_edited、无位)⇒ 两维仍按手动常值读(兼容判据)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-548:手动维显式标记走完接管 → CRVS → viz 读回整条链", "[host][t37][manual][SL548]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setOutputEnabled(true);

    const std::vector<scvb::state::Segment> segs = {sl363Seg(0.0, 10.0, 0.0f, -3.0f), sl363Seg(20.0, 30.0, 0.0f, 6.0f)};
    sl363LoadSegments(r.out, kTestChannel, segs);
    REQUIRE(segmentsOfTrack(r.out, kTestChannel).size() == 2);

    r.ph.playing = false;
    r.ph.timeSamples = sl363Samples(25.0);
    r.runBlocks(24, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
    REQUIRE(r.waitUntilInjected());

    const int v = r.out.versionActive();
    const std::size_t idx = static_cast<std::size_t>(kTestChannel - 1);
    auto viz = std::make_unique<scvb::VizSnapshot>();
    const auto readViz = [&] {
        r.runBlocks(12, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/12);
        REQUIRE(sl363ReadViz(static_cast<scvb::u32>(kTestGroup), *viz));
    };
    const auto packVol = [](double db) { return scvb::vizPackFixed(db, scvb::kVizVolDbMin, scvb::kVizVolDbMax); };
    const auto bitsOf = [&r] {
        std::vector<std::uint32_t> out;
        for (const auto& s : segmentsOfTrack(r.out, kTestChannel))
        {
            out.push_back(s.flags & scvb::state::kSegmentManualMask);
        }
        return out;
    };
    const std::vector<std::uint32_t> volOnly = {scvb::state::kSegmentManualVolBit, scvb::state::kSegmentManualVolBit};

    // ① 拖 vol 卡箍(未冻结 ⇒ 手动接管通道):每段只带 vol 位。
    setFreezeBits(r.out, kTestChannel, 0);
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/false, -9.0f, replaced, replacedLocked));
    CHECK(bitsOf() == volOnly);
    {
        const std::vector<scvb::state::Segment> live = segmentsOfTrack(r.out, kTestChannel);
        CHECK(scvb::output::manualDimOf(live, /*isPan=*/false) != nullptr);
        CHECK(scvb::output::manualDimOf(live, /*isPan=*/true) == nullptr); // ← 按值推断时命中(两段 pan 都是 0)
    }

    // ② 输出 OFF(跟随宿主)+ 宿主把 pan 拉到 -40、vol 参数面另写 +4。
    r.out.setOutputEnabled(false);
    sl363SetParam(r.out, scvb::params::panId(v, kTestChannel), -40.0f);
    sl363SetParam(r.out, scvb::params::volId(v, kTestChannel), 4.0f);
    readViz();
    CHECK(viz->panNow[idx] == scvb::vizPackPan(-40.0)); // ← 按值推断时是段值 0(#302 已知近似)
    CHECK(viz->volDb[idx] == packVol(-9.0)); // vol 是手动常值 ⇒ 不看输出档,不读参数面的 +4

    // ③ set_locked:锁不改段值,位保留 ⇒ vol 仍是手动常值。
    scvb::state::SegmentEditArgs lock;
    lock.op = scvb::state::SegmentEditOp::SetLocked;
    lock.segIdx = 0;
    lock.locked = true;
    REQUIRE(r.out.editSegment(kTestChannel - 1, lock) == scvb::state::SegmentEditResult::Ok);
    CHECK(bitsOf() == volOnly); // ← set_locked 整字重建(只拼 origin + locked)时首段丢位
    readViz();
    CHECK(viz->volDb[idx] == packVol(-9.0)); // ← 同上时回落参数面 +4

    // ④ 存盘重开:CRVS 原样读写 flags 这个 u32,位跟着工程走。
    {
        juce::MemoryBlock blob;
        r.out.getStateInformation(blob);
        r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
        juce::MessageManager::getInstance()->runDispatchLoopUntil(300);
    }
    CHECK(bitsOf() == volOnly);
    readViz();
    CHECK(viz->volDb[idx] == packVol(-9.0));

    // ⑤ set_values 改后段的 vol —— **写同一个值 -9**:按值推断的判据在这一步分不出任何变化,
    // 只有「set_values 清掉被编辑段的位」能让 vol 退出手动常值 ⇒ 输出 OFF 回落参数面。
    scvb::state::SegmentEditArgs sv;
    sv.op = scvb::state::SegmentEditOp::SetValues;
    sv.segIdx = 1;
    sv.hasVol = true;
    sv.volDb = -9.0f;
    REQUIRE(r.out.editSegment(kTestChannel - 1, sv) == scvb::state::SegmentEditResult::Ok);
    CHECK(bitsOf() == std::vector<std::uint32_t>{scvb::state::kSegmentManualVolBit, 0u}); // 只清被编辑段
    // 再写一次 +4(② 写过、随 ④ 存盘重开;这里重写一遍,不让这一格依赖 PRMS 往返)。
    sl363SetParam(r.out, scvb::params::volId(v, kTestChannel), 4.0f);
    readViz();
    CHECK(viz->volDb[idx] == packVol(4.0)); // ← set_values 不清位时仍是 -9

    // ⑥ 撤销:段表整份拷回,位跟着回来(撤销 / 重做 / 复制版本都是整段拷贝)。
    REQUIRE(r.out.undo());
    CHECK(bitsOf() == volOnly);

    // ⑦ 旧工程:单段 user_edited、**没有位**(旧构建在空表上接管的产物)⇒ 兼容判据,两维都按手动常值读。
    {
        scvb::state::Segment legacy = sl363Seg(0.0, 30.0, -70.0f, -12.0f);
        legacy.flags = scvb::state::makeSegmentFlags(scvb::state::SegmentOrigin::UserEdited, false);
        sl363LoadSegments(r.out, kTestChannel, {legacy});
        REQUIRE(bitsOf() == std::vector<std::uint32_t>{0u}); // 前置:确实没有位
        sl363SetParam(r.out, scvb::params::panId(v, kTestChannel), -40.0f);
        sl363SetParam(r.out, scvb::params::volId(v, kTestChannel), 4.0f);
        readViz();
        CHECK(viz->panNow[idx] == scvb::vizPackPan(-70.0)); // ← 删掉兼容判据时回落参数面 -40
        CHECK(viz->volDb[idx] == packVol(-12.0));
    }
}

// ---------------------------------------------------------------------------
// [SL-391] **改 MIN SEG 再重分析,段数必须跟着变** —— 钉的是那一跳,不是零件。
//
// 用户 v5.6.12 在 Cubase 真素材上改 `min_segment_ms` 后重分析,每次都报
// 「0 段有改动 · 新增 0 段 · 移除 0 段」。定谳:**接线是通的,没有任何 VAD 缓存** ——
//   `setSegmentation` 写 `runtime_.segmentationMinSegmentMs`
//   → `armResegment` → `tickResegmentDebounce` → `startAnalysis`
//   → `OutputProcessor.cpp` `cfg.vad.minSegmentMs = runtime_.segmentationMinSegmentMs`
//   → `AnalysisJob::run()` → `runAnalysisPipeline` → `runEnergyVad` **从原始特征重跑**
//   → `EnergyVad` 后处理 P1 丢短。
// 本用例把这条链**端到端**钉住,免得下次再有人问「是不是复用了采集期的 VAD 段」。
//
// **为什么 core 侧那格不够**:`test_analysis_pipeline.cpp` 的 `[SL382] min_segment_ms
// 50/120/500/1000/2000 → 段数单调不增` 直接构造 `PipelineConfig`,**绕过了 `startAnalysis`
// 装配那一跳**。删掉 `cfg.vad.minSegmentMs = runtime_.segmentationMinSegmentMs` 这一行,
// 那条 core 用例照样全绿 —— 本仓对这类「守得住零件、守不住那一跳」有判例
// (`HOST SL263` 头注逐字)。本用例就是补那一跳。
//
// **素材是设计出来的**:机台默认的 `capture()` 是 640ms 爆发 + 427ms 间隙,
//   ① 那一种素材在 [50,2000] 的值域里只有**一档**可丢(640ms 只对 >640ms 的门限失效,
//      50/120/500 三档一段都丢不掉)⇒ 断不出「逐档递减」这条方向;
//   ② 427ms 间隙经 padding(120+200)之后只剩 107ms < mergeGap(150)⇒ P4 会把相邻爆发
//      并成一段,连「有几段」都测不出来。
// 所以这里自造:爆发 3/8/20/45/80/**220** block(≈ 32 / 85 / 213 / 480 / 853 / 2345 ms,
// 1 block = 512/48000 s ≈ 10.67ms),中间垫 60 block(≈ 640ms)静音 —— 640 > 320 + 150,
// 三条后处理都不会把它们并回去。各档门限各自吃掉前几个。
//
// ⚠ **最后那个 220 block(≈ 2345ms)的爆发是 [SL-398] 加的,不是凑数**:`min_segment_ms`
// 的新上限是 **2000ms**,素材里必须存在**长于 2000ms 的段**,那一档才有**非空产出**可断言。
// 只加一档 2000 到旧素材(最长 853ms)上会得到 `n2000 == n500` —— 那不是「2000 没生效」,
// 而是 `applyAnalysisSegments` 的 `src.empty()` 空判(`OutputProcessor.cpp` 的 [SL-399 R16]:
// 「整条时间线上一段都没有」⇒ 段表**保持原样**)把旧段表原封兜住了:**全丢光在 host 面是 no-op**。
// 2026-09-13 的删除式验证第一版正是撞在这上面(旧素材下 500/2000 都是 2 段,看着像没传下去),
// 所以这里的断言是 `n500 > n2000` **且** `n2000 >= 1`,不许把「全丢光」当成判据。
//
// **实测段数**(取自本用例 `SL391-COUNTS` 那行 `UNSCOPED_INFO` 的实跑输出,`-s` 可见,不是推的):
//   50ms   → 6 段   120ms → 4 段   500ms → 3 段   2000ms → 1 段
// 断言只要求**逐档递减**,不写死这几个数:素材一动它们就会变,而本用例要钉的是
// 「这个参数到底有没有传下去」,不是「这份素材恰好切出几段」。
//
// ⚠ [SL-398] 那一档(2000)本用例**够不到 `OutputEditor.cpp` 的 `jlimit(50,2000)`** ——
// editor 依赖 WebView2,不在 host 套件的 TU 清单里(下面那段注释讲得比这里细)。
// 它钉的是**运行时那一跳**:2000 一路传到 VAD 没被谁夹回 500(夹回去则 2000 档与 500 档
// 段数相等 ⇒ `CHECK(n500 > n2000)` 红)。桥面那一跳的缺口照旧登记在下面,不因本档消失;
// 真实桥面那一跳的夹取由 `smoke-tab3-interactions.mjs` 的 (c) 格(源码级对拍)+ 它的
// 删除式验证(D2a:把 `jlimit` 上界改回 500 ⇒ 该格红)兜。
//
// ⚠ 断言写成**逐档递减**,不是「不相等」:几档一起塌成 1 段(= 接线断掉、恒取默认值
// 的那种形态之一)也满足「有变化」,那种绿是假的。
//
// 删除式:① 删掉 `OutputProcessor.cpp` 里 `cfg.vad.minSegmentMs = runtime_.segmentationMinSegmentMs`
// ⇒ 四档恒取 `VadParams` 的默认 120 ⇒ 段数四档相等 ⇒ 本用例红;
// ② 把那一行改成「> 500 就取 500」(模拟上游多一道旧上限的夹取)⇒ 2000 档与 500 档相等 ⇒
// `CHECK(n500 > n2000)` 红(2026-09-13 实跑核过,见 PR 记录)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL391:改 min_segment_ms 重分析 → 段数随之变(钉 startAnalysis 那一跳)",
          "[host][analyze][segmentation][SL391]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // ---- 自造分级爆发素材(理由见头注)--------------------------------------
    // ⚠ 这 240 块静音必须跑在 `setCaptureEnabled(true)` **之前**,口径与本文件
    // `captureSilence()` 同源(理由逐字见其头注,这里不抄第二份):`waitUntilInjected()`
    // 那段 0.25f 正弦会在 Input 的 **K 加权 IIR 与 hop 累加器**里留残余能量(采集 OFF 期间
    // 不写帧,但滤波与累加**在播放中恒跑**),开采集那一刻头几个 hop 带残余响度,
    // VAD 会真检出一小段**幽灵头段**。那条已有判例:「同一份 C++ 换个构建就翻面」。
    // 本用例断的是严格递减,多一个幽灵头段三档会一起 +1、**不至于红** —— 但
    // `SL391-COUNTS` 打出来的数会与头注对不上,下次照那个数排查的人要先怀疑错地方。
    // 所以按判例冲干净,别把「现在不会红」当成不用管。
    r.runBlocks(240, 0.0f); // 采集**关闭**下空跑:衰掉 IIR / hop 累加器里的残余能量
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f); // 开采集后再垫一小段:首个爆发别贴着覆盖区左边界被截断
    // [SL-398] 最后那个 220 block 的爆发(≈ 2345ms)是本卡加的:它是唯一能活过 2000ms 门限的段,
    // 于是 2000 那一档有**非空产出**可比(为什么必须这样,见头注那段「全丢光在 host 面是 no-op」)。
    for (const int blocks : {3, 8, 20, 45, 80, 220})
    {
        r.runBlocks(blocks, 0.5f);
        r.runBlocks(60, 0.0f);
    }
    r.pump(400);

    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    // ---- 逐档重分析,数段 ----------------------------------------------------
    // 直接写 `runtime()` 而不是走桥:本用例钉的是 `startAnalysis` 读不读这个字段。
    // ⚠ **别把这句读成「桥面那一跳有人守着」** —— 它今天**没有任何机检**:
    //   · `smoke-tab3-interactions.mjs` 只到 **JS + mock**,断的是页面把
    //     {mode, sensitivity, min_segment_ms} **整包发得出去**,看不到 native handler;
    //   · 而 native 那半(`OutputEditor.cpp` 的 `p.getProperty("min_segment_ms")`
    //     → `rt.segmentationMinSegmentMs`)**不在 host 套件的 TU 清单里** ——
    //     `tests/CMakeLists.txt` 的 `scvb_host_tests` 只编 `host/test_host_harness.cpp`,
    //     editor 依赖 WebView2,只在 gate 8 真机 pluginval 里编。
    // 所以「桥面 → runtime」是**离线不可达**的一跳,现状是缺口不是覆盖(#253 复审指出)。
    const auto countAt = [&r, &win](int minSegmentMs) {
        r.out.runtime().segmentationMinSegmentMs = minSegmentMs;
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
        return segmentsOfTrack(r.out, kTestChannel).size();
    };

    const std::size_t n50 = countAt(50);
    const std::size_t n120 = countAt(120);
    const std::size_t n500 = countAt(500);
    const std::size_t n2000 = countAt(2000); // [SL-398] 值域上限那一跳

    UNSCOPED_INFO("SL391-COUNTS 段数 50/120/500/2000 = " << n50 << " / " << n120 << " / " << n500 << " / " << n2000);

    // 前提:最松那档真的切出了多段,否则下面的递减是「从 1 递减」的空过
    // (素材没进去 / VAD 一段都没出,都会落在这儿,红得出原因)。
    REQUIRE(n50 > 1u);

    CHECK(n50 > n120);
    CHECK(n120 > n500);
    // [SL-398] 上限档:素材里那条 2345ms 的爆发是**唯一**活得下来的段 ⇒ 段数落在 1。
    // 这一条同时是「2000 没被夹回 500」的判据 —— 夹回去则与 500 档同数,本行红。
    // 另配一条 `n2000 >= 1`:上面那条在「2000 档全丢光、空判保住旧段表」时也可能成立,
    // 而那种形态**证明不了 2000 生效**(它连 VAD 那一跳都没量到)。
    CHECK(n500 > n2000);
    CHECK(n2000 >= 1u);
}

// ===========================================================================
// [SL-411] 分段三参数**随工程保存** —— 存 → 重开 → 三项一致,且重开后的分析真的按持久值跑
//
// 用户 v5.6.13 实测:把 MIN SEG 拖到 1000ms、分析、存盘、关工程、再打开 —— 滑杆跳回 120ms。
// 定谳:`analysis.segmentation.{mode,sensitivity,min_segment_ms}` 只活在 `runtime_` 里,CFGS 不写
// (规格 02 §0.3 与 STATE_SCHEMA §一 却一直把它们列在 state 里);实现补齐,规格不动。
//
// 本用例钉的是**生产那两跳**(它们是这一卡的全部内容):
//   · 保存侧 —— `getStateInformation` 把 `runtime_` 三项写进 CFGS(删掉那三行 ⇒ 本条红);
//   · 加载侧 —— `setStateInformation` 把它们恢复回 `runtime_`(删掉那三行 ⇒ 本条红,
//     且段数会退回 120 档那一份)。
// 搬运层(单档往返 / 旧档缺席 / 越界回落 / 半截拒载)在 `tests/core/test_output_session.cpp`
// 的 [SL-411] 四格;这里补的正是那种「零件守得住、那一跳守不住」的差(判例:`HOST SL263` 头注)。
//
// ⚠ **桥面 → runtime 那一跳依旧离线不可达,本卡没有改变这一点**:`OutputEditor.cpp` 的
// `p.getProperty("min_segment_ms")` → `rt.segmentationMinSegmentMs` 依赖 WebView2,不在 host 套件的
// TU 清单里(理由逐字见上面 `HOST SL391` 的头注)。所以下面写的是 `runtime()` 而不是「模拟一次
// 编辑器调用」—— 别把这一格读成「桥面那一跳有人守着了」。同理,`scvb.state` 回声里那三项
// (`OutputEditor.cpp` 的 put)也编不进来,页面级那一格走 mock 侧
// (`web-preview/tests/smoke-seg-restore-page.mjs` 的 [SL-411] 一节)。
//
// 素材与 `HOST SL391` 同一份(为什么必须自造、为什么最后那个 220 block 的爆发不能删,逐字见那条
// 用例的头注,这里不抄第二份)。本用例在**同一份素材**上跑三档:120 与 1000 两档 **mode/sensitivity
// 完全相同**(只有 min_segment_ms 一个变量,段数差才只能归因于它),第三档是**存盘那一档**
//(vad_only / 37.5 / 1000,三项都非默认)—— 重开后的段数与它对拍,而不是与 1000 那一档对拍:
// mode/sensitivity 同样进 VAD,拿变量不同的两档断言相等,等于埋一个真断链也可能绿的判据。
// ===========================================================================
TEST_CASE("HOST SL411:分段三参数随工程保存 —— 重开后三项一致且分析按持久值跑", "[host][state][segmentation][SL411]")
{
    juce::MemoryBlock blob;
    double winStartS = 0.0;
    double winEndS = 0.0;
    std::size_t n120 = 0;
    std::size_t n1000 = 0;
    std::size_t nSaved = 0;

    {
        MonoMultiRig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());

        // 自造分级爆发素材(与 HOST SL391 逐字同源);先空跑衰掉残余能量再开采集。
        r.runBlocks(240, 0.0f);
        r.out.setCaptureEnabled(true);
        r.pump(400);
        r.runBlocks(20, 0.0f);
        for (const int blocks : {3, 8, 20, 45, 80, 220})
        {
            r.runBlocks(blocks, 0.5f);
            r.runBlocks(60, 0.0f);
        }
        r.pump(400);

        const auto win = r.coverageWindow();
        REQUIRE(win.endS > win.startS);
        winStartS = win.startS;
        winEndS = win.endS;

        const auto analyzeWith = [&r, &win](const char* mode, float sens, int minMs) {
            r.out.runtime().segmentationMode = mode;
            r.out.runtime().segmentationSensitivity = sens;
            r.out.runtime().segmentationMinSegmentMs = minMs;
            REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
            return segmentsOfTrack(r.out, kTestChannel).size();
        };

        // ① 两档只差 min_segment_ms(mode/sensitivity 两档同值):段数差只能归因于它。
        n120 = analyzeWith("valley", 50.0f, 120);
        n1000 = analyzeWith("valley", 50.0f, 1000);
        UNSCOPED_INFO("SL411-COUNTS 段数 120/1000 = " << n120 << " / " << n1000);
        REQUIRE(n120 > 1u); // 前提:最松那档真的切出多段,否则下面的递减/不等都是空过
        REQUIRE(n120 > n1000); // 前提:1000 档确实比 120 档少(同一素材、同一 mode/sens)

        // ② 存盘前把三项设成**都非默认**的一份,并按**这一份**再分析一次拿基准段数:
        //    三项各自都要有判别力 —— mode 非默认证明它没被 valley 覆盖,sensitivity 非默认证明
        //    f32 真的过了 wire,min 1000 是用户报的那一档。
        //    ⚠ `nSaved` 必须用**与存盘完全相同的三项**测出来:mode/sensitivity 同样进 VAD
        //    (`cfg.vad.*` 与 `cfg.segmentation.sensitivity`),拿 ① 里 valley/50 那一档的段数
        //    当基准,就成了「变了两个变量再断言相等」—— 那种断言在真断链时也可能绿。
        nSaved = analyzeWith("vad_only", 37.5f, 1000);
        UNSCOPED_INFO("SL411-COUNTS 存盘那一档(vad_only/37.5/1000)= " << nSaved);
        CHECK(nSaved != n120); // 前提:这一档的产出与 120 档不同,否则 ③ 的相等是空过
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // 作用域退出 = 实例连同内存里的 runtime_ 一起没了(等价于关工程再打开)

    MonoMultiRig r2;
    // 前置:新实例的三项是**默认值**,否则下面的断言证明不了「载入真的改了它们」。
    REQUIRE(r2.out.runtime().segmentationMode == "valley");
    REQUIRE(r2.out.runtime().segmentationSensitivity == 50.0f);
    REQUIRE(r2.out.runtime().segmentationMinSegmentMs == 120);

    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    r2.pump(200);

    // ★ 重开后三项必须逐项回到存盘前那一份。删掉保存侧那三行 ⇒ 三项全是默认,这三条红;
    //   删掉加载侧那三行 ⇒ 同样是默认,这三条也红 —— 两侧各自都有判据,不是只守一头。
    CHECK(r2.out.runtime().segmentationMode == "vad_only");
    CHECK(r2.out.runtime().segmentationSensitivity == 37.5f);
    CHECK(r2.out.runtime().segmentationMinSegmentMs == 1000);

    // ★★ 而且**分析真的按持久值跑**,不只是「字段值对了」—— 这一条是 SL-411 的正题:
    //    用户报的是「滑杆跳回 120」,但他真正失去的是「我设的 1000 没生效」。
    //    加载侧没恢复时,这里跑的是默认的 valley/50/120 ⇒ 段数退回 `n120` 那一份,本行红。
    REQUIRE(r2.runAnalysisIn(winStartS, winEndS, /*clearManual=*/true));
    const std::size_t nAfterLoad = segmentsOfTrack(r2.out, kTestChannel).size();
    UNSCOPED_INFO("SL411-COUNTS 重开后段数 = " << nAfterLoad << "(120 档 " << n120 << " / 1000 档 " << n1000
                                               << " / 存盘档 " << nSaved << ")");
    CHECK(nAfterLoad == nSaved);
    CHECK(nAfterLoad != n120);
}

// ===========================================================================
// [SL-412] 旧构建读到更高 abi 的工程 —— 拒载态**真的被置起来**(提示那一半的前提)
//
// 判据分两层,本格守的是**下面那层**:
//   · **host(本格)**:真 `setStateInformation` 喂一份 **abi 比本机高的合成 blob** ⇒
//     `hasStateAbiMismatch() == true` 且 `stateAbiSeen() == 那个抬上去的数`;`getStateInformation`
//     **原样回写**宿主那串字节(§7.3「绝不静默降级」的另一半);再喂一份**本机读得懂的**
//     blob ⇒ 两位退回「无拒载」(横幅④ 的 `active:false` 撤销帧走的正是这一跳)。
//     ⚠ **本格的 abi 一律是相对量**(`localAbi = scvb::state::kCurrentAbi`、
//     `projectAbi = localAbi + 1`),**用例里没有写死任何 abi 数** —— 所以 [SL-416]/#263 把
//     `kCurrentAbi` 由 4 升到 5 之后本格照旧成立(实测确实照旧)。这一行以前写成「abi=5 / abi=4」,
//     那是**写死的数字**,merge 之后就成了对这棵树的假话(#264 第 2 轮补充裁定 4)。
//   · **发送面**(`OutputEditor::emitNewerStateError` 真的调了 `emitError`):`OutputEditor`
//     要真 WebView2、**编不进任何 C++ 测试目标**(`tests/CMakeLists.txt` 的
//     `scvb_monitor_tests` 头注写着这条边界),故落在三处:纯函数 `planNewerStateEmit`
//     的 `BRIDGEARGS-SL412` 那一组 + `web-preview/tests/smoke-tab2-interactions.mjs` 的
//     源码钉子 + `smoke-group-lock-page.mjs` 的横幅④ 页面级一格。
//     **这是缺口不是覆盖** —— 与 `HOST SL391` / `HOST SL411` 头注同一笔账。
//
// 素材造法照 `tests/core/test_state_codec.cpp` 的 `STATE-ABI-1`:先编一份**真容器**,
// 只把 offset 4 那个 abi 字节抬上去,其余一个字节不动 ⇒ 它是一份格式完全合法、
// 只是「来自未来」的 state,不是随便一串坏字节。
// ===========================================================================
TEST_CASE("HOST SL412:旧构建读更高 abi 的工程 —— 拒载态置位、原样回写、解除可复位", "[host][state][SL412]")
{
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbOutputAudioProcessor out;

    // 前置:干净实例两位都是「无拒载」,否则下面的断言证明不了是**这一次载入**改的。
    REQUIRE_FALSE(out.hasStateAbiMismatch());
    const auto localAbi = static_cast<std::uint32_t>(scvb::state::kCurrentAbi);

    // 一份本机读得懂的工程(abi = kCurrentAbi),留给 ③ 当「解除」那一档用。
    juce::MemoryBlock saved;
    out.getStateInformation(saved);
    REQUIRE(saved.getSize() > 16); // 至少要装得下 16 字节容器头,否则下面改 offset 4 越界

    std::vector<std::uint8_t> newer(static_cast<const std::uint8_t*>(saved.getData()),
                                    static_cast<const std::uint8_t*>(saved.getData()) + saved.getSize());
    newer[4] = static_cast<std::uint8_t>(localAbi + 1); // abi 在 offset 4:抬到「本机 + 1」(相对量,不写死数)

    // ---- ① 拒载态置位 ------------------------------------------------------
    out.setStateInformation(newer.data(), static_cast<int>(newer.size()));

    // ★ 正题:`hasStateAbiMismatch()` 就是 `emitNewerStateError` 的输入。它恒假的话,
    //   提示那一半就算接上线也一个字都发不出去 —— 本格是那个前提的唯一判据。
    CHECK(out.hasStateAbiMismatch());
    // ★★ 数值也要对:横幅④ 的文案是「本机 abi {a} / 工程 abi {b}」,{b} 就是这个数。
    //     只断「拒载了」,等于把「横幅上写着 abi 0」也放过去。
    CHECK(out.stateAbiSeen() == localAbi + 1u);

    // ---- ② 拒载的另一半:原样回写(§7.3 绝不静默降级)--------------------
    {
        juce::MemoryBlock roundTrip;
        out.getStateInformation(roundTrip);
        CHECK(roundTrip == juce::MemoryBlock(newer.data(), newer.size()));
    }

    // ---- ③ 解除:再载一份本机读得懂的工程 ⇒ 拒载态复位 ---------------------
    // 删除式:把 `setStateInformation` 里那句 `stateAbiMismatch_ = false;` 去掉 ⇒
    // 本行红(而 ①② 照绿 —— 它们不经过这一支);横幅④ 也就永远撤不下来。
    out.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
    CHECK_FALSE(out.hasStateAbiMismatch());
}

// ===========================================================================
// [SL-416] analysis.vad 五字段 + analysis.transition_ramp_ms **随工程保存** —— 存 → 重开 → 六项一致,
//          且重开后的分析真的按持久值跑
//
// 用户 v5.6.15 回验 A24:「存盘重开后 MIN SEG 回来了,但 THRESHOLD −45 dB / HYSTERESIS 3 dB /
// HOLD 200 ms / PAD PRE 120 ms / PAD POST 全部回默认」。定谳:这六项只活在 `runtime_` 里,CFGS 不写
// (STATE_SCHEMA §一 与 02 §0.3 却一直把它们列在 state 里);实现补齐,规格不动。
// 本用例与 `HOST SL411` **同形**(同一条纪律、同一份素材、同一种「作用域退出 = 关工程再打开」),
// 差别只在旋钮从 segmentation 三项换成 vad 五字段 + ramp:
//   · 保存侧 —— `getStateInformation` 把 `runtime_` 六项写进 CFGS(删掉那六行 ⇒ 本条红);
//   · 加载侧 —— `setStateInformation` 把它们恢复回 `runtime_`(删掉那六行 ⇒ 本条红,且段数退回默认档)。
// 搬运层(往返 / abi≤4 旧档六默认不计回落 / 越界回落逐字段计数 / 半截拒载)在
// `tests/core/test_output_session.cpp` 的 [SL-416] 四格;abi5 格式锁在 `test_state_codec.cpp`。
//
// ⚠ **桥面 → runtime 那一跳依旧离线不可达**(理由逐字见 `HOST SL391` / `HOST SL411` 的头注):
// `OutputEditor.cpp` 的 `handleSetVadParams` 依赖 WebView2,不在 host 套件的 TU 清单里。所以下面写的是
// `runtime()` 而不是「模拟一次编辑器调用」;页面级那一格走 mock 侧
// (`web-preview/tests/smoke-seg-restore-page.mjs` 的 [SL-416] 一节 + `smoke-tab3-interactions.mjs`
// 的 VAD 常量对拍组)。
//
// 素材与 `HOST SL391` 同一份(为什么必须自造、为什么最后那个 220 block 的爆发不能删,逐字见那条用例
// 的头注)。判别档用**阈值两端 (−60 最灵敏 / −20 最保守)+ hold/pad 同向拉满**:两组只差 VAD 参数,
// 段数差才只能归因于它们。
// ===========================================================================
TEST_CASE("HOST SL416:VAD 五参数 + ramp 随工程保存 —— 重开后六项一致且分析按持久值跑",
          "[host][state][segmentation][SL416]")
{
    juce::MemoryBlock blob;
    double winStartS = 0.0;
    double winEndS = 0.0;
    std::size_t nDefault = 0;
    std::size_t nLoose = 0;
    std::size_t nTight = 0;
    std::size_t nSaved = 0;

    {
        MonoMultiRig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());

        r.runBlocks(240, 0.0f);
        r.out.setCaptureEnabled(true);
        r.pump(400);
        r.runBlocks(20, 0.0f);
        for (const int blocks : {3, 8, 20, 45, 80, 220})
        {
            r.runBlocks(blocks, 0.5f);
            r.runBlocks(60, 0.0f);
        }
        r.pump(400);

        const auto win = r.coverageWindow();
        REQUIRE(win.endS > win.startS);
        winStartS = win.startS;
        winEndS = win.endS;

        // ① 三档:规格默认 / 最灵敏 / 最保守。段数差只能归因于 VAD 参数(segmentation 三项全程默认)。
        //    ⚠ `nDefault` 是**行为断言的判别基准**:③ 的「重开后段数 == 存盘档」只有在存盘档的段数
        //    ≠ 默认档的段数时才有判别力 —— 加载侧漏恢复时那一趟跑的正是默认六项。第一版把存盘档
        //    取成「段数恰好 = 默认档 4」的一组,D1 注入时那条行为断言**照绿**(只有六条值断言红),
        //    所以这一版把默认档也量出来并把它断成前提。
        const auto analyzeWith = [&r, &win](float thr, float hyst, int hold, int pre, int post) {
            auto& rt = r.out.runtime();
            rt.vadThresholdDb = thr;
            rt.vadHysteresisDb = hyst;
            rt.vadHangoverMs = hold;
            rt.vadPaddingPreMs = pre;
            rt.vadPaddingPostMs = post;
            REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
            return segmentsOfTrack(r.out, kTestChannel).size();
        };

        nDefault = analyzeWith(scvb::state::kOutputVadThresholdDbDefault, scvb::state::kOutputVadHysteresisDbDefault,
                               static_cast<int>(scvb::state::kOutputVadHangoverMsDefault),
                               static_cast<int>(scvb::state::kOutputVadPaddingPreMsDefault),
                               static_cast<int>(scvb::state::kOutputVadPaddingPostMsDefault));
        nLoose = analyzeWith(-60.0f, 3.0f, 100, 20, 50); // 最灵敏 + 最短 hold/pad
        nTight = analyzeWith(-20.0f, 12.0f, 600, 400, 400); // 最保守 + 最长 hold/pad
        UNSCOPED_INFO("SL416-COUNTS 段数 默认 = " << nDefault << " / loose(-60/3/100/20/50) = " << nLoose
                                                  << " / tight(-20/12/600/400/400) = " << nTight);
        REQUIRE(nLoose > 0u); // 前提:灵敏档真的切出段(否则下面几条是空过)
        REQUIRE(nLoose != nTight); // 前提:VAD 参数确实改变产出
        REQUIRE(nLoose != nDefault); // 前提:存盘档(下面用 loose 那五个值)与默认档段数不同 ⇒ ③ 有判别力

        // ② 存盘那一档:六个字段**各自都非默认** —— 五个 VAD 值取 ① 的 loose 集合,ramp 取 140
        //    (非默认 80;ramp 只烘焙进曲线、不进 VAD,故段数与 loose 相同)。这样「保存侧漏写某一项」
        //    会直接体现在 ③ 的值断言上,而「加载侧漏恢复」还会额外让段数退回 `nDefault`。
        r.out.runtime().vadThresholdDb = -60.0f;
        r.out.runtime().vadHysteresisDb = 3.0f;
        r.out.runtime().vadHangoverMs = 100;
        r.out.runtime().vadPaddingPreMs = 20;
        r.out.runtime().vadPaddingPostMs = 50;
        r.out.runtime().transitionRampMs = 140.0f;
        REQUIRE(r.runAnalysisIn(winStartS, winEndS, /*clearManual=*/true));
        nSaved = segmentsOfTrack(r.out, kTestChannel).size();
        UNSCOPED_INFO("SL416-COUNTS 存盘那一档(-60/3/100/20/50/ramp140)= " << nSaved);
        CHECK(nSaved != nDefault); // 前提:存盘档与默认档段数不同(否则 ③ 的行为断言是空过)
        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // 作用域退出 = 实例连同内存里的 runtime_ 一起没了(等价于关工程再打开)

    MonoMultiRig r2;
    // 前置:新实例的六项是**规格默认**(真源 02 §0.3),否则下面的断言证明不了「载入真的改了它们」。
    REQUIRE(r2.out.runtime().vadThresholdDb == -38.0f);
    REQUIRE(r2.out.runtime().vadHysteresisDb == 6.0f);
    REQUIRE(r2.out.runtime().vadHangoverMs == 250);
    REQUIRE(r2.out.runtime().vadPaddingPreMs == 120);
    REQUIRE(r2.out.runtime().vadPaddingPostMs == 200);
    REQUIRE(r2.out.runtime().transitionRampMs == 80.0f);

    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    r2.pump(200);

    // ★ 重开后六项必须逐项回到存盘前那一份。删掉保存侧那六行 ⇒ 六项全是默认,这六条红;
    //   删掉加载侧那六行 ⇒ 同样是默认,这六条也红 —— 两侧各自都有判据,不是只守一头。
    CHECK(r2.out.runtime().vadThresholdDb == -60.0f);
    CHECK(r2.out.runtime().vadHysteresisDb == 3.0f);
    CHECK(r2.out.runtime().vadHangoverMs == 100);
    CHECK(r2.out.runtime().vadPaddingPreMs == 20);
    CHECK(r2.out.runtime().vadPaddingPostMs == 50);
    CHECK(r2.out.runtime().transitionRampMs == 140.0f);

    // ★★ 而且**分析真的按持久值跑**,不只是「字段值对了」—— 这一条是 SL-416 的正题(A24 里用户失去的
    //    是「我设的那一档没生效」)。加载侧没恢复时,这里跑的是规格默认那六项 ⇒ 段数退回 `nDefault`
    //    (D1/D2 两个注入都实测过:本行与上面六条一起红)。
    REQUIRE(r2.runAnalysisIn(winStartS, winEndS, /*clearManual=*/true));
    const std::size_t nAfterLoad = segmentsOfTrack(r2.out, kTestChannel).size();
    UNSCOPED_INFO("SL416-COUNTS 重开后段数 = " << nAfterLoad << "(默认 " << nDefault << " / loose " << nLoose
                                               << " / tight " << nTight << " / 存盘档 " << nSaved << ")");
    CHECK(nAfterLoad == nSaved);
    CHECK(nAfterLoad != nDefault);
}

// ===========================================================================
// [SL-399] 三层判据之 host 层 —— H1 值一致 / H2 写面只在写回窗 / H3 回执按写集
//
// 定谳(用户 A22):冻结前显示 pan −20 / vol −0.2,手动改之后「恢复自动」变成 −60 / −0.9。
// 根因与裁定见 `OutputProcessor::startAnalysis` 的头注与 `AnalyzeScopeMath.h` 的
// `analysisWindows()`:计算窗 = 整条已采集时间线,写回窗 = scope × 目标轨。
//
// 这三格是**本卡的主判据**(纯函数那层只钉窗口算术,页面级那层只钉用户可见读数):
//   H1 ← 计算窗的语义(D1 把计算窗改回 scope ⇒ 本格红);
//   H2 ← 写回面的边界(D2 去掉 vadP 的写回窗裁剪 ⇒ 本格红);
//   H3 ← 回执按写回集(与计算集无关)。
// ===========================================================================

namespace
{

// 覆盖时刻 `tSec` 的那一段(找不到回 nullptr —— 调用处 REQUIRE 住,免得后续解引用空指针)。
// ⚠ `Segment::t0/t1` 的单位是**样本**,不是秒(本文件栽过一次:拿秒值去比样本值,
// 比出来恒假而红在「前置不成立」上)。
const scvb::state::Segment* segmentAt(const std::vector<scvb::state::Segment>& segs, double tSec)
{
    for (const auto& sg : segs)
    {
        const double t0 = static_cast<double>(sg.t0) / kSr;
        const double t1 = static_cast<double>(sg.t1) / kSr;
        if (t0 <= tSec && tSec < t1)
        {
            return &sg;
        }
    }
    return nullptr;
}

// 秒 → 该轨段表用的**样本**数(与 `analyzeHopWindow` 同一条 hop 栅格)。
std::int64_t secondsToSamplesOnHopGrid(double tSec)
{
    const double hopS = ScvbOutputAudioProcessor::featHopSeconds();
    const std::int64_t hopSamples = static_cast<std::int64_t>(std::llround(hopS * kSr));
    return static_cast<std::int64_t>(tSec / hopS) * hopSamples;
}

// 某一轨在 [a, b) 上的 vad 列(0/1)—— vadP 写回的**窗外对照**用它。
std::vector<int> vadColumnsOf(ScvbOutputAudioProcessor& out, int ch, double a, double b, int n)
{
    const auto tile = out.waveformOf(ch, a, b, n);
    std::vector<int> v;
    v.reserve(tile.vad.size());
    for (const auto& x : tile.vad)
    {
        v.push_back(x ? 1 : 0);
    }
    return v;
}

} // namespace

TEST_CASE("HOST SL-399 H1:段级「恢复自动」的值 == 全量分析对该段给出的值", "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 4.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    const int ch = 1;
    const std::uint16_t onlyCh = static_cast<std::uint16_t>(1u << (ch - 1));
    const auto waitDone = [&r]() {
        for (int waited = 0; waited < 20000; waited += 50)
        {
            MonoMultiRig::pump(50);
            if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
            {
                return true;
            }
        }
        return false;
    };

    // ① 全量分析(基线):记下取样点 X 所在那一段的 pan/vol。X 取中段 —— 首区间带着
    //    `currentPan` 这个锚(用户刚手动改过的值),拿首区间比会把「锚不同」误读成「实现不对」。
    REQUIRE(r.out.startAnalysis(0, win.startS, win.endS, /*clearManual=*/false, /*fullScope=*/true).ok);
    REQUIRE(waitDone());
    const double span = win.endS - win.startS;
    const double xm = win.startS + span * 0.5; // 取样点
    const double x0 = win.startS + span * 0.40; // scope 窗(把 X 包在里面)
    const double x1 = win.startS + span * 0.60;
    const auto fullSegs = segmentsOfTrack(r.out, ch);
    const auto* xSeg = segmentAt(fullSegs, xm);
    // 前置用 REQUIRE:失败就中止本用例(否则下面解引用空指针,红成崩溃而不是断言)。
    REQUIRE(xSeg != nullptr);
    const float xPan = xSeg->pan;
    const float xVol = xSeg->volDb;

    // ② 用户 A22 的动作:冻结 pan → 手动改 pan 与 vol。
    //
    // [R0-1] 手动 pan 取**与全量值相反的一侧**,并把「两侧符号相反」显式断成前置
    // (④ 那条 `CHECK(std::signbit(...))`)。**如实记账**:统筹原本期望这样能让 D1 红在
    // `CHECK(rSeg->pan == xPan)` 上(上一版实测是「pan 两边都 −60,只有 volDb 差 1 ULP」,
    // 当时的假设是「手动值与全量值同侧」)。
    // **本机复跑 D1 的实得否掉了那个假设**:取反侧之后 pan 仍然是 `−60 == −60`、红仍只在
    // `volDb` 的 `2.17893f == 2.17894f`;而且把取样点挪到 scope **起点**(锚影响最大的地方)
    // 复跑,结果逐字相同 —— 也就是说这台上「锚取 80 还是取全量链的解」**不改变这一段的槽位解**,
    // 差异只体现在平衡那一趟的 u 上(1 ULP)。这条前置于是只守住「夹具确实把锚放在反侧」,
    // 不再是「pan 格会红」的论据;D1 的牙是那 8 条纯函数断言 + 这条 volDb 逐位断言。
    // (要造出 pan 级的差异得换一台能让锚改变槽位指派的多轨台,不在本卡。)
    // `xPan == 0` 时没有「相反一侧」可取:随便取一侧,并把这件事显式打出来(用 `UNSCOPED_INFO`
    // 而不是 `INFO`,后者的作用域消息在 `return` 时就被弹掉 —— 同文件 `coverageWindow` 那条判例)。
    const float manualPan = xPan < 0.0f ? 80.0f : -80.0f;
    if (xPan == 0.0f)
    {
        UNSCOPED_INFO("H1 前提:全量解出来的 pan 恰为 0.0 —— 没有『相反一侧』可取,"
                      "下面那道符号前置会跳过");
    }
    setFreezeBits(r.out, ch, 1);
    int replaced = 0;
    int replacedLocked = 0;
    REQUIRE(r.out.setTrackManual(ch, /*isPan=*/true, manualPan, replaced, replacedLocked));
    REQUIRE(r.out.setTrackManual(ch, /*isPan=*/false, -6.0f, replaced, replacedLocked));
    // 前置:手动值真的落上去了。少了这一条,「恢复后 == 全量值」可能只是「压根没变过」。
    CHECK(paramValueOf(r.out, scvb::params::panId(r.out.versionActive(), ch)) == Catch::Approx(manualPan).margin(0.01));
    {
        const auto manualSegs = segmentsOfTrack(r.out, ch);
        REQUIRE_FALSE(manualSegs.empty());
        CHECK(manualSegs.front().volDb == Catch::Approx(-6.0f).margin(0.01));
    }

    // ③ 段级「恢复自动」:scope = X × 目标轨,clearManual = true(§1.6 的重新识别分支)。
    REQUIRE(r.runAnalysisMasked(onlyCh, x0, x1, /*clearManual=*/true));

    // ④ ★ H1:与全量分析对该段给出的值**逐位相等**。
    const auto restoredSegs = segmentsOfTrack(r.out, ch);
    const auto* rSeg = segmentAt(restoredSegs, xm);
    REQUIRE(rSeg != nullptr);
    INFO("H1 全量 pan/vol = " << xPan << " / " << xVol << ";手动 pan = " << manualPan << ";恢复后 = " << rSeg->pan
                              << " / " << rSeg->volDb);
    // [R0-1] 正证据:手动值与全量值**在相反一侧**(夹具前提,不是判据本身 —— 见 ② 的记账)。
    // `xPan == 0` 时无「相反一侧」可言,跳过(上面已经 `UNSCOPED_INFO` 记过)。
    if (xPan != 0.0f)
    {
        CHECK(std::signbit(manualPan) != std::signbit(xPan));
    }
    CHECK(rSeg->pan == xPan); // ← D1(计算窗改回 scope)时**本机实得照绿**(见 ② 的记账)
    CHECK(rSeg->volDb == xVol); // ← D1 时这一格红:`2.17893f == 2.17894f`(本机实测原文)

    // ⑤ 撤销一步 = 回到手动值那一份(那个值同时也是「用户看见的现状」)。
    REQUIRE(r.out.undo());
    const auto undone = segmentsOfTrack(r.out, ch);
    REQUIRE_FALSE(undone.empty());
    CHECK(undone.front().volDb == Catch::Approx(-6.0f).margin(0.01));
}

TEST_CASE("HOST SL-399 H2:写面只在写回窗(其它轨 / 窗外段 / 窗外 vadP 逐字节不动)", "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 4.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    const double mid = win.startS + (win.endS - win.startS) * 0.5;
    const double aS = win.startS + (mid - win.startS) * 0.5; // 前半的中分点
    const double q0 = win.startS + (mid - win.startS) * 0.60; // 写回窗(落在 [aS, mid) 里)
    const double q1 = win.startS + (mid - win.startS) * 0.80;

    // 打底:前半段分两截各分析一次 ⇒ 目标轨拿到**多段** auto 表(单次全范围分析在
    // 本机台上通常只产出一段,R6/SL-188 的既有手法);**后半段一次都不分析** —— 它是
    // vadP 的「窗外对照」:此刻应当一个 1 都没有。
    REQUIRE(r.runAnalysisIn(win.startS, aS, /*clearManual=*/false));
    REQUIRE(r.runAnalysisIn(aS, mid, /*clearManual=*/false));

    const auto before1 = segmentsOfTrack(r.out, 1);
    const auto before2 = segmentsOfTrack(r.out, 2);
    const auto before3 = segmentsOfTrack(r.out, 3);
    REQUIRE_FALSE(before1.empty());
    // 窗外(后半段)的 vad 列:此刻**全 0**(从没分析过)。这是 D2 的靶子 ——
    // vadP 写回不裁的话,整条时间线的后验会把这半也写亮。
    const auto vadBack1 = vadColumnsOf(r.out, 1, mid, win.endS, 16);
    const auto vadBack2 = vadColumnsOf(r.out, 2, mid, win.endS, 16);
    const auto vadBack3 = vadColumnsOf(r.out, 3, mid, win.endS, 16);
    REQUIRE_FALSE(vadBack1.empty());
    const auto allZero = [](const std::vector<int>& v) {
        for (const int x : v)
        {
            if (x != 0)
            {
                return false;
            }
        }
        return true;
    };
    REQUIRE(allZero(vadBack1)); // 前置:窗外那半确实还没被写过(否则「不变」证明不了什么)

    // 局部重分析:只对 ch1 的 [q0, q1](掩码一位)—— 计算窗仍是整条时间线。
    REQUIRE(r.runAnalysisMasked(static_cast<std::uint16_t>(1u << 0), q0, q1, /*clearManual=*/false));

    // ★ 写回窗**之外**三件事:
    // ① 掩码外的轨:整表逐字节不变;
    CHECK(sameSegments(segmentsOfTrack(r.out, 2), before2));
    CHECK(sameSegments(segmentsOfTrack(r.out, 3), before3));
    // ② 目标轨窗外的段(写回窗**之前**那些,即 [startS, aS])逐字节不变;
    {
        const std::int64_t aSamples = secondsToSamplesOnHopGrid(aS);
        std::vector<scvb::state::Segment> outsideBefore;
        for (const auto& sg : before1)
        {
            if (sg.t1 <= aSamples)
            {
                outsideBefore.push_back(sg);
            }
        }
        std::vector<scvb::state::Segment> outsideAfter;
        for (const auto& sg : segmentsOfTrack(r.out, 1))
        {
            if (sg.t1 <= aSamples)
            {
                outsideAfter.push_back(sg);
            }
        }
        CHECK_FALSE(outsideBefore.empty()); // 前置:窗外真有一段可比(否则下一条恒真)
        CHECK(sameSegments(outsideAfter, outsideBefore));
    }
    // ③ 全轨 vadP 窗外 hop(后半段那半,一个都还没被写过)仍是 0
    //    —— ← D2(vadP 写回去掉写回窗裁剪)时这三格红。
    CHECK(vadColumnsOf(r.out, 1, mid, win.endS, 16) == vadBack1);
    CHECK(vadColumnsOf(r.out, 2, mid, win.endS, 16) == vadBack2);
    CHECK(vadColumnsOf(r.out, 3, mid, win.endS, 16) == vadBack3);
    CHECK(allZero(vadColumnsOf(r.out, 1, mid, win.endS, 16)));

    // 撤销一步:目标轨回到这一趟之前那一份,掩码外的轨照旧不动。
    REQUIRE(r.out.undo());
    CHECK(sameSegments(segmentsOfTrack(r.out, 1), before1));
    CHECK(sameSegments(segmentsOfTrack(r.out, 2), before2));
    CHECK(sameSegments(segmentsOfTrack(r.out, 3), before3));
}

TEST_CASE("HOST SL-399 H3:回执按写集 —— 与覆盖不交 ⇒ 拒绝;有交 ⇒ 只数写回窗内的轨", "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    MonoMultiRig::pump(400);

    // 前半段三轨齐喂,后半段**只喂 ch1** ⇒ 尾部那段只有一条轨有覆盖,而计算集
    // (整条时间线)里三条轨都活跃。回执若按计算集数,这一格会回 3。
    for (int burst = 0; burst < 4; ++burst)
    {
        r.runBlocks(60, 0.5f);
        r.runBlocks(40, 0.0f);
    }
    for (int b = 0; b < 110; ++b)
    {
        r.outBuf.clear();
        Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
        r.ins[0]->processBlock(r.inBuf, r.midi);
        r.out.processBlock(r.outBuf, r.midi);
        if (r.ph.playing)
        {
            r.ph.timeSamples += kBlock;
        }
        if ((b % 4) == 3)
        {
            MonoMultiRig::pump(8);
        }
    }
    MonoMultiRig::pump(400);

    const auto win1 = r.coverageWindow(1);
    const auto win2 = r.coverageWindow(2);
    REQUIRE(win1.endS > win1.startS);
    // 前置:确实造出了「尾部只有 ch1 有覆盖」的形状(否则下面那条断言没有区分力)。
    REQUIRE(win2.endS < win1.endS - 0.5);

    const double tail = win2.endS + (win1.endS - win2.endS) * 0.5;

    // ① 有交,但写回窗内只有 ch1 有覆盖 ⇒ affected.tracks == 1(而不是计算集的 3)。
    const auto accepted = r.out.startAnalysis(/*tracksMask=*/0, tail - 0.2, tail + 0.2);
    CHECK(accepted.ok);
    CHECK(accepted.tracks == 1); // ← 回执按写集;按计算集数会得 3
    // 等在途作业跑完再发下一发(否则下面那次会被 busy 挡回,红在无关的地方)。
    for (int waited = 0; waited < 20000; waited += 50)
    {
        MonoMultiRig::pump(50);
        if (!r.out.analysisRunning() && !r.out.runtime().analysisRunning)
        {
            break;
        }
    }
    REQUIRE_FALSE(r.out.analysisRunning());

    // ② 与覆盖完全不交 ⇒ §1.6 拒绝态 {ok:false, affected:{0,0,0}}。
    const double beyond = win1.endS + 5.0;
    const auto rejected = r.out.startAnalysis(0, beyond, beyond + 2.0);
    CHECK_FALSE(rejected.ok);
    CHECK(rejected.tracks == 0);
    CHECK(rejected.intervals == 0);
    CHECK(rejected.manualKept == 0);
}

// ===========================================================================
// [SL-399 R2] H4:不参与自动声像的轨 —— 锚取**写回窗**起点所在的段
//
// 病根(claude 复审① / deepseek 复审①,H1/H2/H3 与页面级 ⑩ 全没覆盖到的那一格):
// 「计算窗 = 整条已采集时间线」让 `cfg.rangeStartSample` **恒为 0**,而 `startAnalysis` 里
// 给 `tc.currentPan` 取段锚的那一段读的正是它 ⇒ 锚恒解析成「整轨首段」。对**参与自动声像**
// 的轨这是对的(锚只做连续性种子,值由整条时间线解出来,H1 钉着);但对**不参与**的轨,
// `AutoAssign` 的 `!participateInAutoPan` 分支直接把 `currentPan` 当结果写回(AutoAssign.cpp
// 的分类段),**锚就是写回值** —— 于是「保持这条轨原来那一份」变成了「保持整轨首段那一份」:
// 对一条 pan 随时间变化的 `!participate` 轨做中段「恢复自动」,写回去的是首段的 pan。
//
// 修法与判据:锚按该轨此刻的 `tc.participateInAutoPan` 与冻结位分两种(冻结那一路取参数面,
// 与本格无关);不参与 ⇒ 取**写回窗起点**(`startAnalysis` 的局部量 `applyStartSample` =
// `applyFirstHop × hopSamples`,该窗随后随作业对象走)所在的段。
//
// 反向验证 **D6**:把 `rangeT0` 改回恒取 `cfg.rangeStartSample` ⇒ 本格红在
// `CHECK(after->pan == seg2.pan)`(实得首段的 pan);复原后绿。
// ===========================================================================
TEST_CASE("HOST SL-399 H4:!participate 轨的锚取写回窗起点(窄 scope 恢复该段原值,不是首段的)",
          "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 4.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    const int ch = 1;
    const auto onlyCh = static_cast<std::uint16_t>(1u << (ch - 1));

    // 前置①:该轨**不参与自动声像**。两位成对写 —— 只写 `participateAutoPan` 而不置
    // `participateAutoPanSet`,读方按 [J83] 的默认档仍判「参与」,整格会退化成 H1 的重复。
    {
        auto& c = r.out.runtime().channels[static_cast<std::size_t>(ch - 1)];
        c.participateAutoPanSet = true;
        c.participateAutoPan = false;
        REQUIRE_FALSE(c.participatesInAutoPan()); // 前置:设置真的生效
    }

    // 打底:前半段分两截各分析一次 ⇒ 该轨拿到**多段**表(H2 的既有手法;单次全范围分析在
    // 本机台上通常只产出一段)。
    const double mid = win.startS + (win.endS - win.startS) * 0.5;
    const double aS = win.startS + (mid - win.startS) * 0.5;
    REQUIRE(r.runAnalysisIn(win.startS, aS, /*clearManual=*/false));
    REQUIRE(r.runAnalysisIn(aS, mid, /*clearManual=*/false));

    // 两段都写成**手动值**再解锁:`set_values` 的后置是 origin=user_edited ∧ locked=true,
    // 用 `set_locked` 摘锁 —— 于是两段 pan 必然不同,且都落在 clearManual 的清除面内
    // (锁定段免疫,不摘锁的话第二段根本不会被本次产出取代,本格就测不到东西)。
    constexpr float kPanSeg1 = -75.0f;
    constexpr float kPanSeg2 = 45.0f;
    {
        const auto seeded = segmentsOfTrack(r.out, ch);
        REQUIRE(seeded.size() >= 2); // 前置:真有两段可改(否则下面的 segIdx 会 BadArg)
        for (int i = 0; i < 2; ++i)
        {
            scvb::state::SegmentEditArgs sv;
            sv.op = scvb::state::SegmentEditOp::SetValues;
            sv.segIdx = i;
            sv.hasPan = true;
            sv.pan = (i == 0) ? kPanSeg1 : kPanSeg2;
            REQUIRE(r.out.editSegment(ch - 1, sv) == scvb::state::SegmentEditResult::Ok);
            scvb::state::SegmentEditArgs ul;
            ul.op = scvb::state::SegmentEditOp::SetLocked;
            ul.segIdx = i;
            ul.locked = false;
            REQUIRE(r.out.editSegment(ch - 1, ul) == scvb::state::SegmentEditResult::Ok);
        }
    }
    const auto segsBefore = segmentsOfTrack(r.out, ch);
    REQUIRE(segsBefore.size() >= 2);
    const scvb::state::Segment seg1 = segsBefore[0];
    const scvb::state::Segment seg2 = segsBefore[1];
    REQUIRE_FALSE(scvb::state::segmentLocked(seg1.flags)); // 前置:两段都已解锁
    REQUIRE_FALSE(scvb::state::segmentLocked(seg2.flags));
    // ★ 正证据:两段 pan 真的不同。没有它,「写回后 == seg2.pan」在「两段同值」时恒真 ——
    // 而那正是本格要分辨的那件事(锚取首段还是取写回段)。
    REQUIRE(seg1.pan != seg2.pan);

    // 对**第二段**做窄 scope「恢复自动」:clearManual ⇒ 该段(未锁定、在写回窗内)被本次产出取代。
    const double s2t0 = static_cast<double>(seg2.t0) / kSr;
    const double s2t1 = static_cast<double>(seg2.t1) / kSr;
    REQUIRE(r.runAnalysisMasked(onlyCh, s2t0, s2t1, /*clearManual=*/true));

    // ★ H4:该段 pan 逐位等于**它原来那一份**(不是首段的)。
    const auto segsAfter = segmentsOfTrack(r.out, ch);
    const auto* after = segmentAt(segsAfter, (s2t0 + s2t1) * 0.5);
    // 用 REQUIRE:失败就中止(否则下面解引用空指针,红成崩溃而不是断言)。
    REQUIRE(after != nullptr);
    INFO("H4 seg1.pan = " << seg1.pan << " / seg2.pan = " << seg2.pan << ";写回后该段 pan = " << after->pan);
    CHECK(after->pan == seg2.pan); // ← D6(锚恒取计算窗起点)时这一格红:实得 seg1 那一份

    // 反向对照:首段仍在(它整段落在写回窗外,本次分析碰不到它)。
    // 少了这一条,「锚取首段」的失效形态可能被读成「首段被删了」。
    CHECK(segmentAt(segsAfter, static_cast<double>(seg1.t0) / kSr + 0.05) != nullptr);
}

// ===========================================================================
// [SL-399 R16] H5 / H5b:写回窗内的段表 == **全量分析在该窗内的样子**(裁定 b″ 逐字)
//
// 病根(deepseek 复审第 3 轮【重要】①):`applyAnalysisSegments` 开头那道
// `if (src.empty()) continue;` 是改造前「scope 内无产出 ⇒ 该轨一个字节不动」的逃生口。
// 计算窗放宽到整条时间线之后,`src` 覆盖整条 ⇒ 只要该轨在**别处**有一句人声它就非空 ⇒
// 这道 continue 走不到:与写回窗相交的既有 auto 段被 `kept` 排除、而窗内又没有产出要补
// ⇒ **净效果是删除**。改造前那一发是 no-op。
//
// 裁定:**b″ 逐字** —— 窗内的段表就该等于全量分析在该窗内的样子;全量分析在窗内没有段,
// 窗内就不该留着旧段。所以代码**不改**(那是行为错的反面:改造前的 no-op 才是「按钮写着
// 重新识别、却什么都不做」),本卡补的是「记账 + 判据」这两半:
//   · `:3746` 那句注释改成实情(它今天只挡「整条时间线零段」的轨)+ 指路 H5/H5b 与 SL-410;
//   · **H5**(本用例):窗内无产出 ⇒ 该段被清、**其余段逐字节不变**(后半句同时钉
//     「写回只落选区」这一条本卡主判据);
//   · **H5b**:窗落在那两段之间的**精确静音间隙**上(全量分析在窗内本来就没有段)
//     ⇒ 段表逐字节不变 —— 对照格,证明 H5 的红是「窗内无产出」造成的,不是「随便什么
//     窄 scope 都会删段」。
//
// 反向验证 **D8**:把「裁完窗内无产出 ⇒ continue」的守卫注进裁剪循环**之前** ⇒ H5 红在
// `CHECK(stillThere.empty())`(S 仍在);H5b 照绿(它那一路本来就不该有产出)。复原后绿。
//
// ⚠ 素材**必须**用 SL-391 那套分级爆发,不能用机台默认 `capture()`:后者的 427ms 间隙经
// padding(120+200)只剩 107ms < mergeGap(150),三档 min_segment 都会被并成一段 ⇒
// T50 与 T500 逐字节相同 ⇒ 第 ③ 步找不到 S,只能 `REQUIRE(false)`(这是从 SL-391 头注的
// 实测推出来的,本用例没有跑过默认素材那一版)。分级爆发才有「T50 有、T500 没有」的段。素材
// 配方与理由逐字见
// `HOST SL391` 的头注,这里只抄配方(不抄论证)。
// ===========================================================================
TEST_CASE("HOST SL-399 H5:写回窗内全量分析没有段 ⇒ 窗内陈旧 auto 段被清掉(只动选区)", "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // ---- 分级爆发素材(配方同 SL-391;理由见本用例头注)------------------------
    r.runBlocks(240, 0.0f); // 采集**关闭**下空跑:衰掉 IIR / hop 累加器里的残余能量(判例同 SL-391)
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f);
    for (const int blocks : {3, 8, 20, 45, 80})
    {
        r.runBlocks(blocks, 0.5f);
        r.runBlocks(60, 0.0f);
    }
    r.pump(400);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    static constexpr int ch = kTestChannel; // static:lambda 里不必捕获(clang -Wunused-lambda-capture)
    const auto onlyCh = static_cast<std::uint16_t>(1u << (ch - 1));

    // 全量重分析一趟,同时把 min_segment 档写进 runtime(写法同 SL-391 的 countAt:
    // 这里钉的是 `startAnalysis` 读不读这个字段,不走桥)。
    const auto analyzeAll = [&r, &win](int minSegmentMs) {
        r.out.runtime().segmentationMinSegmentMs = minSegmentMs;
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
        return segmentsOfTrack(r.out, ch);
    };

    // ①② 两档全量:50ms 切得细、500ms 只留长句
    const auto t50 = analyzeAll(50);
    const auto t500 = analyzeAll(500);
    UNSCOPED_INFO("H5 段数:50ms = " << t50.size() << ";500ms = " << t500.size());
    REQUIRE(t50.size() >= 2u); // 前提:至少两段,否则第 ③ 步无从谈起
    REQUIRE_FALSE(t500.empty());

    // ③ 找 S:T50 里一条 **auto 未锁定**段,T500 中**没有任何段**与它相交
    //    (auto 未锁定 = clearManual:false 档下会被本次产出取代的那一类;用户段/锁定段免疫)。
    const auto intersects = [](const scvb::state::Segment& a, const scvb::state::Segment& b) {
        return a.t0 < b.t1 && b.t0 < a.t1;
    };
    bool found = false;
    scvb::state::Segment sSeg;
    for (const auto& x : t50)
    {
        if (scvb::state::segmentOrigin(x.flags) != scvb::state::SegmentOrigin::Auto ||
            scvb::state::segmentLocked(x.flags))
        {
            continue;
        }
        bool hit = false;
        for (const auto& y : t500)
        {
            if (intersects(x, y))
            {
                hit = true;
                break;
            }
        }
        if (!hit)
        {
            sSeg = x;
            found = true;
            break;
        }
    }
    if (!found)
    {
        // 红的时候要能读出「为什么没找到」,而不是只有一句 REQUIRE(false)。
        std::string dump = "T50";
        for (const auto& x : t50)
        {
            dump += " [" + std::to_string(x.t0) + "," + std::to_string(x.t1) + ")";
        }
        dump += " | T500";
        for (const auto& y : t500)
        {
            dump += " [" + std::to_string(y.t0) + "," + std::to_string(y.t1) + ")";
        }
        UNSCOPED_INFO("H5 前提:找不到「T50 有、T500 无」的 auto 段。" << dump);
        REQUIRE(found);
    }
    UNSCOPED_INFO("H5 选中 S = [" << sSeg.t0 << "," << sSeg.t1 << ") 采样;T50 共 " << t50.size() << " 段");

    // ④ 复位:50 档再全量一次 ⇒ 段表必须逐字节回到 T50
    //    (否则第 ⑥ 步的「其余段不变」就没有基准可比 —— 那是前置,不是判据)。
    const auto t50b = analyzeAll(50);
    REQUIRE(sameSegments(t50b, t50));

    // ⑤ 回到 500 档,对 S 的区间做窄 scope 重识别(clearManual:false ⇒ 只碰 auto 未锁定段)
    r.out.runtime().segmentationMinSegmentMs = 500;
    const double s0 = static_cast<double>(sSeg.t0) / kSr;
    const double s1 = static_cast<double>(sSeg.t1) / kSr;
    REQUIRE(r.runAnalysisMasked(onlyCh, s0, s1, /*clearManual=*/false));

    // ⑥ ★ H5:窗内没有段了(S 被清掉),且**只**少了 S
    const auto after = segmentsOfTrack(r.out, ch);
    std::vector<scvb::state::Segment> stillThere;
    for (const auto& x : after)
    {
        if (intersects(x, sSeg))
        {
            stillThere.push_back(x);
        }
    }
    UNSCOPED_INFO("H5 写回后:窗内段数 = " << stillThere.size() << ";该轨 " << t50.size() << " 段 → " << after.size()
                                          << " 段");
    CHECK(stillThere.empty()); // ← D8(裁完窗内无产出 ⇒ continue)时这一格红:S 仍在

    // 其余段逐字节不变(T50 去掉 S 就是期望表)—— 这一条同时钉本卡主判据「写回只落选区」。
    std::vector<scvb::state::Segment> expected;
    for (const auto& x : t50)
    {
        if (!(x.t0 == sSeg.t0 && x.t1 == sSeg.t1))
        {
            expected.push_back(x);
        }
    }
    CHECK(sameSegments(after, expected));

    // ---- H5b:对照格 —— 窗落在**精确静音间隙**上 ⇒ 段表逐字节不变 ---------------
    // 复位到 50 档、重算一次(上一次写回已经改过段表),再挑相邻两段之间的真间隙。
    const auto t50c = analyzeAll(50);
    REQUIRE(t50c.size() >= 2u);
    double gap0 = 0.0;
    double gap1 = 0.0;
    bool gapFound = false;
    for (std::size_t i = 0; i + 1 < t50c.size(); ++i)
    {
        if (t50c[i + 1].t0 > t50c[i].t1)
        {
            gap0 = static_cast<double>(t50c[i].t1) / kSr;
            gap1 = static_cast<double>(t50c[i + 1].t0) / kSr;
            // 窄于两个 hop 的间隙会被 `analyzeHopWindow` 判空窗(向内取整)⇒ 那一发是拒绝态,
            // 落不到本格要测的路径上 —— 挑一个宽得够的(本素材的间隙 ≈ 320ms)。
            gapFound = (gap1 - gap0) >= 0.020;
            if (gapFound)
            {
                break;
            }
        }
    }
    UNSCOPED_INFO("H5b 选中的静音间隙 = [" << gap0 << ", " << gap1 << ") 秒");
    REQUIRE(gapFound);
    REQUIRE(r.runAnalysisMasked(onlyCh, gap0, gap1, /*clearManual=*/false));
    // ★ H5b:段表逐字节不变(全量分析在这个窗里本来就没有段 ⇒ b″ 下没有任何东西该动)。
    CHECK(sameSegments(segmentsOfTrack(r.out, ch), t50c));
}

// ===========================================================================
// [SL-399 R22] H5c:`clearManual=true` 档下,窗内**未锁定的手编段**会被清、锁定段留下
//
// 病根(两家复审第 4 轮【重要】①):R16 那句记账写「用户段/锁定段照旧免疫」,而 `kept` 的判据是
//   `isUser = isLocked || (!clearManual && origin != Auto)`
// —— `clearManual=true`(「重新识别(含手动段)」,`tab-wave.js` 的选区重识别与检查器的
// 「恢复自动」都走这一档)下 `isUser` **退化成 `isLocked`**:只有锁定段免疫。这是 §1.6 的
// **既有语义**(与本卡无关),但与 R16 新放开的「窗内无产出 ⇒ 窗内清空」叠加之后多出一个
// 组合:**窗内有未锁定的手编段 + 全量分析在窗内无产出 + `clearManual=true`**
// ⇒ 手编段被清掉且**无替代**(改造前那一发是 no-op)。H5/H5b 都用 `clearManual=false`,
// 量不到这一档 —— 本格就是补它,同时把「用户可见文案要准」那半落到 CHANGELOG 上。
//
// 素材与选法同 H5;按裁定的 fallback 取 T50 里**相邻两条**都不与 T500 相交的段作 S1/S2
// (H5 那条 S 在自己的窗内没有邻居,构不出「窗内一条未锁手编段 + 一条锁定段」)。
//   · S1 → `set_values`(后置 origin=user_edited ∧ locked=true)再 `set_locked(false)`
//     ⇒ **未锁定的手编段**;
//   · S2 → `set_values`(locked 保持 true)⇒ **锁定段**。
// 窗 = [S1.t0, S2.t1),该窗内全量分析(500 档)一个段都没有。
//
// 删除式 **D9**:把 `isUser` 改成 `isLocked || segmentOrigin(sg.flags) != Auto`(忽略
// `clearManual`)⇒ S1 被当用户段保留 ⇒ 本格红在「S1 不在了」那一条。复原后绿;
// H5/H5b 不受影响(它们跑的是 auto 段那一档)。
// ===========================================================================
TEST_CASE("HOST SL-399 H5c:clearManual 档下窗内未锁手编段被清、锁定段逐字节留下", "[host][t37][analyze][SL399]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 素材:配方同 SL-391 / H5(理由见 H5 头注 —— 默认 `capture()` 三档会并成一段)。
    r.runBlocks(240, 0.0f);
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f);
    for (const int blocks : {3, 8, 20, 45, 80})
    {
        r.runBlocks(blocks, 0.5f);
        r.runBlocks(60, 0.0f);
    }
    r.pump(400);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    static constexpr int ch = kTestChannel; // static:lambda 里不必捕获(clang -Wunused-lambda-capture)
    const auto onlyCh = static_cast<std::uint16_t>(1u << (ch - 1));

    const auto analyzeAll = [&r, &win](int minSegmentMs) {
        r.out.runtime().segmentationMinSegmentMs = minSegmentMs;
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
        return segmentsOfTrack(r.out, ch);
    };

    const auto t50 = analyzeAll(50);
    const auto t500 = analyzeAll(500);
    REQUIRE(t50.size() >= 2u);
    REQUIRE_FALSE(t500.empty());

    // 找相邻一对 S1/S2,使**整个窗** [S1.t0, S2.t1) 与 T500 的任何段都不相交
    // (只要求 S1、S2 各自不相交还不够:两条之间的间隙里可能压着一条 T500 段)。
    const auto intersects = [](std::int64_t a0, std::int64_t a1, std::int64_t b0, std::int64_t b1) {
        return a0 < b1 && b0 < a1;
    };
    std::size_t pairIdx = t50.size(); // 哨兵:≥ size = 没找到
    for (std::size_t i = 0; i + 1 < t50.size(); ++i)
    {
        bool hit = false;
        for (const auto& y : t500)
        {
            if (intersects(t50[i].t0, t50[i + 1].t1, y.t0, y.t1))
            {
                hit = true;
                break;
            }
        }
        if (!hit)
        {
            pairIdx = i;
            break;
        }
    }
    if (pairIdx >= t50.size())
    {
        std::string dump = "T50";
        for (const auto& x : t50)
        {
            dump += " [" + std::to_string(x.t0) + "," + std::to_string(x.t1) + ")";
        }
        dump += " | T500";
        for (const auto& y : t500)
        {
            dump += " [" + std::to_string(y.t0) + "," + std::to_string(y.t1) + ")";
        }
        UNSCOPED_INFO("H5c 前提:找不到「相邻两条 + 整窗都不与 T500 相交」的一对。" << dump);
        REQUIRE(pairIdx < t50.size());
    }
    const scvb::state::Segment s1 = t50[pairIdx];
    const scvb::state::Segment s2 = t50[pairIdx + 1];
    UNSCOPED_INFO("H5c S1 = [" << s1.t0 << "," << s1.t1 << ") 采样,S2 = [" << s2.t0 << "," << s2.t1 << ") 采样;T50 共 "
                               << t50.size() << " 段 / T500 共 " << t500.size() << " 段");

    // ⚠ 前置:②那一档刚把段表**整个换成了 T500**,而下面要编辑的是 **T50** 的段 ——
    // 先复位回 50 档并断它逐字节等于 T50,否则 `pairIdx` 指的是另一张表的下标
    // (第一版漏了这一步:`segmentAt` 在那张 T500 表上找不到 S1)。写法同 H5 的第 ④ 步。
    const auto t50r = analyzeAll(50);
    REQUIRE(sameSegments(t50r, t50));

    // 造形态:S1 = 未锁定的手编段;S2 = 锁定段(set_values 的后置已是 locked=true)。
    {
        scvb::state::SegmentEditArgs sv;
        sv.op = scvb::state::SegmentEditOp::SetValues;
        sv.segIdx = static_cast<int>(pairIdx);
        sv.hasPan = true;
        sv.pan = -70.0f;
        REQUIRE(r.out.editSegment(ch - 1, sv) == scvb::state::SegmentEditResult::Ok);
        scvb::state::SegmentEditArgs lk;
        lk.op = scvb::state::SegmentEditOp::SetLocked;
        lk.segIdx = static_cast<int>(pairIdx);
        lk.locked = false; // S1:摘锁
        REQUIRE(r.out.editSegment(ch - 1, lk) == scvb::state::SegmentEditResult::Ok);

        sv.segIdx = static_cast<int>(pairIdx + 1);
        sv.pan = 70.0f;
        REQUIRE(r.out.editSegment(ch - 1, sv) == scvb::state::SegmentEditResult::Ok);
        lk.segIdx = static_cast<int>(pairIdx + 1);
        lk.locked = true; // S2:显式钉住锁(set_values 已经是 true,这里不靠隐式后置)
        REQUIRE(r.out.editSegment(ch - 1, lk) == scvb::state::SegmentEditResult::Ok);
    }

    // 前置:两条段的 origin/locked 形态真如所设(否则本格测的是别的东西)。
    const auto edited = segmentsOfTrack(r.out, ch);
    const auto* e1 = segmentAt(edited, static_cast<double>(s1.t0 + s1.t1) * 0.5 / kSr);
    const auto* e2 = segmentAt(edited, static_cast<double>(s2.t0 + s2.t1) * 0.5 / kSr);
    REQUIRE(e1 != nullptr);
    REQUIRE(e2 != nullptr);
    REQUIRE(scvb::state::segmentOrigin(e1->flags) == scvb::state::SegmentOrigin::UserEdited);
    REQUIRE_FALSE(scvb::state::segmentLocked(e1->flags));
    REQUIRE(scvb::state::segmentOrigin(e2->flags) == scvb::state::SegmentOrigin::UserEdited);
    REQUIRE(scvb::state::segmentLocked(e2->flags));
    const scvb::state::Segment e2Copy = *e2;

    // ★ H5c:500 档 + 整窗重识别(**clearManual=true** —— 就是「重新识别(含手动段)」那一档)
    r.out.runtime().segmentationMinSegmentMs = 500;
    const double w0 = static_cast<double>(s1.t0) / kSr;
    const double w1 = static_cast<double>(s2.t1) / kSr;
    REQUIRE(r.runAnalysisMasked(onlyCh, w0, w1, /*clearManual=*/true));

    const auto after = segmentsOfTrack(r.out, ch);
    const auto* a1 = segmentAt(after, static_cast<double>(s1.t0 + s1.t1) * 0.5 / kSr);
    const auto* a2 = segmentAt(after, static_cast<double>(s2.t0 + s2.t1) * 0.5 / kSr);
    UNSCOPED_INFO("H5c 写回后:该轨 " << edited.size() << " 段 → " << after.size() << " 段;S1 处 "
                                     << (a1 == nullptr ? "无段" : "仍有段") << ",S2 处 "
                                     << (a2 == nullptr ? "无段" : "仍有段"));
    // S1(未锁定的手编段)被清掉 —— ← D9 时这一格红
    CHECK(a1 == nullptr);
    // S2(锁定段)逐字节留下
    REQUIRE(a2 != nullptr);
    CHECK(a2->t0 == e2Copy.t0);
    CHECK(a2->t1 == e2Copy.t1);
    CHECK(a2->pan == e2Copy.pan);
    CHECK(a2->volDb == e2Copy.volDb);
    CHECK(a2->flags == e2Copy.flags);
    // 其余段逐字节不变(期望 = 编辑后的表去掉 S1)
    std::vector<scvb::state::Segment> expected;
    for (const auto& x : edited)
    {
        if (!(x.t0 == s1.t0 && x.t1 == s1.t1))
        {
            expected.push_back(x);
        }
    }
    CHECK(sameSegments(after, expected));
}

// ---------------------------------------------------------------------------
// [SL-414] HOST:MIN SEG 兜底落 `applyAnalysisSegments`(真 startAnalysis 路径)。
//
// 定谳(见 tests/core/test_sl414_min_segment.cpp 头注;真源 = masterPlan 02 §3.4 步骤 5,
// commit 8829bf4):跨轨交叠(> minGlobalInterval 150ms)切出的独立区间让段表出现
// < MIN SEG 的段;兜底在 `applyAnalysisSegments` 的 clash 过滤之后、写回窗裁剪之前,
// 对幸存新段按「时间相接」并入。
//
// 素材(rig 三轨同步馈入管不了逐轨起停,这里自写馈入循环,只喂 ch1/ch2,ch3 静音保活):
//   · A(ch1)先独响 ~8.0s;
//   · 双响 ~224ms(21 块 × 10.67ms —— 交叠区;块栅 + IIR 残余 ⇒ 与理想 210ms 差 ±1 hop,
//     断言不钉这个数,只钉「交叠 ≥ 150ms 切得出独立区间」的后果);
//   · B(ch2)再独响 ~44.8s。
// 交叠区独立区间让 A、B 各得一条 < 2000ms 的段 —— 修前段表形态;兜底后:
//   A 的短段与前段相接 ⇒ 并入前段;B 的短段与后段相接 ⇒ 并入后段。
//
// 删除式(裁定 ②):去掉 `applyAnalysisSegments` 里的 `mergeShortAutoSegments` 调用
//   ⇒ (a) 红在「无 < 2000ms 的 auto 段」两条 CHECK_FALSE 上(210ms 段原样写回)。
TEST_CASE("HOST SL414:两轨交叠 210ms + MIN SEG=2000 重分析 → 段表无 < 2000ms 的 auto 段",
          "[host][analyze][segmentation][SL414]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // SL391 同款:冲 K 加权 IIR / hop 累加器的残余能量,再开采集(理由逐字见其头注)。
    r.runBlocks(240, 0.0f);
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f);

    // 双轨异步馈入:ch1 = A、ch2 = B、ch3 静音保活(心跳靠 processBlock 恒跑)。
    const auto feedPair = [&](bool aOn, bool bOn, int blocks) {
        for (int b = 0; b < blocks; ++b)
        {
            r.outBuf.clear();
            Rig::fillSine(r.inBuf, aOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(0)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, bOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(1)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(2)]->processBlock(r.inBuf, r.midi);
            r.out.processBlock(r.outBuf, r.midi);
            if (r.ph.playing)
            {
                r.ph.timeSamples += kBlock;
            }
            if ((b % 4) == 3)
            {
                MonoMultiRig::pump(8);
            }
        }
    };

    feedPair(true, false, 750); // A 独响 ~8.0s
    feedPair(true, true, 21); // 双响 ~224ms:交叠区
    feedPair(false, true, 4200); // B 独响 ~44.8s
    r.pump(400);

    // 窗取 **ch2(B)** 的覆盖区:B 比 A 晚结束,窗口必须盖住两轨的素材
    // (coverageWindow 的头注:某轨单独起停时要显式传 ch,别默认 ch1 还成立)。
    const auto win = r.coverageWindow(2);
    REQUIRE(win.endS > win.startS);

    r.out.runtime().segmentationMinSegmentMs = 2000;
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));

    const auto segsA = segmentsOfTrack(r.out, 1);
    const auto segsB = segmentsOfTrack(r.out, 2);
    REQUIRE_FALSE(segsA.empty());
    REQUIRE_FALSE(segsB.empty());
    // [SL-414 第 2 推] 裁定 4(a):这一格只钉 **auto** 段 —— 手动段(段表里的 E/C 角标 =
    // `user_edited` / `user_created` / `locked`)不参与兜底,它短是合法的。A20 的前提逐字
    // 就是「带 E/C 角标的手动段不算」;不过滤的话,一条合法的短手动段会被读成兜底失效。
    const auto isAuto = [](const scvb::state::Segment& s) {
        return scvb::state::segmentOrigin(s.flags) == scvb::state::SegmentOrigin::Auto;
    };
    const auto minLenMsOf = [&](const std::vector<scvb::state::Segment>& segs) {
        std::int64_t m = -1;
        for (const auto& s : segs)
        {
            if (!isAuto(s))
            {
                continue;
            }
            if (m < 0 || s.t1 - s.t0 < m)
            {
                m = s.t1 - s.t0;
            }
        }
        return m < 0 ? -1.0 : static_cast<double>(m) / kSr * 1000.0;
    };
    const auto autoCountOf = [&](const std::vector<scvb::state::Segment>& segs) {
        int n = 0;
        for (const auto& s : segs)
        {
            n += isAuto(s) ? 1 : 0;
        }
        return n;
    };
    UNSCOPED_INFO("SL414-A 段数 " << segsA.size() << "(auto " << autoCountOf(segsA) << "),最短 auto "
                                  << minLenMsOf(segsA) << "ms;SL414-B 段数 " << segsB.size() << "(auto "
                                  << autoCountOf(segsB) << "),最短 auto " << minLenMsOf(segsB) << "ms");
    // 前提:过滤之后还剩 auto 段 —— 否则下面两个循环一条断言都不跑,本格退化成恒绿。
    REQUIRE(autoCountOf(segsA) > 0);
    REQUIRE(autoCountOf(segsB) > 0);
    const std::int64_t minLenSamples = static_cast<std::int64_t>(2000.0 * kSr / 1000.0);
    for (const auto& s : segsA)
    {
        if (!isAuto(s))
        {
            continue;
        }
        CHECK(s.t1 - s.t0 >= minLenSamples); // ← 删除式落点:去掉 applyAnalysisSegments 的调用即红
    }
    for (const auto& s : segsB)
    {
        if (!isAuto(s))
        {
            continue;
        }
        CHECK(s.t1 - s.t0 >= minLenSamples);
    }
}

// ---------------------------------------------------------------------------
// [SL-414] HOST (b):交叠区里预置**用户段** ⇒ 重分析后该轨长 auto 段仍在、用户段原样。
//
// 钉的是落点顺序(clash 过滤 → 兜底):与用户段重叠的短新段先被 clash 过滤整条落选,
// 留下的空档让两侧幸存段**不相接** ⇒ 兜底不并 ⇒ 并出来的长段根本不存在,也就不会
// 拖着用户段一起被丢(#261 首轮 Claude-A【重要】②:若在管线里先并,修前「丢 210ms
// 那条」会升级成「丢并出来的整条」)。预置手法:先按 MIN SEG=50 跑一遍(210ms 段在
// 50 档合法在场),对那条短 auto 段做两次 MoveBoundary 把它收成中段 —— 编辑置
// origin=user_edited+locked(SegmentEdit.cpp:103),且 MoveBoundary 会把**相邻**段
// 收缩(相接),所以收完就是「长 auto 段 + 用户段」两张相邻表。
TEST_CASE("HOST SL414 (b):交叠区预置用户段 → 重分析后长 auto 段仍在、用户段原样",
          "[host][analyze][segmentation][SL414]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    r.runBlocks(240, 0.0f);
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f);

    const auto feedPair = [&](bool aOn, bool bOn, int blocks) {
        for (int b = 0; b < blocks; ++b)
        {
            r.outBuf.clear();
            Rig::fillSine(r.inBuf, aOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(0)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, bOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(1)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(2)]->processBlock(r.inBuf, r.midi);
            r.out.processBlock(r.outBuf, r.midi);
            if (r.ph.playing)
            {
                r.ph.timeSamples += kBlock;
            }
            if ((b % 4) == 3)
            {
                MonoMultiRig::pump(8);
            }
        }
    };

    feedPair(true, false, 750);
    feedPair(true, true, 21);
    feedPair(false, true, 4200);
    r.pump(400);

    const auto win = r.coverageWindow(2);
    REQUIRE(win.endS > win.startS);

    // 第一遍 MIN SEG=50:交叠区短段合法在场,拿它改形成用户段。
    r.out.runtime().segmentationMinSegmentMs = 50;
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
    auto segsA = segmentsOfTrack(r.out, 1);
    REQUIRE(segsA.size() >= 2);
    int shortIdx = -1;
    for (int i = 0; i < static_cast<int>(segsA.size()); ++i)
    {
        if (segsA[static_cast<std::size_t>(i)].t1 - segsA[static_cast<std::size_t>(i)].t0 <
            static_cast<std::int64_t>(2000.0 * kSr / 1000.0))
        {
            shortIdx = i;
            break;
        }
    }
    REQUIRE(shortIdx >= 0); // 前提:交叠区短段在场(不然素材/窗口就错了)

    // 两次 MoveBoundary 把短段收成中段(origin → user_edited+locked):各收 1/4 长度。
    const auto shortSeg = segsA[static_cast<std::size_t>(shortIdx)];
    const std::int64_t quarter = (shortSeg.t1 - shortSeg.t0) / 4;
    {
        scvb::state::SegmentEditArgs args;
        args.op = scvb::state::SegmentEditOp::MoveBoundary;
        args.segIdx = shortIdx;
        args.edgeIsT0 = true;
        args.tSamples = shortSeg.t0 + quarter;
        REQUIRE(r.out.editSegment(0, args) == scvb::state::SegmentEditResult::Ok);
    }
    {
        scvb::state::SegmentEditArgs args;
        args.op = scvb::state::SegmentEditOp::MoveBoundary;
        args.segIdx = shortIdx;
        args.edgeIsT0 = false;
        args.tSamples = shortSeg.t1 - quarter;
        REQUIRE(r.out.editSegment(0, args) == scvb::state::SegmentEditResult::Ok);
    }
    segsA = segmentsOfTrack(r.out, 1);
    const auto userSeg = segsA[static_cast<std::size_t>(shortIdx)];
    REQUIRE(scvb::state::segmentOrigin(userSeg.flags) == scvb::state::SegmentOrigin::UserEdited);

    // 第二遍:MIN SEG=2000 重分析(clearManual=false —— 用户段免疫)。
    r.out.runtime().segmentationMinSegmentMs = 2000;
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));

    const auto after = segmentsOfTrack(r.out, 1);
    // 用户段原样(逐字节)。
    bool userIntact = false;
    for (const auto& s : after)
    {
        if (s.t0 == userSeg.t0 && s.t1 == userSeg.t1 && s.flags == userSeg.flags)
        {
            userIntact = true;
        }
    }
    CHECK(userIntact);
    // 长 auto 段仍在:表里至少一条 auto 段、且长度 ≥ 2000ms。
    // ← 删除式(顺序面):若把兜底挪回 clash 过滤**之前**(管线里先并),长段会拖着
    //   用户段一起 clash 整条落选,本格红在「无 auto 段」上。
    bool hasLongAuto = false;
    const std::int64_t longLenSamples = static_cast<std::int64_t>(2000.0 * kSr / 1000.0);
    for (const auto& s : after)
    {
        if (scvb::state::segmentOrigin(s.flags) == scvb::state::SegmentOrigin::Auto && s.t1 - s.t0 >= longLenSamples)
        {
            hasLongAuto = true;
            // ★ 边界钉死([SL-414 第 2 推] 裁定 4(b)):「有长 auto 段」太松 —— 长段若被兜底
            // **并过用户段**(t1 被改写越过 `userSeg.t0`,或 t0 被提前越过 `userSeg.t1`),
            // 上面那条照样绿。长 auto 段必须整体落在用户段的**一侧**。
            // 本 rig 的 ch1 是「A 独响 → 交叠 → 静默」,长段恒在用户段**左侧** ⇒ 判据取
            // `t1 <= userSeg.t0`(用户段的屏障语义见 Segmentation.h 头注)。
            UNSCOPED_INFO("SL414-(b) 长 auto 段 [" << s.t0 << "," << s.t1 << ") 采样;用户段 [" << userSeg.t0 << ","
                                                   << userSeg.t1 << ") 采样");
            CHECK(s.t1 <= userSeg.t0);
        }
    }
    CHECK(hasLongAuto);
}

// ---------------------------------------------------------------------------
// [SL-414] HOST (c):**带写回窗**的形态 —— 窗边残段照旧留下,值仍是它自己的。
//
// 为什么必须补这一格(#261 第 2 轮两家共同指出「没有一格覆盖带写回窗的形态」):(a)(b) 的
// 写回窗都等于**整条覆盖区**,裁剪是恒等变换 ⇒ 「兜底跑在裁剪**之前**」这条语序在两格里
// 照不出来。裁定 1 改的正是这一处(真源 = masterPlan 02 §3.4 步骤 5,commit 8829bf4):
// `survivors` 存**原始几何**、裁剪挪到组 `next` 落笔那一步,clash 判据继续用裁剪几何。
// 反过来(存裁剪几何)语序就成了「裁剪 → clash → 兜底」:窗边残段会被并进相接的邻段并
// **改用邻段的 pan/vol** —— SL-399 的不变量「写回窗内段表 == 全量分析在该窗内的样子」
// 被静默动一处。
//
// 素材(同 (a):rig 的三轨是同步馈入的,管不了逐轨起停 —— 自写馈入循环,只喂 ch1/ch2,
// ch3 静音保活):
//   · A(ch1)独响 ~30s;
//   · A+B 双响 ~30s —— 交叠区被 §3.4 步骤 3/4 切成独立区间 ⇒ ch1 那张表是**两条相接、
//     pan/vol 不同**(独唱段居中 vs 双轨分槽)的段;
//   · 覆盖区 ≈ [0, 60s)。
//
// 两趟分析(都用真 startAnalysis 路径):
//   ① MIN SEG=50 + **整条覆盖区**(裁剪恒等)⇒ 段表 = 管线产物原样,拿它定第二趟的窗;
//   ② 窗 = [首段 t1 − 1000ms, 覆盖区右端)、MIN SEG=2000。
// 断言:段表是**两段** ——
//   · [窗起点, 首段 t1):1000ms 的窗边残段**保留**(SL-399 R8 那条账),pan/vol 仍是
//     **首段自己的**(不是第二段那一段的);
//   · [首段 t1, 覆盖区右端):与第一趟逐字节同形。
//
// ⚠ 几何数值按 rig 实际能造出的形状取值(窗起点走 `analyzeHopWindow` 的**向内取整**,
// 残段因此是 ~1000ms 而不是恰好 48000 采样),但两条前提必须成立:残段 **< MIN SEG**
// 且与窗内下一段**相接** —— 否则兜底根本不会碰它,本格就照不出语序。
//
// ⚠ **隐含前提(第 3 轮补注)**:`a2->*` 那四条是**跨两趟、跨 MIN SEG 档**(50 → 2000)的逐字节
// 相等,它成立靠的是「本素材下分段几何与指派值不随 MIN SEG 变化」—— 本素材是**纯正弦、无能量谷**
// ⇒ 谷切分(S1)不介入、区间产物只有 §3.4 的跨轨交叠那两刀,而 ~30s 的两块都远长于 2000ms
// ⇒ MIN SEG 在两档上对这两块的几何与 pan/vol 都没有作用面(VAD 核心那一层也只对 < MIN SEG 的
// core 段生效,这里没有)。这几条断言**不降级**:逐字节相等正是「窗内下一段没被这一趟动到」的
// 证据;将来谷切分口径一动,它们红是**该红**的 —— 红在这里就先看这句前提。
//
// 删除式(裁定 2,必跑):把 `survivors.push_back` 前那两行改回存**裁剪几何**
// (`s.t0Samples = clippedT0; s.t1Samples = clippedT1;`)⇒ 兜底看见的是 1000ms 短段、且与
// 下一段相接 ⇒ 并成一段、值取下一段 ⇒ 本格红在「两段」与「残段 pan/vol 不变」上。
// 注入与复原都要把源文件 mtime 顶到当前,否则 MSBuild 判 up-to-date 拿旧二进制(假绿假红)。
TEST_CASE("HOST SL414 (c):写回窗裁出 1000ms 残段 + MIN SEG=2000 → 残段保留、值不变、表里两段",
          "[host][analyze][segmentation][SL414]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // SL391 同款:冲 K 加权 IIR / hop 累加器的残余能量,再开采集(理由逐字见其头注)。
    r.runBlocks(240, 0.0f);
    r.out.setCaptureEnabled(true);
    r.pump(400);
    r.runBlocks(20, 0.0f);

    const auto feedPair = [&](bool aOn, bool bOn, int blocks) {
        for (int b = 0; b < blocks; ++b)
        {
            r.outBuf.clear();
            Rig::fillSine(r.inBuf, aOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(0)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, bOn ? 0.5f : 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(1)]->processBlock(r.inBuf, r.midi);
            Rig::fillSine(r.inBuf, 0.0f, r.ph.timeSamples);
            r.ins[static_cast<std::size_t>(2)]->processBlock(r.inBuf, r.midi);
            r.out.processBlock(r.outBuf, r.midi);
            if (r.ph.playing)
            {
                r.ph.timeSamples += kBlock;
            }
            if ((b % 4) == 3)
            {
                MonoMultiRig::pump(8);
            }
        }
    };

    feedPair(true, false, 2812); // A 独响 ~30.0s(2812 × 512 = 1_439_744 采样 @48k)
    feedPair(true, true, 2812); // A+B 双响 ~30.0s:交叠区
    r.pump(400);

    const auto win = r.coverageWindow(1); // 该轨(A)的覆盖区
    REQUIRE(win.endS > win.startS);

    const auto dumpOf = [](const std::vector<scvb::state::Segment>& segs) {
        std::string line = "(" + std::to_string(segs.size()) + " 段)";
        for (const auto& s : segs)
        {
            line += " [" + std::to_string(s.t0) + "," + std::to_string(s.t1) +
                    "|len=" + std::to_string(static_cast<double>(s.t1 - s.t0) / kSr * 1000.0) +
                    "ms|pan=" + std::to_string(static_cast<double>(s.pan)) +
                    ",vol=" + std::to_string(static_cast<double>(s.volDb)) + "]";
        }
        return line;
    };

    // ---- 第一趟:MIN SEG=50 + 整条覆盖区(裁剪恒等)---------------------------------
    r.out.runtime().segmentationMinSegmentMs = 50;
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
    const auto base = segmentsOfTrack(r.out, 1);
    UNSCOPED_INFO("SL414-(c) 第一趟 ch1 = " << dumpOf(base));
    // 前提:正是要的形态 —— 两段、相接、pan/vol 不同(否则本格测的不是「残段 vs 邻段」)。
    REQUIRE(base.size() == 2);
    REQUIRE(base[0].t1 == base[1].t0);
    REQUIRE((base[0].pan != base[1].pan || base[0].volDb != base[1].volDb));

    // ---- 第二趟:窗左端切在首段内部 ⇒ 残段 ~1000ms < MIN SEG 2000 -------------------
    const std::int64_t stubSamples = static_cast<std::int64_t>(1000.0 * kSr / 1000.0);
    REQUIRE(base[0].t1 > stubSamples);
    const double cutS = static_cast<double>(base[0].t1 - stubSamples) / kSr; // 向内取整后会略短
    const std::int64_t hopSamples =
        static_cast<std::int64_t>(std::llround(ScvbOutputAudioProcessor::featHopSeconds() * kSr));

    r.out.runtime().segmentationMinSegmentMs = 2000;
    REQUIRE(r.runAnalysisIn(cutS, win.endS, /*clearManual=*/false));
    const auto after = segmentsOfTrack(r.out, 1);
    UNSCOPED_INFO("SL414-(c) 第二趟 ch1 = " << dumpOf(after) << ";窗起点 " << cutS << "s,首段 t1 "
                                            << static_cast<double>(base[0].t1) / kSr << "s");

    const double stubMidS = (cutS + static_cast<double>(base[0].t1) / kSr) * 0.5;
    const double nextMidS = static_cast<double>(base[1].t0 + base[1].t1) * 0.5 / kSr;
    const auto* a1 = segmentAt(after, stubMidS);
    const auto* a2 = segmentAt(after, nextMidS);
    REQUIRE(a1 != nullptr);
    REQUIRE(a2 != nullptr);

    // ★ 两段:残段**没有**被并进相接的下一段。← 删除式落点(存裁剪几何 ⇒ 只剩一段)
    CHECK(after.size() == 2);
    // ★ 残段的值仍是**它自己的**(不是下一段那一段的)。← 删除式落点(并了就变成下一段的值)
    CHECK(a1->pan == base[0].pan);
    CHECK(a1->volDb == base[0].volDb);
    // 残段几何:确实是「首段被窗裁掉左边一截」,且裁完仍短于 MIN SEG。
    CHECK(a1->t1 == base[0].t1);
    CHECK(a1->t0 > base[0].t0);
    CHECK(a1->t1 - a1->t0 < static_cast<std::int64_t>(2000.0 * kSr / 1000.0));
    CHECK(a1->t1 - a1->t0 >= stubSamples - 2 * hopSamples); // 不是被裁成一条毫厘级的碎渣
    // 窗内下一段逐字节与第一趟同形(它本来就不该被这一趟动到)。
    CHECK(a2->t0 == base[1].t0);
    CHECK(a2->t1 == base[1].t1);
    CHECK(a2->pan == base[1].pan);
    CHECK(a2->volDb == base[1].volDb);
}

// ---------------------------------------------------------------------------
// [SL-478] 宿主不给时间线 → `hostTimelineMissing()` 置起;给回 → 撤下。
//
// 这是 `scvb.error{noTimeline}` 与 §1.2/§1.3/§1.23 三处拒绝分支**共同的条件源**。那四处都在
// `OutputEditor` 里(要真 WebView2,编不进任何 C++ 测试目标),它们的调用点由
// `smoke-tab2-interactions.mjs` 的 [SL-478] 钉子锁住,边沿判定由 `test_bridge_args.cpp` 的
// `planConditionErrorEmit` 那组锁住;这里锁的是「条件在真 processor 上真的会翻」。
//
// 四格:
//   T1 有时间线 ⇒ 不置;
//   T2 无时间线但**不足 0.5s**(去抖:单块 `timelineValid_` 逐块刷新,直接上桥会让横幅⑥
//      随宿主抖动翻转)⇒ 仍不置。定时器在负载下只会**少**跑几拍、不会多跑,故 100ms 这格
//      不会因为机器慢而假红;
//   T3 持续无时间线 ⇒ 置起(预算 3s,远大于 0.5s 判据);
//   T4 给回时间线 ⇒ 撤下;负 t0 仍算有效时间线([J51])⇒ 不置。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-478:宿主不给 timeInSamples 持续 0.5s 以上 ⇒ hostTimelineMissing 置起,给回即撤", "[host][sl478]")
{
    Rig rig;
    rig.ph.playing = true;

    // T1
    rig.runBlocks(16, 0.25f, /*pumpEveryN=*/2, /*pumpMs=*/20);
    CHECK_FALSE(rig.out.hostTimelineMissing());

    // T2:一块无时间线 + 约 100ms 消息泵(约 2-3 拍,判据是 12 拍)
    rig.ph.haveTime = false;
    rig.runBlocks(1, 0.25f, /*pumpEveryN=*/0);
    Rig::pumpMessages(100);
    CHECK_FALSE(rig.out.hostTimelineMissing());

    // T3
    bool raised = false;
    for (int waited = 0; waited < 3000 && !raised; waited += 40)
    {
        rig.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        raised = rig.out.hostTimelineMissing();
    }
    CHECK(raised);

    // T4a:给回
    rig.ph.haveTime = true;
    bool cleared = false;
    for (int waited = 0; waited < 2000 && !cleared; waited += 40)
    {
        rig.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        cleared = !rig.out.hostTimelineMissing();
    }
    CHECK(cleared);

    // T4b:负 t0 是有效时间线([J51]),跑满 1s 也不置
    rig.ph.timeSamples = -static_cast<std::int64_t>(kSr) * 4;
    for (int waited = 0; waited < 1000; waited += 40)
    {
        rig.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
    }
    CHECK(rig.ph.timeSamples < 0); // 前提:这 1s 确实都在负 t0 上跑(没越过 0)
    CHECK_FALSE(rig.out.hostTimelineMissing());

    // T5:丢时间线后宿主停掉音频引擎(releaseResources,此后不再有 processBlock)⇒ 不得冻在 true。
    // 冻住的话 §1.2/§1.3 会一直拒绝(#278 复审建议 1):采集打不开、输出开关两向都拨不动
    // ([SL-509] 起关采集不再受 noTimeline 挡,这条理由只剩「打不开」这一半)。
    rig.ph.haveTime = false;
    bool raisedAgain = false;
    for (int waited = 0; waited < 3000 && !raisedAgain; waited += 40)
    {
        rig.runBlocks(2, 0.25f, /*pumpEveryN=*/1, /*pumpMs=*/20);
        raisedAgain = rig.out.hostTimelineMissing();
    }
    REQUIRE(raisedAgain); // 前提:确实进了 missing 态,否则这一格是白测
    rig.out.releaseResources();
    Rig::pumpMessages(200); // 约 5 拍,只要一拍就够
    CHECK_FALSE(rig.out.hostTimelineMissing());
    rig.out.prepareToPlay(kSr, kBlock); // 还给 Rig 析构一个已 prepare 的实例
}

// ===========================================================================
// [SL-487] 宿主块长超过 prepare 预告的上限(离线 bounce 放大块长 / 播放中超发)。
//
// Output 按 preparedMaxBlock_ 分段把整块处理完。修前 `n = jmin(numSamples, preparedMaxBlock_)`
// 后只处理前 n 个样本,buffer 是就地处理 ⇒ 尾段原样留着宿主传入的干信号。
//
// 本用例只钉 Output 侧:让 Input 按正常块长分段写同一段时间线,只把超长块喂给 Output,隔离出
// Output 的行为。Input 采集那一半(超长块整块分段写环)由 SL-523 修,Input 与 Output 都喂超长块
// 的用例在下面「HOST SL-523」那几条。
//
// 判据形态照 SL-210:干信号用 L=+0.9 / R=-0.9 反相记号(混音是同一条正弦的 L≈R,不可能凑出
// 这一对),尾段只要有一个样本没被替换就会原样露出它;另断尾段真的带着混音(不是被清成 0)。
// 三格各钉一个落点:processBlock 的分段、processBlockBypassed 的分段、超长块之后的时间线推进
// (按整块长推,不按夹取后的 n 推 —— 否则每块都被误判成跳变,epoch 连跳)。
// ===========================================================================
TEST_CASE("HOST SL-487:宿主块长超过 prepare 预算,整块含尾段都被替换(processBlock / bypass / epoch)", "[host][sl487]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilMixSettled());

    constexpr int kBig = kBlock * 4 + 100; // 非整数倍:最后一段不满,边界算错也会露出来
    juce::AudioBuffer<float> outBig{2, kBig};

    const auto feedBig = [&](bool bypassed) {
        const std::int64_t t0 = r.ph.timeSamples;
        // Input 按正常块长把 [t0, t0+kBig) 写进环(见头注:这里只隔离 Output 侧)。
        for (int off = 0; off < kBig; off += kBlock)
        {
            const int len = std::min(kBlock, kBig - off);
            juce::AudioBuffer<float> chunk{2, len};
            Rig::fillSine(chunk, 0.5f, t0 + off);
            r.ph.timeSamples = t0 + off;
            r.in.processBlock(chunk, r.midi);
        }
        r.ph.timeSamples = t0;
        for (int i = 0; i < kBig; ++i)
        {
            outBig.getWritePointer(0)[i] = 0.9f; // 干信号记号
            outBig.getWritePointer(1)[i] = -0.9f;
        }
        if (bypassed)
        {
            r.out.processBlockBypassed(outBig, r.midi);
        }
        else
        {
            r.out.processBlock(outBig, r.midi);
        }
        r.ph.timeSamples = t0 + kBig;
    };
    const auto countDry = [&] {
        int nd = 0;
        for (int i = 0; i < kBig; ++i)
        {
            if (outBig.getReadPointer(0)[i] == 0.9f && outBig.getReadPointer(1)[i] == -0.9f)
            {
                ++nd;
            }
        }
        return nd;
    };
    const auto tailPeak = [&] {
        float p = 0.0f;
        for (int i = kBlock; i < kBig; ++i)
        {
            p = std::max(p, std::fabs(outBig.getReadPointer(0)[i]));
        }
        return p;
    };

    // ① processBlock:没有一个样本留着干信号,且尾段是混音(修前 [512, kBig) 全是记号)。
    feedBig(/*bypassed=*/false);
    CHECK(countDry() == 0);
    CHECK(tailPeak() > 0.05f);

    // ② 时间线推进:紧接着的第二个超长块是连续的,epoch 不得跳。
    const auto epochBefore = r.out.playheadSnapshot().epoch;
    feedBig(/*bypassed=*/false);
    CHECK(r.out.playheadSnapshot().epoch == epochBefore);
    CHECK(countDry() == 0);

    // ③ processBlockBypassed:§5.4 unity 求和同样要盖满整块(有注入、有数据 ⇒ 替换)。
    feedBig(/*bypassed=*/true);
    CHECK(countDry() == 0);
    CHECK(tailPeak() > 0.05f);
}

// ===========================================================================
// [SL-523] Input 采集半边:宿主块长超过 prepare 预算时,Input 按 preparedMaxBlock_ 分段把整块
// 写进环、把整块喂给特征提取(SL-487 修的是 Output 那一半)。修前 Input 只写每块前
// preparedMaxBlock 个样本:环里尾段是洞,Output 尾段读环失败按「不含该轨」混音 ⇒ 尾段静音;
// 特征 hop 记账每块少记尾段那么长,帧落到越来越早的 hop 号上。
//
// 判据形态:Output 母线在这台机器上只有本轨一条正弦(0.5 幅、440Hz,相位按时间线绝对位置算)。
// 尾段按一个周期(109 样本)开窗,每窗与「本该在那个时间线位置上的正弦」求归一化相关:
//   · 每窗都要有能量 —— 环里有洞 ⇒ 那几窗全零 ⇒ 红;
//   · 每窗相关 > 0.99 —— 写对了长度但写错了位置(段首偏移没带上 ⇒ 每段都是块首那一段的相位)
//     ⇒ 相位差 2π·440·off/48000,off = 512/1024/1536 时相关约 -0.35/-0.76/0.87 ⇒ 红。
//   按周期开窗是为了扛 busXfade 的淡入包络(跨零点那两格要过一次交叉):整段求相关会被包络拉低,
//   单个周期内包络近似常数。
// 读「另一条仍绿」要靠 CHECK:REQUIRE 一红就掐断 TEST_CASE,「仍绿」与「压根没跑」同形。
// ===========================================================================
namespace
{
constexpr int kSl523Big = kBlock * 4 + 100; // 非整数倍:最后一段不满,段界算错也会露出来
constexpr int kSl523Win = 109; // ≈ 一个 440Hz 周期 @48k

struct WindowCorr
{
    int windows = 0; // 窗总数
    int energetic = 0; // 有能量的窗(RMS > 1e-4)
    double worst = 2.0; // 有能量窗里的最小相关(没有有能量窗时保持 2.0,由 energetic 判红)
};

// x[from, to) 按 kSl523Win 开窗;x[i] 对应时间线位置 tStart + i。
WindowCorr windowCorr(const float* x, int from, int to, std::int64_t tStart)
{
    WindowCorr r;
    for (int w = from; w + kSl523Win <= to; w += kSl523Win)
    {
        ++r.windows;
        double xy = 0.0;
        double xx = 0.0;
        double yy = 0.0;
        for (int i = w; i < w + kSl523Win; ++i)
        {
            const double y =
                std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * static_cast<double>(tStart + i) / kSr);
            xy += static_cast<double>(x[i]) * y;
            xx += static_cast<double>(x[i]) * static_cast<double>(x[i]);
            yy += y * y;
        }
        if (xx <= 1e-8 * kSl523Win)
        {
            continue;
        }
        ++r.energetic;
        r.worst = std::min(r.worst, xy / std::sqrt(xx * yy));
    }
    return r;
}

// 宿主推一块超长块:Input 与 Output 都收 kSl523Big 个样本(Input 先,常见宿主顺序)。
// 返回这一块的 t0;outBig 留着 Output 的输出。播放中推进时间线。
std::int64_t feedBigBoth(Rig& r, juce::AudioBuffer<float>& inBig, juce::AudioBuffer<float>& outBig)
{
    const std::int64_t t0 = r.ph.timeSamples;
    Rig::fillSine(inBig, 0.5f, t0);
    r.in.processBlock(inBig, r.midi);
    outBig.clear(); // 干信号 = 0:尾段没被混音盖到 ⇒ 全零窗,由 energetic 判红
    r.out.processBlock(outBig, r.midi);
    if (r.ph.playing)
    {
        r.ph.timeSamples += kSl523Big;
    }
    return t0;
}
} // namespace

TEST_CASE("HOST SL-523:Input 与 Output 都收超长块,尾段按时间线位置带着该轨信号", "[host][sl523]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilMixSettled());

    juce::AudioBuffer<float> inBig{2, kSl523Big};
    juce::AudioBuffer<float> outBig{2, kSl523Big};
    std::int64_t t0 = 0;
    // 连推几块超长块(中间泵消息保心跳),读最后一块:前几块让 busXfade 与 Output 的有效代走稳。
    for (int b = 0; b < 6; ++b)
    {
        t0 = feedBigBoth(r, inBig, outBig);
        Rig::pumpMessages(10);
    }

    // 首段:修前也有数据(Input 本来就写前 preparedMaxBlock 个样本),是本格的对照。
    const WindowCorr head = windowCorr(outBig.getReadPointer(0), 0, kBlock, t0);
    CHECK(head.energetic == head.windows);
    CHECK(head.worst > 0.99);

    // 尾段 [kBlock, kSl523Big):修前全零(环里是洞)。
    const WindowCorr tail = windowCorr(outBig.getReadPointer(0), kBlock, kSl523Big, t0);
    REQUIRE(tail.windows >= 14); // 前提:窗数算对了(1636 / 109 = 15)
    CHECK(tail.energetic == tail.windows);
    CHECK(tail.worst > 0.99);
}

TEST_CASE("HOST SL-523:跨零点的超长块,0 之后的每一段都写进环", "[host][sl523]")
{
    // 两格,各钉负时间线分支的一处:
    //   · t0 = -100:跨零点那一段是第 0 段(段首 < 0),它之后的段走「只补写环」那一支;
    //   · t0 = -kBlock:第 1 段段首恰好 == 0,必须走 writeTailFromZero 换代 —— 当成普通段写的话
    //     不换代,Output 的有效代起点停在跳变前(远大于 0),[0, …) 整段读不出来。
    // Output 侧跨零点的块前一段直通(负 t0)、后几段混音,中间经 busXfade 交叉(SL-487 renderSpan 头注)。
    const std::int64_t starts[] = {-100, -static_cast<std::int64_t>(kBlock)};
    for (const std::int64_t start : starts)
    {
        DYNAMIC_SECTION("t0 = " << start)
        {
            Rig r;
            r.ph.playing = true;
            // 先稳在替换态:注入若恰好从这一块才开始,逐轨 fade 与总线交叉都从 0 起,第一窗的包络是二次的,
            // 相关只有 0.767 / 0.744(t0 = -512 / -100),与写环对不对无关。
            REQUIRE(r.waitUntilMixSettled());

            juce::AudioBuffer<float> inBig{2, kSl523Big};
            juce::AudioBuffer<float> outBig{2, kSl523Big};
            r.ph.timeSamples = start; // 定位到 pre-roll(一次跳变)
            const std::int64_t t0 = feedBigBoth(r, inBig, outBig);
            REQUIRE(t0 == start);

            // 第 1 段起(时间线 [t0 + kBlock, t0 + kSl523Big),全在 0 之后)。
            const WindowCorr tail = windowCorr(outBig.getReadPointer(0), kBlock, kSl523Big, t0);
            REQUIRE(tail.windows >= 14);
            CHECK(tail.energetic == tail.windows);
            CHECK(tail.worst > 0.99);
        }
    }
}

TEST_CASE("HOST SL-523:超长块采集时特征 hop 记账跟着时间线走", "[host][sl523]")
{
    // 修前 FeatRing 每块只收前 preparedMaxBlock 个样本,而时间线按整块走:kSl523Big 的块下
    // 特征只记了约 512/2148 ≈ 24% 的长度,覆盖区间停在采集起点之后不远处。这里取采集区段的
    // **后半段**做窗:修前那里一帧都没有,修后应基本盖满。
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400); // 等 capture_enabled 广播到 Input(同 L-6c)
    r.runBlocks(8, 0.5f, /*pumpEveryN=*/2, /*pumpMs=*/6);

    juce::AudioBuffer<float> inBig{2, kSl523Big};
    juce::AudioBuffer<float> outBig{2, kSl523Big};
    const std::int64_t tA = r.ph.timeSamples;
    for (int b = 0; b < 48; ++b) // ≈ 2.1s 时间线
    {
        feedBigBoth(r, inBig, outBig);
        if (b % 2 == 1)
        {
            Rig::pumpMessages(10);
        }
    }
    const std::int64_t tB = r.ph.timeSamples;
    Rig::pumpMessages(400); // 让 [M] 把在途帧拉完

    const double s0 = (static_cast<double>(tA) + static_cast<double>(tB - tA) / 2.0) / kSr;
    const double s1 = static_cast<double>(tB) / kSr - 0.1;
    REQUIRE(s1 - s0 > 0.8); // 前提:窗口够长
    const auto cov = r.out.coverageOf(kTestChannel, s0, s1);
    CHECK(cov.coveredS >= 0.9 * (s1 - s0));
}

// ===========================================================================
// [SL-488] 面板关轨:那一轨按 80ms 淡出离开母线,而不是在块边界上硬切一刀。
//
// 修前:inject 快照同时决定「读不读环」和「fade 目标」,刚离开 inject 的轨当块就不再读环,
// hasData 恒假,混音循环整轨跳过 —— 淡出平滑器在空转,没乘在任何样本上。
//
// 机台:MonoMultiRig 三条 mono 轨,只有 ch1 喂正弦,ch2/ch3 喂静音。后两条留在 inject 里,
// 所以关掉 ch1 之后 inject ≠ 0,走的是逐轨混音路径(「关掉的是最后一条轨、inject 变 0」那一幕
// 由下面 SL-521 的用例钉);而母线输出恰好等于 ch1 这一条的贡献。
// ===========================================================================
namespace
{
struct SoloBlock
{
    std::int64_t t0 = 0;
    std::vector<float> l; // Output 这一块的 L 声道
};

// otherAmp:ch2/ch3 的素材幅度。默认 0(静音,对母线零贡献);见 checkNoResidualRelease 为什么要非零。
SoloBlock soloBlock(MonoMultiRig& r, float amp, bool bypassed = false, float otherAmp = 0.0f)
{
    SoloBlock b;
    b.t0 = r.ph.timeSamples;
    r.outBuf.clear();
    for (int i = 0; i < MonoMultiRig::kCount; ++i)
    {
        if (i == 0)
        {
            Rig::fillSine(r.inBuf, amp, r.ph.timeSamples);
        }
        else if (otherAmp != 0.0f)
        {
            Rig::fillSine(r.inBuf, otherAmp, r.ph.timeSamples);
        }
        else
        {
            r.inBuf.clear();
        }
        r.ins[static_cast<std::size_t>(i)]->processBlock(r.inBuf, r.midi);
    }
    if (bypassed)
    {
        r.out.processBlockBypassed(r.outBuf, r.midi);
    }
    else
    {
        r.out.processBlock(r.outBuf, r.midi);
    }
    b.l.assign(r.outBuf.getReadPointer(0), r.outBuf.getReadPointer(0) + kBlock);
    if (r.ph.playing)
    {
        r.ph.timeSamples += kBlock;
    }
    return b;
}

float peakOf(const std::vector<float>& v)
{
    float p = 0.0f;
    for (const float s : v)
    {
        p = std::max(p, std::fabs(s));
    }
    return p;
}

// 与「从本块 t0 起继续走的 440Hz 正弦」的归一化相关。淡出乘的是一条正的包络 ⇒ 同相 ≈ 1;
// 全零块 ⇒ 0(分母保护)。
double corrWithSine(const SoloBlock& b)
{
    double xy = 0.0;
    double xx = 0.0;
    double yy = 0.0;
    for (int i = 0; i < kBlock; ++i)
    {
        const double y = std::sin(2.0 * juce::MathConstants<double>::pi * 440.0 * static_cast<double>(b.t0 + i) / kSr);
        const double x = b.l[static_cast<std::size_t>(i)];
        xy += x * y;
        xx += x * x;
        yy += y * y;
    }
    return (xx > 0.0 && yy > 0.0) ? xy / std::sqrt(xx * yy) : 0.0;
}

void setTrackEnabled(ScvbOutputAudioProcessor& out, int ch, bool on)
{
    out.runtime().channels[static_cast<std::size_t>(ch - 1)].enabled = on;
    ++out.runtime().configSeq;
}

// [B 线 M12b] 关轨之后,等 Output 的 [M] 真跑过一拍(启用位图已推给 [A])再推下一块,期间不推块。
// 原先是固定的 pump(100)(SL-488 首格注释写「≥2 拍 [M] tick」):Windows 上 25Hz Timer 准点,100ms 里
// 必有两拍;mac CI 上同一个 Timer 实得间隔 p50 92 ms / p90 179 ms,100ms 里可能一拍都没有 —— 位图没推
// 下去,关掉的轨照常在母线上(SL-488 首格在 mac 上就这样红过:③ 的 12 块恒为 0.354、本轨电平表 0.5)。
// soloBlock 不泵消息,所以这一拍只能落在这里。
// 条件:Input 读到的广播区 config_seq 追上了这次递增。[M] 的 timerCallback 先存启用位图、同一拍末尾才
// publishConfigBroadcast(config_seq = configSeq + 1),所以追上 ⇒ 位图已在 [A] 手里。上界是墙钟 400 ms
// (steadyNowMs,与挂起判定同一个时钟;不按名义 ms 累加 —— mac 上 runDispatchLoopUntil 会被拉长)。截止只在
// 两次 pump 之间查,mac 上单次 runDispatchLoopUntil 实测可被拉长到百 ms 量级(诊断里 40 ms 那档最长 199 ms),
// 所以**失败路径**的总时长不严格保证低于写头冻结判挂起的 500 ms(kSuspendStallMs);那条路本来就要红 ——
// 到点没追上就红在这里,不让后面的判据替它背锅。成功路径在 [M] 那一拍处理完就退出。
void pumpUntilTrackConfigApplied(MonoMultiRig& r)
{
    const scvb::u32 want = r.out.runtime().configSeq + 1u;
    const auto seen = [&r] { return r.ins.front()->bridgeTickSnapshot().configSeq; };
    const scvb::u64 deadline = scvb::steadyNowMs() + 400;
    while (seen() < want && scvb::steadyNowMs() < deadline)
    {
        MonoMultiRig::pump(10);
    }
    REQUIRE(seen() >= want);
}

// 跑到 ch1 的声音稳定混进母线(注入延迟走完、fade 到 1、busXfade 稳在替换态)。返回最后一块。
SoloBlock settleSolo(MonoMultiRig& r)
{
    SoloBlock last;
    for (int round = 0; round < 60; ++round)
    {
        for (int k = 0; k < 4; ++k)
        {
            last = soloBlock(r, 0.5f);
        }
        MonoMultiRig::pump(8);
        if (peakOf(last.l) > 0.1f && corrWithSine(last) > 0.99)
        {
            break;
        }
    }
    return last;
}

// ch1 已关掉的前提下跑 10 块,断言母线上没有 ch1 的残留(没被当成释放中续读)。
//
// ⚠ 「母线逐位为 0」本身是**会静默变绿**的判据:Output 若还没重新 claim(观察早退)或 ch2/ch3
// 还没回到 inject(总线直通早退),每块同样是 0,这一格就什么都没证明(#280 复审第 2 轮)。
// 所以 ch2/ch3 这里喂一个很小的信号(1e-3),并在首块**要求**本轨电平表读到 ch2 ——
// publishMeters 只在混音路径上、且只给真读到环的轨报电平,早退一律发全零。
// 判据相应从 `== 0` 放宽到 `< 0.01`:ch2/ch3 的贡献 ≤ 1e-3 量级,ch1 的残留是 0.1 量级。
void checkNoResidualRelease(MonoMultiRig& r)
{
    constexpr float kOther = 1.0e-3f;
    for (int k = 0; k < 10; ++k)
    {
        const SoloBlock b = soloBlock(r, 0.5f, /*bypassed=*/false, kOther);
        if (k == 0)
        {
            // 前提:本块走的是混音路径且 ch2 真被读了(否则下面的 CHECK 恒真)。
            REQUIRE(r.out.meterSnapshot().trackPeak[1] > 0.0f);
        }
        // 不变量本身:ch1 没被读环。hasData[0] 为真时 trackPeak[0] = 峰值 × 增益 > 0,为假恒 0 ——
        // 无阈值,不依赖下面那条的增益余量(#280 复审第 3 轮,统筹裁定加)。
        CHECK(r.out.meterSnapshot().trackPeak[0] == 0.0f);
        CHECK(peakOf(b.l) < 0.01f);
    }
}
} // namespace

TEST_CASE("HOST SL-488:多轨在注入时面板关掉一轨,那一轨 80ms 淡出而不是块边界硬切", "[host][sl488]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    const SoloBlock last = settleSolo(r);
    REQUIRE(peakOf(last.l) > 0.1f); // 前提:ch1 确实在母线上
    REQUIRE(corrWithSine(last) > 0.99);

    setTrackEnabled(r.out, 1, false);
    pumpUntilTrackConfigApplied(r); // 把启用位图推给 [A];期间不推块

    // ① 关轨后的首块:仍是 ch1 的声音、与继续走的正弦同相(修前逐位为 0)。
    const SoloBlock first = soloBlock(r, 0.5f);
    CHECK(peakOf(first.l) > 0.05f);
    CHECK(corrWithSine(first) > 0.9);
    // ② 块边界连续:首样本与关轨前末样本之差在一个样本步进的量级(硬切 = 落差为整个幅度)。
    CHECK(std::abs(first.l.front() - last.l.back()) < 0.05f);

    // ③ 淡出真的走完:80ms = 3840 样本 = 7.5 块。之后 ch1 不再进母线(逐位 0),
    //    且不再被读环 —— 电平表本轨落回地板(读环的判据若漏了「fade 已到 0 就停」,
    //    本轨会一直被当成释放中读下去,电平表冻在 pre-fade 的电平上)。
    std::vector<SoloBlock> tail;
    for (int k = 0; k < 12; ++k)
    {
        tail.push_back(soloBlock(r, 0.5f));
    }
    CHECK(peakOf(tail[1].l) < peakOf(first.l)); // 在往下走,不是恒定
    for (int k = 8; k < 12; ++k)
    {
        CHECK(peakOf(tail[static_cast<std::size_t>(k)].l) == 0.0f);
    }
    CHECK(r.out.meterSnapshot().trackPeak[0] == 0.0f);
}

TEST_CASE("HOST SL-488:总线直通期间关掉的轨,恢复混音后不被当成释放中续读", "[host][sl488]")
{
    // 「上一段真混进过」的记账必须在每条早退路径上作废:早退不推进 fade,ch1 的 fade 冻在 1。
    // 若记账跨过了直通段,恢复混音时 ch1 会被当成释放中、从 1 淡出 —— 一条已经关掉的轨
    // 在母线上响 80ms。
    //
    // [SL-521] 直通段原先靠「三条全关 ⇒ inject == 0」造;SL-521 起那一幕会先让 ch1 走完淡出
    // (fade 落到 0)再直通,不再是「fade 冻在 1 的直通段」,这一格就钉不住记账了。改用
    // 「只给 Output 一个没有时间线的 playhead」造直通段(noTimeline 早退,同样不推进 fade);
    // Input 仍按原 playhead 推块,inject 不掉。
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(peakOf(settleSolo(r).l) > 0.1f);

    FakePlayHead noTime;
    noTime.playing = true;
    noTime.haveTime = false;
    r.out.setPlayHead(&noTime);
    for (int k = 0; k < 4; ++k)
    {
        soloBlock(r, 0.5f);
        // 前提:这一段真走了早退(不推进 fade)。混音路径上 ch1 此时仍启用、电平表读得到它;
        // 早退一律发全零电平。没有这一句,noTimeline 分支哪天改成照常混音,这一格会静默失去判据。
        REQUIRE(r.out.meterSnapshot().trackPeak[0] == 0.0f);
    }
    setTrackEnabled(r.out, 1, false);
    pumpUntilTrackConfigApplied(r);
    for (int k = 0; k < 2; ++k)
    {
        soloBlock(r, 0.5f);
    }

    // 时间线回来 ⇒ 重回混音路径(ch2/ch3 一直在 inject 里);ch1 已关,母线上不许有它。
    r.out.setPlayHead(&r.ph);
    checkNoResidualRelease(r);
}

TEST_CASE("HOST SL-488:宿主 bypass 期间关掉的轨,解除 bypass 后不被当成释放中续读", "[host][sl488]")
{
    // processBlockBypassed 也不推进逐轨 fade,同一条记账在那里同样要作废。
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(peakOf(settleSolo(r).l) > 0.1f);

    for (int k = 0; k < 4; ++k)
    {
        soloBlock(r, 0.5f, /*bypassed=*/true);
    }
    setTrackEnabled(r.out, 1, false);
    pumpUntilTrackConfigApplied(r);
    for (int k = 0; k < 2; ++k)
    {
        soloBlock(r, 0.5f, /*bypassed=*/true);
    }

    checkNoResidualRelease(r);
}

TEST_CASE("HOST SL-488:release 期间关掉的轨,重新 prepare 后不被当成释放中续读", "[host][sl488]")
{
    // 「刚混进过」的记账跨 releaseResources → prepareToPlay 不得存活。不能指望 prepare 后首段必走
    // 早退:本类 25Hz Timer 从不停,首块之前 [M] 已重新 claim、把 inject 填回来;channelFade_ 的
    // 当前值也跨 prepare 存活(reset 只换档)。两者凑齐,release 期间关掉的 ch1 会从 1 淡出、响 80ms。
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(peakOf(settleSolo(r).l) > 0.1f);

    r.out.releaseResources();
    setTrackEnabled(r.out, 1, false);
    r.out.prepareToPlay(kSr, kBlock);
    // 只停用/重启 Output 所在轨、别的轨照常在播(宿主里最常见的一幕):Input 继续推块、Output 不推。
    // Input 必须在推 —— 写头冻结 ≥ kSuspendStallMs(500ms)该轨就判挂起、退出 inject,首块反而走
    // 早退把记账清掉,这一格就什么都证明不了(第一版用例只 pump 不推块,删掉复位行照样绿,就是这个原因)。
    // 推 ~0.2s:够 [M] 重新 claim、重新绑定并把 inject 填回(prepare 重启 25Hz Timer,首拍 ≤ 40ms;三条 Input
    // 一直报 muted 确认位,[J32] 当拍注入),inject 在 Output 首块之前已填回。
    // ⚠ 不能推到 ≥ 0.5s(本格原先推 ~0.7s):Input 照写而 Output 一块不跑满 0.5s 就是 KI-6 的停调形状,
    // 停摆看门狗会闩住全部轨(#379 修 H5 之后不再只清一拍),Output 首块因 inject = 0 走早退 ——
    // 同样什么都证明不了;下面 checkNoResidualRelease 首块的 REQUIRE(本轨电平表读到 ch2)就是拦它的。
    // [B 线 M12b-fix] 「~0.2s」与「< 0.5s」都是墙钟量(停摆看门狗按 steadyNowMs 判),所以按墙钟推,不按块数:
    // 原写法固定 10 次 pump(20),Windows 上实测 219 ms;mac CI 上 runDispatchLoopUntil 被拉长,同样 10 次实测
    // 591 ms(run 38194842347 的诊断格),已越过 0.5s。那次没红,是因为看门狗的基线取在 prepare 后的首拍(T1),
    // 要从 T1 再满 500 ms、且恰有一拍落在那之后才判停摆 —— 余量全看拍点相位。改为:推到墙钟满 200 ms,且 [M] 在
    // prepare 之后真跑过一拍(Input 读到这次关轨的广播:timerCallback 先 tick —— 重新 claim、绑定、填回 inject ——
    // 拍末才发广播,且只在已 claim 时发)。成功路径在 max(200 ms, T1) 之后那次 pump 结束就退出,够不到 T1 + 500 ms;
    // 墙钟上界 400 ms 只在每轮开头查,所以失败路径最坏是 400 ms 再加一整轮(三块 Input + pump(20);mac 上一轮实测
    // 约 59 ms,单次泵偶尔更长),看门狗要从 T1 再满 500 ms 才闩,余量仍在。到点 [M] 还没跑过一拍就红在这里,不让后面
    // 的判据替它背锅。
    const scvb::u32 wantConfigSeq = r.out.runtime().configSeq + 1u;
    const auto configSeen = [&r] { return r.ins.front()->bridgeTickSnapshot().configSeq; };
    const scvb::u64 pushStartMs = scvb::steadyNowMs();
    const auto pushedMs = [pushStartMs] { return scvb::steadyNowMs() - pushStartMs; };
    while ((configSeen() < wantConfigSeq || pushedMs() < 200) && pushedMs() < 400)
    {
        for (int i = 0; i < MonoMultiRig::kCount; ++i)
        {
            if (i == 0)
            {
                Rig::fillSine(r.inBuf, 0.5f, r.ph.timeSamples);
            }
            else
            {
                r.inBuf.clear();
            }
            r.ins[static_cast<std::size_t>(i)]->processBlock(r.inBuf, r.midi);
        }
        r.ph.timeSamples += kBlock;
        MonoMultiRig::pump(20);
    }
    INFO("pushed Input-only blocks for " << pushedMs() << " ms wall after prepare");
    REQUIRE(configSeen() >= wantConfigSeq);

    checkNoResidualRelease(r);
}

// ===========================================================================
// [SL-521] 播放中关掉**最后一条**轨:inject 变 0,旧实现走「总线直通」早退,busXfade 从混音
// 交叉回直通时,混音侧传的是 accum —— 上一段混音的样本。交叉要走 80ms(7.5 块),每块都把
// 关轨前最后一块的样本按递减增益重放一遍:一小段重复/咔嗒。
//
// 现在这一幕与 SL-488 的「多轨关一轨」走同一条逐轨淡出路径(ch1 仍被读环、fade 乘在真样本上),
// 只是总线交叉的目标改为直通;淡出走完后直通段的混音侧给 0。
//
// 机台同 SL-488:ch1 正弦 0.5,Output 的宿主输入为 0,所以母线输出 = ch1 的贡献。
// ===========================================================================
namespace
{
// 两块样本的归一化相关(任一为全零 ⇒ 0)。
double corrOf(const std::vector<float>& a, const std::vector<float>& b)
{
    double xy = 0.0;
    double xx = 0.0;
    double yy = 0.0;
    for (std::size_t i = 0; i < a.size() && i < b.size(); ++i)
    {
        xy += static_cast<double>(a[i]) * b[i];
        xx += static_cast<double>(a[i]) * a[i];
        yy += static_cast<double>(b[i]) * b[i];
    }
    return (xx > 0.0 && yy > 0.0) ? xy / std::sqrt(xx * yy) : 0.0;
}
} // namespace

TEST_CASE("HOST SL-521:播放中关掉最后一条轨,淡出乘在真样本上,不重放已输出过的样本", "[host][sl488][sl521]")
{
    constexpr float kOther = 1.0e-3f; // ch2/ch3 的小信号:只为让电平表能证明它们「被读 / 不再被读」
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(peakOf(settleSolo(r).l) > 0.1f);

    // 前提 1:ch2/ch3 此刻真在混音里(电平表只给读到环的轨报电平)。
    soloBlock(r, 0.5f, /*bypassed=*/false, kOther);
    REQUIRE(r.out.meterSnapshot().trackPeak[1] > 0.0f);

    // 先关 ch2/ch3,跑满它们的淡出,让 ch1 成为唯一还在 inject 里的轨。
    setTrackEnabled(r.out, 2, false);
    setTrackEnabled(r.out, 3, false);
    pumpUntilTrackConfigApplied(r);
    SoloBlock last;
    for (int k = 0; k < 12; ++k)
    {
        last = soloBlock(r, 0.5f, /*bypassed=*/false, kOther);
    }
    // 前提 2:ch2/ch3 已不再被读(否则关 ch1 后 inject ≠ 0,走的是 SL-488 那一支,本格什么都没证明);
    // ch1 仍稳定在母线上。
    REQUIRE(r.out.meterSnapshot().trackPeak[1] == 0.0f);
    REQUIRE(r.out.meterSnapshot().trackPeak[2] == 0.0f);
    REQUIRE(r.out.meterSnapshot().trackPeak[0] > 0.0f);
    REQUIRE(peakOf(last.l) > 0.1f);
    REQUIRE(corrWithSine(last) > 0.99);

    // 关掉最后一条轨。
    setTrackEnabled(r.out, 1, false);
    pumpUntilTrackConfigApplied(r);
    std::vector<SoloBlock> tail;
    for (int k = 0; k < 12; ++k)
    {
        tail.push_back(soloBlock(r, 0.5f, /*bypassed=*/false, kOther));
    }

    // ① 关轨后的首块:仍在响、块边界连续(与关轨前末样本之差在一个样本步进的量级)。
    CHECK(peakOf(tail[0].l) > 0.05f);
    CHECK(std::abs(tail[0].l.front() - last.l.back()) < 0.05f);

    // ② 淡出期间(前 7 块,80ms = 7.5 块)每一块都是「继续往下走的正弦」,不是关轨前最后一块的
    //    缩放副本。修前每块 = last × 递减增益 ⇒ 与 last 的相关恒为 1;继续走的正弦每块比上一块
    //    多走 4.693 周,与 last 的相关随块号在 -1..1 之间转(本机台实测最高约 0.86),0.99 分得开两者。
    for (std::size_t k = 0; k < 7; ++k)
    {
        INFO("关轨后第 " << k << " 块");
        CHECK(corrOf(tail[k].l, last.l) < 0.99);
    }
    //    另一侧:前 6 块与本块时刻的正弦同相。第 7 块(k=6)两个增益都接近 0、包络在块内陡降,
    //    包络本身就把相关压到 0.9 以下(实测约 0.88),所以只钉前 6 块。
    for (std::size_t k = 0; k < 6; ++k)
    {
        INFO("关轨后第 " << k << " 块");
        CHECK(corrWithSine(tail[k]) > 0.9);
    }

    // ③ 包络单调不增(逐轨 fade 与总线交叉两个增益都在往下走),且不超过关轨前的电平。
    CHECK(peakOf(tail[0].l) <= peakOf(last.l) + 1.0e-4f);
    for (std::size_t k = 0; k + 1 < 8; ++k)
    {
        INFO("关轨后第 " << k << " -> " << (k + 1) << " 块");
        CHECK(peakOf(tail[k + 1].l) <= peakOf(tail[k].l) + 1.0e-4f);
    }

    // ④ 淡出走完:之后母线 = 宿主输入(这里为 0),逐位为 0;ch1 不再被读环。
    for (std::size_t k = 8; k < 12; ++k)
    {
        CHECK(peakOf(tail[k].l) == 0.0f);
    }
    CHECK(r.out.meterSnapshot().trackPeak[0] == 0.0f);
}

// ===========================================================================
// [SL-485] 采样率变化 = 采集特征硬失效(04 §4.5「立即全局 stale」)。
//
// 段表只存样本数、特征只存 hop 序号,换采样率后按当前 sr 换算的秒数整体漂移(44.1k→48k
// 约 8.8%),而此前没有任何提示。修法不改 CFGS/CRVS/FEAT 布局:FEAT 节本来就记着采集采样率,
// restoreFeatures 也逐轨写进了 FrameStore,只是没人读。现在:
//   ① 有覆盖的轨,采集采样率 ≠ 当前采样率 ⇒ captureStale(§2.8 channels[].stale,既有的 ⚠);
//   ② 保存时 FEAT 写采集采样率,不写当前值(否则存一次判据就永久丢了);
//   ③ 采集采样率只在「空轨第一次落账」时记成当前值:非空轨上只重采一段不撤 ⚠(采集率是整轨
//      一个标量,那一段之外仍按旧采样率漂移);清除该轨采集数据后再重采才撤。
// 用例按落点各有一行 CHECK;运行期改采样率走同一判据,顺带钉住「改回原采样率即撤」。
// ===========================================================================
namespace
{
std::uint32_t savedFeatSampleRate(ScvbOutputAudioProcessor& out)
{
    juce::MemoryBlock blob;
    out.getStateInformation(blob);
    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    const scvb::state::Chunk* feat = chunks.find(scvb::state::kFourccFeat);
    REQUIRE(feat != nullptr);
    const auto dec = scvb::state::decodeFeatures(feat->payload.data(), feat->payload.size());
    REQUIRE(dec.ok);
    REQUIRE(dec.embedded);
    return dec.features.sampleRate;
}
} // namespace

TEST_CASE("HOST SL-485:采集采样率 ≠ 当前采样率 ⇒ 该轨 stale;保存保留采集率;清除后重采才撤", "[host][sl485]")
{
    Rig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());

    // 造一份「44.1k 下采过 ch3」的工程:取本实例的 state,换进一节 44100 的内嵌 FEAT。
    {
        scvb::state::FeaturesData d;
        d.sampleRate = 44100;
        d.hopMs = 10;
        d.vadPresent = false;
        scvb::state::ChannelFeatures c;
        c.channelId = static_cast<std::uint8_t>(kTestChannel);
        constexpr std::uint32_t kHops = 64;
        c.coverage.push_back(scvb::state::HopRange{0, kHops});
        for (std::uint32_t i = 0; i < kHops; ++i)
        {
            c.kwDbq.push_back(static_cast<std::int16_t>(-3000));
            c.peakDbq.push_back(static_cast<std::int16_t>(-2000));
        }
        d.channels.push_back(std::move(c));

        juce::MemoryBlock base;
        r.out.getStateInformation(base);
        scvb::state::StateChunks chunks;
        REQUIRE(
            scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
        chunks.set(scvb::state::kFourccFeat, scvb::state::encodeFeatures(d));
        std::vector<std::uint8_t> blob;
        REQUIRE(scvb::state::encodeContainer(chunks, blob));
        r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
        Rig::pumpMessages(100);
    }
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 1.0).coveredS > 0.0); // 前提:特征真的装上了

    // ① 48k 下打开 44.1k 采的轨 ⇒ stale;没有覆盖的轨不亮(空轨没有「过期」)。
    CHECK(r.out.captureStale(kTestChannel));
    CHECK_FALSE(r.out.captureStale(1));

    // ② 保存:FEAT 仍记 44100(写当前值就是 48000,重开即丢提示)。
    CHECK(savedFeatSampleRate(r.out) == 44100u);
    // ②a 往返:把刚存的 state 原样装回来,提示仍在(存盘若写成当前值,装回来就不亮了)。
    {
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved);
        r.out.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
        Rig::pumpMessages(100);
        REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 1.0).coveredS > 0.0);
        CHECK(r.out.captureStale(kTestChannel));
    }
    // ②b 未 prepare 时保存(releaseResources 后 sr=0,没有当前值可比):同样记采集率,不落回默认 48000。
    r.out.releaseResources();
    CHECK(savedFeatSampleRate(r.out) == 44100u);
    CHECK_FALSE(r.out.captureStale(kTestChannel)); // 未 prepare 不判(没有「当前采样率」可比)
    r.out.prepareToPlay(kSr, kBlock);

    // 运行期改采样率走同一判据:切到 44.1k 即撤、切回 48k 即亮。
    r.out.prepareToPlay(44100.0, kBlock);
    CHECK_FALSE(r.out.captureStale(kTestChannel));
    // 空轨在 44.1k 下也不亮:它的采集采样率是 FrameStore 的默认值(48000),与当前不等,
    // 但没有数据就没有「过期」—— 这一行在 48k 下判不出来(默认值恰好等于当前值)。
    CHECK_FALSE(r.out.captureStale(1));
    r.out.prepareToPlay(kSr, kBlock);
    CHECK(r.out.captureStale(kTestChannel));

    // ③a 非空轨上在 48k 下只重采一段(采集开着播几秒)⇒ 覆盖确实长了,但 ⚠ 不撤:
    //     旧的那 64 个 hop 仍是 44.1k 下的,整轨标成 48k 就是静默漂移。
    REQUIRE(r.waitUntilInjected());
    const double coveredBefore = r.out.coverageOf(kTestChannel, 0.0, 600.0).coveredS;
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    r.runBlocks(200, 0.5f, /*pumpEveryN=*/4, /*pumpMs=*/6);
    Rig::pumpMessages(200);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 600.0).coveredS > coveredBefore); // 前提:确实重采到了
    // 直接断采样率那一半:captureStale 是 fingerprint 失配与采样率失效取或,只断它的话,
    // 采样率这半被改坏时可能由 fingerprint 那半糊绿(#280 复审第 2 轮)。
    CHECK(r.out.featureSampleRateStale(kTestChannel));

    // ③b 清除这条轨的采集数据(轨变空)→ 继续采 ⇒ 空轨第一次落账记成 48000,⚠ 撤下;再存记 48000。
    r.out.clearCoverage(static_cast<std::uint16_t>(1u << (kTestChannel - 1)), 0.0, 1.0e6);
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, 600.0).coveredS == 0.0);
    bool recaptured = false;
    for (int round = 0; round < 40 && !recaptured; ++round)
    {
        r.runBlocks(20, 0.5f, /*pumpEveryN=*/4, /*pumpMs=*/6);
        Rig::pumpMessages(40);
        recaptured = r.out.coverageOf(kTestChannel, 0.0, 600.0).coveredS > 0.0;
    }
    REQUIRE(recaptured);
    CHECK_FALSE(r.out.captureStale(kTestChannel));
    CHECK(savedFeatSampleRate(r.out) == 48000u);
    r.out.setCaptureEnabled(false);
}

// ===========================================================================
// [SL-490][SL-491][SL-484] 分析 × 版本 × 冻结 三件状态机缺陷(发布前扫描第一轮)。
// ===========================================================================
namespace
{

bool sameTracksW2a(const scvb::state::CrvsData& a, const scvb::state::CrvsData& b, int version)
{
    const auto& ta = a.versions[static_cast<std::size_t>(version - 1)].tracks;
    const auto& tb = b.versions[static_cast<std::size_t>(version - 1)].tracks;
    for (std::size_t t = 0; t < ta.size(); ++t)
    {
        if (!scvb::output::segmentsIdentical(ta[t].segments, tb[t].segments))
        {
            return false;
        }
    }
    return true;
}

int freezeOfW2a(ScvbOutputAudioProcessor& out, int version, int ch)
{
    return juce::roundToInt(out.getAPVTS().getRawParameterValue(scvb::params::freezeId(version, ch))->load());
}

void setFreezeOnVersionW2a(ScvbOutputAudioProcessor& out, int version, int ch, int bits)
{
    auto* p = out.getAPVTS().getParameter(scvb::params::freezeId(version, ch));
    REQUIRE(p != nullptr);
    p->beginChangeGesture();
    p->setValueNotifyingHost(p->convertTo0to1(static_cast<float>(bits)));
    p->endChangeGesture();
}

} // namespace

// ---------------------------------------------------------------------------
// [SL-490] 在 V1 点「重新识别(含手动段)」,趁在途切到 V2 ⇒ 这一趟**整份丢弃**:
// 两个版本的段表都一字不动,两个版本的冻结位也都不动。
//
// 修复前:setVersionActive 不碰 generation,handleAsyncUpdate 那道唯一的门对切版本不可见,
// finishAnalysis 读写回时刻的 versionActive_ ⇒ V1 的结果整表写进 V2。
// 冻结那半是 [SL-491] 的连带:清冻结位推迟到落地时做,落地读的也是写回时刻的版本 ——
// 切版本若不取消,会把 **V2** 的 ch1 冻结位清掉(用户从没在 V2 上点过重新识别)。
// 故 V1、V2 的 ch1 都先冻上,两条冻结断言才分得出「清到了哪一版」。
//
// 删除式落点:`setVersionActive` 里那次 `cancelAnalysis()`。删掉 ⇒ ★1(仍在途)、
// ★2(V2 段表被改写)、★3(V2 冻结被清)红。
// 对照臂(末尾):同一份素材在 V2 上真跑完 ⇒ V2 段表**确实会变** —— 否则「没变」是空真。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-490:分析在途切版本 ⇒ 这一趟整份丢弃,不写进新版本", "[host][sl490][sl491][analyze][version]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    // Follow 档:本格测的是「分析 × 版本」,不让 PRINT 拒绝([SL-484])混进来。
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(200);
    REQUIRE(r.out.versionActive() == 1);

    constexpr int kCh = 1;
    setFreezeOnVersionW2a(r.out, 1, kCh, 1);
    setFreezeOnVersionW2a(r.out, 2, kCh, 1);
    MonoMultiRig::pump(100);
    REQUIRE(freezeOfW2a(r.out, 1, kCh) == 1);
    REQUIRE(freezeOfW2a(r.out, 2, kCh) == 1);

    const auto before = r.out.crvsSnapshot();

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/true).ok);
    REQUIRE(r.out.analysisRunning());
    // 结果只会在消息线程上回落(AsyncUpdater),这里还没泵过消息 ⇒ 切换必然发生在落地之前。
    CHECK(r.out.setVersionActive(2));
    CHECK(r.out.versionActive() == 2);
    CHECK_FALSE(r.out.analysisRunning()); // ★1 切版本即取消
    CHECK_FALSE(r.out.runtime().analysisRunning);

    // 给「没被取消的那一趟」足够的时间落地(修复后这里立刻退出,再多泵 1s 收掉在途线程的交接)。
    for (int waited = 0; waited < 20000 && r.out.analysisRunning(); waited += 50)
    {
        MonoMultiRig::pump(50);
    }
    MonoMultiRig::pump(1000);

    const auto after = r.out.crvsSnapshot();
    CHECK(sameTracksW2a(before, after, 2)); // ★2 V1 发起的结果没写进 V2
    CHECK(sameTracksW2a(before, after, 1)); // 也没写回 V1(取消 = 整份丢弃)
    CHECK(freezeOfW2a(r.out, 2, kCh) == 1); // ★3 V2 的冻结没被清
    CHECK(freezeOfW2a(r.out, 1, kCh) == 1); // V1 的冻结也没被清(这一趟被取消了)

    // 对照臂:同一份素材在 V2 上真跑完 ⇒ V2 段表会变。
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));
    CHECK_FALSE(sameTracksW2a(before, r.out.crvsSnapshot(), 2));
}

// ---------------------------------------------------------------------------
// [SL-491] 「重新识别(含手动段)」被取消 ⇒ 冻结位**不动**。
//
// 修复前:startAnalysis 在作业起跑前就同步清整轨 freeze(带 gesture),而取消那条路不经过
// finishAnalysis ⇒ 冻结被静默解掉,撤销救不回来。
// 删除式落点 A:把清位挪回起跑前 ⇒ ★ 两条红。
// 删除式落点 B:finishAnalysis 里那次真实清位 ⇒ 本格对照臂与 `HOST P0-3` 红。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-491:重新识别(含手动段)被取消 ⇒ 冻结位不动", "[host][sl491][analyze][freeze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);

    constexpr int kCh = 1;
    const int v = r.out.versionActive();
    setFreezeOnVersionW2a(r.out, v, kCh, 1);
    MonoMultiRig::pump(100);
    REQUIRE(freezeOfW2a(r.out, v, kCh) == 1);

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/true).ok);
    CHECK(freezeOfW2a(r.out, v, kCh) == 1); // ★ 起跑时不清(落地才清)
    r.out.cancelAnalysis();
    MonoMultiRig::pump(1000);
    CHECK(freezeOfW2a(r.out, v, kCh) == 1); // ★ 取消之后冻结仍在

    // 对照臂:同一请求真跑完 ⇒ 冻结位被清(P0-3 的承诺没被这次推迟弄丢)。
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/true));
    CHECK(freezeOfW2a(r.out, v, kCh) == 0);
}

// ---------------------------------------------------------------------------
// [SL-484] 契约 §1.9/§1.11:PRINT 态 C++ 硬拒绝切版本与复制版本。
//
// PRINT 用**真仲裁**造(SL-231 同款配方:分析出段表 → 开输出 → 走带回到段包络内),
// 不直接 setMode —— 生产上那道判据读的就是 timerCallback 求出来的档。
// 删除式落点 A:setVersionActive 里的 stepAuthority 判据 ⇒ ★A 红。
// 删除式落点 B:copyVersion 改回只判范围 ⇒ ★B 红(并连带 V2 段表被改)。
// 对照臂:关输出回 Follow ⇒ 两件都照常受理,且复制真的落地。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-484:PRINT 态切版本 / 复制版本被 C++ 硬拒绝", "[host][sl484][print][version]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.ph.timeSamples = 0; // 段包络从 0 附近起,理由见 SL-231 那条
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    r.out.setOutputEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);
    REQUIRE(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);
    REQUIRE(r.out.versionActive() == 1);

    const auto before = r.out.crvsSnapshot();
    // 前置:V1 与 V2 段表不同,否则「复制没发生」与「复制了同样的东西」分不开。
    REQUIRE_FALSE(sameTracksW2a(
        before,
        [&] {
            auto c = before;
            c.versions[1] = c.versions[0];
            return c;
        }(),
        2));

    CHECK_FALSE(r.out.setVersionActive(2)); // ★A
    CHECK(r.out.versionActive() == 1);
    CHECK(r.out.copyVersion(1, 2) == scvb::engine::CopyVersionResult::RejectedPrint); // ★B
    CHECK(sameTracksW2a(before, r.out.crvsSnapshot(), 2));

    // 对照臂:Follow 档两件都受理。
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(300);
    REQUIRE(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Follow);
    CHECK(r.out.copyVersion(1, 2) == scvb::engine::CopyVersionResult::Ok);
    {
        auto expect = before;
        expect.versions[1].tracks = expect.versions[0].tracks;
        CHECK(sameTracksW2a(expect, r.out.crvsSnapshot(), 2));
    }
    CHECK(r.out.setVersionActive(2));
    CHECK(r.out.versionActive() == 2);
}

// ---------------------------------------------------------------------------
// [SL-490/SL-491 复审] 分析在途时宿主载入工程 ⇒ 这一趟整份作废:段表不落进载入的工程,
// 清冻结位也不打到载入工程的冻结参数上。
//
// 载入的是**同一个版本号**的工程(存档时 versionActive=1,载入后仍是 1)—— 这正是「作业带
// 起跑版本号、落地不等即丢」挡不住的那一格,所以用它钉。
// 删除式两格(setStateInformation 里各动一处):
//   · 去掉 bump 代号 ⇒ ★2(冻结被清)与段表那条红;★1 仍绿(运行态是另一行清的)。
//   · 去掉清运行态那三行 ⇒ ★1 红(UI 会一直停在「分析中」)。
// ⚠ 钉不住的一半:handleAsyncUpdate 把比对挪进 lifecycleMutex_,挡的是**跨线程**交错
//   (比对通过 → 等锁 → 载入 → 落地)。本机台单线程泵消息,造不出那条交错,本格对它不敏感。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-491:分析在途时载入工程 ⇒ 这一趟作废,不清载入工程的冻结", "[host][sl491][sl490][analyze][state]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    r.out.setOutputEnabled(false); // Follow:与 PRINT 无关
    MonoMultiRig::pump(200);

    constexpr int kCh = 1;
    const int v = r.out.versionActive();
    setFreezeOnVersionW2a(r.out, v, kCh, 1);
    MonoMultiRig::pump(100);
    REQUIRE(freezeOfW2a(r.out, v, kCh) == 1);

    // 「另一份工程」= 此刻的存档(ch1 冻着、段表为此刻的样子)。
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);
    const auto before = r.out.crvsSnapshot();

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS, /*clearManual=*/true).ok);
    REQUIRE(r.out.analysisRunning());
    // 结果只在消息线程回落,这里还没泵过消息 ⇒ 载入必然发生在落地之前。
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    REQUIRE(r.out.versionActive() == v); // 前提:版本号没变(本格要钉的就是这种情形)
    CHECK_FALSE(r.out.analysisRunning()); // ★1 载入即作废
    CHECK_FALSE(r.out.runtime().analysisRunning);

    for (int waited = 0; waited < 20000 && r.out.analysisRunning(); waited += 50)
    {
        MonoMultiRig::pump(50);
    }
    MonoMultiRig::pump(1000);

    CHECK(freezeOfW2a(r.out, v, kCh) == 1); // ★2 载入工程的冻结没被清
    CHECK(sameTracksW2a(before, r.out.crvsSnapshot(), v)); // 段表仍是载入工程那一份
}

// ---------------------------------------------------------------------------
// [SL-527] Output 停用 / 冻结期间(releaseResources 之后、下次 prepareToPlay 之前)切版本与
// 「复制到…」不得被一直拒成 printing。
//
// 修前:播放头快照只在 processBlock 里发布,release 后冻在最后一帧(playing 位仍真),
// 25Hz tick 照常据此求 mode ⇒ 停在 Print ⇒ [SL-484] 那道 PRINT 闸拒切拒复制。
// 删除式落点:releaseResources 里补发「清 playing 位」快照那一段 ⇒ ★1/★2/★3 红。
// PRINT 配方与 SL-484 那格同款(真仲裁,不直接 setMode)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-527:releaseResources 后切版本 / 复制版本不再被拒成 printing", "[host][sl527][print][version]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.ph.timeSamples = 0;
    const double coveredS = r.capture();
    REQUIRE(coveredS > 0.0);
    REQUIRE(r.runAnalysisToCompletion(coveredS, /*clearManual=*/false));

    r.out.setOutputEnabled(true);
    r.ph.timeSamples = 0;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);
    // 前提:确实在 Print(否则下面「release 后受理」恒真)。
    REQUIRE(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);
    const auto shotBefore = r.out.playheadSnapshot();
    REQUIRE((shotBefore.flags & scvb::engine::kPlayheadIsPlaying) != 0);

    // ★ 停用:只 release,不再推块(宿主停用 / 冻结轨的真实形态)。
    r.out.releaseResources();
    MonoMultiRig::pump(300); // 若干拍 25Hz tick:修前 mode 在这里被冻结快照重新求成 Print
    const auto shotAfter = r.out.playheadSnapshot();
    CHECK((shotAfter.flags & scvb::engine::kPlayheadIsPlaying) == 0); // ★1
    CHECK(shotAfter.timeSamples == shotBefore.timeSamples); // 只清 playing 位,位置原样
    CHECK(r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Print); // ★2
    CHECK(r.out.copyVersion(1, 2) == scvb::engine::CopyVersionResult::Ok); // ★3
    CHECK(r.out.setVersionActive(2));
    CHECK(r.out.versionActive() == 2);

    // 恢复:重新 prepare 并推块后,首块重新发布真实的 playing ⇒ 照常回到 Print。
    REQUIRE(r.out.setVersionActive(1));
    r.out.prepareToPlay(kSr, kBlock);
    r.ph.timeSamples = 0;
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);
    CHECK(r.out.getPrinter().mode() == scvb::engine::AuthorityMode::Print);
    r.out.setOutputEnabled(false);
    MonoMultiRig::pump(200);
}

// ---------------------------------------------------------------------------
// [SL-531] 撤销 / 重做 / 切版本 / 载入工程真的发生时,丢弃已排未到点的松手档重分段防抖。
//
// 修前:防抖计时器在 C++ 侧(tickResegmentDebounce),web 的 settlePendingEdits 够不着 ⇒
// 松手后 300ms 内 Ctrl+Z / Ctrl+Shift+Z / 切版本 / 宿主载入工程,重分段随后落进撤销后的
// 段表、新版本或刚载入的工程,且作为新事务入栈(撤销那两条路上顺带清空重做栈)。
// 删除式四格,每格只动一处:undo() 里的丢弃 ⇒ ★U 红;redo() 里的 ⇒ ★R 红;
// setVersionActive 里的 ⇒ ★V 红;setStateInformation 里的 ⇒ ★L 红。各自独立成例,互不串台。
// 对照例(最后一格):栈空的撤销、切到同一版本都不丢 —— 否则「丢弃」与「防抖链断了」分不开,
// 也钉住「只在真的动了栈 / 真的切了版本时丢」这两个条件。
// 判据用机制(takeAnalysisDone 仍为 None + 修订号不动),不用段数(理由见 SL-255 那组)。
// ---------------------------------------------------------------------------
namespace
{
// 采一段分得开的素材、停走带(离开 PRINT,否则防抖被合法抑制)。analyze=true 时再分析一次,
// 并把那次完成位消费掉,免得下面「没跑」的断言被它喂饱。
double sl531Prepare(Rig& r, bool analyze)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    r.out.setCaptureEnabled(false);
    if (analyze)
    {
        REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
        waitAnalysis(r);
        REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
    }
    r.ph.playing = false;
    r.runBlocks(8, 0.0f); // 快照只在音频块里更新
    Rig::pumpMessages(200);
    REQUIRE(r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Print);
    // 与默认差得远:重分段真跑的话段表必变,「清空重做栈」那条才测得出来。
    r.out.runtime().vadThresholdDb = 12.0f;
    return coveredS;
}

void sl531WaitPastDebounce(Rig& r)
{
    Rig::pumpMessages(600); // 远超 300ms 窗(25Hz tick ⇒ 实际 300~340ms)
    waitAnalysis(r);
}
} // namespace

TEST_CASE("HOST SL-531:防抖窗内撤销 ⇒ 重分段不落进撤销后,重做栈还在", "[host][sl531][SL255][undo]")
{
    Rig r;
    sl531Prepare(r, /*analyze=*/true);

    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    REQUIRE(r.out.undo()); // 撤掉那次分析
    const auto revAfterUndo = r.out.crvsRevision();
    sl531WaitPastDebounce(r);

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★U
    CHECK(r.out.crvsRevision() == revAfterUndo);
    CHECK(r.out.redo()); // 用户可见的那一半:刚撤掉的那一步还能重做回来
}

TEST_CASE("HOST SL-531:防抖窗内重做 ⇒ 重分段不落进重做后", "[host][sl531][SL255][undo]")
{
    Rig r;
    sl531Prepare(r, /*analyze=*/true);
    REQUIRE(r.out.undo()); // 先撤掉分析,让重做栈里有东西;此时尚未布防,不涉及丢弃
    Rig::pumpMessages(100);

    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    REQUIRE(r.out.redo());
    const auto revAfterRedo = r.out.crvsRevision();
    sl531WaitPastDebounce(r);

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★R
    CHECK(r.out.crvsRevision() == revAfterRedo);
}

TEST_CASE("HOST SL-531:防抖窗内切版本 ⇒ 重分段不落进新版本", "[host][sl531][SL255][version]")
{
    Rig r;
    sl531Prepare(r, /*analyze=*/true);
    REQUIRE(r.out.versionActive() == 1);
    const auto before = r.out.crvsSnapshot();

    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    REQUIRE(r.out.setVersionActive(2));
    sl531WaitPastDebounce(r);

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★V
    CHECK(sameTracksW2a(before, r.out.crvsSnapshot(), 2)); // 新版本段表没被改
    CHECK(sameTracksW2a(before, r.out.crvsSnapshot(), 1)); // 旧版本同样没动(丢弃,不是冲刷)
}

TEST_CASE("HOST SL-531 对照:栈空的撤销 / 切到同一版本不丢防抖", "[host][sl531][SL255][undo][version]")
{
    Rig r;
    sl531Prepare(r, /*analyze=*/false); // 不分析 ⇒ 撤销栈为空

    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    CHECK_FALSE(r.out.undo()); // 前提:栈空,什么都没撤
    CHECK_FALSE(r.out.redo());
    CHECK(r.out.setVersionActive(r.out.versionActive())); // 同一版本:no-op
    sl531WaitPastDebounce(r);

    // 删掉 undo/redo 的 `if (ok)` 或切版本的 `versionActive_ != version` 任一条件 ⇒ 这里红。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
}

TEST_CASE("HOST SL-531:防抖窗内宿主载入工程 ⇒ 重分段不落进刚载入的工程", "[host][sl531][SL255][state]")
{
    Rig r;
    sl531Prepare(r, /*analyze=*/true);

    // 「另一份工程」= 此刻的存档(与 SL-491 那格同一配方)。
    juce::MemoryBlock blob;
    r.out.getStateInformation(blob);
    REQUIRE(blob.getSize() > 0);

    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    r.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    // 载入会把 vadThresholdDb 读回存档里的值;重设成远离默认,确保「真跑了」的话段表必变。
    r.out.runtime().vadThresholdDb = 12.0f;
    const auto revAfterLoad = r.out.crvsRevision();
    const auto loaded = r.out.crvsSnapshot();
    sl531WaitPastDebounce(r);

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★L
    CHECK(r.out.crvsRevision() == revAfterLoad);
    CHECK(sameTracksW2a(loaded, r.out.crvsSnapshot(), r.out.versionActive())); // 载入的段表原样
}

// ---------------------------------------------------------------------------
// [SL-532] 撤销 / 重做真的动了栈时,**已经在跑**的分析整份作废([J110] 用户裁定「取消」)。
//
// 修前:undo()/redo() 只丢待触发的防抖([SL-531]),不碰在途分析 ⇒ 分析随后作为新事务落进
// 撤销(重做)后的状态,并清空重做栈。修法与 setStateInformation 载入那处同形:bump 代号 +
// 清运行态三件(`abandonAnalysisInFlight`),调用点在 undo()/redo() 的 `if (ok)` 里。
//
// 两个时间窗都钉:
//   · 窗 a(撤销那格):作业线程还在跑;
//   · 窗 b(重做那格):作业已把结果交进槽、AsyncUpdater 已投递,但还没泵消息(没落地)——
//     此时 analysisRunning_ 仍为真,只有代号门挡得住;作业不再写进度,「进度归零」才测得稳。
// 判据用机制(takeAnalysisDone 仍为 None + 修订号不动),不用段数(理由见 SL-255 那组)。
//
// 删除式(每格只动一处):
//   D1 undo() 里那次调用 ⇒ ★U 红;D2 redo() 里那次 ⇒ ★R 红;
//   D3 helper 里 bump 代号 ⇒ ★U3/★R3 红(运行态两条 CHECK 仍绿);
//   D4 清 runtime_.analysisRunning ⇒ ★U2/★R2 红;D5 清 analysisRunning_ ⇒ ★U1/★R1 红;
//   D6 清 analysisProgress ⇒ ★R4 红;
//   D7 undo() 的调用挪出 `if (ok)` ⇒ ★CU 红;D7r redo() 同 ⇒ ★CR 红;
//   D8 helper 开头的「没在跑就不动」⇒ ★N 红。
// ---------------------------------------------------------------------------
namespace
{
// 与 sl531Prepare 同一配方,少了最后那句把 VAD 阈值拧远 —— 本组要的是「在途那一趟若落地,
// 一定会被看见」,阈值留默认。
double sl532Prepare(Rig& r, bool analyze)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    captureSpacedBursts(r);
    Rig::pumpMessages(400);
    const double coveredS = r.out.coverageOf(kTestChannel, 0.0, 60.0).coveredS;
    REQUIRE(coveredS > 2.0);
    r.out.setCaptureEnabled(false);
    if (analyze)
    {
        REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
        waitAnalysis(r);
        REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
    }
    r.ph.playing = false;
    r.runBlocks(8, 0.0f);
    Rig::pumpMessages(200);
    REQUIRE(r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Print);
    return coveredS;
}

// 不泵消息地等作业线程报到 1.0(流水线最后一次进度回调在交接之前),再等交接完成。
// 不泵 ⇒ AsyncUpdater 投递的那条落地消息留在队列里,结果「已交接、未落地」。
bool sl532WaitHandedOffNoPump(Rig& r)
{
    for (int waited = 0; waited < 20000; waited += 20)
    {
        if (r.out.runtime().analysisProgress.load(std::memory_order_relaxed) >= 1.0f)
        {
            juce::Thread::sleep(300);
            return true;
        }
        juce::Thread::sleep(20);
    }
    return false;
}

// 被作废的那一趟没人 signal,线程会跑完;等它把进度推到 1.0 再泵一阵,让它的落地消息(若有)被处理。
void sl532DrainOrphan(Rig& r)
{
    for (int waited = 0; waited < 20000; waited += 50)
    {
        Rig::pumpMessages(50);
        if (r.out.runtime().analysisProgress.load(std::memory_order_relaxed) >= 1.0f)
        {
            break;
        }
    }
    Rig::pumpMessages(1000);
}
} // namespace

TEST_CASE("HOST SL-532:分析在跑时撤销 ⇒ 这一趟整份丢弃,重做栈还在", "[host][sl532][analyze][undo]")
{
    Rig r;
    const double coveredS = sl532Prepare(r, /*analyze=*/true); // 撤销栈:[分析 A]

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    REQUIRE(r.out.analysisRunning());
    REQUIRE(r.out.undo()); // 撤掉 A;B 还在跑(窗 a)
    CHECK_FALSE(r.out.analysisRunning()); // ★U1
    CHECK_FALSE(r.out.runtime().analysisRunning); // ★U2
    const auto revAfterUndo = r.out.crvsRevision();

    sl532DrainOrphan(r);

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★U3
    CHECK(r.out.crvsRevision() == revAfterUndo);
    CHECK(r.out.redo()); // 用户可见的那一半:刚撤掉的 A 还能重做回来
}

TEST_CASE("HOST SL-532:结果已交接未落地时重做 ⇒ 同样丢弃,进度归零", "[host][sl532][analyze][undo]")
{
    Rig r;
    const double coveredS = sl532Prepare(r, /*analyze=*/true);
    REQUIRE(r.out.undo()); // 让重做栈里有 A;此刻没有在跑的分析
    Rig::pumpMessages(100);

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    REQUIRE(sl532WaitHandedOffNoPump(r)); // 窗 b:交接完、未落地
    REQUIRE(r.out.analysisRunning()); // 前提:落地前 analysisRunning_ 仍为真
    REQUIRE(r.out.redo());
    CHECK_FALSE(r.out.analysisRunning()); // ★R1
    CHECK_FALSE(r.out.runtime().analysisRunning); // ★R2
    CHECK(r.out.runtime().analysisProgress.load(std::memory_order_relaxed) == 0.0f); // ★R4
    const auto revAfterRedo = r.out.crvsRevision();

    Rig::pumpMessages(1000); // 那条落地消息在这里被处理 —— 代号不符应整份丢弃

    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::None); // ★R3
    CHECK(r.out.crvsRevision() == revAfterRedo);
}

TEST_CASE("HOST SL-532 对照:栈空的撤销不取消在途分析", "[host][sl532][analyze][undo]")
{
    Rig r;
    const double coveredS = sl532Prepare(r, /*analyze=*/false); // 撤销栈为空

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    CHECK_FALSE(r.out.undo()); // 前提:栈空,什么都没撤
    CHECK(r.out.analysisRunning()); // ★CU 照常在跑
    waitAnalysis(r);
    // 这一趟照常落地 —— 同时证明本组「落地会被看见」的判据不是空真。
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
}

TEST_CASE("HOST SL-532 对照:栈空的重做不取消在途分析", "[host][sl532][analyze][undo]")
{
    Rig r;
    const double coveredS = sl532Prepare(r, /*analyze=*/false);

    REQUIRE(r.out.startAnalysis(0, 0.0, coveredS).ok);
    CHECK_FALSE(r.out.redo());
    CHECK(r.out.analysisRunning()); // ★CR
    waitAnalysis(r);
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
}

TEST_CASE("HOST SL-532 对照:没有在跑的分析时撤销不动运行态", "[host][sl532][analyze][undo]")
{
    Rig r;
    sl532Prepare(r, /*analyze=*/true); // A 已落地:progress=1、不在跑
    REQUIRE_FALSE(r.out.analysisRunning());
    REQUIRE(r.out.runtime().analysisProgress.load(std::memory_order_relaxed) == 1.0f);

    REQUIRE(r.out.undo());
    CHECK(r.out.runtime().analysisProgress.load(std::memory_order_relaxed) == 1.0f); // ★N
    CHECK_FALSE(r.out.analysisRunning());
}

// ---------------------------------------------------------------------------
// [SL-510] 版本复制的「零参数写入 / 零 gesture」(03 §5.3「明确不做的事」)钉在**生产路径**上。
//
// 原先这两条只钉在 `OutputAuthority::copyVersion`(曲线层)上,而那份实现零生产调用点
// ([J109] 已删)—— web 侧三处注释(mock / readback.js / smoke-tab1)拿它当「真机复制不写
// 参数面」的证据,证的其实是一段没人调用的代码。这里改在 processor 的 CRVS 事务上断。
// 两格:dst 不是活动版本、dst 是活动版本(后者会触发活动版本的曲线重绑)。
// 删除式:在 processor copyVersion 的 mutator 里注入一次 setValueNotifyingHost ⇒ ★Z 红。
// ---------------------------------------------------------------------------
namespace
{
struct CopyWriteSpy final : juce::AudioProcessorListener
{
    void audioProcessorParameterChanged(juce::AudioProcessor*, int, float) override { ++changed; }
    void audioProcessorChanged(juce::AudioProcessor*, const ChangeDetails&) override {}
    void audioProcessorParameterChangeGestureBegin(juce::AudioProcessor*, int) override { ++begins; }
    void audioProcessorParameterChangeGestureEnd(juce::AudioProcessor*, int) override { ++ends; }
    int changed = 0;
    int begins = 0;
    int ends = 0;
};

std::vector<float> sl510ParamValues(juce::AudioProcessor& p)
{
    std::vector<float> v;
    for (auto* prm : p.getParameters())
    {
        v.push_back(prm->getValue());
    }
    return v;
}
} // namespace

TEST_CASE("HOST SL-510:复制版本零参数写入、零 gesture(生产路径)", "[host][sl510][version][copy]")
{
    CopyWriteSpy spy; // 两个 spy 都比 rig 活得久(理由见 HOST SL-231 那格)
    CopyWriteSpy spy2;
    Rig r;
    sl532Prepare(r, /*analyze=*/true); // V1 有段表、V2 空
    r.out.setOutputEnabled(false);
    Rig::pumpMessages(200);
    REQUIRE(r.out.versionActive() == 1);
    const auto before = r.out.crvsSnapshot();
    // 前提:V1 与 V2 段表不同,否则「复制没发生」与「复制了同样的东西」分不开。
    REQUIRE_FALSE(sameTracksW2a(
        before,
        [&] {
            auto c = before;
            c.versions[1] = c.versions[0];
            return c;
        }(),
        2));

    // 格 1:dst(V2)不是活动版本。
    r.out.addListener(&spy);
    const auto p1 = sl510ParamValues(r.out);
    REQUIRE(r.out.copyVersion(1, 2) == scvb::engine::CopyVersionResult::Ok);
    CHECK(sl510ParamValues(r.out) == p1); // ★Z
    CHECK(spy.changed == 0);
    CHECK(spy.begins == 0);
    CHECK(spy.ends == 0);
    r.out.removeListener(&spy);
    {
        auto expect = before;
        expect.versions[1].tracks = expect.versions[0].tracks;
        CHECK(sameTracksW2a(expect, r.out.crvsSnapshot(), 2)); // 复制真的落地了
    }

    // 格 2:撤回复制,切到 V2(空),再把 V1 复制进**活动版本**。切版本本身会怎样动参数面
    // 不在本格判定面内,所以 spy 在切完之后才挂。
    REQUIRE(r.out.undo());
    REQUIRE(r.out.setVersionActive(2));
    Rig::pumpMessages(100);
    r.out.addListener(&spy2);
    const auto p2 = sl510ParamValues(r.out);
    REQUIRE(r.out.copyVersion(1, 2) == scvb::engine::CopyVersionResult::Ok);
    CHECK(sl510ParamValues(r.out) == p2); // ★Z
    CHECK(spy2.changed == 0);
    CHECK(spy2.begins == 0);
    CHECK(spy2.ends == 0);
    r.out.removeListener(&spy2);
}

// ===========================================================================
// [SL-472] 轨道页七项(enabled / label / participate_in_auto_pan / priority / lead_lock / lead_vol_exempt /
// pair_id)**随工程保存** —— 存 → 关 → 新实例载入 → 运行态与推给 Input 的广播区逐项一致。
//
// 用户 v5.6.18 真机实测(J113):「配对、优先级、命名全部没有保存下来,主唱锁定也没有保存下来」。
// 定谳:`runtime_.channels` 整节从未接过持久化 —— CFGS 不写、加载不读(STATE_SCHEMA §一 却一直列着)。
//
// 本用例钉**生产那几跳**(搬运层单档往返 / 旧档缺席 / 非法值回落 / 半截拒载在
// `tests/core/test_output_session.cpp` 的 [SL-472] 各格):
//   · 写入 —— `getStateInformation` 把 runtime_.channels 七项写进 CFGS(删掉那段 ⇒ ① 全红);
//   · 读取 + 应用 —— `setStateInformation` 把它们写回 runtime_(删掉那段 ⇒ ① 全红);
//   · 推送 —— 载入后 `++configSeq`,下一拍 `publishConfigBroadcast` 把新配置写进广播区,Input 看得到
//     (删掉那一行 ⇒ ② 红:广播区停在载入前那一份);
//   · 旧工程 —— abi=5 形态的 CFGS(无 channels 档)载入后七项回到**构造默认**,并与 codec 的
//     `OutputChannelState` 缺省值逐项对拍(两边的默认值各写了一份,见 OutputProcessor.h 那段注释)。
//   · 与 [SL-485] 共存 —— 同一份工程里带一节 44.1k 采的 FEAT:载入后 stale 仍亮、再存仍记 44100,
//     七项也不被那条路径覆盖(两者都在 setStateInformation 里、互不相干,这里钉「互不相干」)。
//
// ⚠ **离线不可达的那一跳照实登记**:`OutputEditor::buildStateSubtree` 把 runtime_.channels 装进
// `scvb.state` 回推给 web 页面 —— OutputEditor 依赖 WebView2,不在 host 套件的 TU 清单里(与 `HOST SL411`
// 头注同一笔账)。那一跳是**纯读** runtime_.channels(每 25Hz 全量比对下发),所以本用例对 runtime_ 的
// 逐项断言就是它的输入;但「装配那几行没写错」不在这里,别把这一格读成「web 回推已覆盖」。
// ===========================================================================
TEST_CASE("HOST SL472:轨道页七项随工程保存 —— 重开后运行态与广播区逐项一致,旧工程回默认,与 SL-485 共存",
          "[host][state][sl472]")
{
    const juce::String kLabelVox = juce::String::fromUTF8("\xE4\xB8\xBB\xE5\x94\xB1 Lead"); // 「主唱 Lead」
    const juce::String kLabelTest = juce::String::fromUTF8("\xE5\x92\x8C\xE5\xA3\xB0 R"); // 「和声 R」
    constexpr std::size_t kIdx = static_cast<std::size_t>(kTestChannel - 1);
    juce::MemoryBlock blob;

    {
        Rig r;
        r.ph.playing = true;
        REQUIRE(r.waitUntilInjected());
        Rig::pumpMessages(300);

        // 先装一节「44.1k 下采过 kTestChannel」的 FEAT(造法与 HOST SL-485 同源),好让本工程同时带着
        // SL-485 那条要往返的东西。
        {
            scvb::state::FeaturesData d;
            d.sampleRate = 44100;
            d.hopMs = 10;
            d.vadPresent = false;
            scvb::state::ChannelFeatures c;
            c.channelId = static_cast<std::uint8_t>(kTestChannel);
            constexpr std::uint32_t kHops = 64;
            c.coverage.push_back(scvb::state::HopRange{0, kHops});
            for (std::uint32_t i = 0; i < kHops; ++i)
            {
                c.kwDbq.push_back(static_cast<std::int16_t>(-3000));
                c.peakDbq.push_back(static_cast<std::int16_t>(-2000));
            }
            d.channels.push_back(std::move(c));
            juce::MemoryBlock base;
            r.out.getStateInformation(base);
            scvb::state::StateChunks chunks;
            REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(base.getData()), base.getSize(), chunks)
                        .status == scvb::state::StateLoadStatus::Ok);
            chunks.set(scvb::state::kFourccFeat, scvb::state::encodeFeatures(d));
            std::vector<std::uint8_t> withFeat;
            REQUIRE(scvb::state::encodeContainer(chunks, withFeat));
            r.out.setStateInformation(withFeat.data(), static_cast<int>(withFeat.size()));
            Rig::pumpMessages(100);
        }
        REQUIRE(r.out.captureStale(kTestChannel)); // 前提:SL-485 那一半在存盘前是亮的

        // 用户在轨道页上改的七项 —— 走桥面 setChannelConfig 阶段 2 用的同一个持锁口
        // `bridgeApplyChannelConfig`([SL-472 R1]),顺带钉住它「值变化才 ++configSeq、返回是否变化」。
        // 每项至少一条轨取非默认值;kTestChannel 那条多项同时非默认,好在 Input 侧广播区里逐项看得到。
        using Patch = ScvbOutputAudioProcessor::ChannelConfigPatch;
        {
            Patch p0;
            p0.label = kLabelVox;
            p0.leadLock = true;
            p0.priority = 10;
            CHECK(r.out.bridgeApplyChannelConfig(0, p0));
            const std::uint32_t seqAfter = r.out.runtime().configSeq;
            CHECK_FALSE(r.out.bridgeApplyChannelConfig(0, p0)); // 同值再下发:不算变化、不 bump
            CHECK(r.out.runtime().configSeq == seqAfter);
        }
        {
            Patch pt;
            pt.label = kLabelTest;
            pt.priority = 9;
            pt.leadLock = true;
            pt.leadVolExempt = true;
            pt.pairId = 4;
            pt.participate = false; // 显式不参与(默认是「未设置 ⇒ 参与」)
            CHECK(r.out.bridgeApplyChannelConfig(static_cast<int>(kIdx), pt));
        }
        {
            Patch p5;
            p5.enabled = false;
            p5.pairId = 4;
            CHECK(r.out.bridgeApplyChannelConfig(5, p5));
            Patch p6;
            p6.participate = true; // 显式参与:与「未设置」存成两个值
            // [SL-472 R2] 生效值没变(未设置本来就是参与)⇒ 不算变化、不 bump;但「显式设置」位已落下,
            // 重开后 c2[6].participateAutoPanSet 那一行钉它确实被存了下来。
            CHECK_FALSE(r.out.bridgeApplyChannelConfig(6, p6));
            CHECK(r.out.runtime().channels[6].participateAutoPanSet);
        }
        CHECK_FALSE(r.out.bridgeApplyChannelConfig(15, Patch{})); // 越界 index 不写
        {
            // [SL-472 R2] participate 按**生效值**判变化:从没动过的轨 8(生效 = 参与)只下发 false,
            // 必须算变化并 bump —— 按存储值判会得到「false == false 没变」,广播区停在「参与」。
            // 单字段 patch,不让别的字段的变化把 bump 带出来。
            CHECK_FALSE(
                r.out.runtime().channels[8].participateAutoPanSet); // 前提:轨 9 从没动过(CHECK:红了也让后面的格照跑)
            const std::uint32_t seqBefore = r.out.runtime().configSeq;
            Patch p8;
            p8.participate = false;
            CHECK(r.out.bridgeApplyChannelConfig(8, p8));
            CHECK(r.out.runtime().configSeq == seqBefore + 1u);
            // 反方向:显式设回 true(生效值 false → true)同样算变化。
            Patch p8b;
            p8b.participate = true;
            CHECK(r.out.bridgeApplyChannelConfig(8, p8b));
            // 再下发一次 true:生效值不变 ⇒ 不算变化。
            CHECK_FALSE(r.out.bridgeApplyChannelConfig(8, p8b));
        }
        Rig::pumpMessages(300);
        // 持锁口的 bump 真的把改动推到了广播区(存盘前,同一实例)。
        CHECK(juce::String::fromUTF8(r.in.bridgeTickSnapshot().broadcast.labels[kIdx]) == kLabelTest);
        // 读口:channelsSnapshot 与 runtime_ 同值。
        CHECK(r.out.channelsSnapshot()[kIdx].label == kLabelTest);

        r.out.getStateInformation(blob);
        REQUIRE(blob.getSize() > 0);
    } // 作用域退出 = 实例连同 runtime_ 一起没了(等价于关工程再打开)

    Rig r2;
    r2.ph.playing = true;
    REQUIRE(r2.waitUntilInjected());
    Rig::pumpMessages(300);
    // 前置:新实例是**构造默认**,且广播区里 kTestChannel 也是默认 —— 否则下面证明不了「载入真的改了它们」。
    REQUIRE(r2.out.runtime().channels[kIdx].priority == 5);
    REQUIRE(r2.out.runtime().channels[kIdx].label.isEmpty());
    {
        const auto snap0 = r2.in.bridgeTickSnapshot();
        REQUIRE(snap0.broadcastValid);
        REQUIRE(snap0.broadcast.channels[kIdx].priority == 5u);
    }

    r2.out.setStateInformation(blob.getData(), static_cast<int>(blob.getSize()));
    Rig::pumpMessages(300); // 让 25Hz Timer 把广播区写出去

    // ① 运行态逐项回到存盘那一份(用 CHECK:一格红了其余格照样要跑)。
    const auto& c2 = r2.out.runtime().channels;
    CHECK(c2[0].label == kLabelVox);
    CHECK(c2[0].leadLock);
    CHECK(c2[0].priority == 10);
    CHECK(c2[kIdx].label == kLabelTest);
    CHECK(c2[kIdx].priority == 9);
    CHECK(c2[kIdx].leadLock);
    CHECK(c2[kIdx].leadVolExempt);
    CHECK(c2[kIdx].pairId == 4);
    CHECK(c2[kIdx].participateAutoPanSet);
    CHECK_FALSE(c2[kIdx].participateAutoPan);
    CHECK_FALSE(c2[kIdx].participatesInAutoPan());
    CHECK_FALSE(c2[5].enabled);
    CHECK(c2[5].pairId == 4);
    CHECK(c2[6].participateAutoPanSet);
    CHECK(c2[6].participateAutoPan);
    CHECK_FALSE(c2[7].participateAutoPanSet); // 没动过的轨保持「未显式设置」
    CHECK(c2[7].participatesInAutoPan());
    CHECK(c2[7].enabled);
    CHECK(c2[7].priority == 5);

    // ② 推给 Input 的广播区(Input 轨道页读的就是这里)逐项一致。
    {
        const auto snap = r2.in.bridgeTickSnapshot();
        REQUIRE(snap.broadcastValid);
        const auto& m = snap.broadcast.channels[kIdx];
        CHECK(m.priority == 9u);
        CHECK(m.pair_id == 4u);
        CHECK((m.flags & scvb::kCfgFlagEnabled) != 0);
        CHECK((m.flags & scvb::kCfgFlagLeadLock) != 0);
        CHECK((m.flags & scvb::kCfgFlagLeadVolExempt) != 0);
        CHECK((m.flags & scvb::kCfgFlagParticipateAutoPan) == 0);
        CHECK(juce::String::fromUTF8(snap.broadcast.labels[kIdx]) == kLabelTest);
    }

    // ③ 与 SL-485 共存:同一份工程里的 44.1k 采集率随载入恢复、再存仍记 44100,且再存一次七项还在。
    CHECK(r2.out.captureStale(kTestChannel));
    CHECK(savedFeatSampleRate(r2.out) == 44100u);
    {
        juce::MemoryBlock again;
        r2.out.getStateInformation(again);
        r2.out.setStateInformation(again.getData(), static_cast<int>(again.getSize()));
        Rig::pumpMessages(100);
        CHECK(r2.out.runtime().channels[kIdx].label == kLabelTest);
        CHECK(r2.out.runtime().channels[0].priority == 10);
        CHECK(r2.out.captureStale(kTestChannel));
    }

    // ④ 旧工程(abi=5 形态:CFGS 没有 channels 档)⇒ 七项 × 15 轨回到构造默认,不残留上一份工程的值。
    {
        scvb::state::StateChunks chunks;
        REQUIRE(
            scvb::state::loadState(static_cast<const std::uint8_t*>(blob.getData()), blob.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
        scvb::state::Chunk* cfgs = nullptr;
        for (auto& ck : chunks.chunks)
        {
            if (ck.fourcc == scvb::state::kFourccCfgs)
            {
                cfgs = &ck;
            }
        }
        REQUIRE(cfgs != nullptr);
        REQUIRE(cfgs->payload.size() > 1860u);
        cfgs->payload.resize(cfgs->payload.size() - 1860u); // 砍掉 channels 那一整档
        chunks.abi = 5u;
        std::vector<std::uint8_t> old;
        REQUIRE(scvb::state::encodeContainer(chunks, old));
        r2.out.setStateInformation(old.data(), static_cast<int>(old.size()));
        Rig::pumpMessages(100);

        const OutputRuntimeState::Channel ctorDefault{};
        const scvb::state::OutputChannelState codecDefault{};
        // 两份默认值先互相对拍(改了一边忘了另一边,这里先红)。
        CHECK(ctorDefault.enabled == codecDefault.enabled);
        CHECK(ctorDefault.label.toStdString() == codecDefault.label);
        CHECK(ctorDefault.participateAutoPanSet ==
              (codecDefault.participateAutoPan != scvb::state::kOutputParticipateUnset));
        CHECK(static_cast<std::uint32_t>(ctorDefault.priority) == codecDefault.priority);
        CHECK(ctorDefault.leadLock == codecDefault.leadLock);
        CHECK(ctorDefault.leadVolExempt == codecDefault.leadVolExempt);
        CHECK(static_cast<std::uint32_t>(ctorDefault.pairId) == codecDefault.pairId);
        for (std::size_t t = 0; t < 15u; ++t)
        {
            INFO("channel index " << t);
            const auto& c = r2.out.runtime().channels[t];
            CHECK(c.enabled == ctorDefault.enabled);
            CHECK(c.label == ctorDefault.label);
            CHECK(c.participateAutoPanSet == ctorDefault.participateAutoPanSet);
            CHECK(c.participateAutoPan == ctorDefault.participateAutoPan);
            CHECK(c.priority == ctorDefault.priority);
            CHECK(c.leadLock == ctorDefault.leadLock);
            CHECK(c.leadVolExempt == ctorDefault.leadVolExempt);
            CHECK(c.pairId == ctorDefault.pairId);
        }
    }
}

// ---------------------------------------------------------------------------
// [J157 / SL-447] pan 曲线拖动实时预览(契约 §1.37 `previewPanCurve`)—— 真 Processor、真混音路径、
// 真消息循环(重试定时器是 juce::TimedCallback,只有泵消息它才转)。
// 断的是**听到的**(outBuf 峰值,不经电平表:电平表取块起点的仲裁目标,看不见 G 的淡入)与
// **记下的**(撤销栈 / 段真身 / 打印器与 viz 读的曲线对象)。
// ---------------------------------------------------------------------------
namespace
{

float outPeak(const Rig& r)
{
    return std::max(r.outBuf.getMagnitude(0, 0, kBlock), r.outBuf.getMagnitude(1, 0, kBlock));
}

// 宽 bell(Q=0.5 ⇒ 半宽 200°):立体声轨的左右两个子声像各查各的 G,窄了的话两侧查到的就不是 A。
std::vector<scvb::PanCurvePoint> wideBell(float db)
{
    scvb::PanCurvePoint p;
    p.angle = 0.0f;
    p.gainDb = db;
    p.shape = scvb::PanCurveShape::bell;
    p.q = 0.5f;
    p.side = scvb::PanCurveSide::out;
    return {p};
}

bool samePanPoints(const std::vector<scvb::PanCurvePoint>& a, const std::vector<scvb::PanCurvePoint>& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].angle != b[i].angle || a[i].gainDb != b[i].gainDb || a[i].shape != b[i].shape || a[i].q != b[i].q ||
            a[i].side != b[i].side)
            return false;
    }
    return true;
}

// 一块一块地跑(不泵消息:只量「音频线程拿到新快照之后几块听得到」),直到 pred(峰值) 成立;
// 返回用了几块,budget 块内没成立返回 -1。
template<typename Pred>
int blocksUntil(Rig& r, int budget, Pred pred)
{
    for (int b = 1; b <= budget; ++b)
    {
        r.runBlocks(1, 0.5f, /*pumpEveryN=*/0);
        if (pred(outPeak(r)))
            return b;
    }
    return -1;
}

// 边跑音频边泵消息(重试定时器要靠它转),直到 done() 成立;预算 maxRounds × (1 块 + 10 ms)。
template<typename Done>
bool pumpUntil(Rig& r, int maxRounds, Done done)
{
    for (int i = 0; i < maxRounds; ++i)
    {
        r.runBlocks(1, 0.5f, /*pumpEveryN=*/1, /*pumpMs=*/10);
        if (done())
            return true;
    }
    return false;
}

// 起一台在 FOLLOW 档出声的 Rig(pan 取 host 参数,默认居中),回报 G≡0 时的输出峰值。
float settleFollowBase(Rig& r)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.waitUntilAudioFlowing());
    r.out.setOutputEnabled(false);
    r.runBlocks(40, 0.5f);
    r.runBlocks(1, 0.5f, /*pumpEveryN=*/0);
    return outPeak(r);
}

} // namespace

TEST_CASE("HOST J157:拖动 pan 曲线 —— 音频在限速窗内跟随预览,预览不进撤销栈不写段真身,一次手势恰好一步",
          "[host][j157][pancurve]")
{
    using Req = scvb::output::OutputAuthority::PanCurvePreviewRequest;
    Rig r;
    const float base = settleFollowBase(r);
    REQUIRE(base > 0.05f);
    const int v = r.out.versionActive();
    // 先给本轨一条常值段(pan 0 = 居中,听感不变):打印器与 viz 读的是各轨曲线对象,从没分析过的轨
    // 那里是 nullptr —— 拿 nullptr 比「预览前后没换」恒等,那一格就空了。这一下本身入栈一步,
    // 所以下面「恰好一步」按**增量**数,不按「栈空」数。
    {
        int replacedSegments = 0;
        int replacedLocked = 0;
        REQUIRE(r.out.setTrackManual(kTestChannel, /*isPan=*/true, 0.0f, replacedSegments, replacedLocked));
    }
    r.runBlocks(8, 0.5f);
    const auto curvesBefore = r.out.authority().activeCurves();
    REQUIRE(curvesBefore[static_cast<std::size_t>(kTestChannel - 1)] != nullptr);
    const int stepsBefore = r.out.authority().undoManager().getUndoDescriptions().size();
    const auto panCurveBefore = r.out.crvsSnapshot().versions[static_cast<std::size_t>(v - 1)].panCurve;

    // ① 第一份预览:闸门开着 ⇒ 就地发出(不等定时器);30 ms 淡入 = 1440 样本 < 3 块,再给 1 块余量。
    REQUIRE(r.out.previewPanCurve(v, wideBell(-12.0f)) == Req::accepted);
    CHECK_FALSE(r.out.panCurvePreviewPending());
    CHECK(blocksUntil(r, 4, [&](float p) { return p < base * 0.5f; }) > 0);

    // ② 紧接着第二份:限速(50 ms)与回收闸拦住 ⇒ 待发。此后**不再有任何新请求**(手指停在半路),
    //    只靠重试定时器把它发出去 —— 删掉重试,这一格永远等不到。预算 2 s 给慢机;正常约 60 ms。
    REQUIRE(r.out.previewPanCurve(v, wideBell(0.0f)) == Req::accepted);
    CHECK(r.out.panCurvePreviewPending());
    CHECK(pumpUntil(r, 200, [&] { return !r.out.panCurvePreviewPending() && outPeak(r) > base * 0.9f; }));

    // ③ 预览期间:撤销栈零新增、段真身的 pan_curve 一个字节没动、打印器与 viz 读的曲线对象没换
    //    (预览不走 rebuildAllCurves,打印区间缓存与 viz 车道都不会因它刷新)。
    CHECK(r.out.authority().undoManager().getUndoDescriptions().size() == stepsBefore);
    CHECK(samePanPoints(r.out.crvsSnapshot().versions[static_cast<std::size_t>(v - 1)].panCurve, panCurveBefore));
    CHECK(r.out.authority().activeCurves() == curvesBefore);

    // ④ 拖回 -12 dB 再松手、提交同一组点 ⇒ 沿用预览那张表(不重烘、音频不开淡入窗口)。
    REQUIRE(r.out.previewPanCurve(v, wideBell(-12.0f)) == Req::accepted);
    REQUIRE(pumpUntil(r, 200, [&] { return !r.out.panCurvePreviewPending() && outPeak(r) < base * 0.5f; }));
    r.runBlocks(4, 0.5f, /*pumpEveryN=*/0); // 2048 样本 > 1440:让这份预览自己的淡入窗口先走完
    REQUIRE(r.out.authority().arbiter().panCurveXfadeRemaining() == 0);
    const auto previewLut = r.out.authority().panCurvePreviewLut();
    REQUIRE(previewLut != nullptr);
    REQUIRE(r.out.setPanCurve(v, wideBell(-12.0f)));
    CHECK(r.out.authority().activePanCurveLut() == previewLut);
    CHECK_FALSE(r.out.authority().panCurvePreviewLive());
    r.runBlocks(1, 0.5f, /*pumpEveryN=*/0);
    CHECK(r.out.authority().arbiter().panCurveXfadeRemaining() == 0);
    CHECK(outPeak(r) < base * 0.5f);

    // ⑤ 一次手势(三份预览 + 一次松手)恰好一条撤销步,就是这次松手;撤掉它就回到 G≡0。
    const auto steps = r.out.authority().undoManager().getUndoDescriptions();
    CHECK(steps.size() == stepsBefore + 1);
    CHECK(steps[0] == "Set pan curve"); // JUCE:下标 0 = 最近一步
    REQUIRE(r.out.undo());
    CHECK(r.out.authority().undoManager().getUndoDescriptions().size() == stepsBefore);
    CHECK(blocksUntil(r, 6, [&](float p) { return p > base * 0.9f; }) > 0);
}

TEST_CASE("HOST J157:撤回预览 / 旧版本号 / 点表没变的松手 —— 音频都回到已提交曲线", "[host][j157][pancurve]")
{
    using Req = scvb::output::OutputAuthority::PanCurvePreviewRequest;
    Rig r;
    const float base = settleFollowBase(r);
    REQUIRE(base > 0.05f);
    const int v = r.out.versionActive();

    // ① 撤回(桥面 previewPanCurve(v, null);编辑器关窗也走这一条)⇒ 回到已提交曲线(这里是 G≡0)。
    REQUIRE(r.out.previewPanCurve(v, wideBell(-12.0f)) == Req::accepted);
    REQUIRE(blocksUntil(r, 4, [&](float p) { return p < base * 0.5f; }) > 0);
    r.out.cancelPanCurvePreview();
    CHECK(blocksUntil(r, 6, [&](float p) { return p > base * 0.9f; }) > 0);
    CHECK_FALSE(r.out.authority().undoManager().canUndo());

    // ② 旧版本号(UI 在「切版本已发出、回声未到」窗口里捕获的)⇒ staleVersion,音频不动。
    const int other = (v == 1) ? 2 : 1;
    CHECK(r.out.previewPanCurve(other, wideBell(-12.0f)) == Req::staleVersion);
    CHECK_FALSE(r.out.panCurvePreviewPending());
    CHECK(blocksUntil(r, 6, [&](float p) { return p < base * 0.5f; }) < 0);

    // ③ 拖出去又拖回原处松手:提交的点表与已提交的一字不差(authority 那边走 no-op、不碰预览),
    //    processor 的松手路径必须自己撤预览 —— 否则最后那份预览会一直留在音频里。
    REQUIRE(r.out.previewPanCurve(v, wideBell(-12.0f)) == Req::accepted);
    REQUIRE(pumpUntil(r, 200, [&] { return !r.out.panCurvePreviewPending() && outPeak(r) < base * 0.5f; }));
    REQUIRE(r.out.setPanCurve(v, {})); // 已提交的就是空表(从没画过)
    CHECK_FALSE(r.out.authority().panCurvePreviewLive());
    CHECK(blocksUntil(r, 6, [&](float p) { return p > base * 0.9f; }) > 0);
}

TEST_CASE("HOST SL-451:setPanCurve 带旧版本号 —— 拒绝且什么都不写;版本相符照常写入", "[host][sl451][pancurve]")
{
    Rig r;
    REQUIRE(r.out.versionActive() == 1);
    REQUIRE(r.out.setPanCurve(1, wideBell(-3.0f)));
    REQUIRE(r.out.setVersionActive(2));
    REQUIRE(r.out.setPanCurve(2, wideBell(-6.0f)));
    const auto panCurveOf = [&](int v) {
        return r.out.crvsSnapshot().versions[static_cast<std::size_t>(v - 1)].panCurve;
    };
    const auto lutBefore = r.out.authority().activePanCurveLut();
    const int stepsBefore = r.out.authority().undoManager().getUndoDescriptions().size();
    using Req = scvb::output::OutputAuthority::PanCurvePreviewRequest;
    REQUIRE(r.out.previewPanCurve(2, wideBell(-9.0f)) == Req::accepted);
    const auto previewBefore = r.out.authority().panCurvePreviewLut();
    REQUIRE(previewBefore != nullptr); // 预览已经发布出去,下面「预览没被动过」才有东西可比
    REQUIRE(r.out.authority().panCurvePreviewLive());

    // 「切版本已生效、UI 还没收到回声」时送来的 V1 点表;越界的版本号同一口径。
    for (const int stale : {1, 0, 3, -1})
    {
        INFO("stale = " << stale);
        CHECK_FALSE(r.out.setPanCurve(stale, wideBell(-12.0f)));
        CHECK(samePanPoints(panCurveOf(1), wideBell(-3.0f)));
        CHECK(samePanPoints(panCurveOf(2), wideBell(-6.0f)));
        CHECK(r.out.authority().undoManager().getUndoDescriptions().size() == stepsBefore);
        CHECK(r.out.authority().panCurvePreviewLut() == previewBefore);
        CHECK(r.out.authority().panCurvePreviewLive());
    }
    r.out.cancelPanCurvePreview();
    CHECK(r.out.authority().activePanCurveLut() == lutBefore);

    CHECK(r.out.setPanCurve(2, wideBell(-12.0f)));
    CHECK(samePanPoints(panCurveOf(2), wideBell(-12.0f)));
    CHECK(samePanPoints(panCurveOf(1), wideBell(-3.0f)));
    CHECK(r.out.authority().undoManager().getUndoDescriptions().size() == stepsBefore + 1);

    // 没给版本(桥面不传 v 的老调用形态)⇒ 写激活版本,跟着切换走,不回 false。
    REQUIRE(r.out.setVersionActive(1));
    CHECK(r.out.setPanCurve(std::nullopt, wideBell(-15.0f)));
    CHECK(samePanPoints(panCurveOf(1), wideBell(-15.0f)));
    CHECK(samePanPoints(panCurveOf(2), wideBell(-12.0f)));
}

// ---------------------------------------------------------------------------
// pan 曲线只在播放时叠加(变更文档 20261101-pan-curve-playback-only.md)。
//
// 三条用例对应对用户的三条承诺:
//   ① 分析不读曲线:同一份采集换曲线重新分析,段表逐位相同;
//   ② 写入不受曲线影响:打印器读的是各轨 pan/vol 曲线,里面没有 G;
//   ③ 播放仍然叠加:输出按 G(P_eff) 变,而且和宿主参数(用户画的自动化)互不覆盖。
// ---------------------------------------------------------------------------
namespace
{

// 只压右半边。**必须左右不对称**:对称曲线左右压得一样多,左右平衡本来就不变,
// 曲线就算还接在分析里,用例①也照样全绿(wideBell 就是这种曲线,不能拿来测这件事)。
std::vector<scvb::PanCurvePoint> rightShelf(float db)
{
    scvb::PanCurvePoint p;
    p.angle = 10.0f;
    p.gainDb = db;
    p.shape = scvb::PanCurveShape::shelf;
    p.q = 2.0f;
    p.side = scvb::PanCurveSide::right;
    return {p};
}

using SegTables = std::vector<std::vector<std::array<double, 5>>>;

SegTables segTablesOf(MonoMultiRig& r)
{
    SegTables t;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        t.push_back(r.segTableOf(ch));
    }
    return t;
}

// 两份段表里 volDb 的最大差。判据仍是逐位相等,这个数只为红的时候说得清差多少。
double maxVolDiff(const SegTables& a, const SegTables& b)
{
    double d = 0.0;
    for (std::size_t ch = 0; ch < std::min(a.size(), b.size()); ++ch)
    {
        for (std::size_t s = 0; s < std::min(a[ch].size(), b[ch].size()); ++s)
        {
            d = std::max(d, std::abs(a[ch][s][3] - b[ch][s][3]));
        }
    }
    return d;
}

} // namespace

TEST_CASE("HOST 曲线不进分析:换曲线重新分析,段表逐位相同(全量 / 范围 / 另一版本)", "[host][analyze][pancurve]")
{
    MonoMultiRig r;
    r.variedCrest = true; // 三轨能量各异,左右平衡才有东西可解。必须在采集之前置位
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 1.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    const auto analyze = [&r](double startS, double endS) {
        REQUIRE(r.runAnalysisIn(startS, endS, /*clearManual=*/true));
        return segTablesOf(r);
    };

    const auto curve = rightShelf(-12.0f);
    const int v1 = r.out.versionActive();

    // ---- 全量 ----
    const SegTables flatFull = analyze(win.startS, win.endS);
    REQUIRE(r.fallbackLevel() >= 1); // 0 = 这次没跑过平衡,下面的相等全是空过

    // 前提:各轨确实落在曲线增益差得开的位置。差不开的话,曲线接在分析里也改不动解,
    // 下面的相等同样是空过。
    double gMin = std::numeric_limits<double>::max();
    double gMax = std::numeric_limits<double>::lowest();
    const auto pans = r.pansOf();
    REQUIRE_FALSE(pans.empty());
    for (const double p : pans)
    {
        const double g = scvb::evalCurve(curve, p);
        gMin = std::min(gMin, g);
        gMax = std::max(gMax, g);
    }
    INFO("各段 pan 上曲线增益的跨度 = " << (gMax - gMin) << " dB");
    REQUIRE(gMax - gMin > 3.0);

    REQUIRE(r.out.setPanCurve(v1, curve));
    const SegTables curvedFull = analyze(win.startS, win.endS);
    INFO("全量:volDb 最大差 = " << maxVolDiff(flatFull, curvedFull));
    CHECK((curvedFull == flatFull)); // 把曲线接回 startAnalysis ⇒ 这里红

    // ---- 范围 ----
    // 范围分析的产物取决于范围外的既有段,所以两边都从同一份全量段表起步。
    const double len = win.endS - win.startS;
    const double rangeStartS = win.startS + len * 0.25;
    const double rangeEndS = win.startS + len * 0.75;
    REQUIRE(r.out.setPanCurve(v1, {}));
    (void)analyze(win.startS, win.endS);
    const SegTables flatRange = analyze(rangeStartS, rangeEndS);
    (void)analyze(win.startS, win.endS);
    REQUIRE(r.out.setPanCurve(v1, curve));
    const SegTables curvedRange = analyze(rangeStartS, rangeEndS);
    INFO("范围:volDb 最大差 = " << maxVolDiff(flatRange, curvedRange));
    CHECK((curvedRange == flatRange));

    // ---- 另一个版本:曲线按版本存,分析也不读那一份 ----
    REQUIRE(r.out.setVersionActive(2));
    const int v2 = r.out.versionActive();
    REQUIRE(v2 == 2);
    const SegTables flatV2 = analyze(win.startS, win.endS);
    REQUIRE(r.out.setPanCurve(v2, rightShelf(-6.0f)));
    const SegTables curvedV2 = analyze(win.startS, win.endS);
    INFO("V2:volDb 最大差 = " << maxVolDiff(flatV2, curvedV2));
    CHECK((curvedV2 == flatV2));
}

TEST_CASE("HOST 曲线不进写入:改曲线不改打印器读的值,写进宿主的 Pan/Vol 里没有 G", "[host][analyze][print][pancurve]")
{
    MonoMultiRig r;
    r.variedCrest = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 1.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));

    const int v = r.out.versionActive();
    const auto curve = rightShelf(-12.0f);

    // 打印器未冻结分支采样的就是这些曲线对象(AutomationPrinter 的 panAt / volAt)。
    const auto sampleCurves = [&] {
        std::vector<double> s;
        const auto curves = r.out.authority().activeCurves();
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            const auto* c = curves[static_cast<std::size_t>(ch - 1)];
            REQUIRE(c != nullptr);
            for (int k = 0; k <= 200; ++k)
            {
                const double t = win.startS + (win.endS - win.startS) * k / 200.0;
                s.push_back(c->panAt(t));
                s.push_back(c->volAt(t));
            }
        }
        return s;
    };
    const auto before = sampleCurves();
    REQUIRE(r.out.setPanCurve(v, curve));
    CHECK(sampleCurves() == before);

    // 找一条落在曲线压低区的轨:在那里 G 最大,混进打印值就看得出来。
    int rightCh = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount && rightCh == 0; ++ch)
    {
        if (scvb::evalCurve(curve, r.firstPan(ch)) < -6.0)
        {
            rightCh = ch;
        }
    }
    REQUIRE(rightCh != 0);

    // 端到端:打开输出、走带回已分析区域,宿主参数上的值就是曲线真身的值,不带 G。
    // 判据取「最近半秒内的真身值」:打印器在 25 Hz 定时器上采样,落在哪一拍取决于机器负载。
    r.out.setOutputEnabled(true);
    r.ph.timeSamples = static_cast<std::int64_t>(win.startS * kSr);
    r.runBlocks(120, 0.5f);
    MonoMultiRig::pump(400);

    const auto curves = r.out.authority().activeCurves();
    const auto* c = curves[static_cast<std::size_t>(rightCh - 1)];
    REQUIRE(c != nullptr);
    const auto* rawPan = r.out.getAPVTS().getRawParameterValue(scvb::params::panId(v, rightCh));
    const auto* rawVol = r.out.getAPVTS().getRawParameterValue(scvb::params::volId(v, rightCh));
    REQUIRE(rawPan != nullptr);
    REQUIRE(rawVol != nullptr);
    const double tEnd = static_cast<double>(r.ph.timeSamples) / kSr;
    double bestPan = std::numeric_limits<double>::max();
    double bestVol = std::numeric_limits<double>::max();
    for (int k = 0; k <= 50; ++k)
    {
        const double t = tEnd - 0.01 * k;
        bestPan = std::min(bestPan, std::abs(static_cast<double>(rawPan->load()) - c->panAt(t)));
        bestVol = std::min(bestVol, std::abs(static_cast<double>(rawVol->load()) - c->volAt(t)));
    }
    INFO("ch" << rightCh << " 打印值与真身的差:pan " << bestPan << ",vol " << bestVol);
    CHECK(bestPan < 0.5);
    CHECK(bestVol < 0.5); // G 在这里是 -12 dB,混进打印值的话差 12 dB
}

TEST_CASE("HOST 曲线仍在播放时叠加:输出按 G(P_eff) 变,宿主参数和曲线互不覆盖(实时 / 离线)", "[host][pancurve]")
{
    for (const bool offline : {false, true})
    {
        CAPTURE(offline);
        Rig r;
        if (offline)
        {
            r.in.setNonRealtime(true);
            r.out.setNonRealtime(true);
        }
        REQUIRE(settleFollowBase(r) > 0.05f); // FOLLOW 档:pan/vol 取宿主参数,等于用户在 DAW 里画的自动化

        const int v = r.out.versionActive();
        auto& apvts = r.out.getAPVTS();
        auto* panParam = apvts.getParameter(scvb::params::panId(v, kTestChannel));
        REQUIRE(panParam != nullptr);
        const auto* rawPan = apvts.getRawParameterValue(scvb::params::panId(v, kTestChannel));
        const auto* rawVol = apvts.getRawParameterValue(scvb::params::volId(v, kTestChannel));
        const float volBefore = rawVol->load();

        const auto setPan = [&](float pan) { panParam->setValueNotifyingHost(panParam->convertTo0to1(pan)); };
        struct LR
        {
            double l = 0.0;
            double r = 0.0;
        };
        const auto measure = [&r] {
            r.runBlocks(40, 0.5f); // 够走完参数平滑与 30 ms 曲线淡入
            r.runBlocks(1, 0.5f, /*pumpEveryN=*/0);
            return LR{r.outBuf.getMagnitude(0, 0, kBlock), r.outBuf.getMagnitude(1, 0, kBlock)};
        };
        // 解析期望走实时链同一个原语:Rig 的 Input 是立体声布局,左右同一路正弦,每轨 width 默认 100。
        const auto expected = [](const std::vector<scvb::PanCurvePoint>& points, float pan) {
            scvb::PanCurveLut lut;
            lut.rebuild(points);
            const scvb::PanCurveXfade xf{&lut, nullptr, 1.0f};
            float l = 0.0f;
            float rr = 0.0f;
            scvb::output::mixStereoSample(1.0f, 1.0f, pan, 0.0f, 100.0f, 100.0f, 1.0f, xf, l, rr);
            return LR{l, rr};
        };
        const auto db = [](double a, double b) { return 20.0 * std::log10(a / b); };

        const auto curve = rightShelf(-12.0f);

        // ---- 右 60:子声像 (-40, +100),只有右子声像被压 ----
        setPan(60.0f);
        const LR flatRight = measure();
        REQUIRE(flatRight.r > 0.05);
        REQUIRE(r.out.setPanCurve(v, curve));
        const LR curvedRight = measure();

        const LR e0 = expected({}, 60.0f);
        const LR e1 = expected(curve, 60.0f);
        REQUIRE(std::abs(db(e1.r, e0.r)) > 1.0); // 判别量:这个位置上曲线确实压得动,否则下面全是空过
        CHECK(db(curvedRight.l, flatRight.l) == Catch::Approx(db(e1.l, e0.l)).margin(0.1));
        CHECK(db(curvedRight.r, flatRight.r) == Catch::Approx(db(e1.r, e0.r)).margin(0.1));

        // 改曲线不碰宿主参数。
        CHECK(rawPan->load() == Catch::Approx(60.0f).margin(1e-3));
        CHECK(rawVol->load() == volBefore);

        // ---- 反过来:动宿主参数不碰曲线,曲线按新的角继续叠加 ----
        setPan(-60.0f); // 子声像 (-100, +40)
        const LR curvedLeft = measure();
        CHECK(samePanPoints(r.out.crvsSnapshot().versions[static_cast<std::size_t>(v - 1)].panCurve, curve));
        const LR e2 = expected(curve, -60.0f);
        CHECK(db(curvedLeft.l, curvedLeft.r) == Catch::Approx(db(e2.l, e2.r)).margin(0.1));
    }
}

// ---------------------------------------------------------------------------
// 每轨 width 和全局 Width 只在播放时起作用。这里钉真实链路:Input 走立体声布局,调了它们之后重新分析,结果不变。
// ---------------------------------------------------------------------------
TEST_CASE("HOST 每轨 width 与全局 Width 不进分析:调了之后重新分析,段表逐位相同", "[host][analyze][width]")
{
    MonoMultiRig r(2);
    r.variedCrest = true;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 1.0);
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        REQUIRE(r.out.runtime().channels[static_cast<std::size_t>(ch - 1)].sourceChannels == 2);
    }
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    const auto analyze = [&r, &win] {
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/true));
        std::vector<std::vector<std::array<double, 5>>> t;
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            t.push_back(r.segTableOf(ch));
        }
        return t;
    };

    const auto before = analyze();
    REQUIRE(r.fallbackLevel() >= 1); // 0 = 这次没跑过平衡,下面的相等是空过
    bool anyOffCentre = false;
    for (const double p : r.pansOf())
    {
        anyOffCentre = anyOffCentre || std::abs(p) > 30.0;
    }
    REQUIRE(anyOffCentre); // 全在中间时子声像对称,width 接进分析也改不动解

    const int v = r.out.versionActive();
    auto& apvts = r.out.getAPVTS();
    const auto setParam = [&apvts](const juce::String& id, float value) {
        auto* p = apvts.getParameter(id);
        REQUIRE(p != nullptr);
        p->setValueNotifyingHost(p->convertTo0to1(value));
    };
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        setParam(scvb::params::widthId(v, ch), 20.0f);
    }
    CHECK((analyze() == before));

    setParam("width", 40.0f);
    CHECK((analyze() == before));
}

// ===========================================================================
// [J146] 拖动档即时预览(契约 §1.18 / §1.19 拖动档 + §2.10 scvb.vadPreview + §1.27 vad 列)。
//
// 这里模拟 `OutputEditor::handleSetVadParams` 的 native 那一半:写 runtime → `armResegment` →
// `previewVadSegmentation()`(editor 本身编不进 host,它把返回的预览经 §2.10 发出去 —— 那一跳
// 由 `web-preview/tests/smoke-vad-preview.mjs` 的源码钉子守)。
//
// 素材是「两档响度」:4 段响的(0.5)+ 4 段轻的(0.002,低约 48 dB),中间长静音。默认门限下
// 轻的那几段判成无声;把门限拖到最低(−60)它们就该变有声 —— 阈值于是**有牙**,不会像单档
// 素材那样「随便拖,VAD 列都不动」而让判据空转。
//
// 删除式(每格只动一处落点,见 PR 描述):
//   D1 editor/processor 不重算预览(`previewVadSegmentation` 早退)⇒ ★P 红;
//   D2 `waveformOf` 不读覆盖层 ⇒ ★W 红;
//   D3 `finishAnalysis` 不收尾 ⇒ ★L 红;
//   D4 `discardPendingResegment` 不收尾 ⇒ ★U / ★V 红;
//   D5 timerCallback 不跑空闲收尾 ⇒ ★I 红;
//   D6 缓存命中判据删掉(每次重建)⇒ ★C 红;
//   D7 段不裁写回窗 ⇒ ★R 红;
//   D8 写回集不看「此刻已连接」([SL-535])⇒ ★N 红;
//   D9 重建不限频 ⇒ ★T 红;
//   D10 / D11 / D12 / D13 见下方「复审②」那一组的头注(★D / ★A / ★S)。
// ===========================================================================
namespace
{
constexpr int kJ146Cols = 256;

// 采两档响度的素材 → 按「松手那一趟会用的窗」(已采集时间线全长)分析一次 → 停走带离开 PRINT。
// 返回已采集时间线右端(秒)。
double j146Prepare(Rig& r)
{
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    r.out.setCaptureEnabled(true);
    Rig::pumpMessages(400);
    for (int i = 0; i < 4; ++i)
    {
        r.runBlocks(60, 0.5f, 4, 4); // 响
        r.runBlocks(200, 0.0f, 4, 4);
        r.runBlocks(60, 0.002f, 4, 4); // 轻(约 −48 dB:默认深度 30 dB 之外、最低门限的深度 52 dB 之内)
        r.runBlocks(200, 0.0f, 4, 4);
    }
    Rig::pumpMessages(400);
    r.out.setCaptureEnabled(false);
    const double extentS = r.out.capturedExtentSeconds();
    REQUIRE(extentS > 10.0);
    // 与松手档同一个窗分析(计算窗 = 写回窗 = 整条已采集时间线),vadP 于是与「默认参数下的预览」
    // 同窗同参 —— 下面「拖回默认 ⇒ VAD 列与分析结果逐位相同」那格才成立。
    REQUIRE(r.out.startAnalysis(0, 0.0, extentS, false, true).ok);
    waitAnalysis(r);
    REQUIRE(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Analyze);
    r.ph.playing = false;
    r.runBlocks(8, 0.0f);
    Rig::pumpMessages(200);
    REQUIRE(r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Print);
    return extentS;
}

int voicedCols(const std::vector<int>& vad)
{
    int n = 0;
    for (const int v : vad)
        n += v != 0 ? 1 : 0;
    return n;
}

// editor 的 handleSetVadParams 在写完 runtime 之后做的两件事(native 那一半)。
const ScvbOutputAudioProcessor::VadPreviewState& j146Drag(Rig& r, float thresholdDb)
{
    r.out.runtime().vadThresholdDb = thresholdDb;
    r.out.armResegment(ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    return r.out.previewVadSegmentation();
}
} // namespace

TEST_CASE("HOST J146:拖动档每次调用当场产出预览,段与 VAD 列随阈值变;存档字节 / CRVS / 撤销栈一个字节不动",
          "[host][j146]")
{
    Rig r;
    const double extentS = j146Prepare(r);
    const auto vadAnalyzed = r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad;
    const int voicedAnalyzed = voicedCols(vadAnalyzed);
    REQUIRE(voicedAnalyzed > 0); // 前置:分析确实写了 vadP(响的那几段)

    // 拖到最低门限:轻的那几段也该判成有声。**不排防抖**(这一格只看拖动档本身,不让松手那一趟混进来)。
    r.out.runtime().vadThresholdDb = -60.0f;
    juce::MemoryBlock stateBefore;
    r.out.getStateInformation(stateBefore);
    const auto revBefore = r.out.crvsRevision();
    auto& um = r.out.authority().undoManager();
    const bool canUndo0 = um.canUndo();
    const bool canRedo0 = um.canRedo();
    const auto units0 = um.getNumberOfUnitsTakenUpByStoredCommands();
    const auto desc0 = um.getUndoDescription();
    const auto seq0 = r.out.vadPreview().seq;

    const auto& pvLow = r.out.previewVadSegmentation();
    CHECK(pvLow.active); // ★P
    CHECK(pvLow.seq == seq0 + 1);
    CHECK((pvLow.tracksMask & (1u << (kTestChannel - 1))) != 0);
    const auto spansLow = pvLow.spans[kTestChannel - 1];
    INFO("spans@-60 = " << spansLow.size());
    // editor 读的是加锁版:头与快照必须与无锁引用同一份。
    CHECK(r.out.vadPreviewHead().seq == pvLow.seq);
    CHECK(r.out.vadPreviewHead().active);
    CHECK(r.out.vadPreviewSnapshot().spans[kTestChannel - 1] == spansLow);
    CHECK(spansLow.size() >= 8); // 4 响 + 4 轻,各自成段
    for (const auto& sp : spansLow)
    {
        CHECK(sp.second > sp.first);
        CHECK(sp.first >= pvLow.startS - 1e-9);
        CHECK(sp.second <= pvLow.endS + 1e-9);
    }

    const auto vadLow = r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad;
    INFO("voiced cols: analyzed=" << voicedAnalyzed << " preview@-60=" << voicedCols(vadLow));
    CHECK(voicedCols(vadLow) > voicedAnalyzed); // ★W VAD 列跟着即时重判决走(覆盖层)

    // 非破坏:存档字节(CRVS / FEAT 含 vadP / CFGS 全在里面)逐字节不变、修订号不动、撤销栈不动。
    juce::MemoryBlock stateAfter;
    r.out.getStateInformation(stateAfter);
    CHECK(stateAfter == stateBefore);
    CHECK(r.out.crvsRevision() == revBefore);
    CHECK(um.canUndo() == canUndo0);
    CHECK(um.canRedo() == canRedo0);
    CHECK(um.getNumberOfUnitsTakenUpByStoredCommands() == units0);
    CHECK(um.getUndoDescription() == desc0);

    // 拖回默认:预览跟着回来,而且这时的覆盖层与分析写下的 vadP 逐位相同(同参数、同特征、同窗)。
    r.out.runtime().vadThresholdDb = scvb::state::kOutputVadThresholdDbDefault;
    const auto& pvDef = r.out.previewVadSegmentation();
    CHECK(pvDef.seq == seq0 + 2);
    CHECK(pvDef.spans[kTestChannel - 1].size() < spansLow.size());
    CHECK(r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad == vadAnalyzed);
}

TEST_CASE("HOST J146:松手那一趟落地 ⇒ 预览收尾、内存归零,VAD 列与拖动时看到的逐位相同", "[host][j146][SL255]")
{
    Rig r;
    const double extentS = j146Prepare(r);
    const auto& pv = j146Drag(r, -60.0f);
    REQUIRE(pv.active);
    const auto seqDrag = pv.seq;
    const auto vadPreviewed = r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad;
    REQUIRE(r.out.vadPreviewBytes() > 0);

    Rig::pumpMessages(600); // 过 300ms 防抖(25Hz tick ⇒ 实际 300~340ms)
    waitAnalysis(r);
    CHECK(r.out.takeAnalysisDone() == ScvbOutputAudioProcessor::AnalysisDoneReason::Vad);
    CHECK_FALSE(r.out.vadPreview().active); // ★L 落地即收尾(空闲收尾要 1.5s,这里远没到)
    CHECK(r.out.vadPreview().seq == seqDrag + 1); // 恰好一帧收尾
    CHECK(r.out.vadPreviewBytes() == 0);
    // 覆盖层撤了,VAD 列现在读的是松手那一趟写下的 vadP —— 与拖动时预览的逐位相同。
    CHECK(r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad == vadPreviewed);
}

TEST_CASE("HOST J146:缓存命中 —— 连拖 40 次只建一次基准、占用不随次数涨;特征一改,限频 1s 后重建", "[host][j146]")
{
    Rig r;
    const double extentS = j146Prepare(r);
    const auto builds0 = r.out.vadPreviewCacheBuilds();
    std::size_t bytesAfter2 = 0;
    for (int i = 0; i < 40; ++i)
    {
        r.out.runtime().vadThresholdDb = (i % 2) == 0 ? -60.0f : -20.0f;
        REQUIRE(r.out.previewVadSegmentation().active);
        if (i == 1)
            bytesAfter2 = r.out.vadPreviewBytes();
    }
    CHECK(r.out.vadPreviewCacheBuilds() == builds0 + 1); // ★C
    INFO("bytes after 2 drags = " << bytesAfter2 << ", after 40 = " << r.out.vadPreviewBytes());
    CHECK(r.out.vadPreviewBytes() == bytesAfter2); // 占用只随时间线 × 轨数,不随拖动次数

    // 特征变了(清掉一小段覆盖 = 采集面被改,边播边采时每 25Hz 就是这样)。
    REQUIRE(r.out.clearCoverage(static_cast<std::uint16_t>(1u << (kTestChannel - 1)), extentS * 0.5,
                                extentS * 0.5 + 0.5) > 0.0);
    // [J146 复审①] 距上次重建不足 1s ⇒ **不重建**,沿用旧缓存按**当前参数**照跑 —— 虚影仍随拖动变。
    const auto seqBefore = r.out.vadPreview().seq;
    const auto spansAt20 = r.out.vadPreview().spans[kTestChannel - 1].size(); // 上一拍停在 −20
    r.out.runtime().vadThresholdDb = -60.0f;
    const auto& pvT = r.out.previewVadSegmentation();
    REQUIRE(pvT.active);
    CHECK(r.out.vadPreviewCacheBuilds() == builds0 + 1); // ★T 限频期不重建
    CHECK(pvT.seq == seqBefore + 1); // 仍然当场出了一帧
    CHECK(pvT.spans[kTestChannel - 1].size() > spansAt20); // 而且是按新参数(−60 判得出轻的那几段)
    // 过了 1s:下一次拖动调用按新特征重建。中间每 400ms 拖一下,别让空闲收尾把预览收掉。
    for (int i = 0; i < 3; ++i)
    {
        Rig::pumpMessages(400);
        REQUIRE(r.out.previewVadSegmentation().active);
    }
    CHECK(r.out.vadPreviewCacheBuilds() == builds0 + 2); // ★C 特征一改就重建(限频之后)
}

TEST_CASE("HOST J146:丢弃事件(撤销 / 真切版本)收尾预览", "[host][j146][sl531]")
{
    SECTION("撤销真的动了栈")
    {
        Rig r;
        j146Prepare(r);
        REQUIRE(j146Drag(r, -60.0f).active);
        const auto seq = r.out.vadPreview().seq;
        REQUIRE(r.out.undo()); // 撤掉那次分析
        CHECK_FALSE(r.out.vadPreview().active); // ★U
        CHECK(r.out.vadPreview().seq == seq + 1);
        CHECK(r.out.vadPreviewBytes() == 0);
    }
    SECTION("真切版本")
    {
        Rig r;
        j146Prepare(r);
        REQUIRE(j146Drag(r, -60.0f).active);
        REQUIRE(r.out.setVersionActive(2));
        CHECK_FALSE(r.out.vadPreview().active); // ★V
    }
    SECTION("对照:栈空的撤销 / 切到同一版本不收尾")
    {
        Rig r;
        j146Prepare(r);
        r.out.authority().undoManager().clearUndoHistory();
        REQUIRE(j146Drag(r, -60.0f).active);
        CHECK_FALSE(r.out.undo());
        CHECK(r.out.setVersionActive(r.out.versionActive()));
        CHECK(r.out.vadPreview().active);
    }
}

TEST_CASE("HOST J146:没人接手(抑制态松手)⇒ 空闲 1.5s 后收尾;之前不收", "[host][j146]")
{
    Rig r;
    j146Prepare(r);
    // 不排防抖 = 抑制态松手(PRINT / 分析中时 armResegment 什么都不排)的同一形态。
    r.out.runtime().vadThresholdDb = -60.0f;
    REQUIRE(r.out.previewVadSegmentation().active);
    Rig::pumpMessages(700);
    CHECK(r.out.vadPreview().active); // 对照:还没到 1.5s,不许早收
    Rig::pumpMessages(1300);
    CHECK_FALSE(r.out.vadPreview().active); // ★I
    CHECK(r.out.vadPreviewBytes() == 0);
}

TEST_CASE("HOST J146:范围档 ⇒ 预览只在写回窗内(段裁到窗、窗外 VAD 列不动)", "[host][j146]")
{
    Rig r;
    const double extentS = j146Prepare(r);
    const auto vadAnalyzed = r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad;
    const double a = extentS * 0.25;
    const double b = extentS * 0.75;
    r.out.runtime().rangeMode = 2; // manual
    r.out.runtime().rangeStartS = a;
    r.out.runtime().rangeEndS = b;
    const auto& pv = j146Drag(r, -60.0f);
    REQUIRE(pv.active);
    CHECK(pv.startS >= a - 0.011);
    CHECK(pv.endS <= b + 0.011);
    const auto& spans = pv.spans[kTestChannel - 1];
    REQUIRE_FALSE(spans.empty());
    for (const auto& sp : spans)
    {
        CHECK(sp.first >= pv.startS - 1e-9); // ★R
        CHECK(sp.second <= pv.endS + 1e-9);
    }
    // 窗外的列:覆盖层不管,仍是分析写下的那一份。
    const auto vadNow = r.out.waveformOf(kTestChannel, 0.0, extentS, kJ146Cols).vad;
    const double colS = extentS / kJ146Cols;
    int outsideSame = 0;
    int outsideTotal = 0;
    for (int i = 0; i < kJ146Cols; ++i)
    {
        const double c0 = colS * i;
        const double c1 = c0 + colS;
        if (c1 <= pv.startS || c0 >= pv.endS)
        {
            ++outsideTotal;
            outsideSame += vadNow[static_cast<std::size_t>(i)] == vadAnalyzed[static_cast<std::size_t>(i)] ? 1 : 0;
        }
    }
    REQUIRE(outsideTotal > 0);
    CHECK(outsideSame == outsideTotal);
    // 关掉这条轨 ⇒ 写回集为空 ⇒ 预览结束。
    r.out.runtime().channels[kTestChannel - 1].enabled = false;
    CHECK_FALSE(r.out.previewVadSegmentation().active);
    r.out.runtime().channels[kTestChannel - 1].enabled = true;
    REQUIRE(r.out.previewVadSegmentation().active); // 对照:开回来就又有了

    // [SL-535] 此刻没连上 Input ⇒ 松手那一趟不计它 ⇒ 预览也不画它(旧采集数据还在)。
    r.in.releaseResources();
    Rig::pumpMessages(200);
    REQUIRE_FALSE(scvb::output::isConnectedForDisplay(r.out.connSnapshot().channels[kTestChannel - 1]));
    REQUIRE(r.out.coverageOf(kTestChannel, 0.0, extentS).coveredS > 0.0);
    CHECK_FALSE(r.out.previewVadSegmentation().active); // ★N
    // 接回来:不改 enabled、不清数据,自动回到预览里。
    r.in.prepareToPlay(kSr, kBlock);
    REQUIRE(r.waitUntilInjected());
    CHECK(r.out.previewVadSegmentation().active);
}

// ---------------------------------------------------------------------------
// [J146 复审②] 调度两格 + 双轨两格。
//   ★D 自适应占空比:距上次重判决不足「耗时 × 2 / 下限」时,拖动调用只记「有待算」,25Hz 定时器按最新
//      参数补算(删除式 D10:去掉到点判据 ⇒ 第二发当场算、红;D11:定时器不补算 ⇒ 红)。
//   ★A 限频只数写回集里的缓存:上一拍唯一有缓存的轨刚出、另一条刚进 ⇒ 按首建,不收尾(删 inSet 条件 ⇒ 红)。
//   ★S 限频期覆盖层记哨兵:别的轨在采、把时间线延长,这条轨自己没被写过 ⇒ VAD 列也退回 vadP
//      (删哨兵、照记缓存序号 ⇒ 这条轨读到旧窗算的覆盖层 ⇒ 红)。
// ---------------------------------------------------------------------------
TEST_CASE("HOST J146:自适应占空比 —— 没到点的拖动调用只记待算,定时器按最新参数补算", "[host][j146]")
{
    Rig r;
    j146Prepare(r);
    r.out.setVadPreviewMinGapForTesting(400); // 本机小素材一次只要零点几毫秒,给判据一个确定的下限
    r.out.runtime().vadThresholdDb = -60.0f;
    r.out.requestVadPreview();
    const auto seq1 = r.out.vadPreview().seq;
    REQUIRE(r.out.vadPreview().active); // 第一发:从没算过 ⇒ 当场算
    const auto spans60 = r.out.vadPreview().spans[kTestChannel - 1].size();

    r.out.runtime().vadThresholdDb = scvb::state::kOutputVadThresholdDbDefault;
    r.out.requestVadPreview();
    CHECK(r.out.vadPreview().seq == seq1); // ★D 没到点:这一发不当场算
    Rig::pumpMessages(700); // 过下限;25Hz 定时器补算
    CHECK(r.out.vadPreview().seq == seq1 + 1); // ★D 补算了恰好一次
    CHECK(r.out.vadPreview().spans[kTestChannel - 1].size() < spans60); // 而且按的是最新参数(默认门限)
}

namespace
{
// Rig 之外再挂第二条轨(ch5)的 Input;推块时两条可分别开关(造「只有一条在写」的时刻)。
struct J146TwoTrack
{
    static constexpr int kChB = 5;
    Rig r;
    ScvbInputAudioProcessor inB;
    juce::AudioBuffer<float> bufB{2, kBlock};

    J146TwoTrack()
    {
        inB.setGroupId(kTestGroup);
        inB.setChannelId(kChB);
        inB.setPlayHead(&r.ph);
        inB.prepareToPlay(kSr, kBlock);
    }
    ~J146TwoTrack() { inB.releaseResources(); }

    void blocks(int n, bool a, bool b, float amp)
    {
        for (int i = 0; i < n; ++i)
        {
            if (a)
            {
                Rig::fillSine(r.inBuf, amp, r.ph.timeSamples);
                r.in.processBlock(r.inBuf, r.midi);
            }
            if (b)
            {
                Rig::fillSine(bufB, amp, r.ph.timeSamples);
                inB.processBlock(bufB, r.midi);
            }
            r.outBuf.clear();
            r.out.processBlock(r.outBuf, r.midi);
            if (r.ph.playing)
                r.ph.timeSamples += kBlock;
            if ((i % 4) == 3)
                Rig::pumpMessages(4);
        }
    }

    bool connected(int ch)
    {
        return scvb::output::isConnectedForDisplay(r.out.connSnapshot().channels[static_cast<std::size_t>(ch - 1)]);
    }

    // 两条都连上、都采一段(响 / 静交替),停走带。
    void prepare()
    {
        r.ph.playing = true;
        for (int w = 0; w < 4000 && !(connected(kTestChannel) && connected(kChB)); w += 40)
        {
            blocks(2, true, true, 0.25f);
            Rig::pumpMessages(20);
        }
        REQUIRE(connected(kTestChannel));
        REQUIRE(connected(kChB));
        r.out.setCaptureEnabled(true);
        Rig::pumpMessages(400);
        for (int i = 0; i < 3; ++i)
        {
            blocks(60, true, true, 0.5f);
            blocks(120, true, true, 0.0f);
        }
        Rig::pumpMessages(400);
        r.out.setCaptureEnabled(false);
        r.ph.playing = false;
        blocks(8, true, true, 0.0f);
        Rig::pumpMessages(200);
        REQUIRE(r.out.getPrinter().mode() != scvb::engine::AuthorityMode::Print);
    }
};
} // namespace

TEST_CASE("HOST J146:限频只数写回集里的缓存 —— 一条刚出一条刚进,按首建、不收尾", "[host][j146]")
{
    J146TwoTrack t;
    t.prepare();
    auto& rt = t.r.out.runtime();
    rt.vadThresholdDb = -60.0f;
    rt.channels[static_cast<std::size_t>(J146TwoTrack::kChB - 1)].enabled = false; // 先只有 A
    const auto& pvA = t.r.out.previewVadSegmentation();
    REQUIRE(pvA.active);
    REQUIRE(pvA.tracksMask == (1u << (kTestChannel - 1)));
    const auto seqA = pvA.seq;

    // 1s 之内:A 出、B 进。
    rt.channels[static_cast<std::size_t>(kTestChannel - 1)].enabled = false;
    rt.channels[static_cast<std::size_t>(J146TwoTrack::kChB - 1)].enabled = true;
    const auto& pvB = t.r.out.previewVadSegmentation();
    CHECK(pvB.active); // ★A 没被收尾(不闪)
    CHECK(pvB.seq == seqA + 1); // 恰好一帧,中间没有 active:false
    CHECK(pvB.tracksMask == (1u << (J146TwoTrack::kChB - 1)));
    CHECK_FALSE(pvB.spans[static_cast<std::size_t>(J146TwoTrack::kChB - 1)].empty());
}

TEST_CASE("HOST J146:限频期覆盖层记哨兵 —— 别的轨延长了时间线,这条轨的 VAD 列也退回 vadP", "[host][j146]")
{
    J146TwoTrack t;
    t.prepare();
    const double extent0 = t.r.out.capturedExtentSeconds();
    constexpr int kCols = 128;
    // 从没分析过 ⇒ vadP 全 0:这就是「退回 vadP」时该看到的那一份。
    const auto vadP = t.r.out.waveformOf(kTestChannel, 0.0, extent0, kCols).vad;
    // 采集开关先打开、让 Input 经 ctrl 广播(25Hz)看到它 —— 这一步不推块,谁都不写特征。
    // 放在首建**之前**:下面「B 接着采」必须落在首建后 1s 的限频窗里,不能把这段等待也算进去。
    t.r.out.setCaptureEnabled(true);
    Rig::pumpMessages(300);
    t.r.out.runtime().vadThresholdDb = -60.0f;
    REQUIRE(t.r.out.previewVadSegmentation().active);
    const auto builds1 = t.r.out.vadPreviewCacheBuilds();
    REQUIRE(t.r.out.waveformOf(kTestChannel, 0.0, extent0, kCols).vad != vadP); // 前置:覆盖层在用

    // 只让 B 接着采:A 一个字节都不写,时间线被 B 延长(计算窗变了,A 的修改序号没变)。
    // 推到时间线真的变长为止(特征经 Output 25Hz 拉取才入库),封顶约 0.8s,仍在限频窗内。
    t.r.ph.playing = true;
    for (int k = 0; k < 20 && !(t.r.out.capturedExtentSeconds() > extent0); ++k)
    {
        t.blocks(8, false, true, 0.5f);
        Rig::pumpMessages(30);
    }
    t.r.out.setCaptureEnabled(false);
    t.r.ph.playing = false;
    REQUIRE(t.r.out.capturedExtentSeconds() > extent0);
    REQUIRE(t.connected(kTestChannel)); // A 仍连着、仍在写回集里

    REQUIRE(t.r.out.previewVadSegmentation().active);
    REQUIRE(t.r.out.vadPreviewCacheBuilds() == builds1); // 前置:这一拍确实走了限频(没重建)
    CHECK(t.r.out.waveformOf(kTestChannel, 0.0, extent0, kCols).vad == vadP); // ★S
}

// ===========================================================================
// [SL-216 / J136] 主唱居中进分析计算。
//
// 用户裁定(J136):主唱居中由「播放期强制覆盖」改为进入分析引擎的槽位/平衡计算,其余声部据此排布。
// `lead_select` 是宿主可自动化的参数,插件拿不到宿主的自动化曲线,只能在**播放经过时**看到它的值 ——
// 所以 Output 在走带播放时逐块记下它(LeadRecorder → LeadTimeline),分析在记录的值变化处切开区间
// ([SL-570 / J167];此前是逐区间取多数值),选中轨在它被选中的那段并入集合 C(与 lead_lock 同一条路径)。
// 纯算法那半在 tests/core/test_lead_timeline.cpp;
// 这里钉**接线**:播放时真的记了、分析真的取了、记录真的随工程存取、队列真的有人排干。
// ===========================================================================
namespace
{
// 宿主那条写入路径:直接 setValueNotifyingHost,不经插件的任何写入口 —— 与 VST3 wrapper 把宿主的参数写入
// (自动化回放 / 宿主参数面板)转交插件时的 setValueAndNotifyIfChanged 是同一个调用。[SL-545] 起它记下的那段
// 算「宿主写的」(`LeadRun::automated`);插件界面那条见 `setLeadSelectFromUi`。
void setLeadSelect(ScvbOutputAudioProcessor& out, int v)
{
    auto* p = out.getAPVTS().getParameter("lead_select");
    REQUIRE(p != nullptr);
    p->beginChangeGesture();
    p->setValueNotifyingHost(p->convertTo0to1(static_cast<float>(v)));
    p->endChangeGesture();
    juce::MessageManager::getInstance()->runDispatchLoopUntil(60);
}

int countOffCenter(const std::vector<scvb::state::Segment>& segs)
{
    int n = 0;
    for (const auto& s : segs)
    {
        if (std::abs(s.pan) > 1.0f)
        {
            ++n;
        }
    }
    return n;
}

// 从一份完整 blob 里只留下指定的 chunk(按容器层解开→筛→重编,与生产同一套编解码)。
std::vector<std::uint8_t> blobKeeping(const juce::MemoryBlock& src, const std::vector<std::uint32_t>& keep)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    chunks.chunks.erase(std::remove_if(chunks.chunks.begin(), chunks.chunks.end(),
                                       [&](const scvb::state::Chunk& c) {
                                           return std::find(keep.begin(), keep.end(), c.fourcc) == keep.end();
                                       }),
                        chunks.chunks.end());
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

std::vector<std::uint8_t> blobWithout(const juce::MemoryBlock& src, std::uint32_t fourcc)
{
    scvb::state::StateChunks chunks;
    const auto res = scvb::state::loadState(static_cast<const std::uint8_t*>(src.getData()), src.getSize(), chunks);
    REQUIRE(res.status == scvb::state::StateLoadStatus::Ok);
    chunks.chunks.erase(std::remove_if(chunks.chunks.begin(), chunks.chunks.end(),
                                       [&](const scvb::state::Chunk& c) { return c.fourcc == fourcc; }),
                        chunks.chunks.end());
    std::vector<std::uint8_t> out;
    REQUIRE(scvb::state::encodeContainer(chunks, out));
    return out;
}

bool sameRuns(const std::vector<scvb::analysis::LeadRun>& a, const std::vector<scvb::analysis::LeadRun>& b)
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i)
    {
        if (a[i].t0 != b[i].t0 || a[i].t1 != b[i].t1 || a[i].lead != b[i].lead ||
            a[i].automated != b[i].automated) // [SL-545] 来源位也随工程存取
        {
            return false;
        }
    }
    return true;
}
} // namespace

TEST_CASE("HOST SL-216:改主唱、播一遍、重新分析 → 新主唱每段都在正中,其余两轨离开正中", "[host][sl216][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 0.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    // 基线:lead_select = 0 采集并分析。挑**离开正中的段最多**的那条轨当新主唱 ——
    // 这样下面「它每段都在正中」只能来自本卡的改动,不会是它本来就居中。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    int leadCh = 0;
    int bestOff = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const int off = countOffCenter(segmentsOfTrack(r.out, ch));
        if (off > bestOff)
        {
            bestOff = off;
            leadCh = ch;
        }
    }
    REQUIRE(leadCh != 0);

    // 换主唱 → 播放头送回采集起点,采集关着把这段再放一遍(只为让 Output 记下新值)→ 重新分析。
    r.out.setCaptureEnabled(false);
    MonoMultiRig::pump(100);
    setLeadSelect(r.out, leadCh);
    const std::int64_t s0 = static_cast<std::int64_t>(std::llround(win.startS * kSr));
    const std::int64_t s1 = static_cast<std::int64_t>(std::llround(win.endS * kSr));
    r.ph.timeSamples = s0;
    r.runBlocks(static_cast<int>((s1 - s0) / kBlock) + 2, 0.5f);

    // 前提:记录覆盖了分析窗,多数值就是新主唱(播放路径真的记了;整窗只有这一个值,分析里没有切换点)。
    CHECK(scvb::analysis::majorityLead(r.out.leadTimelineSnapshot(), s0, s1) == leadCh);

    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    const auto leadSegs = segmentsOfTrack(r.out, leadCh);
    REQUIRE_FALSE(leadSegs.empty());
    for (const auto& s : leadSegs)
    {
        CHECK(s.pan == 0.0f); // ★ 主唱进了分析:段表里就是正中,不靠播放期覆盖
    }
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        if (ch == leadCh)
        {
            continue;
        }
        INFO("non-lead track " << ch);
        CHECK(countOffCenter(segmentsOfTrack(r.out, ch)) > 0); // 其余声部围绕主唱排到两侧
    }
}

TEST_CASE("HOST SL-216:lead_select 记录随工程存取;完整工程无 LEAD 即清空,只带 PRMS 的预设不动它",
          "[host][sl216][state]")
{
    Rig r;
    r.ph.playing = true;
    setLeadSelect(r.out, 2);
    r.runBlocks(40);
    setLeadSelect(r.out, 5);
    r.runBlocks(40);
    const auto before = r.out.leadTimelineSnapshot();
    REQUIRE(before.size() == 2);
    CHECK(before[0].lead == 2);
    CHECK(before[1].lead == 5);

    juce::MemoryBlock full;
    r.out.getStateInformation(full);
    {
        scvb::state::StateChunks chunks;
        REQUIRE(
            scvb::state::loadState(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
        REQUIRE(chunks.find(scvb::state::kFourccLead) != nullptr); // 写侧:存档里真有这一块
    }

    // 只带 PRMS 的预设:记录不动。
    const auto presetOnly = blobKeeping(full, {scvb::state::kFourccPrms});
    r.out.setStateInformation(presetOnly.data(), static_cast<int>(presetOnly.size()));
    Rig::pumpMessages(60);
    CHECK(sameRuns(r.out.leadTimelineSnapshot(), before));

    // 完整工程但没有 LEAD(旧工程 / 从没播过):记录清空,不能把上一份工程的主唱带进来。
    // 载入前先放几块、**不泵消息**:这几块还留在音频线程队列里(是上一份工程的播放),
    // 载入必须把它们一并丢掉,不能在下一次排干时混进新工程。
    setLeadSelect(r.out, 7);
    r.runBlocks(10, 0.25f, /*pumpEveryN=*/0);
    const auto noLead = blobWithout(full, scvb::state::kFourccLead);
    r.out.setStateInformation(noLead.data(), static_cast<int>(noLead.size()));
    Rig::pumpMessages(60);
    CHECK(r.out.leadTimelineSnapshot().empty());

    // 读侧:原样灌回 → 记录逐字段回来。
    r.out.setStateInformation(full.getData(), static_cast<int>(full.getSize()));
    Rig::pumpMessages(60);
    CHECK(sameRuns(r.out.leadTimelineSnapshot(), before));
}

TEST_CASE("HOST SL-216:更高 minor 的 LEAD 块原样回写,不被内存里的记录覆盖", "[host][sl216][state]")
{
    Rig r;
    r.ph.playing = true;
    setLeadSelect(r.out, 3);
    r.runBlocks(20);
    juce::MemoryBlock full;
    r.out.getStateInformation(full);

    scvb::state::StateChunks chunks;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(full.getData()), full.getSize(), chunks).status ==
            scvb::state::StateLoadStatus::Ok);
    std::vector<std::uint8_t> newer;
    for (auto& c : chunks.chunks)
    {
        if (c.fourcc == scvb::state::kFourccLead)
        {
            c.payload[0] = static_cast<std::uint8_t>(scvb::analysis::kLeadChunkMinor + 1);
            newer = c.payload;
        }
    }
    REQUIRE_FALSE(newer.empty());
    std::vector<std::uint8_t> blob;
    REQUIRE(scvb::state::encodeContainer(chunks, blob));
    r.out.setStateInformation(blob.data(), static_cast<int>(blob.size()));
    Rig::pumpMessages(60);
    CHECK(r.out.leadTimelineSnapshot().empty()); // 不认识 → 分析按「没有记录」

    // 再载一份只带 PRMS 的预设:loadedChunks_ 被整个换成 {PRMS},那份更高 minor 的字节
    // 只剩自留的那一份 —— 保存时仍必须写回它。
    const auto presetOnly = blobKeeping(full, {scvb::state::kFourccPrms});
    r.out.setStateInformation(presetOnly.data(), static_cast<int>(presetOnly.size()));
    Rig::pumpMessages(60);

    // 再播一段(内存里有了新记录),保存:LEAD 仍是那份更高 minor 的原始字节。
    r.runBlocks(20);
    juce::MemoryBlock saved;
    r.out.getStateInformation(saved);
    scvb::state::StateChunks back;
    REQUIRE(scvb::state::loadState(static_cast<const std::uint8_t*>(saved.getData()), saved.getSize(), back).status ==
            scvb::state::StateLoadStatus::Ok);
    const auto* lead = back.find(scvb::state::kFourccLead);
    REQUIRE(lead != nullptr);
    CHECK(lead->payload == newer);
}

TEST_CASE("HOST SL-216:长时间播放不分析不存盘,记录队列由定时器排干,不丢块", "[host][sl216]")
{
    // 队列容量 4096 块;这里连放 4400 块,中间只靠 25Hz 定时器排干(每 256 块泵一次消息循环)。
    // 定时器那一句不在,多出来的 304 块会被丢掉,记录的右端停在 4096 块处。
    Rig r;
    r.ph.playing = true;
    setLeadSelect(r.out, 4);
    const std::int64_t start = r.ph.timeSamples;
    constexpr int kBlocks = static_cast<int>(scvb::analysis::LeadRecorder::kCapacity) + 304;
    r.runBlocks(kBlocks, 0.25f, /*pumpEveryN=*/256, /*pumpMs=*/60);
    const auto runs = r.out.leadTimelineSnapshot();
    REQUIRE(runs.size() == 1);
    CHECK(runs[0].lead == 4);
    CHECK(runs[0].t0 == start);
    CHECK(runs[0].t1 == start + static_cast<std::int64_t>(kBlocks) * kBlock);
}

TEST_CASE("HOST SL-216:走带停住时不记录(定位点上的值不代表那段时间被播过)", "[host][sl216]")
{
    Rig r;
    r.ph.playing = true;
    setLeadSelect(r.out, 2);
    r.runBlocks(20);
    const auto before = r.out.leadTimelineSnapshot();
    REQUIRE(before.size() == 1);

    // 停住、换值、空转:宿主照样调 processBlock(t0 不动),但这不算「播过」。
    r.ph.playing = false;
    setLeadSelect(r.out, 9);
    r.runBlocks(20);
    CHECK(sameRuns(r.out.leadTimelineSnapshot(), before));
}

// ---------------------------------------------------------------------------
// [SL-216 × SL-535] 主唱是一条没连上 Input 的轨:照样不进分析,主唱记录对其余轨零影响。
//
// 两张卡在 startAnalysis 里各管一面:SL-535 定「谁参与」(计算集与写回集都只认此刻已连接的轨),
// SL-216 定「参与的轨里谁按主唱锁排」(记录选中的轨并入集合 C;[SL-570] 起按记录的值变化处切区间)。合起来的口径是
// **参与面先定、主唱后挑**:选中的轨没连上时它不在区间的活跃轨里,主唱锁无处可落,其余轨的解
// 与主唱记录为 0 时逐字段相同,它自己的段表一个字节不动。反过来(主唱记录把没连上的轨带回
// 计算集或写回集)就是两条判据打架 —— 一条早已没有 Input 的轨仍在左右其余声部的排布。
//
// 判据两格,各钉一个落点(前提另断,前提不成立时两格恒绿、测不到东西):
//   ① 写回集:受理回执是 2 轨。删除式:预扫那一处让主唱轨绕过连接判据 ⇒ 回执 3 轨,只红这一条。
//      「主唱轨段表逐字段不动」在这一注入下**仍绿**(没进计算集的轨写回时本来不改写,同上面
//      SL-535 那条的说明),它钉的是「不清数据」,别把它读成 ① 的判据。干跑那条读的是 previewAnalysis,
//      不经预扫,同样不是 ① 的判据。
//   ② 计算集:主唱记录 = 该轨 与 = 0 两次分析,其余两轨的段表逐字段相同。删除式:取样那一处让主唱轨
//      绕过连接判据 ⇒ 两次的段表不同,只红这一条(实测差在 volDb:平衡把它的旧能量算进去了;
//      pan 两次都是两侧对称,所以只比 pan 测不到)。
// 挑主唱轨的办法同上面 SL-216 那条:全连着分析时离开正中的段最多的轨。
// 断开后不再调它的 processBlock(宿主不会调已卸下的插件),所以重放不用 runBlocks、只推仍连着的两条。
// ---------------------------------------------------------------------------
TEST_CASE("HOST SL-216 × SL-535:主唱是没连上 Input 的轨 → 照样不进分析,其余轨与主唱记录为 0 时同解",
          "[host][sl216][sl535][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 0.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);

    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    int leadCh = 0;
    int bestOff = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const int off = countOffCenter(segmentsOfTrack(r.out, ch));
        if (off > bestOff)
        {
            bestOff = off;
            leadCh = ch;
        }
    }
    REQUIRE(leadCh != 0);

    // 之后推块只为让 Output 记下 lead_select,不许改写采集数据。
    r.out.setCaptureEnabled(false);
    MonoMultiRig::pump(100);

    const auto leadBefore = r.segTableOf(leadCh);
    REQUIRE_FALSE(leadBefore.empty());
    r.ins[static_cast<std::size_t>(leadCh - 1)]->releaseResources();
    MonoMultiRig::pump(200);

    const std::int64_t s0 = static_cast<std::int64_t>(std::llround(win.startS * kSr));
    const std::int64_t s1 = static_cast<std::int64_t>(std::llround(win.endS * kSr));
    const auto replayWithLead = [&](int lead) {
        setLeadSelect(r.out, lead);
        r.ph.timeSamples = s0;
        const int blocks = static_cast<int>((s1 - s0) / kBlock) + 2;
        for (int b = 0; b < blocks; ++b)
        {
            r.outBuf.clear();
            for (int i = 0; i < MonoMultiRig::kCount; ++i)
            {
                if (i + 1 == leadCh)
                {
                    continue;
                }
                Rig::fillSine(r.inBuf, 0.5f * (0.4f + 0.3f * static_cast<float>(i)), r.ph.timeSamples);
                r.ins[static_cast<std::size_t>(i)]->processBlock(r.inBuf, r.midi);
            }
            r.out.processBlock(r.outBuf, r.midi);
            r.ph.timeSamples += kBlock;
            if ((b % 4) == 3)
            {
                MonoMultiRig::pump(8);
            }
        }
        MonoMultiRig::pump(100);
    };
    // 前提:记录真是 lead、主唱轨没连上但旧数据还在、另两条连着。
    const auto requirePremise = [&](int lead) {
        REQUIRE(scvb::analysis::majorityLead(r.out.leadTimelineSnapshot(), s0, s1) == lead);
        const auto snap = r.out.connSnapshot();
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            INFO("ch " << ch);
            REQUIRE(scvb::output::isConnectedForDisplay(snap.channels[static_cast<std::size_t>(ch - 1)]) ==
                    (ch != leadCh));
        }
        REQUIRE(r.out.coverageOf(leadCh, win.startS, win.endS).coveredS > 0.0);
    };
    const auto analyzeOthers = [&]() {
        CHECK(r.out.previewAnalysis(0, win.startS, win.endS).tracks == MonoMultiRig::kCount - 1);
        const auto accepted = r.out.startAnalysis(0, win.startS, win.endS, /*clearManual=*/false);
        REQUIRE(accepted.ok);
        CHECK(accepted.tracks == MonoMultiRig::kCount - 1); // ① 主唱记录没把它带回写回集
        bool done = false;
        for (int waited = 0; waited < 20000 && !done; waited += 50)
        {
            MonoMultiRig::pump(50);
            done = !r.out.analysisRunning() && !r.out.runtime().analysisRunning;
        }
        REQUIRE(done);
        std::vector<std::vector<std::array<double, 5>>> tables;
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            if (ch != leadCh)
            {
                tables.push_back(r.segTableOf(ch));
                REQUIRE_FALSE(tables.back().empty()); // 前提:有段可比,否则「相同」毫无意义
            }
        }
        return tables;
    };

    replayWithLead(leadCh);
    requirePremise(leadCh);
    const auto withLead = analyzeOthers();
    CHECK(r.segTableOf(leadCh) == leadBefore); // 不清数据、不改写(不是 ① 的判据,见头注)

    replayWithLead(0);
    requirePremise(0);
    const auto withoutLead = analyzeOthers();
    CHECK(withLead == withoutLead); // ② 主唱记录没把它的旧数据带回计算集
    CHECK(r.segTableOf(leadCh) == leadBefore);
}

// ===========================================================================
// [SL-545 / J143 + J143b] 点分析那一刻的 Lead Select 进分析;自动化证据按**写入来源**判。
//
// J143:没有记录的区间用点分析那一刻的 lead_select。J143b(统筹 2026-09-28,取代 J143a):只有**宿主写进来的**
// 值记下的那几段(`LeadRun::automated`)算自动化 —— 窗里一条都没有 ⇒ 整窗用当前值;有 ⇒ 宿主记录盖到的地方
// 按记录,其余用当前值。插件界面改的、撤销重做写回的、载入工程恢复的值记下的那几段不看。
// J143a(「记录里有 ≥ 2 个不同的值才算自动化」)被推翻的原因就是下面「试听一小段」那一格(#317 复审【重要】1):
// 采集把整窗记成 0,用户在插件里改成主唱轨再试听一小段 ⇒ 窗里有 0 和主唱轨两个值 ⇒ 被当成自动化,只有试听
// 那段居中。
// 纯算法那半在 tests/core/test_lead_timeline.cpp 的 [sl545];这里钉**接线**:① 每条写入路径把来源标对了、
// 记录带着来源存取;② startAnalysis 真的只按宿主记录取、把参数面上的当前值交给了管线。
// 两条写入路径:`setLeadSelect`(宿主那条 —— 直接 setValueNotifyingHost,与 VST3 wrapper 转交宿主写入的
// setValueAndNotifyIfChanged 是同一个调用)、`setLeadSelectFromUi`(插件界面那条 —— 桥面 setParam 三段式
// 落到的 uiBeginParamGesture / uiSetParam / uiEndParamGesture)。
// ===========================================================================
namespace
{
void setLeadSelectFromUi(ScvbOutputAudioProcessor& out, int v)
{
    REQUIRE(out.uiBeginParamGesture("lead_select"));
    REQUIRE(out.uiSetParam("lead_select", static_cast<float>(v)));
    REQUIRE(out.uiEndParamGesture("lead_select"));
    juce::MessageManager::getInstance()->runDispatchLoopUntil(60);
}
} // namespace

TEST_CASE("HOST SL-545:每条写入路径的来源 —— 界面 / 撤销重做 / 载入工程 = 插件,宿主参数写入 = 宿主", "[host][sl545]")
{
    Rig r;
    r.ph.playing = true;
    const auto lastRun = [&] {
        const auto runs = r.out.leadTimelineSnapshot();
        REQUIRE_FALSE(runs.empty());
        return runs.back();
    };

    // 起点:还没人改过 lead_select ⇒ 插件(默认值不是自动化)。
    r.runBlocks(8);
    CHECK_FALSE(lastRun().automated);

    SECTION("插件界面(uiSetParam)写的 → 不算自动化;随后宿主改值 → 算")
    {
        setLeadSelectFromUi(r.out, 3);
        r.runBlocks(8);
        CHECK(lastRun().lead == 3);
        CHECK_FALSE(lastRun().automated); // ★ 界面那条路
        setLeadSelect(r.out, 4);
        r.runBlocks(8);
        CHECK(lastRun().lead == 4);
        CHECK(lastRun().automated); // ★ 宿主那条路
    }

    SECTION("撤销 / 重做写回 lead_select → 不算自动化(即使上一笔是宿主写的)")
    {
        setLeadSelectFromUi(r.out, 3); // 压一步撤销:0 → 3
        setLeadSelect(r.out, 5); // 宿主改成 5:来源 = 宿主(宿主写入不进插件撤销栈)
        r.runBlocks(8);
        REQUIRE(lastRun().automated);
        REQUIRE(r.out.undo()); // 撤销:经 paramWriter 写回 0
        Rig::pumpMessages(60);
        r.runBlocks(8);
        CHECK(lastRun().lead == 0);
        CHECK_FALSE(lastRun().automated); // ★ 撤销
        setLeadSelect(r.out, 5);
        r.runBlocks(8);
        REQUIRE(lastRun().automated);
        REQUIRE(r.out.redo()); // 重做:经 paramWriter 写回 3
        Rig::pumpMessages(60);
        r.runBlocks(8);
        CHECK(lastRun().lead == 3);
        CHECK_FALSE(lastRun().automated); // ★ 重做
    }

    SECTION("载入工程恢复出来的 lead_select → 不算自动化")
    {
        setLeadSelectFromUi(r.out, 6);
        juce::MemoryBlock saved;
        r.out.getStateInformation(saved); // PRMS 里 lead_select = 6
        setLeadSelect(r.out, 2); // 宿主改成 2
        r.runBlocks(8);
        REQUIRE(lastRun().automated);
        r.out.setStateInformation(saved.getData(), static_cast<int>(saved.getSize())); // replaceState 恢复成 6
        Rig::pumpMessages(60);
        r.runBlocks(8);
        CHECK(lastRun().lead == 6);
        CHECK_FALSE(lastRun().automated); // ★ 载入
    }

    SECTION("插件界面写一次同值 → 来源也改成插件(ScopedPluginWrite 的预置;监听器这次不会来)")
    {
        setLeadSelect(r.out, 3);
        r.runBlocks(8);
        REQUIRE(lastRun().automated);
        setLeadSelectFromUi(r.out, 3); // 同值:JUCE 不调监听器,只剩预置在起作用
        r.runBlocks(8);
        CHECK(lastRun().lead == 3);
        CHECK_FALSE(lastRun().automated);
    }

    SECTION("宿主写进来的值与此刻相同 → 监听器不来,来源保持上一次改值时的(已知边,USER_GUIDE 写明)")
    {
        // 钉住现行行为,不是判据:自动化的第一个值恰好等于播放前的值时,那一截记成插件写的。
        setLeadSelectFromUi(r.out, 3);
        setLeadSelect(r.out, 3);
        r.runBlocks(8);
        CHECK(lastRun().lead == 3);
        CHECK_FALSE(lastRun().automated);
    }

    SECTION("来源随工程存取(LEAD minor 2):界面那段与宿主那段分开存、原样读回")
    {
        setLeadSelectFromUi(r.out, 3);
        r.runBlocks(8);
        setLeadSelect(r.out, 5);
        r.runBlocks(8);
        const auto before = r.out.leadTimelineSnapshot();
        REQUIRE(before.size() == 3); // 起点那段 0 / 界面 3 / 宿主 5
        REQUIRE_FALSE(before[1].automated);
        REQUIRE(before[2].automated);

        juce::MemoryBlock full;
        r.out.getStateInformation(full);
        const auto noLead = blobWithout(full, scvb::state::kFourccLead);
        r.out.setStateInformation(noLead.data(), static_cast<int>(noLead.size()));
        Rig::pumpMessages(60);
        REQUIRE(r.out.leadTimelineSnapshot().empty());
        r.out.setStateInformation(full.getData(), static_cast<int>(full.getSize()));
        Rig::pumpMessages(60);
        CHECK(sameRuns(r.out.leadTimelineSnapshot(), before)); // sameRuns 连来源位一起比
    }
}

TEST_CASE("HOST SL-545:插件界面改的值不算自动化、宿主写的才按记录 —— 改完旋钮试听一小段,不再只有那段居中",
          "[host][sl545][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 0.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    const std::int64_t s0 = static_cast<std::int64_t>(std::llround(win.startS * kSr));
    const std::int64_t s1 = static_cast<std::int64_t>(std::llround(win.endS * kSr));

    // 事实前提(不是本卡造的):采集就是走带播放 ⇒ 从时间线起点到采集末尾全有记录,值都是 0;
    // 采集期间没人改过 lead_select ⇒ 全是插件来源,一条宿主记录都没有。
    {
        const auto runs = r.out.leadTimelineSnapshot();
        REQUIRE(scvb::analysis::majorityLead(runs, s0, s1, /*fallback=*/7) == 0); // 7 当哨兵:取到 0 = 窗里有记录
        REQUIRE(scvb::analysis::automatedLeadRuns(runs).empty());
    }

    // 基线:Lead Select = 0。挑离开正中的段最多的那条轨当主唱 —— 这样下面「它每段都在正中」只能来自本卡。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    const auto panBase = r.flatOf(/*wantPan=*/true);
    const auto volBase = r.flatOf(/*wantPan=*/false);
    int leadCh = 0;
    int bestOff = 0;
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const int off = countOffCenter(segmentsOfTrack(r.out, ch));
        if (off > bestOff)
        {
            bestOff = off;
            leadCh = ch;
        }
    }
    REQUIRE(leadCh != 0);
    r.out.setCaptureEnabled(false); // 下面几格的重播只为让 Output 记下 Lead Select,不改特征
    MonoMultiRig::pump(100);

    const auto checkLeadCentredOthersAround = [&] {
        const auto leadSegs = segmentsOfTrack(r.out, leadCh);
        REQUIRE_FALSE(leadSegs.empty());
        for (const auto& s : leadSegs)
        {
            CHECK(s.pan == 0.0f); // ★ 主唱进了分析:段表里就是正中,不靠播放期覆盖
        }
        for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
        {
            if (ch == leadCh)
            {
                continue;
            }
            INFO("non-lead track " << ch);
            CHECK(countOffCenter(segmentsOfTrack(r.out, ch)) > 0); // 其余声部围绕主唱排到两侧
        }
    };

    SECTION("记录全是 0、界面改 Lead Select 不重播 → 主唱居中,其余围绕它")
    {
        const auto before = r.out.leadTimelineSnapshot();
        setLeadSelectFromUi(r.out, leadCh); // 只改参数,不走带
        REQUIRE(sameRuns(r.out.leadTimelineSnapshot(), before)); // 前提:记录没变,居中只能来自当前值
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        checkLeadCentredOthersAround();
    }

    SECTION("旧工程(没有 LEAD 块)、界面选主唱轨、不播放 → 主唱居中,其余围绕它")
    {
        juce::MemoryBlock full;
        r.out.getStateInformation(full);
        const auto noLead = blobWithout(full, scvb::state::kFourccLead);
        r.out.setStateInformation(noLead.data(), static_cast<int>(noLead.size()));
        MonoMultiRig::pump(100);
        REQUIRE(r.out.leadTimelineSnapshot().empty());
        setLeadSelectFromUi(r.out, leadCh);
        REQUIRE(r.out.leadTimelineSnapshot().empty());
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        checkLeadCentredOthersAround();
    }

    SECTION("★ 记录全是 0、界面改成主唱轨、试听开头一小段再分析 → 主唱居中(整窗用当前值,不只是试听那段)")
    {
        // #317 复审【重要】1 的原样:本机台每轨只切出**一段**(六个爆发之间的静音短于换气容忍,整窗并成一段)
        // ⇒ 整窗只有一个全局区间。试听开头 1/4:窗里有 0 与主唱轨两个值、0 占多数 —— J143a 判成自动化,
        // 这个区间按多数值 0,主唱不居中。J143b:两种值都是插件写的,整窗按当前值 = 主唱轨。
        setLeadSelectFromUi(r.out, leadCh);
        const std::int64_t cut = s0 + ((s1 - s0) / 4 / kBlock) * kBlock;
        r.ph.timeSamples = s0;
        r.runBlocks(static_cast<int>((cut - s0) / kBlock), 0.5f);
        {
            const auto runs = r.out.leadTimelineSnapshot();
            REQUIRE(scvb::analysis::majorityLead(runs, s0, cut, /*fallback=*/7) == leadCh); // 前提:试听那段记下了
            REQUIRE(scvb::analysis::majorityLead(runs, s0, s1) == 0); // 前提:整窗仍是 0 占多数
            REQUIRE(scvb::analysis::automatedLeadRuns(runs).empty()); // 前提:全是插件来源
        }
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        checkLeadCentredOthersAround();
    }

    SECTION("宿主写的记录前 2/3 是主唱轨、界面随后换成另一轨不重播 → 前 2/3 按宿主记录,没播到的后 1/3 按当前值")
    {
        // [SL-570 / J167] 本格原先断言「整窗都是宿主记录那一轨」—— 那是 J143 逐区间取多数值的副产品:本机台整窗
        // 一个全局区间,后 1/3 没有宿主记录,却被并进前 2/3 的多数值。J167 按时间取有效主唱:宿主记录盖到的地方按记录,
        // 盖不到的地方取点分析那一刻的值(J143b 的本意),交界是一个切换点(±1 s 内吸附)。
        const std::int64_t cut = s0 + ((s1 - s0) * 2 / 3 / kBlock) * kBlock;
        setLeadSelect(r.out, leadCh); // 宿主那条路(自动化回放)
        r.ph.timeSamples = s0;
        r.runBlocks(static_cast<int>((cut - s0) / kBlock), 0.5f);
        const int otherCh = leadCh % MonoMultiRig::kCount + 1;
        setLeadSelectFromUi(r.out, otherCh); // 停下后在插件里换成另一轨,不播
        {
            const auto automated = scvb::analysis::automatedLeadRuns(r.out.leadTimelineSnapshot());
            REQUIRE_FALSE(automated.empty()); // 前提:有自动化证据
            REQUIRE(scvb::analysis::majorityLead(automated, s0, cut, /*fallback=*/7) == leadCh);
            REQUIRE(scvb::analysis::majorityLead(automated, cut, s1, /*fallback=*/7) == 7); // 后 1/3 盖不到
        }
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        INFO("leadCh=" << leadCh << " otherCh=" << otherCh << " cut=" << cut);
        const std::int64_t radius = static_cast<std::int64_t>(std::llround(scvb::analysis::kLeadSnapRadiusS * kSr));
        const auto panAt = [&](int ch, std::int64_t at) {
            for (const auto& s : segmentsOfTrack(r.out, ch))
            {
                if (s.t0 <= at && at < s.t1)
                {
                    return s.pan;
                }
            }
            FAIL("ch " << ch << " 没有段盖住样本 " << at); // 别拿哨兵值糊过去:!= 0 的断言会被它蒙过
            return 0.0f;
        };
        const std::int64_t before = cut - radius - kBlock; // 切换点吸附不超过 1 s ⇒ 这里一定还在前 2/3
        const std::int64_t after = cut + radius + kBlock;
        REQUIRE(before > s0);
        REQUIRE(after < s1);
        CHECK(panAt(leadCh, before) == 0.0f); // 宿主记录盖到的地方按记录
        CHECK(panAt(otherCh, before) != 0.0f); // 当前值没把宿主记录盖掉
        CHECK(panAt(otherCh, after) == 0.0f); // ★ 没播到的地方按当前值
        CHECK(panAt(leadCh, after) != 0.0f);
    }

    SECTION("宿主写的记录恒为主唱轨、界面改回 0 → 仍按记录居中")
    {
        setLeadSelect(r.out, leadCh);
        r.ph.timeSamples = 0; // 从时间线起点重播到采集末尾:计算窗里全是宿主写的主唱轨
        r.runBlocks(static_cast<int>(s1 / kBlock) + 2, 0.5f);
        setLeadSelectFromUi(r.out, 0);
        {
            const auto runs = r.out.leadTimelineSnapshot();
            const auto automated = scvb::analysis::automatedLeadRuns(runs);
            REQUIRE(automated.size() == runs.size()); // 前提:全是宿主来源
            REQUIRE(scvb::analysis::majorityLead(automated, 0, s1) == leadCh);
        }
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        checkLeadCentredOthersAround();
    }

    SECTION("界面写的记录恒为主唱轨、界面改回 0 → 不居中,与基线逐位同解")
    {
        // 与上一格只差「重播前是谁把 Lead Select 改成主唱轨的」。
        setLeadSelectFromUi(r.out, leadCh);
        r.ph.timeSamples = 0;
        r.runBlocks(static_cast<int>(s1 / kBlock) + 2, 0.5f);
        setLeadSelectFromUi(r.out, 0);
        {
            const auto runs = r.out.leadTimelineSnapshot();
            REQUIRE(scvb::analysis::automatedLeadRuns(runs).empty()); // 前提:全是插件来源
            REQUIRE(scvb::analysis::majorityLead(runs, 0, s1) == leadCh);
        }
        REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
        CHECK(r.flatOf(/*wantPan=*/true) == panBase);
        CHECK(r.flatOf(/*wantPan=*/false) == volBase);
    }
}

// ===========================================================================
// [SL-570 / J167] 主唱切换立即生效 + 吸附 —— 接线。
//
// 用户 rc.1 实测 A27-3 之后提出(J167):J143 的口径是「每个全局区间取宿主记录的多数值、整段套用」,切换点落在
// 区间后半段时,切换点之后那一截仍按旧主唱。本机台每轨只切出一段(六个爆发之间的静音短于换气容忍,见上面 SL-545
// 那条的注释)⇒ 整窗一个全局区间 —— 正是最坏情形:0 → L → M 三段里 L 占一半,旧口径下整窗都按 L,M 一段都不居中。
// J167:在有效主唱变值处把区间切开(1 s 内有段边界 / 停顿就对齐过去)。纯算法那半在
// tests/core/test_lead_timeline.cpp 的 [sl570];这里钉接线:宿主写入 → 播放记录 → startAnalysis → 管线切开。
// ===========================================================================
TEST_CASE("HOST SL-570:宿主自动化 0 → L → M 播一遍再分析 —— 换成 M 之后那段 M 居中,不再按整窗多数值算成 L",
          "[host][sl570][analyze]")
{
    MonoMultiRig r;
    r.ph.playing = true;
    REQUIRE(r.waitUntilInjected());
    REQUIRE(r.capture() > 0.0);
    const auto win = r.coverageWindow();
    REQUIRE(win.endS > win.startS);
    const std::int64_t s0 = static_cast<std::int64_t>(std::llround(win.startS * kSr));
    const std::int64_t s1 = static_cast<std::int64_t>(std::llround(win.endS * kSr));
    const std::int64_t radius = static_cast<std::int64_t>(std::llround(scvb::analysis::kLeadSnapRadiusS * kSr));
    const std::int64_t t1 = s0 + ((s1 - s0) / 4 / kBlock) * kBlock;
    const std::int64_t t2 = s0 + ((s1 - s0) * 3 / 4 / kBlock) * kBlock;

    // 基线(Lead Select = 0):离开正中的段最多的两条轨当 L、M —— 下面「它们居中」只能来自这次的记录。
    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    std::vector<std::pair<int, int>> off; // (离开正中的段数, 通道号)
    for (int ch = 1; ch <= MonoMultiRig::kCount; ++ch)
    {
        const auto segs = segmentsOfTrack(r.out, ch);
        off.emplace_back(countOffCenter(segs), ch);
        // 前提:T1、T2 前后 1 s 内没有任何段边界 —— 否则切换点先吸边界,那是 core 那几格的事。
        for (const auto& s : segs)
        {
            INFO("ch " << ch << " seg [" << s.t0 << ", " << s.t1 << ") T1 " << t1 << " T2 " << t2);
            REQUIRE(std::llabs(s.t0 - t1) > radius);
            REQUIRE(std::llabs(s.t1 - t1) > radius);
            REQUIRE(std::llabs(s.t0 - t2) > radius);
            REQUIRE(std::llabs(s.t1 - t2) > radius);
        }
    }
    std::sort(off.begin(), off.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    REQUIRE(off[1].first > 0);
    const int leadL = off[0].second;
    const int leadM = off[1].second;

    // 重播(采集关着,只为让 Output 记下宿主写进来的值):A27-3 的做法 —— 起播前在插件里先改成非 0,开头宿主写的 0
    // 才是一次看得见的改值(记成自动化);T1 处换成 L,T2 处换成 M,一直播到窗尾。
    r.out.setCaptureEnabled(false);
    MonoMultiRig::pump(100);
    setLeadSelectFromUi(r.out, leadM);
    r.ph.timeSamples = s0;
    setLeadSelect(r.out, 0);
    r.runBlocks(static_cast<int>((t1 - s0) / kBlock), 0.5f);
    setLeadSelect(r.out, leadL);
    r.runBlocks(static_cast<int>((t2 - t1) / kBlock), 0.5f);
    setLeadSelect(r.out, leadM);
    r.runBlocks(static_cast<int>((s1 - t2) / kBlock) + 2, 0.5f);
    {
        const auto automated = scvb::analysis::automatedLeadRuns(r.out.leadTimelineSnapshot());
        REQUIRE(scvb::analysis::majorityLead(automated, s0, t1, /*fallback=*/99) == 0);
        REQUIRE(scvb::analysis::majorityLead(automated, t1, t2, /*fallback=*/99) == leadL);
        REQUIRE(scvb::analysis::majorityLead(automated, t2, s1, /*fallback=*/99) == leadM);
        // J143 的口径:整窗一个区间、多数值 = L ⇒ T2 之后也按 L。本卡要改掉的就是这一句。
        REQUIRE(scvb::analysis::majorityLead(automated, s0, s1, /*fallback=*/99) == leadL);
    }

    REQUIRE(r.runAnalysisIn(win.startS, win.endS, /*clearManual=*/false));
    const auto segAt = [](const std::vector<scvb::state::Segment>& segs,
                          std::int64_t at) -> const scvb::state::Segment* {
        for (const auto& s : segs)
        {
            if (s.t0 <= at && at < s.t1)
            {
                return &s;
            }
        }
        return nullptr;
    };
    const auto mSegs = segmentsOfTrack(r.out, leadM);
    const auto lSegs = segmentsOfTrack(r.out, leadL);
    INFO("L=" << leadL << " M=" << leadM << " T1=" << t1 << " T2=" << t2);
    // ★ M:T2 之后 1 s 处所在的那段居中,且这段从 T2 前后 1 s 以内起(切点吸到了 T2 附近的停顿)。
    const auto* m = segAt(mSegs, t2 + radius);
    REQUIRE(m != nullptr);
    CHECK(m->pan == 0.0f);
    CHECK(m->t0 >= t2 - radius); // (m 盖住 T2 + 1 s,所以 t0 <= T2 + 1 s 自然成立)
    for (const auto& s : mSegs)
    {
        if (s.t0 >= m->t0)
        {
            CHECK(s.pan == 0.0f); // 一直到窗尾
        }
    }
    // L:T1–T2 中点所在的那段居中,两头都在 T1 / T2 前后 1 s 以内,且与 M 那段在同一处交接。
    const auto* l = segAt(lSegs, (t1 + t2) / 2);
    REQUIRE(l != nullptr);
    CHECK(l->pan == 0.0f);
    CHECK(std::llabs(l->t0 - t1) <= radius);
    CHECK(std::llabs(l->t1 - t2) <= radius);
    CHECK(l->t1 == m->t0);
}

// ===========================================================================
// 起播时先接(OutputSession::noteEarlyStart,KI-29):停着超过 5 秒滞回之后 Input 都在直通,起播第一块 Output 就自己判断环里
// 是不是写方这次起播刚写的,整组读得到就当块替换总线,不等 [M] 置位、Input 静音。LUNA 离线导出不报离线、比实时快十几倍,
// 等的话开头约 0.8 s 是没处理的原声。
// ===========================================================================

namespace
{
constexpr std::array<float, 4> kEarlyLevels{0.5f, 0.25f, 0.125f, 0.0625f};
constexpr std::array<float, 4> kEarlyPans{-60.0f, 20.0f, 80.0f, -10.0f};
constexpr float kEarlyDry = 0.9375f;

// 位置 p 上的素材(乘各轨电平)。恒正:输出里出现 0 就是断了,出现负数就是读到了别的一遍(下面的 factor)。周期和块长、
// 环长都不成倍数,读错位置也对不上。
float earlyWave(std::int64_t p)
{
    return 0.6f +
           0.3f * static_cast<float>(std::sin(2.0 * juce::MathConstants<double>::pi * static_cast<double>(p) / 211.7));
}

void restartAt(juce::AudioProcessor& p, double sr, int maxBlock, bool offline)
{
    p.releaseResources();
    p.setNonRealtime(offline);
    p.prepareToPlay(sr, maxBlock);
}

// 四条 mono Input + 一个 Output。素材是「电平 × earlyWave(位置) × factor」,所以混音任何时候都该等于「恒定增益 × wave ×
// factor」;每一遍播放换一个 factor,环里哪怕漏出一个上一遍的样本也看得出来。
struct EarlyRig
{
    static constexpr std::size_t kCount = 4;

    const double sr;
    int block; // 宿主给的块长,见 setBlock
    const int maxBlock; // prepare 时说的最大块长;宿主给的更长时 Output 分段渲染
    juce::ScopedJuceInitialiser_GUI juceInit;
    ScvbOutputAudioProcessor out;
    std::vector<std::unique_ptr<ScvbInputAudioProcessor>> ins;
    FakePlayHead ph;
    juce::AudioBuffer<float> bus;
    juce::AudioBuffer<float> one;
    juce::MidiBuffer midi;
    std::array<bool, kCount> called{true, true, true, true};
    std::array<bool, kCount> bypassed{};
    std::array<int, kCount> inBlock{}; // 各轨自己的块长(0 = 和 Output 一样),见 splitInput
    std::array<std::vector<float>, kCount> ahead{}; // 这样的轨已经算好、总线还没要的
    bool outputBypassed = false;
    std::int64_t outputShift = 0; // 宿主给 Output 的位置比 Input 早几个样本(延迟补偿)
    bool outputFirst = false; // Output 排在 Input 前面跑;总线上放的是各轨直通时的原声
    float factor = 1.0f;

    explicit EarlyRig(double sampleRate = kSr, int hostBlock = kBlock, int preparedBlock = 0)
        : sr(sampleRate), block(hostBlock), maxBlock(preparedBlock > 0 ? preparedBlock : hostBlock), bus(2, hostBlock),
          one(1, hostBlock)
    {
        out.setGroupId(MonoMultiRig::kGroup);
        REQUIRE(out.groupId() == MonoMultiRig::kGroup);
        out.setPlayHead(&ph);
        out.prepareToPlay(sr, maxBlock);
        for (std::size_t i = 0; i < kCount; ++i)
        {
            addInput(static_cast<int>(i) + 1, sr);
        }
    }

    ~EarlyRig()
    {
        out.releaseResources();
        for (auto& p : ins)
        {
            p->releaseResources();
        }
    }

    void addInput(int channel, double sampleRate)
    {
        auto p = std::make_unique<ScvbInputAudioProcessor>();
        juce::AudioProcessor::BusesLayout mono;
        mono.inputBuses.add(juce::AudioChannelSet::mono());
        mono.outputBuses.add(juce::AudioChannelSet::mono());
        p->setBusesLayout(mono);
        p->setGroupId(MonoMultiRig::kGroup);
        p->setChannelId(channel);
        p->setPlayHead(&ph);
        p->prepareToPlay(sampleRate, maxBlock);
        ins.push_back(std::move(p));
    }

    // 第 i 条 Input 一块,输出留在 one 里。没被调用的那条宿主照样把原声送上总线。
    void oneInput(std::size_t i)
    {
        float* const d = one.getWritePointer(0);
        for (int s = 0; s < block; ++s)
        {
            d[s] = kEarlyLevels[i] * factor * earlyWave(ph.timeSamples + s);
        }
        if (called[i])
        {
            bypassed[i] ? ins[i]->processBlockBypassed(one, midi) : ins[i]->processBlock(one, midi);
        }
    }
    // 四条各一块,加起来进 bus。
    void inputs()
    {
        bus.clear();
        for (std::size_t i = 0; i < kCount; ++i)
        {
            inBlock[i] == 0 ? oneInput(i) : splitInput(i);
            bus.addFrom(0, 0, one, 0, 0, block);
            bus.addFrom(1, 0, one, 0, 0, block);
        }
    }
    // 块长和 Output 不一样的轨(LUNA 没开监听的轨固定按 512 跑,开了监听的轨和总线按缓冲设置跑)。
    // Output 这一块还没算到,就先按自己的块长往前跑。停着时谁都停在同一个位置上重写。
    void splitInput(std::size_t i)
    {
        std::vector<float>& queue = ahead[i];
        const std::int64_t at = ph.timeSamples;
        const int wanted = block;
        block = inBlock[i];
        one.setSize(1, block);
        while (queue.size() < static_cast<std::size_t>(wanted))
        {
            ph.timeSamples = ph.playing ? at + static_cast<std::int64_t>(queue.size()) : at;
            oneInput(i);
            queue.insert(queue.end(), one.getReadPointer(0), one.getReadPointer(0) + block);
        }
        ph.timeSamples = at;
        block = wanted;
        one.setSize(1, block);
        one.copyFrom(0, 0, queue.data(), block);
        queue.erase(queue.begin(), queue.begin() + block);
    }
    // 停走带、挪位置:宿主扔掉提前算好的。
    void flush() { ahead = {}; }
    void output()
    {
        ph.timeSamples -= outputShift;
        outputBypassed ? out.processBlockBypassed(bus, midi) : out.processBlock(bus, midi);
        ph.timeSamples += outputShift;
    }
    // 停着的一块:不动播放头。
    void render()
    {
        if (!outputFirst)
        {
            inputs();
            output();
            return;
        }
        for (int s = 0; s < block; ++s)
        {
            bus.setSample(0, s, kEarlyDry * factor * earlyWave(ph.timeSamples + s));
        }
        bus.copyFrom(1, 0, bus, 0, 0, block);
        output();
        for (std::size_t i = 0; i < kCount; ++i)
        {
            oneInput(i);
        }
    }
    void setBlock(int samples)
    {
        block = samples;
        bus.setSize(2, samples);
        one.setSize(1, samples);
    }
    void play()
    {
        render();
        ph.timeSamples += block;
    }
    int blocksFor(double seconds) const { return static_cast<int>(std::ceil(seconds * sr / block)); }

    // 这一块离「恒定增益 × 素材」最远多少。
    float diff(const ExportLevel& gain) const
    {
        float worst = 0.0f;
        for (int c = 0; c < 2; ++c)
        {
            for (int s = 0; s < block; ++s)
            {
                const float want = gain[static_cast<std::size_t>(c)] * factor * earlyWave(ph.timeSamples + s);
                worst = std::max(worst, std::abs(bus.getReadPointer(c)[s] - want));
            }
        }
        return worst;
    }
    ExportLevel gainAt(int s) const
    {
        const float x = factor * earlyWave(ph.timeSamples + s);
        return {bus.getReadPointer(0)[s] / x, bus.getReadPointer(1)[s] / x};
    }

    void setPans(const std::array<float, 4>& pans)
    {
        int replaced = 0;
        int locked = 0;
        for (std::size_t i = 0; i < kCount; ++i)
        {
            REQUIRE(out.setTrackManual(static_cast<int>(i) + 1, /*isPan=*/true, pans[i], replaced, locked));
        }
    }
    void setParam(const char* id, float value)
    {
        auto* p = out.getAPVTS().getParameter(id);
        REQUIRE(p != nullptr);
        p->setValueNotifyingHost(p->convertTo0to1(value));
    }
    bool anyHealthy() { return countHealthy() > 0; }
    std::size_t countHealthy()
    {
        std::size_t n = 0;
        for (auto& in : ins)
        {
            n += in->bridgeTickSnapshot().healthy ? 1u : 0u;
        }
        return n;
    }

    // 停着,Input 全在直通、都没连着,[M] 判过了。realHysteresis = 真等 5 秒滞回;否则重新 prepare 各 Input,马上回直通。
    // 停着时给的是静音(LUNA 停着时总线没声)。
    void parkInPassthrough(bool realHysteresis = false)
    {
        flush();
        ph.playing = false;
        const float resume = factor;
        factor = 0.0f;
        bool alone = false;
        for (int tries = 0; tries < 300 && !alone; ++tries)
        {
            render();
            MonoMultiRig::pump(20);
            alone = !anyHealthy() && tries > 5;
        }
        REQUIRE(alone);
        if (!realHysteresis)
        {
            for (auto& in : ins)
            {
                restartAt(*in, sr, maxBlock, /*offline=*/false);
            }
        }
        const auto rawGain = [this] {
            flush();
            factor = 1.0f;
            inputs();
            int first = block; // 停着时块短的轨一直重写同一段,只有它的第一块对得上位置
            for (const int n : inBlock)
            {
                first = n > 0 ? std::min(first, n) : first;
            }
            const float g = gainAt(first - 1)[0];
            flush();
            factor = 0.0f;
            return g;
        };
        bool dry = false;
        for (int tries = 0; tries < 200 && !dry; ++tries)
        {
            dry = std::abs(rawGain() - kEarlyDry) < 1e-4f;
            render();
            MonoMultiRig::pump(50);
        }
        REQUIRE(dry);
        for (int i = 0; i < 3; ++i)
        {
            render();
            MonoMultiRig::pump(50);
        }
        REQUIRE(countHealthy() == 0);
        render();
        REQUIRE(bus.getMagnitude(0, block) == 0.0f);
        factor = resume;
    }

    void startAt(std::int64_t from, float newFactor = 1.0f)
    {
        flush();
        ph.timeSamples = from;
        ph.playing = true;
        factor = newFactor;
    }

    // 一边放一边让 [M] 跑,直到各轨都放行、Input 都静音。speed = 音频比墙钟快几倍。每一块都交给 check 看。
    template<typename Check>
    void playUntilHandedBack(double speed, Check&& check)
    {
        bool done = false;
        int extra = 0;
        for (int tries = 0; tries < 300 && extra < 5; ++tries)
        {
            MonoMultiRig::pump(40);
            for (int b = 0; b < blocksFor(0.04 * speed); ++b)
            {
                inputs();
                done = bus.getMagnitude(0, block) == 0.0f;
                output();
                check();
                ph.timeSamples += block;
            }
            extra += done && countHealthy() == ins.size() ? 1 : 0;
        }
        REQUIRE(done);
        REQUIRE(countHealthy() == ins.size());
    }

    void checkNoMisalign()
    {
        for (int ch = 1; ch <= static_cast<int>(ins.size()); ++ch)
        {
            INFO("channel " << ch);
            CHECK(out.misalignCount(ch) == 0u);
            CHECK(out.gapCount(ch) == 0u);
        }
    }
};

// 同一套设置报离线时的混音增益:离线从第一块、第 0 个样本起就是对的(SL-254),这里顺带确认它是个常数。
template<typename Setup>
ExportLevel offlineGain(double sr, int block, Setup&& setup)
{
    EarlyRig r(sr, block);
    setup(r);
    restartAt(r.out, sr, block, /*offline=*/true);
    for (auto& in : r.ins)
    {
        restartAt(*in, sr, block, /*offline=*/true);
    }
    r.startAt(480000);
    r.render();
    const ExportLevel gain = r.gainAt(block - 1);
    for (int b = 0; b < 8; ++b)
    {
        REQUIRE(r.diff(gain) <= kBusTransparentTolerance);
        r.ph.timeSamples += block;
        r.render();
    }
    REQUIRE(std::abs(gain[0] - kEarlyDry) + std::abs(gain[1] - kEarlyDry) > 0.05f); // 和原声不是同一个数
    return gain;
}

// 从 from 起播,各轨领先 Output lead[i] 块。一次一块:Input 先跑到该领先的地方,Output 再算这一块。
struct AheadPlayer
{
    EarlyRig& r;
    const std::int64_t from;
    const std::array<int, EarlyRig::kCount> lead;
    std::array<std::vector<juce::AudioBuffer<float>>, EarlyRig::kCount> done{}; // 各轨已经算好的块
    int rendered = 0;

    void block()
    {
        for (std::size_t i = 0; i < EarlyRig::kCount; ++i)
        {
            while (static_cast<int>(done[i].size()) < rendered + 1 + lead[i])
            {
                r.ph.timeSamples = from + static_cast<std::int64_t>(done[i].size()) * r.block;
                r.oneInput(i);
                done[i].push_back(r.one);
            }
        }
        r.ph.timeSamples = from + static_cast<std::int64_t>(rendered) * r.block;
        r.bus.clear();
        for (auto& blocks : done)
        {
            r.bus.addFrom(0, 0, blocks[static_cast<std::size_t>(rendered)], 0, 0, r.block);
            r.bus.addFrom(1, 0, blocks[static_cast<std::size_t>(rendered)], 0, 0, r.block);
        }
        r.output();
        ++rendered;
    }
    // 一边放一边让 [M] 跑,直到连着 20 块都是混音。中间不能有全零块。
    void settle(const ExportLevel& gain)
    {
        int settled = 0;
        for (int tries = 0; tries < 600 && settled < 20; ++tries)
        {
            MonoMultiRig::pump(10);
            block();
            CHECK(r.bus.getMagnitude(0, 0, r.block) > 0.0f);
            settled = r.diff(gain) <= kBusTransparentTolerance ? settled + 1 : 0;
        }
        REQUIRE(settled == 20);
    }
};
} // namespace

// 停着(Input 都在直通)之后从别处起播,前 0.3 s 一拍 [M] 都不跑,再按 10 倍速跑到交还给 [M]:从第 0 个样本起每个样本都等于
// 报离线时的输出 —— 没有原声开头、没有全零块,Input 被 [M] 置位、静音的过程里也没有一轨掉出去。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 开头是原声;不同块到位 ⇒ 头 80 ms 不对;[M] 看到走带那一拍整组清掉 ⇒ Input
// 静音后全零。
TEST_CASE("HOST:停够滞回再从别处起播,第 0 个样本就是混音,一直到 [M] 接手", "[host][earlystart]")
{
    struct Cell
    {
        double sr;
        int block;
        int prepared; // 0 = 和 block 一样;否则宿主给的块比 prepare 时说的长,Output 分段渲染
        bool realHysteresis;
        std::int64_t from = 960000;
    };
    const Cell cell =
        GENERATE(Cell{48000.0, 512, 0, true}, Cell{44100.0, 64, 0, false}, Cell{48000.0, 64, 0, false},
                 Cell{44100.0, 128, 0, false}, Cell{48000.0, 128, 0, false}, Cell{44100.0, 1024, 0, false},
                 Cell{48000.0, 1024, 0, false}, Cell{48000.0, 1300, 512, false}, Cell{96000.0, 2048, 0, false},
                 Cell{192000.0, 256, 0, false}, Cell{44100.0, 4096, 512, false}, Cell{48000.0, 8192, 0, false},
                 Cell{48000.0, 512, 0, false, 0}, Cell{48000.0, 1300, 512, false, 0});
    INFO("sr=" << cell.sr << " block=" << cell.block << " prepared=" << cell.prepared << " from=" << cell.from);
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(cell.sr, kBlock, setup); // 稳态增益,和块长无关

    EarlyRig r(cell.sr, cell.block, cell.prepared);
    setup(r);
    r.ph.timeSamples = 480000;
    r.parkInPassthrough(cell.realHysteresis);
    r.startAt(cell.from);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < r.blocksFor(0.3); ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 先在别处放过一段,再改声像、宽度、M/S,停够之后导出:总线直通期间 DspArbiter 和全局平滑器都停在上一次的值上。环里还
// 留着上一次播放的内容(素材取负),起播位置就落在上面。
// 反向 = 接上时不重新置位 DspArbiter / 宽度 / M/S ⇒ 头 10–30 ms 是从旧值滑过来的。
TEST_CASE("HOST:先在别处放过一段再导出,旧的平滑器和旧的环内容都不漏出来", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) {
        r.setPans(kEarlyPans);
        r.setParam("width", 40.0f);
        r.setParam("ms_balance", 30.0f);
    };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);

    EarlyRig r;
    r.setPans({60.0f, -20.0f, -80.0f, 10.0f});
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    const std::int64_t end = r.ph.timeSamples;
    r.parkInPassthrough();
    setup(r);
    MonoMultiRig::pump(100);

    r.startAt((480000 + end) / 2);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < r.blocksFor(0.3); ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 起播位置就是停着的位置。Input 停着时一直在重写那一块:它起播后又写了一遍才算数;没再写的话环里只有停着时那一块。
// 反向 = 不比代(stale 那一条放行)⇒ 第二节第一块就是停着时写的旧块。
TEST_CASE("HOST:从停着的位置起播,Input 写了才接,没写就一块都不读", "[host][earlystart]")
{
    EarlyRig r;
    r.setPans(kEarlyPans);
    r.ph.timeSamples = 96000;
    r.parkInPassthrough();
    r.factor = -1.0f; // 停着时环里留一块认得出来的东西
    r.render();
    SECTION("Input 起播后在写")
    {
        r.factor = 0.0f;
        r.render(); // 前面没有声音
        r.startAt(96000);
        r.render();
        const ExportLevel gain = r.gainAt(0);
        CHECK(std::abs(gain[0] - gain[1]) > 0.05f); // 第 0 个样本就是混音,不是原声
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    }
    SECTION("Input 停着时被旁路,起播后也不写")
    {
        r.bypassed = {true, true, true, true};
        r.factor = 0.0f;
        r.render();
        MonoMultiRig::pump(50);
        r.startAt(96000);
        for (int b = 0; b < 64; ++b)
        {
            r.render();
            INFO("第 " << b << " 块");
            CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
            r.ph.timeSamples += r.block;
            if (b >= 32)
            {
                MonoMultiRig::pump(10);
            }
        }
    }
}

// 环里有上一次播放的内容,起播位置落在上面,有一条 Input 没被调用(心跳照旧):整组不接,总线是原声,一个旧样本都没有。
// 它恢复之后再接上,中间没有一块缺了谁。
// 反向 = 判定跳过没证据的轨 ⇒ 总线被替换成另外三条;不比代 ⇒ 漏出上一次的(取负的)内容。
TEST_CASE("HOST:起播时有一条 Input 没在写,整组不接,它恢复之后再接上", "[host][earlystart]")
{
    const bool onOldContent = GENERATE(true, false);
    INFO("起播位置落在上一次播放的内容上=" << onOldContent);
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    const ExportLevel dry{kEarlyDry, kEarlyDry};

    EarlyRig r;
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    const std::int64_t end = r.ph.timeSamples;
    r.parkInPassthrough();

    r.called[2] = false;
    r.startAt(onOldContent ? (480000 + end) / 2 : end + 480000);
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.diff(dry) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
    }
    // 它恢复之后:这一组齐了,从原声交叉到混音,每一块都在两者之间,没有哪一条先掉再回来。之后由 [M] 接手,一个样本都不变。
    r.called[2] = true;
    for (int b = 0; b < 24; ++b)
    {
        r.render();
        INFO("恢复之后第 " << b << " 块");
        for (const int s : {0, r.block / 2, r.block - 1})
        {
            const ExportLevel g = r.gainAt(s);
            for (std::size_t c = 0; c < 2; ++c)
            {
                CHECK(g[c] >= std::min(gain[c], dry[c]) * 0.94f);
                CHECK(g[c] <= std::max(gain[c], dry[c]) * 1.09f);
            }
        }
        if (b >= 9)
        {
            CHECK(r.diff(gain) <= kBusTransparentTolerance);
        }
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    });
    r.checkNoMisalign();
}

// 有一条在用的槽判不了,它的声音 Output 就没有:整组不接,总线照旧是原声(含它的)。
// 反向 = 判定跳过不可达的轨 ⇒ 总线被替换成另外四条。
TEST_CASE("HOST:起播时有一条 Input 刚上线 / 采样率不符,整组不接", "[host][earlystart]")
{
    EarlyRig r;
    r.setPans(kEarlyPans);
    r.parkInPassthrough();
    SECTION("刚上线,[M] 还没判过")
    {
        r.addInput(5, kSr);
    }
    SECTION("采样率不符,[M] 判过了")
    {
        r.addInput(5, 44100.0);
        for (int i = 0; i < 5; ++i)
        {
            r.render();
            MonoMultiRig::pump(40);
        }
    }
    r.startAt(960000);
    for (int b = 0; b < 32; ++b)
    {
        r.inputs();
        // 第五条的声音:直通,和别的加在一起。
        for (int s = 0; s < r.block; ++s)
        {
            r.one.getWritePointer(0)[s] = 0.03f * earlyWave(r.ph.timeSamples + s);
        }
        r.ins[4]->processBlock(r.one, r.midi);
        r.bus.addFrom(0, 0, r.one, 0, 0, r.block);
        r.bus.addFrom(1, 0, r.one, 0, 0, r.block);
        r.output();
        INFO("第 " << b << " 块");
        CHECK(r.diff({kEarlyDry + 0.03f, kEarlyDry + 0.03f}) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
    }
}

// REAPER 起播时把各轨先跑出去好几块:环里这一块说不准是不是这次写的(写方也可能是从更后面起的),不接,照旧等 [M]。
// 总线上先是原声、再是混音,没有断,也不算失准。只有一条领先时也一样:整组不接,不能把它的原声吞了。
// 反向 = 先接时不管写头领先多少(earlyHead 与 tryAnchor 的上界都放开)⇒ 第一块就换了。只放开 earlyHead ⇒ 头几块读方自己还
// 挡着,读方走到它锚的写头那里就接上了,也红;readEarlyGroup 再不要求整组读齐 ⇒ 第二节第一块就被替换成另外三条。
TEST_CASE("HOST:起播时 Input 领先好几块,不先接,照旧由 [M] 接上", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();

    std::array<int, EarlyRig::kCount> lead{6, 6, 6, 6};
    if (GENERATE(false, true))
    {
        lead = {0, 0, 6, 0};
    }
    INFO("各轨领先的块数 " << lead[0] << "," << lead[1] << "," << lead[2] << "," << lead[3]);
    const std::int64_t from = 960000;
    r.startAt(from);
    AheadPlayer player{r, from, lead};
    for (int b = 0; b < 32; ++b)
    {
        player.block();
        INFO("第 " << b << " 块");
        CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
    }
    player.settle(gain);
    r.checkNoMisalign();
}

// 平时写方就领先三块的宿主,起播也领先三块:停着时两边对得齐,认平时量到的提前量,第 0 个样本就接上。环里留着上一次的内容。
// 反向 = 先接时一律只认一块 ⇒ 开头是原声。
TEST_CASE("HOST:Input 平时就领先三块,起播也领先三块,第 0 个样本接上", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    constexpr std::array<int, EarlyRig::kCount> kLead{3, 3, 3, 3};
    EarlyRig r;
    setup(r);
    r.startAt(480000, -1.0f);
    AheadPlayer before{r, 480000, kLead};
    before.settle(gain);
    r.parkInPassthrough();

    r.startAt(481024);
    AheadPlayer player{r, 481024, kLead};
    for (int b = 0; b < 32; ++b)
    {
        player.block();
        INFO("第 " << b << " 块");
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    }
    player.settle(gain);
    CHECK(player.rendered == 32 + 20); // 交还给 [M] 的过程里也没有一块不是混音
    r.checkNoMisalign();
}

// 宿主按延迟补偿,给 Output 的位置比 Input 早 d 个样本。平时量到的提前量是一块加 d,起播第一块的写头正好也领先这么多,可
// [起播位置 − d, 起播位置) 环里还是上一次播放的(素材取负)。停着时看得出两边对不齐,不先接,照旧等 [M]。
// 反向 = 不看停着时对不对得齐 ⇒ 第一块就换成了混音,里面有上一次的内容。
TEST_CASE("HOST:Output 的位置比 Input 早一截,不先接,旧内容一个样本都不出来", "[host][earlystart]")
{
    const int shift = GENERATE(179, 3000);
    INFO("早 " << shift << " 个样本");
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.outputShift = shift;
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    const std::int64_t end = r.ph.timeSamples;
    r.parkInPassthrough();

    r.startAt((480000 + end) / 2);
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
    }
    // 之后由 [M] 接上(交接时的凹陷和这里无关,是没先接时的老样子)。素材恒正,上一次的取负,漏出来就是负的。
    r.playUntilHandedBack(4.0, [&] {
        INFO("位置 " << r.ph.timeSamples);
        for (int c = 0; c < 2; ++c)
        {
            CHECK(r.bus.findMinMax(c, 0, r.block).getStart() >= 0.0f);
        }
    });
    r.ph.timeSamples -= r.block + shift;
    CHECK(r.diff(gain) <= kBusTransparentTolerance);
}

// 起播之前量到的提前量只有一小块,起播之后宿主给的块变长:超过 prepare 时说的长度(分段渲染),或者首块被切短、后面的更长。
// 第二块的写头一下子走得比量到的远,锚不能因此撤掉,撤了三条轨整块一起没数据,混音里就是一个洞。
// 反向 = 先接窗口里的锚不当 anchorFromStart_ ⇒ 两节都红在第二块。
TEST_CASE("HOST:起播之后块变长,第二块照样是混音", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    const bool cut = GENERATE(false, true);
    INFO("首块被切短=" << cut);
    const int longBlock = cut ? 1024 : 2048;

    EarlyRig r(kSr, kBlock, cut ? 1024 : kBlock);
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    r.parkInPassthrough();

    r.setBlock(cut ? 100 : longBlock);
    r.startAt(960000);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.bus.getMagnitude(0, 0, r.block) > 0.0f);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    r.render();
    check();
    r.ph.timeSamples += r.block;
    r.setBlock(longBlock);
    for (int b = 0; b < r.blocksFor(0.3); ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 宿主每块给的长度都不一样(Studio One 的 Dropout Protection、首块切短):平时、停着、起播后都在变,从别处起播照样第 0 个
// 样本就对。环里留着上一次的内容。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 开头是原声。
TEST_CASE("HOST:块长一直在变的宿主,起播第 0 个样本就是混音", "[host][earlystart]")
{
    const bool alternate = GENERATE(false, true);
    INFO((alternate ? "64、2048 交替" : "先 64 后 2048"));
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r(kSr, kBlock, 2048);
    setup(r);
    const auto lengthOf = [&](int k) { return alternate ? (k % 2 == 0 ? 64 : 2048) : (k < 20 ? 64 : 2048); };
    int k = 0;
    const auto next = [&] { r.setBlock(lengthOf(k++)); };
    r.startAt(480000, -1.0f);
    for (int b = 0; b < 400; ++b)
    {
        next();
        r.play();
        if (b % 4 == 0)
        {
            MonoMultiRig::pump(5);
        }
    }
    REQUIRE(r.countHealthy() == EarlyRig::kCount);
    r.ph.timeSamples = 480000;
    r.setBlock(kBlock);
    r.parkInPassthrough();
    r.factor = 0.0f;
    for (int b = 0; b < 9; ++b)
    {
        next();
        r.render();
    }

    k = 0;
    r.startAt(500000);
    const auto check = [&] {
        INFO("第 " << k << " 块,位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    bool handed = false;
    for (int b = 0; b < 600 && !handed; ++b)
    {
        next();
        r.inputs();
        const bool muted = r.bus.getMagnitude(0, r.block) == 0.0f;
        r.output();
        check();
        r.ph.timeSamples += r.block;
        if (b >= 40)
        {
            MonoMultiRig::pump(5);
            handed = muted && r.countHealthy() == EarlyRig::kCount;
        }
    }
    REQUIRE(handed);
    r.checkNoMisalign();
}

// 停着时两边对得齐,起播第一块 Output 的位置才比 Input 早一截(延迟补偿只在播放时加上):这一截环里是上一次播放的(素材取
// 负)。平时量到的领先里不能含着块长:宿主块分段渲染、或者起播的块比平时短,早的那一截就被放过去了。平时领先几块的宿主,
// 起播的块比平时长也一样。
// 反向 = 只比「写头超出块首多少」⇒ 起播块变短的两格红:第一块就换成了混音,里面有上一次的内容(剩下的长度再重复算一次 ⇒
// 分段渲染那格也红)。只比「超出块尾多少」⇒ 最后一格红。
TEST_CASE("HOST:起播时 Output 的位置才早一截,不先接,旧内容一个样本都不出来", "[host][earlystart]")
{
    struct Cell
    {
        int prepared;
        int usual; // 平时和停着时的块长
        int first; // 起播第一块
        int then;
        int early;
        int lead; // 平时各轨领先几块
    };
    // 一、三是对照:平时量到的领先正好等于这一块,本来就挡得住。
    const Cell cell = GENERATE(Cell{1300, 1300, 1300, 1300, 700, 0}, Cell{512, 1300, 1300, 1300, 700, 0},
                               Cell{1024, 256, 256, 256, 600, 0}, Cell{1024, 1024, 256, 256, 600, 0},
                               Cell{2048, 2048, 64, 2048, 300, 0}, Cell{2048, 512, 2048, 2048, 600, 3});
    INFO("prepare " << cell.prepared << ",平时 " << cell.usual << ",起播 " << cell.first << " / " << cell.then << ",早 "
                    << cell.early << ",平时领先 " << cell.lead << " 块");
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r(kSr, cell.usual, cell.prepared);
    setup(r);
    r.startAt(480000, -1.0f);
    if (cell.lead > 0)
    {
        AheadPlayer before{r, 480000, {cell.lead, cell.lead, cell.lead, cell.lead}};
        before.settle(gain);
    }
    else
    {
        r.playUntilHandedBack(1.0, [] {});
    }
    const std::int64_t end = r.ph.timeSamples;
    r.parkInPassthrough();
    r.factor = 0.0f;
    for (int b = 0; b < r.blocksFor(0.1); ++b) // 块短,停进直通时的淡出要多走几块才走完
    {
        r.render();
    }

    r.outputShift = cell.early;
    r.setBlock(cell.first);
    r.startAt((480000 + end) / 2);
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
        r.setBlock(cell.then);
    }
}

// 有的轨块长比 Output 长。先接上之后 80 ms 从原声连续地过到混音,没有哪一条轨缺一块,一直到 [M] 接手。
// 缺一块的样子:还有别的轨读得到时是一个台阶;全都读不到时总线退回原声再来一次,到齐就晚了。
// 环里留着上一次的内容(素材取负)。
// 反向 = 从停着的位置起播时,写头和停着时一样也算写到了 ⇒ 每一格「从停着的位置」都红:接上之后断一个 Input 块。
TEST_CASE("HOST:有的轨块长比 Output 长,先接上之后没有一条轨缺块", "[host][earlystart]")
{
    struct Cell
    {
        std::array<int, EarlyRig::kCount> in;
        int out;
        bool lastOff; // 面板关掉第 4 条
    };
    const Cell cell = GENERATE(Cell{{512, 512, 512, 128}, 128, false}, Cell{{512, 512, 512, 128}, 128, true},
                               Cell{{512, 512, 512, 512}, 128, false}, Cell{{4096, 4096, 4096, 512}, 512, false});
    const bool fromParked = GENERATE(true, false);
    INFO("Input " << cell.in[0] << " / " << cell.in[3] << ",Output " << cell.out << ",第 4 条关着=" << cell.lastOff
                  << ",从停着的位置起播=" << fromParked);
    const auto setup = [&](EarlyRig& r) {
        r.setPans(kEarlyPans);
        r.out.runtime().channels[3].enabled = !cell.lastOff;
        ++r.out.runtime().configSeq;
        MonoMultiRig::pump(60);
    };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r(kSr, cell.out, cell.in[0]);
    r.inBlock = cell.in;
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    const std::int64_t parked = (480000 + r.ph.timeSamples) / 2; // 放过的地方
    r.ph.timeSamples = parked;
    r.parkInPassthrough();
    r.factor = 0.0f;
    for (int b = 0; b < r.blocksFor(0.1); ++b) // 块短,停进直通时的淡出要多走几块才走完
    {
        r.render();
    }

    const std::int64_t from = fromParked ? parked : parked + 1234;
    r.startAt(from);
    std::int64_t leftRaw = -1; // 从哪个样本起不再是原声
    std::int64_t lastOther = -1; // 最后一个不是混音的样本
    ExportLevel last{kEarlyDry, kEarlyDry};
    float step = 0.0f;
    for (int b = 0; b < r.blocksFor(0.4); ++b)
    {
        r.render();
        for (int s = 0; s < r.block; ++s)
        {
            const std::int64_t at = r.ph.timeSamples - from + s;
            const ExportLevel g = r.gainAt(s);
            for (std::size_t c = 0; c < 2; ++c)
            {
                step = std::max(step, std::abs(g[c] - last[c]));
                leftRaw = leftRaw < 0 && std::abs(g[c] - kEarlyDry) > 1e-5f ? at : leftRaw;
                lastOther = std::abs(g[c] - gain[c]) > 1e-4f ? at : lastOther;
            }
            last = g;
        }
        r.ph.timeSamples += r.block;
    }
    INFO("第 " << leftRaw << " 个样本开始过渡,第 " << lastOther << " 个样本之后都是混音,相邻样本最多差 " << step);
    REQUIRE(leftRaw >= 0);
    CHECK(leftRaw <= 2 * cell.in[0]); // 最晚在各轨的第二块末尾接上
    CHECK(lastOther - leftRaw <= static_cast<std::int64_t>(0.08 * kSr));
    CHECK(step < 1e-3f); // 口径同「停着监听时按播放」
    r.playUntilHandedBack(1.0, [&] {
        INFO("位置 " << r.ph.timeSamples - from);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    });
    r.checkNoMisalign();
}

// 反过来:Input 每块 256、Output 每块 1024。写方写完四小块 Output 才算,写头正好在 Output 的块尾,第 0 个样本就对。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 开头是原声。
TEST_CASE("HOST:各轨块长比 Output 短,第 0 个样本接上", "[host][earlystart]")
{
    const bool fromParked = GENERATE(true, false);
    INFO("从停着的位置起播=" << fromParked);
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r(kSr, 1024);
    r.inBlock = {256, 256, 256, 256};
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    const std::int64_t parked = (480000 + r.ph.timeSamples) / 2;
    r.ph.timeSamples = parked;
    r.parkInPassthrough();
    r.startAt(fromParked ? parked : parked + 1234);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < r.blocksFor(0.3); ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 停着时宿主把位置挪到要导出的地方,只给一块就起播。Input 先跑的宿主上,Output 在那一块看到的已经是换完的代,第 0 个样本
// 接上;Output 先跑的宿主上那一块的代不作数,环里停着时写的那一块(这里是静音)不能当成这次起播写的放出来。
// 反向 = 不看 settled ⇒ 第二遍第一块就换成了混音(停着时那块静音)。位置刚跳过来的一律不当基线 ⇒ 第一遍开头是原声。
TEST_CASE("HOST:停着只挪了一块就起播,Input 先跑的接上,Output 先跑的一块都不读", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();
    r.outputFirst = GENERATE(false, true);
    INFO("Output 先跑=" << r.outputFirst);
    r.factor = 0.0f;
    r.render();
    r.ph.timeSamples = 960000;
    r.render();
    r.startAt(960000);
    const ExportLevel want = r.outputFirst ? ExportLevel{kEarlyDry, kEarlyDry} : gain;
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.diff(want) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
    }
}

// 停着的时候总线上有声音(监听着输入),按下播放:前面有声音可接,走 80 ms 交叉,从原声连续地过到混音。
// 反向 = 不看上一块是不是静音、一律直接到位 ⇒ 第一节第 0 个样本一步跳到混音;
// 逐轨直接置 1、不跟着总线交叉一起淡入 ⇒ 第二节(原声和混音相同)中间鼓出 3 dB。
TEST_CASE("HOST:停着监听时按播放,80 ms 交叉过去,没有台阶", "[host][earlystart]")
{
    EarlyRig r;
    const bool sameAsRaw = GENERATE(false, true);
    INFO("原声和混音相同=" << sameAsRaw);
    const auto setup = [](EarlyRig& x) { x.setPans(kEarlyPans); };
    ExportLevel gain{kEarlyDry, kEarlyDry};
    if (!sameAsRaw)
    {
        setup(r);
    }
    else
    {
        // 居中的 mono 轨混出来比原声低 3 dB(等功率声像),补回来两者就是同一个数。
        int replaced = 0;
        int locked = 0;
        for (int ch = 1; ch <= 4; ++ch)
        {
            REQUIRE(r.out.setTrackManual(ch, /*isPan=*/false, 3.0103f, replaced, locked));
        }
    }
    r.parkInPassthrough();
    r.factor = 1.0f;
    r.render();
    ExportLevel last = r.gainAt(r.block - 1);
    REQUIRE(std::abs(last[0] - kEarlyDry) < 1e-4f);

    r.startAt(960000);
    float lowest = 10.0f;
    float highest = 0.0f;
    float step = 0.0f;
    for (int b = 0; b < 16; ++b)
    {
        r.render();
        for (int s = 0; s < r.block; ++s)
        {
            const ExportLevel g = r.gainAt(s);
            for (std::size_t c = 0; c < 2; ++c)
            {
                step = std::max(step, std::abs(g[c] - last[c]));
                lowest = std::min(lowest, g[c]);
                highest = std::max(highest, g[c]);
            }
            last = g;
        }
        r.ph.timeSamples += r.block;
    }
    CHECK(step < 1e-3f); // 80 ms 走完全程,每个样本只动一点点
    r.ph.timeSamples -= r.block;
    if (sameAsRaw)
    {
        CHECK(20.0f * std::log10(highest / kEarlyDry) <= 0.7f);
        CHECK(20.0f * std::log10(lowest / kEarlyDry) >= -0.5f);
    }
    else
    {
        gain = last;
        CHECK(std::abs(gain[0] - gain[1]) > 0.05f); // 确实在这 16 块里换过去了
    }
    CHECK(r.diff(gain) <= kBusTransparentTolerance);
}

// 监听着按播放,80 ms 过渡走到一半 [M] 就置了位,Input 自己的 80 ms 淡出和过渡叠在一起。原声和混音调成相同,量总电平。
// Input 比过渡晚 1.3 / 10.7 / 21.3 / 42.7 ms 开始淡出时,量到最低 -1.53 / -0.83 / -0.29 / 0 dB,最高 +0.59 dB。
// 反向 = 逐轨直接置 1、不跟着总线交叉一起淡入 ⇒ 鼓出 2 dB 以上。
TEST_CASE("HOST:停着监听时按播放,过渡中途 Input 被置位静音,最多凹不到 2 dB", "[host][earlystart]")
{
    struct Cell
    {
        int blocks; // 过渡走了几块之后 [M] 才置位
        float lowest; // dB
    };
    const Cell cell = GENERATE(Cell{1, -1.7f}, Cell{8, -1.0f}, Cell{16, -0.5f}, Cell{32, -0.2f});
    INFO("过渡走了 " << cell.blocks << " 块之后置位");
    EarlyRig r(kSr, 64);
    int replaced = 0;
    int locked = 0;
    for (int ch = 1; ch <= 4; ++ch)
    {
        REQUIRE(r.out.setTrackManual(ch, /*isPan=*/false, 3.0103f, replaced, locked)); // 见上一条
    }
    r.parkInPassthrough();
    r.factor = 1.0f;
    for (int b = 0; b < r.blocksFor(0.1); ++b) // 块短,停进直通时的逐轨淡出要多走几块才走完
    {
        r.render();
    }
    r.startAt(960000);
    float lowest = 10.0f;
    float highest = 0.0f;
    for (int b = 0; b < r.blocksFor(0.2); ++b)
    {
        for (int tries = 0; b == cell.blocks && tries < 200 && r.countHealthy() < EarlyRig::kCount; ++tries)
        {
            MonoMultiRig::pump(5);
        }
        if (b == cell.blocks)
        {
            MonoMultiRig::pump(100); // 各 Input 的 [M] 再走一两拍,换到静音档
        }
        r.render();
        for (int s = 0; s < r.block; ++s)
        {
            const ExportLevel g = r.gainAt(s);
            lowest = std::min({lowest, g[0], g[1]});
            highest = std::max({highest, g[0], g[1]});
        }
        r.ph.timeSamples += r.block;
    }
    REQUIRE(r.countHealthy() == EarlyRig::kCount);
    const float lowDb = 20.0f * std::log10(lowest / kEarlyDry);
    const float highDb = 20.0f * std::log10(highest / kEarlyDry);
    INFO("最低 " << lowDb << " dB,最高 " << highDb << " dB");
    CHECK(lowDb >= cell.lowest);
    CHECK(highDb <= 0.7f);
}

// 先接着的时候各条 Input 不同拍静音:两条先看到置位,[M] 先放行它们,另外两条还直通着(它们的 [M] 卡住了);再一条一条放开。
// 音频一直在跑,每一块都要是四条齐的混音。
// 反向 = [M] 放行一条就整组交还 ⇒ 还没放行的那两条掉出去。
TEST_CASE("HOST:先接之后各条 Input 不同拍静音,没有一条掉出去", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();
    freezeTimer(*r.ins[2]);
    freezeTimer(*r.ins[3]);
    r.startAt(960000);
    // 每条 Input 这一块还有没有声音送上总线。
    const auto play = [&] {
        std::array<bool, EarlyRig::kCount> audible{};
        r.bus.clear();
        for (std::size_t i = 0; i < EarlyRig::kCount; ++i)
        {
            r.oneInput(i);
            audible[i] = r.one.getMagnitude(0, r.block) > 0.0f;
            r.bus.addFrom(0, 0, r.one, 0, 0, r.block);
            r.bus.addFrom(1, 0, r.one, 0, 0, r.block);
        }
        r.output();
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
        return audible;
    };
    const auto playUntil = [&](const std::array<bool, EarlyRig::kCount>& want) {
        bool reached = false;
        for (int tries = 0; tries < 400 && !reached; ++tries)
        {
            MonoMultiRig::pump(5);
            for (int b = 0; b < 5; ++b)
            {
                reached = play() == want;
            }
        }
        REQUIRE(reached);
        for (int tries = 0; tries < 10; ++tries) // [M] 再走一两拍:放行已经静音的那几条
        {
            MonoMultiRig::pump(5);
            play();
        }
    };
    playUntil({false, false, true, true});
    resumeTimer(*r.ins[2]);
    playUntil({false, false, false, true});
    resumeTimer(*r.ins[3]);
    playUntil({false, false, false, false});
    r.checkNoMisalign();
}

// 嵌套:下层总线(四条人声的混音)后面再接一个上层的 Input,和另一条单独的轨一起进上层总线。两层都停够了再从别处起播:下层
// Output 先接上,同一块里它的混音被上层 Input 写进环,上层也在这一块接上。素材的每一级都是「常数 × 波形」,所以上层总线从
// 第 0 个样本起、一直到两层都交还给 [M],增益是同一个常数。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 开头是原声。
TEST_CASE("HOST:两层 SCVB 一起起播,两层都从第 0 个样本接上", "[host][earlystart]")
{
    constexpr int kUpperGroup = 4;
    constexpr float kSolo = 0.2f;
    struct Cell
    {
        double sr;
        int block;
        int prepared;
    };
    const Cell cell = GENERATE(Cell{48000.0, 512, 512}, Cell{44100.0, 128, 128}, Cell{96000.0, 1024, 1024},
                               Cell{48000.0, 2048, 512}); // 最后一格宿主块比 prepare 时说的长,分段渲染
    INFO("sr=" << cell.sr << " block=" << cell.block << " prepared=" << cell.prepared);
    const int block = cell.block;
    EarlyRig r(cell.sr, block, cell.prepared); // 下层
    r.setPans(kEarlyPans);
    r.parkInPassthrough();

    ScvbOutputAudioProcessor upper;
    upper.setGroupId(kUpperGroup);
    REQUIRE(upper.groupId() == kUpperGroup);
    upper.setPlayHead(&r.ph);
    upper.prepareToPlay(cell.sr, cell.prepared);
    std::array<std::unique_ptr<ScvbInputAudioProcessor>, 2> upperIns; // 下层总线(立体声)、单独的一条轨
    for (std::size_t i = 0; i < upperIns.size(); ++i)
    {
        auto p = std::make_unique<ScvbInputAudioProcessor>();
        juce::AudioProcessor::BusesLayout layout;
        const auto set = i == 0 ? juce::AudioChannelSet::stereo() : juce::AudioChannelSet::mono();
        layout.inputBuses.add(set);
        layout.outputBuses.add(set);
        p->setBusesLayout(layout);
        p->setGroupId(kUpperGroup);
        p->setChannelId(static_cast<int>(i) + 1);
        p->setPlayHead(&r.ph);
        p->prepareToPlay(cell.sr, cell.prepared);
        upperIns[i] = std::move(p);
    }
    int replaced = 0;
    int locked = 0;
    REQUIRE(upper.setTrackManual(1, /*isPan=*/true, 30.0f, replaced, locked));
    REQUIRE(upper.setTrackManual(2, /*isPan=*/true, -70.0f, replaced, locked));

    juce::AudioBuffer<float> top(2, block);
    juce::AudioBuffer<float> solo(1, block);
    const auto render = [&] {
        r.render();
        upperIns[0]->processBlock(r.bus, r.midi);
        for (int s = 0; s < block; ++s)
        {
            solo.setSample(0, s, kSolo * r.factor * earlyWave(r.ph.timeSamples + s));
        }
        upperIns[1]->processBlock(solo, r.midi);
        for (int c = 0; c < 2; ++c)
        {
            top.copyFrom(c, 0, r.bus, c, 0, block);
            top.addFrom(c, 0, solo, 0, 0, block);
        }
        upper.processBlock(top, r.midi);
    };
    const auto upperHealthy = [&] {
        return (upperIns[0]->bridgeTickSnapshot().healthy ? 1 : 0) +
               (upperIns[1]->bridgeTickSnapshot().healthy ? 1 : 0);
    };
    // 上层也停到直通。下层不受影响:位置没动,写头也就没动。
    r.ph.playing = false;
    r.factor = 0.0f;
    bool alone = false;
    for (int tries = 0; tries < 300 && !alone; ++tries)
    {
        render();
        MonoMultiRig::pump(20);
        alone = tries > 50 && upperHealthy() == 0;
    }
    REQUIRE(alone);
    for (auto& in : upperIns)
    {
        restartAt(*in, cell.sr, cell.prepared, /*offline=*/false);
    }
    for (int i = 0; i < 10; ++i)
    {
        render();
        MonoMultiRig::pump(50);
    }
    REQUIRE(upperHealthy() == 0);
    REQUIRE(r.countHealthy() == 0);
    REQUIRE(top.getMagnitude(0, block) == 0.0f);

    // 每一块两个声道的增益范围。
    std::vector<std::array<juce::Range<float>, 2>> gains;
    const auto play = [&] {
        render();
        std::array<juce::Range<float>, 2> span;
        for (int c = 0; c < 2; ++c)
        {
            float lo = 100.0f;
            float hi = -100.0f;
            for (int s = 0; s < block; ++s)
            {
                const float g = top.getSample(c, s) / earlyWave(r.ph.timeSamples + s);
                lo = std::min(lo, g);
                hi = std::max(hi, g);
            }
            span[static_cast<std::size_t>(c)] = {lo, hi};
        }
        gains.push_back(span);
        r.ph.timeSamples += block;
    };
    r.startAt(960000);
    for (int b = 0; b < r.blocksFor(0.3); ++b) // [M] 一拍都没跑
    {
        play();
    }
    bool handed = false;
    int extra = 0;
    for (int tries = 0; tries < 300 && extra < 5; ++tries)
    {
        MonoMultiRig::pump(40);
        for (int b = 0; b < r.blocksFor(0.17); ++b)
        {
            play();
        }
        handed = r.countHealthy() == EarlyRig::kCount && upperHealthy() == 2 && r.bus.getMagnitude(0, block) == 0.0f &&
                 solo.getMagnitude(0, block) == 0.0f;
        extra += handed ? 1 : 0;
    }
    REQUIRE(handed);
    const float left = gains.back()[0].getStart();
    const float right = gains.back()[1].getStart();
    REQUIRE(std::abs(left - right) > 0.05f);
    for (std::size_t b = 0; b < gains.size(); ++b)
    {
        INFO("第 " << b << " 块,稳态 " << left << " / " << right);
        CHECK(std::abs(gains[b][0].getStart() - left) <= 1e-4f);
        CHECK(std::abs(gains[b][0].getEnd() - left) <= 1e-4f);
        CHECK(std::abs(gains[b][1].getStart() - right) <= 1e-4f);
        CHECK(std::abs(gains[b][1].getEnd() - right) <= 1e-4f);
    }
    for (auto& in : upperIns)
    {
        in->releaseResources();
    }
    upper.releaseResources();
    r.checkNoMisalign();
}

// 稳态里的走带动作不归先接管,由读方自己处理:播放中循环、定位,都和放着的时候一样(停下马上从原位再播见 [playstart])。每
// 一遍换一个系数,漏出一个上一遍的样本就红。
TEST_CASE("HOST:已经接上之后循环 / 定位,每一块还是混音", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    float factor = 1.0f;
    for (const std::int64_t from : {480000, 480000, 960000, 486400})
    {
        r.startAt(from, factor);
        factor *= -0.9f;
        for (int b = 0; b < 24; ++b)
        {
            r.render();
            INFO("从 " << from << " 起第 " << b << " 块");
            CHECK(r.diff(gain) <= kBusTransparentTolerance);
            r.ph.timeSamples += r.block;
            if (b % 8 == 7)
            {
                MonoMultiRig::pump(10);
            }
        }
    }
    r.checkNoMisalign();
}

// 播放中关掉一条轨,超过一圈环(48 kHz 约 10.9 秒)再打开:马上回到完整的混音,之后停一下再播、只切离线标志就导出也都完整。
// 宿主停调 Output 这么久再恢复也一样,那时四条轨都是这样。
// 反向 = 读方把漏读的整段量成写方的一步(ShmRingMixSource::sameGeneration)⇒ 每一节都红。
TEST_CASE("HOST:播放中关掉一条轨超过一圈环再打开,马上回到混音", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.startAt(480000);
    r.playUntilHandedBack(1.0, [] {});
    const auto enable = [&](bool on) {
        r.out.runtime().channels[1].enabled = on;
        ++r.out.runtime().configSeq;
        MonoMultiRig::pump(60);
    };
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    const bool wholeOutput = GENERATE(false, true);
    INFO("宿主停调 Output=" << wholeOutput);
    if (!wholeOutput)
    {
        enable(false);
    }
    for (int b = 0; b < r.blocksFor(12.0); ++b)
    {
        r.inputs();
        if (!wholeOutput)
        {
            r.output();
        }
        r.ph.timeSamples += r.block;
    }
    if (!wholeOutput)
    {
        enable(true);
    }
    for (int b = 0; b < r.blocksFor(1.0); ++b)
    {
        r.render();
        if (b > r.blocksFor(0.1)) // 逐轨 80 ms 淡入
        {
            check();
        }
        r.ph.timeSamples += r.block;
    }
    SECTION("停 1 秒,从别处再播")
    {
        r.ph.playing = false;
        r.factor = 0.0f;
        for (int b = 0; b < 25; ++b)
        {
            r.render();
            MonoMultiRig::pump(40);
        }
        r.startAt(1000000);
        for (int b = 0; b < r.blocksFor(1.0); ++b)
        {
            r.render();
            check();
            r.ph.timeSamples += r.block;
        }
    }
    SECTION("只切离线标志、不重新 prepare 就导出")
    {
        r.ph.playing = false;
        r.factor = 0.0f;
        for (int b = 0; b < 25; ++b)
        {
            r.render();
            MonoMultiRig::pump(40);
        }
        r.out.setNonRealtime(true);
        for (auto& in : r.ins)
        {
            in->setNonRealtime(true);
        }
        r.startAt(1000000);
        int muted = 0;
        for (int b = 0; b < r.blocksFor(5.0); ++b)
        {
            r.inputs();
            const bool handed = r.bus.getMagnitude(0, r.block) == 0.0f; // 停过之后要等 [M] 重新接上,之前是原声
            r.output();
            if (handed)
            {
                ++muted;
                check();
            }
            else
            {
                MonoMultiRig::pump(10);
            }
            r.ph.timeSamples += r.block;
        }
        CHECK(muted > r.blocksFor(3.0));
    }
    r.checkNoMisalign();
}

// 停着监听 / 录音待命:走带没在跑,总线上一直有声音。停多久、[M] 跑多少拍、停着时把位置挪来挪去,都不是起播,总线原样不动。
// 反向 = 停着也算起播 ⇒ 挪位置的那一块就换成了混音。
TEST_CASE("HOST:停着监听输入,总线一直是原声", "[host][earlystart]")
{
    EarlyRig r;
    r.setPans(kEarlyPans);
    r.parkInPassthrough();
    r.factor = 1.0f;
    const auto check = [&](const char* when) {
        r.render();
        INFO(when << ",位置 " << r.ph.timeSamples);
        CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < 64; ++b)
    {
        check("停着");
        MonoMultiRig::pump(10);
    }
    CHECK(r.countHealthy() == 0);
    for (const std::int64_t to : {960000, 480000, 480000 + 3 * kBlock})
    {
        r.ph.timeSamples = to;
        for (int b = 0; b < 4; ++b)
        {
            check("停着挪了位置");
        }
    }
}

// 停了不到 5 秒就从别处再播:Input 还在滞回里静音,写头不在停着的位置,起播判定不成立,原来要等 [M],这一段是全零(KI-22)。
// 现在第 0 个样本就接上。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 全零。
TEST_CASE("HOST:停了不到 5 秒从别处再播,Input 还静音着,也从第 0 个样本接上", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.startAt(480000, -1.0f);
    r.playUntilHandedBack(1.0, [] {});
    r.ph.playing = false;
    r.factor = 0.0f;
    bool dropped = false;
    for (int tries = 0; tries < 100 && !dropped; ++tries)
    {
        r.render();
        MonoMultiRig::pump(20);
        dropped = !r.anyHealthy();
    }
    REQUIRE(dropped);
    r.render();

    r.startAt(960000);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 只读观察实例不接管总线。它没有槽,[M] 也不判,两道都在才放得过去,所以这条是冒烟。
TEST_CASE("HOST:起播时只读观察实例不动总线", "[host][earlystart]")
{
    EarlyRig r;
    r.setPans(kEarlyPans);
    r.parkInPassthrough();
    r.factor = 0.0f;
    auto second = std::make_unique<ScvbOutputAudioProcessor>();
    second->setGroupId(MonoMultiRig::kGroup);
    second->setPlayHead(&r.ph);
    second->prepareToPlay(kSr, kBlock);
    r.render();
    second->processBlock(r.bus, r.midi);
    MonoMultiRig::pump(100);
    REQUIRE(second->isReadOnly());
    r.render();
    second->processBlock(r.bus, r.midi);

    r.startAt(960000);
    for (int b = 0; b < 16; ++b)
    {
        r.inputs();
        second->processBlock(r.bus, r.midi);
        CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
        r.output();
        CHECK(std::abs(r.gainAt(0)[0] - r.gainAt(0)[1]) > 0.05f); // 同一块里真正的 Output 已经接上
        r.ph.timeSamples += r.block;
    }
    second->releaseResources();
}

// 被旁路的 Output 走 renderBypassedUnity(等权相加):同一道判定。凑得齐从第 0 个样本起是四条之和,凑不齐一块都不动。总线给
// 一个和各轨之和不同的数才分得出来。
// 反向 = processBlockBypassed 不先接 ⇒ 第一节还是总线上的数;不比代 ⇒「没在写」少一条轨;「领先」那一节同上一条用例,放开
// earlyHead 之后 renderBypassedUnity 凑不齐还往下走 ⇒ 少一条轨。
TEST_CASE("HOST:Output 被旁路时先接的判定一样,凑不齐就不动总线", "[host][earlystart]")
{
    EarlyRig r;
    r.parkInPassthrough();
    r.outputBypassed = true;
    r.render();
    bool whole = false;
    int ahead = 0; // 第二条 Input 领先几块
    SECTION("四条都在写")
    {
        whole = true;
    }
    SECTION("有一条没在写")
    {
        r.called[1] = false;
    }
    SECTION("有一条领先六块")
    {
        ahead = 6;
    }
    const std::int64_t from = 960000;
    r.startAt(from);
    constexpr float kBusLevel = 0.3f;
    int second = 0; // 第二条已经跑了几块
    for (int b = 0; b < 32; ++b)
    {
        for (; second <= b + ahead; ++second)
        {
            r.ph.timeSamples = from + static_cast<std::int64_t>(second) * r.block;
            r.oneInput(1);
        }
        r.ph.timeSamples = from + static_cast<std::int64_t>(b) * r.block;
        for (const std::size_t i : {std::size_t{0}, std::size_t{2}, std::size_t{3}})
        {
            r.oneInput(i);
        }
        fillConstant(r.bus, kBusLevel);
        r.output();
        INFO("第 " << b << " 块");
        if (whole)
        {
            CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
        }
        else
        {
            CHECK(blockDiff(r.bus, {kBusLevel, kBusLevel}) <= kBusTransparentTolerance);
        }
    }
}

// 宿主不报在播,时间线一块接一块往前走:跳过去的那一块还看不出在跑,是原声;下一块接着走了就接上,从原声连续地过去。
// 反向 = 起播只认宿主报的在播 ⇒ 一直是原声;基线取跳了之后那一块的 ⇒ 也一直是原声。
TEST_CASE("HOST:宿主没报在播但时间线在走,第二块起接上", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();
    r.startAt(960000);
    r.ph.playing = false;
    r.render();
    CHECK(r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance);
    r.ph.timeSamples += r.block;
    ExportLevel last{kEarlyDry, kEarlyDry};
    float step = 0.0f;
    for (int b = 1; b < 12; ++b)
    {
        r.render();
        for (int s = 0; s < r.block; ++s)
        {
            const ExportLevel g = r.gainAt(s);
            step = std::max({step, std::abs(g[0] - last[0]), std::abs(g[1] - last[1])});
            last = g;
        }
        r.ph.timeSamples += r.block;
    }
    CHECK(step < 1e-3f);
    const auto check = [&] {
        INFO("位置 " << r.ph.timeSamples);
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
    };
    for (int b = 0; b < 16; ++b)
    {
        r.render();
        check();
        r.ph.timeSamples += r.block;
    }
    r.playUntilHandedBack(10.0, check);
    r.checkNoMisalign();
}

// 宿主停着的时候不调插件,再从别处起播。没给过停着的块时,起播那一块的前一块还算在跑,只有位置对不上(基线怎么取见
// scvb_tests 的「先接:停着时一块都不给」)。
// 反向 = processBlock 不调 noteEarlyStart ⇒ 两节都一直是原声。
TEST_CASE("HOST:停着时宿主不调插件,再从别处起播也接上", "[host][earlystart]")
{
    const auto setup = [](EarlyRig& r) { r.setPans(kEarlyPans); };
    const ExportLevel gain = offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();
    bool fades = false;
    SECTION("停下来之后还给过一块停着的")
    {
        MonoMultiRig::pump(1000);
    }
    SECTION("最后一块是播放的,停着的时候一块都不给")
    {
        // 接不上(有一条没被调用),放过几块原声就停:起播时上一块还算在跑,只有位置对不上。
        r.called[3] = false;
        r.startAt(480000, -1.0f);
        for (int b = 0; b < 4; ++b)
        {
            r.play();
        }
        CHECK(r.bus.getMagnitude(0, r.block) > 0.0f);
        r.called[3] = true;
        fades = true;
    }
    r.startAt(960000);
    const int settledAfter = fades ? r.blocksFor(0.08) + 1 : 0;
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.bus.getMagnitude(0, 0, r.block) > 0.0f);
        if (b >= settledAfter)
        {
            CHECK(r.diff(gain) <= kBusTransparentTolerance);
        }
        r.ph.timeSamples += r.block;
    }
}

// 音频在跑的时候重新 prepare / 载入 state(它会走到 prepare;换组见 scvb_tests 的 [earlystart]):之前先接上的不能接着算,
// 旧的基线也不能拿来证明什么。
// 反向 = prepare 不加 startGen_ ⇒ [A] 接着用旧的掩码,[M] 重新判过一拍可达之后又接上了。
TEST_CASE("HOST:先接上之后重新 prepare / 载入 state,旧的起播状态不留", "[host][earlystart]")
{
    EarlyRig r;
    r.setPans(kEarlyPans);
    juce::MemoryBlock state;
    r.out.getStateInformation(state);
    r.parkInPassthrough();
    for (auto& in : r.ins)
    {
        freezeTimer(*in); // Input 一直直通:下面总线上的原声不会因为它们静音而没了
    }
    r.startAt(960000);
    for (int b = 0; b < 16; ++b)
    {
        r.play();
    }
    r.ph.timeSamples -= r.block;
    REQUIRE(std::abs(r.gainAt(0)[0] - r.gainAt(0)[1]) > 0.05f); // 先接上了
    r.ph.timeSamples += r.block;

    SECTION("重新 prepare")
    {
        r.out.prepareToPlay(kSr, kBlock);
    }
    SECTION("载入 state")
    {
        r.out.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    }
    // [M] 重新判过、位也置了,就停住:再跑下去 200 ms 一到它自己会放行。Input 的 [M] 停着,一直是直通。
    for (int tries = 0; tries < 30 && r.countHealthy() < EarlyRig::kCount; ++tries)
    {
        MonoMultiRig::pump(10);
    }
    REQUIRE(r.countHealthy() == EarlyRig::kCount);
    freezeTimer(r.out);
    int raw = 0;
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        CHECK(r.bus.getMagnitude(0, 0, r.block) > 0.0f);
        raw = r.diff({kEarlyDry, kEarlyDry}) <= kBusTransparentTolerance ? raw + 1 : 0;
        r.ph.timeSamples += r.block;
    }
    CHECK(raw >= 20); // 80 ms 之内退回原声,之后一直是
}

// 面板关掉的轨本来就没声,不要求读到;别的照样从第 0
// 个样本接上。全关着时和原来一样,总线不动(这一节是冒烟:判定、整组读齐、 renderSpan 一条都不注入就直接返回,三道都在)。
// 反向 = 关着的轨也要求读到 ⇒ 第一节一直是原声。
TEST_CASE("HOST:起播时有轨被面板关着", "[host][earlystart]")
{
    const bool allOff = GENERATE(false, true);
    INFO("全关着=" << allOff);
    const auto setup = [allOff](EarlyRig& r) {
        r.setPans(kEarlyPans);
        for (std::size_t i = 0; i < EarlyRig::kCount; ++i)
        {
            r.out.runtime().channels[i].enabled = !allOff && i != 1;
        }
        ++r.out.runtime().configSeq;
        MonoMultiRig::pump(60);
    };
    const ExportLevel gain = allOff ? ExportLevel{kEarlyDry, kEarlyDry} : offlineGain(kSr, kBlock, setup);
    EarlyRig r;
    setup(r);
    r.parkInPassthrough();
    r.startAt(960000);
    for (int b = 0; b < 32; ++b)
    {
        r.render();
        INFO("第 " << b << " 块");
        CHECK(r.diff(gain) <= kBusTransparentTolerance);
        r.ph.timeSamples += r.block;
    }
}

// Mac 上只有一次机会:接上了写在第几个样本、是直接到位还是走过渡,没接上写是哪一条不满足、哪一轨。
// 反向 = processBlock 不报 noteEarlyWhy / noteEarlyTaken ⇒ 都没有这三项;不报怎么接的(恒 snap=1)⇒ 第二节红。
TEST_CASE("HOST:起播那一行写明先接没先接、为什么", "[host][streamlog][earlystart]")
{
    StreamLogCapture capture;
    EarlyRig r;
    r.setPans(kEarlyPans);
    r.parkInPassthrough();
    streamLogLines().clear();
    const char* expected = " early=0 snap=1 why=-";
    SECTION("接上了") {}
    SECTION("接上了,停着时总线有声,走的是过渡")
    {
        r.factor = 1.0f;
        r.render();
        expected = " early=0 snap=0 why=-";
    }
    SECTION("轨 3 没在写")
    {
        r.called[2] = false;
        expected = " early=- snap=- why=stale#3";
    }
    r.startAt(960000);
    for (int tries = 0; tries < 400 && countStreamLog({"play-start "}) == 0; ++tries)
    {
        r.play();
        MonoMultiRig::pump(5);
        if (tries == 100)
        {
            r.ph.playing = false; // 接不上的那一节:停下来才写这一行
        }
    }
    INFO((streamLogLines().empty() ? std::string("-") : streamLogLines().back()));
    CHECK(countStreamLog({"play-start output ", expected}) == 1);
}
