// SPDX-License-Identifier: GPL-3.0-or-later
// test_viz_rate_meter —— viz 实得速率的计数与窗口汇总(B 线 M07b,src/core/diag/VizRateMeter.*)。
//
// 全部用注入的逻辑时刻驱动,不看墙钟:这些格判的是「怎么数、怎么分窗、怎么算」,与本机定时器快慢无关,
// 进门禁不会变成抖动源。真实宿主里的数字由 mac 平台文件日志带回(LUNA 会话)。
//
// 每一格钉一个落点(反向注入时只红自己那一格):
//   · 定锚拍不计数(栅栏柱)            —— 「第一窗定锚」格;
//   · 收窗边界 >= 与收窗拍的归属         —— 「窗口边界」格;
//   · 频率按窗口实长                    —— 「实长」格;
//   · 零事件 / 时钟回退 / 间隔归属       —— 各自一格;
//   · Output 侧 publish 只数发布器真的发出去的帧 —— 「OutputVizRate」格(真 VizPublisher 驱动)。

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include "diag/StreamLog.h"
#include "diag/VizRateMeter.h"
#include "diag/VizRateSink.h"
#include "ipc/SegmentBackendInProcess.h"
#include "output/VizPublisher.h"

using scvb::diag::MonitorVizRate;
using scvb::diag::OutputVizRate;
using scvb::diag::VizRateMeter;

namespace
{
std::vector<std::string>& capturedLines()
{
    static std::vector<std::string> lines;
    return lines;
}

void captureSink(const char* line) noexcept
{
    try
    {
        capturedLines().emplace_back(line);
    }
    catch (...)
    {
    }
}

// 本格期间把 viz-rate 槽接到 capturedLines(),结束时摘掉(不让别的格看到残留的 sink)。
struct CaptureGuard
{
    CaptureGuard()
    {
        capturedLines().clear();
        scvb::diag::setVizRateSink(&captureSink);
    }
    ~CaptureGuard()
    {
        scvb::diag::setVizRateSink(nullptr);
        capturedLines().clear();
    }
    CaptureGuard(const CaptureGuard&) = delete;
    CaptureGuard& operator=(const CaptureGuard&) = delete;
};

// 60Hz 定时器的第 k 拍(整数毫秒,向下取整):间隔在 16 / 17 ms 之间交替,第 600 拍恰好落在 10000 ms。
std::uint64_t beat60(std::uint64_t k)
{
    return (k * 1000u) / 60u;
}

bool isPrintableAscii(const std::string& s)
{
    for (const char c : s)
    {
        if (c < 0x20 || c > 0x7e)
            return false;
    }
    return true;
}
} // namespace

TEST_CASE("[M07b] VizRateMeter: the first close only anchors; the anchor beat is not counted", "[M07b][vizrate]")
{
    VizRateMeter m({"tick"}, 10000);
    std::vector<VizRateMeter::Window> closed;
    for (std::uint64_t k = 0; k <= 1200; ++k)
    {
        const auto t = beat60(k);
        m.note(0, t);
        VizRateMeter::Window w;
        if (m.closeIfDue(t, w))
            closed.push_back(w);
    }
    REQUIRE(closed.size() == 2);

    // 第一窗:锚在第 0 拍,收在第 600 拍。601 次回调、600 个间隔 —— 计 600 个才是 60.0Hz。
    // 把定锚那一拍也算进去,就成了 601 / 10 s = 60.1Hz(栅栏柱错误)。
    CHECK(closed[0].startMs == 0);
    CHECK(closed[0].endMs == 10000);
    CHECK(closed[0].series[0].count == 600);
    CHECK(closed[0].rateDeciHz(0) == 600);
    CHECK(closed[0].series[0].hasGap);
    CHECK(closed[0].series[0].maxGapMs == 17);

    // 第二窗紧接着第一窗的收窗时刻,同样 600 个。
    CHECK(closed[1].startMs == 10000);
    CHECK(closed[1].endMs == 20000);
    CHECK(closed[1].series[0].count == 600);
    CHECK(closed[1].rateDeciHz(0) == 600);
}

TEST_CASE("[M07b] VizRateMeter: a window closes exactly at its length; the closing beat's events stay in it",
          "[M07b][vizrate]")
{
    VizRateMeter m({"tick"}, 1000);
    VizRateMeter::Window w;
    CHECK_FALSE(m.closeIfDue(0, w)); // 定锚
    CHECK(m.anchored());
    m.note(0, 500);
    CHECK_FALSE(m.closeIfDue(999, w)); // 差 1 ms:不收

    m.note(0, 1000); // 收窗那一拍先记事件、后收窗:归这一窗
    REQUIRE(m.closeIfDue(1000, w)); // 恰好满一个窗长:收(>=,不是 >)
    CHECK(w.durationMs() == 1000);
    CHECK(w.series[0].count == 2);

    // 收窗之后、同一毫秒里再来的事件归下一窗(按调用先后,不按时刻比较:不重算、不漏算)。
    m.note(0, 1000);
    m.note(0, 1500);
    CHECK_FALSE(m.closeIfDue(1999, w));
    REQUIRE(m.closeIfDue(2000, w));
    CHECK(w.startMs == 1000);
    CHECK(w.series[0].count == 2);
}

TEST_CASE("[M07b] VizRateMeter: the rate divides by the real window length, not the nominal one", "[M07b][vizrate]")
{
    // 定时器被拉到 3 s 一拍:收窗那一拍本身晚到 2 s。实长 12 s、4 个事件 = 0.33Hz;
    // 按标称 10 s 算会得到 0.4Hz —— 把「被拉长」算成「没那么长」。
    VizRateMeter m({"tick"}, 10000);
    VizRateMeter::Window w;
    bool closed = false;
    for (std::uint64_t t = 0; t <= 12000 && !closed; t += 3000)
    {
        m.note(0, t);
        closed = m.closeIfDue(t, w);
    }
    REQUIRE(closed);
    CHECK(w.durationMs() == 12000);
    CHECK(w.series[0].count == 4);
    CHECK(w.rateDeciHz(0) == 3);
    CHECK(w.series[0].maxGapMs == 3000);
    CHECK(m.format("t", w) == "viz-rate t window=12.0s tick=0.3Hz tick-max=3000ms");
}

TEST_CASE("[M07b] VizRateMeter: an empty window reports 0.0Hz and no gap", "[M07b][vizrate]")
{
    VizRateMeter m({"tick", "push"}, 1000);
    VizRateMeter::Window w;
    CHECK_FALSE(m.closeIfDue(5, w));
    m.note(1, 500); // 只有 push 一路有一个事件:它也没有前驱,不产生间隔
    REQUIRE(m.closeIfDue(1005, w));
    CHECK(w.series[0].count == 0);
    CHECK(w.rateDeciHz(0) == 0);
    CHECK_FALSE(w.series[0].hasGap);
    CHECK(w.series[1].count == 1);
    CHECK_FALSE(w.series[1].hasGap);
    CHECK(m.format("x", w) == "viz-rate x window=1.0s tick=0.0Hz push=1.0Hz tick-max=- push-max=-");

    // 窗口实长为 0 的 Window(只有手搓才会出现)不做除法。
    VizRateMeter::Window zero;
    zero.series[0].count = 5;
    CHECK(zero.rateDeciHz(0) == 0);
    CHECK(zero.rateDeciHz(VizRateMeter::kMaxSeries) == 0); // 下标越界同样给 0
}

TEST_CASE("[M07b] VizRateMeter: a clock step back drops the window and re-anchors", "[M07b][vizrate]")
{
    VizRateMeter m({"tick"}, 10000);
    VizRateMeter::Window w;
    CHECK_FALSE(m.closeIfDue(5000, w)); // 锚在 5000
    m.note(0, 5100);
    m.note(0, 5200);

    // 时钟退到 4000:不能拿 4000 - 5000 的无符号差当窗长(那是一个天文数字,会当场收出一个假窗)。
    m.note(0, 4000);
    CHECK_FALSE(m.anchored());
    CHECK_FALSE(m.closeIfDue(4000, w)); // 重新定锚
    m.note(0, 5000);
    CHECK_FALSE(m.closeIfDue(13999, w));
    REQUIRE(m.closeIfDue(14000, w));
    CHECK(w.startMs == 4000);
    CHECK(w.durationMs() == 10000);
    CHECK(w.series[0].count == 1); // 回退之前的两个事件随旧窗作废;4000 那一下是定锚前的
    CHECK(w.series[0].maxGapMs == 1000); // 4000 -> 5000
    CHECK(w.clockBackSteps == 1);
    CHECK(m.format("x", w) == "viz-rate x window=10.0s tick=0.1Hz tick-max=1000ms clock-back=1");

    // 回退次数只进紧接着的那一条汇总。
    REQUIRE(m.closeIfDue(24000, w));
    CHECK(w.clockBackSteps == 0);
}

TEST_CASE("[M07b] VizRateMeter: a gap is charged to the window of its later event; restart forgets predecessors",
          "[M07b][vizrate]")
{
    VizRateMeter m({"tick"}, 1000);
    VizRateMeter::Window w;
    m.note(0, 0); // 定锚前:不计数,只当下一个事件的前驱
    CHECK_FALSE(m.closeIfDue(0, w));
    m.note(0, 100);
    m.note(0, 900);
    REQUIRE(m.closeIfDue(1000, w));
    CHECK(w.series[0].count == 2);
    CHECK(w.series[0].maxGapMs == 800);

    m.note(0, 1500); // 与上一窗的 900 相隔 600:跨窗的这一段归这一窗
    REQUIRE(m.closeIfDue(2000, w));
    CHECK(w.series[0].count == 1);
    CHECK(w.series[0].maxGapMs == 600);

    // restart(音频流重起)之后,停表前的那个事件不再是前驱:2100 -> 2200 是 100,不是 1500 -> 2200。
    m.restart();
    CHECK_FALSE(m.anchored());
    m.note(0, 2100);
    CHECK_FALSE(m.closeIfDue(2100, w));
    m.note(0, 2200);
    REQUIRE(m.closeIfDue(3100, w));
    CHECK(w.series[0].count == 1);
    CHECK(w.series[0].maxGapMs == 100);
}

TEST_CASE("[M07b] VizRateMeter: the line is fixed ASCII with integer-only numbers", "[M07b][vizrate]")
{
    VizRateMeter m({"tick", "publish"});
    CHECK(m.windowMs() == scvb::diag::kVizRateWindowMs);
    CHECK(m.seriesCount() == 2);

    VizRateMeter::Window w;
    w.startMs = 0;
    w.endMs = 10000;
    w.series[0] = {600, 17, true};
    w.series[1] = {300, 34, true};
    const auto line = m.format("output VST3#1 group=1 writer=on", w);
    CHECK(line == "viz-rate output VST3#1 group=1 writer=on window=10.0s tick=60.0Hz publish=30.0Hz tick-max=17ms "
                  "publish-max=34ms");
    CHECK(isPrintableAscii(line));

    // 窗长四舍五入到 0.1 s;频率四舍五入到 0.1Hz。
    w.endMs = 10049;
    CHECK(m.format("x", w).find(" window=10.0s ") != std::string::npos);
    w.endMs = 10050;
    CHECK(m.format("x", w).find(" window=10.1s ") != std::string::npos);
    w.endMs = 10000;
    w.series[0].count = 599; // 59.9Hz
    w.series[1].count = 1;
    CHECK(m.format("x", w).find(" tick=59.9Hz publish=0.1Hz ") != std::string::npos);

    // 名字多于 kMaxSeries 的忽略;nullptr 名字记成 "?";窗长 0 按 1 ms 处理(不除零、每拍都能收)。
    VizRateMeter many({"a", "b", nullptr, "d", "e"}, 0);
    CHECK(many.seriesCount() == VizRateMeter::kMaxSeries);
    CHECK(many.windowMs() == 1);
    VizRateMeter::Window empty;
    empty.endMs = 1;
    CHECK(many.format("p", empty) == "viz-rate p window=0.0s a=0.0Hz b=0.0Hz ?=0.0Hz d=0.0Hz a-max=- b-max=- ?-max=- "
                                     "d-max=-");
    many.note(9, 5); // 下标越界:忽略,不崩
}

TEST_CASE("[M07b] instance tags number the instances of one binary", "[M07b][vizrate]")
{
    const auto a = scvb::diag::makeVizRateInstanceTag("VST3");
    const auto b = scvb::diag::makeVizRateInstanceTag("AU");
    const auto q = scvb::diag::makeVizRateInstanceTag(nullptr);
    REQUIRE(a.rfind("VST3#", 0) == 0);
    REQUIRE(b.rfind("AU#", 0) == 0);
    REQUIRE(q.rfind("?#", 0) == 0);
    const auto na = std::stoi(a.substr(5));
    CHECK(std::stoi(b.substr(3)) == na + 1);
    CHECK(std::stoi(q.substr(2)) == na + 2);
}

TEST_CASE("[M07b] viz-rate sink: no sink is a no-op; an installed sink gets the line verbatim", "[M07b][vizrate]")
{
    scvb::diag::setVizRateSink(nullptr);
    scvb::diag::reportVizRate("dropped on the floor"); // 不崩、不留痕
    {
        CaptureGuard capture;
        CHECK(scvb::diag::vizRateSink() == &captureSink);
        scvb::diag::reportVizRate("viz-rate x window=1.0s");
        REQUIRE(capturedLines().size() == 1);
        CHECK(capturedLines()[0] == "viz-rate x window=1.0s");
    }
    CHECK(scvb::diag::vizRateSink() == nullptr);
}

namespace
{
constexpr double kSr = 48000.0;

struct PublishRig
{
    scvb::SegmentBackendInProcess backend;
    scvb::output::VizPublisher pub{backend, 3};
    scvb::output::VizPublishInput in;

    explicit PublishRig(bool open)
    {
        in.sampleRate = kSr;
        in.versionActive = 1;
        if (open)
            REQUIRE(pub.open() == scvb::InitResult::kOk);
    }

    // OutputProcessor 的 vizTimer_ 一拍:publishVizFrame(isOpen + due 闸门 + tick)之后 onBeat。
    bool beat(OutputVizRate& rate, std::uint64_t t)
    {
        if (pub.isOpen() && pub.due(t))
            pub.tick(t, in);
        return rate.onBeat(t, pub.publishCount(), pub.isOpen(), 3);
    }
};
} // namespace

TEST_CASE("[M07b] OutputVizRate counts the frames the real VizPublisher actually published", "[M07b][vizrate]")
{
    CaptureGuard capture;
    constexpr std::uint64_t kT0 = 1000;

    SECTION("60Hz driver, 25 ms gate: tick 60Hz, publish 30Hz")
    {
        PublishRig rig(true);
        OutputVizRate rate("VST3#7", 10000);
        int closed = 0;
        for (std::uint64_t k = 0; k <= 600; ++k)
            closed += rig.beat(rate, kT0 + beat60(k)) ? 1 : 0;
        REQUIRE(closed == 1);
        // 发布器在第 0 拍(首帧)与此后每个偶数拍发帧;第 0 拍是定锚拍,不计。
        CHECK(rig.pub.publishCount() == 301);
        CHECK(rate.lastWindow().series[OutputVizRate::kTick].count == 600);
        CHECK(rate.lastWindow().series[OutputVizRate::kPublish].count == 300);
        REQUIRE(capturedLines().size() == 1);
        CHECK(capturedLines()[0] == "viz-rate output VST3#7 group=3 writer=on window=10.0s tick=60.0Hz publish=30.0Hz "
                                    "tick-max=17ms publish-max=34ms");
    }

    SECTION("timer stretched to 36 ms: every beat clears the gate, both rates fall to 27.8Hz")
    {
        PublishRig rig(true);
        OutputVizRate rate("AU#1", 10000);
        int closed = 0;
        for (std::uint64_t k = 0; k <= 278; ++k)
            closed += rig.beat(rate, kT0 + 36 * k) ? 1 : 0;
        REQUIRE(closed == 1);
        CHECK(rate.lastWindow().durationMs() == 10008);
        REQUIRE(capturedLines().size() == 1);
        CHECK(capturedLines()[0] == "viz-rate output AU#1 group=3 writer=on window=10.0s tick=27.8Hz publish=27.8Hz "
                                    "tick-max=36ms publish-max=36ms");
    }

    SECTION("not the viz writer (segment never opened): publish 0, writer=off")
    {
        PublishRig rig(false);
        OutputVizRate rate("VST3#2", 10000);
        for (std::uint64_t k = 0; k <= 600; ++k)
            rig.beat(rate, kT0 + beat60(k));
        CHECK(rig.pub.publishCount() == 0);
        REQUIRE(capturedLines().size() == 1);
        CHECK(capturedLines()[0] == "viz-rate output VST3#2 group=3 writer=off window=10.0s tick=60.0Hz publish=0.0Hz "
                                    "tick-max=17ms publish-max=-");
    }

    SECTION("restart (prepareToPlay again): the stopped stretch is not a beat gap")
    {
        PublishRig rig(true);
        OutputVizRate rate("VST3#3", 10000);
        for (std::uint64_t k = 0; k <= 300; ++k) // 5 s 后宿主停了音频流
            rig.beat(rate, kT0 + beat60(k));
        CHECK(capturedLines().empty());

        rate.restart(); // 10 s 后重新 prepareToPlay
        const std::uint64_t resume = kT0 + 15000;
        int closed = 0;
        for (std::uint64_t k = 0; k <= 600; ++k)
            closed += rig.beat(rate, resume + beat60(k)) ? 1 : 0;
        REQUIRE(closed == 1);
        CHECK(rate.lastWindow().startMs == resume);
        REQUIRE(capturedLines().size() == 1);
        // 停表那 10 s 不进 tick-max;publish 计数从重起后的基线算(重起那一拍是定锚拍)。
        CHECK(capturedLines()[0] == "viz-rate output VST3#3 group=3 writer=on window=10.0s tick=60.0Hz publish=30.0Hz "
                                    "tick-max=17ms publish-max=34ms");
    }

    SECTION("no sink installed: windows still close, nothing is formatted or reported")
    {
        scvb::diag::setVizRateSink(nullptr);
        PublishRig rig(true);
        OutputVizRate rate("VST3#4", 10000);
        int closed = 0;
        for (std::uint64_t k = 0; k <= 600; ++k)
            closed += rig.beat(rate, kT0 + beat60(k)) ? 1 : 0;
        CHECK(closed == 1);
        CHECK(capturedLines().empty());
    }
}

TEST_CASE("[M07b] MonitorVizRate names the group, segment state and editor flag", "[M07b][vizrate]")
{
    CaptureGuard capture;
    MonitorVizRate rate("AU#2", 1000);
    rate.onTick(0);
    CHECK_FALSE(rate.closeIfDue(0, 2, "online", true)); // 定锚
    for (std::uint64_t t = 50; t <= 1000; t += 50)
    {
        if (t % 100 == 0)
        {
            rate.onTick(t);
            rate.onPoll(t);
        }
        if (t % 200 == 0)
            rate.onFresh(t);
        if (t % 250 == 0)
            rate.onPush(t);
        rate.closeIfDue(t, 2, "online", true);
    }
    REQUIRE(capturedLines().size() == 1);
    CHECK(capturedLines()[0] ==
          "viz-rate monitor AU#2 group=2 seg=online editor=on window=1.0s tick=10.0Hz poll=10.0Hz "
          "fresh=5.0Hz push=4.0Hz tick-max=100ms poll-max=100ms fresh-max=200ms push-max=250ms");
    CHECK(rate.lastWindow().series[MonitorVizRate::kPush].count == 4);

    // 段状态缺省 / 编辑器没开。
    for (std::uint64_t t = 1100; t <= 2000; t += 100)
    {
        rate.onTick(t);
        rate.closeIfDue(t, 5, nullptr, false);
    }
    REQUIRE(capturedLines().size() == 2);
    CHECK(capturedLines()[1].rfind("viz-rate monitor AU#2 group=5 seg=? editor=off window=1.0s tick=10.0Hz poll=0.0Hz",
                                   0) == 0);
}

// ===========================================================================
// 音频流启停与起播的诊断行(src/core/diag/StreamLog.h,#457)
// ===========================================================================
namespace
{
constexpr int kProbeBlock = 512;
// 没取现场时行尾的样子。
const std::string kEmptyScene = " at=0 parked=0 act=0000 bound=0000 reach=0000 stop=0000 conn=0000 mute=0000 "
                                "fresh=0000 lead=-";

// [A] 跑 count 块。replaced / hasData 是这几块里 renderSpan 给的结果。
void probeBlocks(scvb::diag::PlayStartProbe& p, int count, bool replaced, bool hasData, bool playing = true,
                 const scvb::diag::PlayStartScene& scene = {})
{
    for (int i = 0; i < count; ++i)
    {
        p.beginBlock(playing, /*advancing=*/false, /*nonRealtime=*/false, kProbeBlock, scene);
        p.noteMix(0, replaced, hasData);
        p.endBlock(kProbeBlock);
    }
}

// [M] 一拍。
std::string probeTick(scvb::diag::PlayStartLog& log, const scvb::diag::PlayStartProbe& p, std::uint64_t nowMs)
{
    scvb::diag::PlayStartProbe::Snapshot s;
    REQUIRE(p.read(s));
    std::string line;
    return log.onTick(nowMs, s, "AU#1", 48000.0, line) ? line : std::string();
}
} // namespace

TEST_CASE("stream line: prepare / release / nrt-change carry nrt, sample rate and block size", "[diag][streamlog]")
{
    scvb::diag::StreamLine s;
    s.role = "input";
    s.event = "prepare";
    s.group = 2;
    s.channel = 3;
    s.nonRealtime = true;
    s.sampleRate = 44100.0;
    s.block = 1024;
    CHECK(scvb::diag::formatStreamLine("AU#4", s) ==
          "stream input AU#4 prepare group=2 ch=3 nrt=1 sr=44100 block=1024");
    s.role = "output";
    s.event = "release";
    s.channel = 0;
    s.nonRealtime = false;
    CHECK(scvb::diag::formatStreamLine("AU#4", s) == "stream output AU#4 release group=2 nrt=0 sr=44100 block=1024");

    // 没装日志:什么都不做;装了:原样一行。
    scvb::diag::setVizRateSink(nullptr);
    scvb::diag::reportStream("AU#4", s);
    CaptureGuard guard;
    scvb::diag::reportStream("AU#4", s);
    REQUIRE(capturedLines().size() == 1);
    CHECK(capturedLines()[0] == "stream output AU#4 release group=2 nrt=0 sr=44100 block=1024");
    CHECK(isPrintableAscii(capturedLines()[0]));
}

TEST_CASE("play-start line: one per start, with where and when the mix took over", "[diag][streamlog]")
{
    scvb::diag::PlayStartProbe p;
    scvb::diag::PlayStartLog log;
    CHECK(probeTick(log, p, 1000).empty()); // 还没起播过
    probeBlocks(p, 5, false, false, /*playing=*/false); // 停着
    CHECK(probeTick(log, p, 1040).empty());

    probeBlocks(p, 10, false, false); // 起播,还是原声
    CHECK(probeTick(log, p, 1080).empty());
    probeBlocks(p, 10, false, false);
    CHECK(probeTick(log, p, 1120).empty());
    probeBlocks(p, 3, false, false);
    probeBlocks(p, 7, true, true);
    // 起播在 1040–1080 之间,接上在 1120–1160 之间。
    CHECK(probeTick(log, p, 1160) == "play-start output AU#1 run=1 nrt=0 playing=1 sr=48000 block=512 mix-at=11776 "
                                     "data-at=11776 wall=40-120ms rendered=15360 elapsed=120ms" +
                                         kEmptyScene);
    probeBlocks(p, 100, true, true);
    CHECK(probeTick(log, p, 1200).empty()); // 这一次写过了

    // 停了再播:另一次。[M] 卡住 300 ms,起播和接上落在同一拍里,下界是 0。
    probeBlocks(p, 1, false, false, /*playing=*/false);
    CHECK(probeTick(log, p, 1240).empty());
    probeBlocks(p, 4, true, true);
    CHECK(probeTick(log, p, 1540) == "play-start output AU#1 run=2 nrt=0 playing=1 sr=48000 block=512 mix-at=0 "
                                     "data-at=0 wall=0-300ms rendered=2048 elapsed=300ms" +
                                         kEmptyScene);
}

TEST_CASE("play-start line: replaced the bus but read nothing, stopped early, or never took over", "[diag][streamlog]")
{
    scvb::diag::PlayStartProbe p;
    scvb::diag::PlayStartLog log;
    CHECK(probeTick(log, p, 1000).empty());
    SECTION("替换了总线却一直读不到:等满 3 秒写,data-at 空着")
    {
        probeBlocks(p, 2, false, false);
        probeBlocks(p, 2, true, false);
        CHECK(probeTick(log, p, 1040).empty());
        CHECK(probeTick(log, p, 4039).empty());
        CHECK(probeTick(log, p, 4040) == "play-start output AU#1 run=1 nrt=0 playing=1 sr=48000 block=512 "
                                         "mix-at=1024 data-at=- wall=0-40ms rendered=2048 elapsed=3040ms" +
                                             kEmptyScene);
    }
    SECTION("没接上就停了")
    {
        probeBlocks(p, 2, false, false);
        probeBlocks(p, 1, false, false, /*playing=*/false);
        CHECK(probeTick(log, p, 1040) == "play-start output AU#1 run=1 nrt=0 playing=1 sr=48000 block=512 mix-at=- "
                                         "data-at=- wall=- rendered=1024 elapsed=40ms" +
                                             kEmptyScene);
        CHECK(probeTick(log, p, 1080).empty());
    }
}

TEST_CASE("play-start line: a start is never timed from before the prepare it follows", "[diag][streamlog]")
{
    scvb::diag::PlayStartProbe p;
    scvb::diag::PlayStartLog log;
    const auto prepare = [&](std::uint64_t nowMs) {
        p.restart();
        scvb::diag::PlayStartProbe::Snapshot s;
        REQUIRE(p.read(s));
        log.prepared(nowMs, s.run);
    };
    const auto expected = [](int run, int ms) {
        return "play-start output AU#1 run=" + std::to_string(run) +
               " nrt=0 playing=1 sr=48000 block=512 mix-at=0 data-at=0 wall=0-" + std::to_string(ms) +
               "ms rendered=2048 elapsed=" + std::to_string(ms) + "ms" + kEmptyScene;
    };
    prepare(1000);
    probeBlocks(p, 4, true, true); // 主线程忙,第一拍 300 ms 后才来
    CHECK(probeTick(log, p, 1300) == expected(1, 300));

    // release 之后隔了 10 分钟再 prepare(这期间没有拍),第一拍之前就起播:不把那 10 分钟算进去。
    prepare(601300);
    probeBlocks(p, 4, true, true);
    CHECK(probeTick(log, p, 601380) == expected(2, 80));

    // 起播在 prepare 之前、还没有拍看到过:照旧从上一拍算,不能算短。
    probeBlocks(p, 1, false, false, /*playing=*/false);
    CHECK(probeTick(log, p, 601420).empty());
    probeBlocks(p, 4, true, true);
    prepare(601450);
    CHECK(probeTick(log, p, 601460) == expected(3, 40));
}

TEST_CASE("play-start line: the scene of the first block, only taken when a start begins", "[diag][streamlog]")
{
    using Scene = scvb::diag::PlayStartScene;
    scvb::diag::PlayStartProbe p;
    scvb::diag::PlayStartLog log;
    CHECK(probeTick(log, p, 1000).empty());
    Scene scene;
    scene[Scene::kAt] = 96000;
    scene[Scene::kParked] = -1;
    scene[Scene::kActive] = 0x7FFF;
    scene[Scene::kBound] = 0x000F;
    scene[Scene::kReachable] = 0x4001;
    scene[Scene::kStopped] = 0x0002;
    scene[Scene::kConnected] = 0x0003;
    scene[Scene::kMuted] = 0x0010;
    scene[Scene::kFresh] = 0x000B;
    scene[Scene::kLeadMin] = -96000;
    scene[Scene::kLeadMax] = 512;
    probeBlocks(p, 1, true, true, /*playing=*/true, scene);
    probeBlocks(p, 3, true, true); // 之后的块不改它
    const std::string line = probeTick(log, p, 1040);
    CHECK(line == "play-start output AU#1 run=1 nrt=0 playing=1 sr=48000 block=512 mix-at=0 data-at=0 wall=0-40ms "
                  "rendered=2048 elapsed=40ms at=96000 parked=- act=7fff bound=000f reach=4001 stop=0002 conn=0003 "
                  "mute=0010 fresh=000b lead=-96000..512");
    CHECK(isPrintableAscii(line));
}

TEST_CASE("play-start probe: what counts as a start", "[diag][streamlog]")
{
    using scvb::diag::PlayStartProbe;
    PlayStartProbe p;
    const auto runOf = [&p] {
        PlayStartProbe::Snapshot s;
        REQUIRE(p.read(s));
        return s;
    };
    const auto block = [&p](bool playing, bool advancing) {
        p.beginBlock(playing, advancing, /*nonRealtime=*/true, kProbeBlock, {});
        p.endBlock(kProbeBlock);
    };
    CHECK(runOf().run == 0);

    // 宿主没报在播,时间线却在走:算一次,playing 记 0。
    block(false, true);
    block(false, true);
    CHECK(runOf().run == 1);
    CHECK_FALSE(runOf().playing);
    CHECK(runOf().nonRealtime);
    CHECK(runOf().rendered == 2 * kProbeBlock);
    // 这时按下播放:另一次。
    block(true, true);
    block(true, false); // 循环回跳:还在播,不另算
    CHECK(runOf().run == 2);
    CHECK(runOf().playing);
    CHECK(runOf().rendered == 2 * kProbeBlock);
    // 停下的那一块时间线还接着,不另算;再停就结束。
    block(false, true);
    CHECK(runOf().run == 2);
    CHECK(runOf().running);
    block(false, false);
    CHECK_FALSE(runOf().running);
    CHECK(runOf().run == 2);
    // 中间没有停走带的块,直接重新 prepare。
    block(true, false);
    p.restart();
    CHECK_FALSE(runOf().running);
    block(true, false);
    CHECK(runOf().run == 4);
}

// 起播时先接的三项(口径见 StreamLog.h 文件头)。
// 反向 = 「别的路径接手了」盖掉前面那条 ⇒「最后由别的路径接手」红;接上之后还在改 ⇒「接上之后」红。
TEST_CASE("play-start line: early / snap / why say when and how it attached early and what stopped it",
          "[diag][streamlog][earlystart]")
{
    using scvb::diag::EarlyWhy;
    using scvb::diag::earlyWhyCode;
    scvb::diag::PlayStartProbe p;
    scvb::diag::PlayStartLog log;
    CHECK(probeTick(log, p, 1000).empty());
    bool snap = true;
    const auto block = [&p, &snap](std::uint32_t code, bool taken, bool mixed) {
        p.beginBlock(/*playing=*/true, /*advancing=*/false, /*nonRealtime=*/false, kProbeBlock, {});
        p.noteEarlyWhy(code);
        if (taken)
        {
            p.noteEarlyTaken(0, snap);
        }
        p.noteMix(0, mixed, mixed);
        p.endBlock(kProbeBlock);
    };
    std::string tail;
    SECTION("第一块就先接上")
    {
        block(0, true, true);
        tail = " early=0 snap=1 why=-";
    }
    SECTION("第一块就先接上,走的是过渡")
    {
        snap = false;
        block(0, true, true);
        tail = " early=0 snap=0 why=-";
    }
    SECTION("一直是同一条不满足")
    {
        block(earlyWhyCode(EarlyWhy::kStale, 3), false, false);
        block(earlyWhyCode(EarlyWhy::kStale, 3), false, false);
        block(0, true, true);
        tail = " early=1024 snap=1 why=stale#3";
    }
    SECTION("原因变过")
    {
        block(earlyWhyCode(EarlyWhy::kBehind, 1), false, false);
        block(earlyWhyCode(EarlyWhy::kStale, 2), false, false);
        block(earlyWhyCode(EarlyWhy::kAhead, 12), false, false);
        block(0, false, true);
        tail = " early=- snap=- why=behind#1,ahead#12";
    }
    SECTION("最后由别的路径接手")
    {
        block(earlyWhyCode(EarlyWhy::kStale, 2), false, false);
        block(earlyWhyCode(EarlyWhy::kOther), false, true);
        tail = " early=- snap=- why=stale#2";
    }
    SECTION("一开始就是别的路径")
    {
        block(earlyWhyCode(EarlyWhy::kOther), false, true);
        tail = " early=- snap=- why=other";
    }
    SECTION("接上之后")
    {
        block(0, true, true);
        snap = false;
        block(earlyWhyCode(EarlyWhy::kOther), true, true);
        tail = " early=0 snap=1 why=-";
    }
    const std::string line = probeTick(log, p, 1040);
    INFO(line);
    REQUIRE(line.size() > tail.size());
    CHECK(line.compare(line.size() - tail.size(), tail.size(), tail) == 0);
    CHECK(isPrintableAscii(line));

    // 下一次起播从头记。
    p.beginBlock(false, false, false, kProbeBlock, {});
    p.endBlock(kProbeBlock);
    CHECK(probeTick(log, p, 1080).empty());
    p.beginBlock(true, false, false, kProbeBlock, {});
    p.noteEarlyWhy(earlyWhyCode(EarlyWhy::kNoTime));
    p.noteMix(0, true, true);
    p.endBlock(kProbeBlock);
    const std::string next = probeTick(log, p, 1120);
    INFO(next);
    CHECK(next.find(" early=- snap=- why=notime") != std::string::npos);
}

TEST_CASE("play-start line: every early reason has its own word", "[diag][streamlog][earlystart]")
{
    const std::vector<std::string> words = {"-",        "offline", "other",   "noslot", "notime",  "nobase",
                                            "unjudged", "reach",   "unbound", "rate",   "layout",  "stale",
                                            "behind",   "offset",  "ahead",   "read",   "noinput", "alloff"};
    REQUIRE(static_cast<std::size_t>(scvb::diag::EarlyWhy::kAllOff) + 1 == words.size());
    for (std::uint32_t i = 0; i < words.size(); ++i)
    {
        CHECK(scvb::diag::earlyWhyText(i) == words[i]);
    }
    CHECK(scvb::diag::earlyWhyText(static_cast<std::uint32_t>(words.size())) == "?");
    CHECK(scvb::diag::earlyWhyText(scvb::diag::earlyWhyCode(scvb::diag::EarlyWhy::kReach, 15)) == "reach#15");
}
