// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// StreamLog —— 音频流启停与起播的诊断行(#457:LUNA 导出像是走了实时路径,要看宿主实际给了什么)。
//
// 走 VizRateSink 那个槽落盘:没装平台文件日志时什么都不拼、不写;装了就和 viz-rate 行共用同一道每分钟行数上限
// (PlatformLog.h 的 kVizRateLinesPerWindow)。两种行:
//   stream <role> <tag> <event> group=1 [ch=3 ]nrt=0 sr=48000 block=512
//       event = prepare / release / nrt-change。nrt = 宿主此刻报没报离线。
//       block = prepare 时说的最大块长,下一种行也是。宿主实际给的可能短得多(AU 上常见)。
//   play-start output <tag> run=3 nrt=0 playing=1 sr=48000 block=512 mix-at=36864 data-at=36864 wall=80-160ms
//       rendered=61440 elapsed=200ms at=0 parked=0 act=0007 bound=0007 reach=0007 stop=0007 conn=0000 mute=0000
//       fresh=0007 lead=512..512 early=- snap=- why=stale#3,ahead#1
//       每次起播一行(不是每块)。例外:宿主停着时一块都没给过 Output,上一次播放又没有重新
//       prepare,下一次起播看着就像播放中 换位置,没有新的一行。看日志先核对时间和 at= 是不是这一次: · run =
//       本实例第几次起播,从 1 起。[M] 没来得及看到的那次没有行,号会跳。 · playing =
//       宿主报没报在播。没报、但时间线一块接一块往前走,也算起播,记 0。 · mix-at / data-at = 从起播算起,Output
//       第一次替换总线 / 第一次读到数据的样本位置。`-` = 到写这一行为止还没有。 · wall =
//       替换总线离起播多少毫秒,给上下界:只在 [M] 的拍上看表,起播与接上各差最多一拍。 · rendered / elapsed =
//       写这一行时已经算了多少样本、最多过了多少毫秒。两者相除是宿主渲染的速度(下界)。 · 从 at
//       起是起播第一块那一刻的现场,用来看「从第一块就接上」缺哪一条(掩码十六进制,最低位 = 轨 1):
//         at = 第一块的时间线位置;parked = [M] 停着时看到的位置(`-` = 没有);act = 槽活跃的 Input;bound = 读方已绑上;
//         reach = [M] 判可达;stop = [M] 停着时看到它在重写 parked;conn = 已置位;mute = 已静音;
//         fresh = 环的代和 Output 上一块看到的不一样。定位后写方从新位置写会换代,但写方重新 prepare、Output 新绑上 /
//         换组也会,那时它可能一个样本都没写,所以要和 lead 一起看;lead = 写头领先 at 多少样本,绑上的轨里最小..最大。
//       · early = 起播时先接(OutputSession::noteEarlyStart,不等 Input 静音)在第几个样本接上;`-` = 没有先接。
//       · snap = 先接上的那一刻怎么接的:1 = 起播第一块、前面总线又没有声音(或 Output 被旁路),直接到位,从那个样本起就是
//         混音;0 = 从那个样本起走 80 ms 过渡,前面有声音,或者不是起播第一块接上的;`-` = 没有先接。early=0 snap=1 才是
//         「开头没有原声」。
//       · why = 没能在第一块先接时,第一条不满足的条件;到接上(或写这一行)为止原因变过的话,逗号后面是最后一条。`#3` = 是
//         轨 3。第一块就先接上时是 `-`。取值:
//           offline  宿主报了离线(走离线那条路,不先接)
//           other    别的路径已经带进了轨(停不到 5.5 秒从原位再播、[M] 已放行……),不需要先接
//           noslot   本实例没占到 Output 槽(只读观察 / 段没开)
//           notime   没有时间线,或位置是负的
//           nobase   没有起播之前的代可比(prepare / 换组 / 离线切回来之后,停着时一块都没跑过就起播)。带 #n = 这一轨的
//                    环刚绑上或换过,或者起播前最后一块时它的 Input 还没跟上,那一块的代不作数:位置刚跳过来、Output 又排
//                    在 Input 前面跑;位置刚跳过来、停着时只调了 Output 没调 Input;或者 Input 刚重新 prepare。这时领先超
//                    过一块的写成 offset
//           unjudged prepare 之后 [M] 还一拍都没判过
//           reach    槽在用,[M] 上一拍判它不可达(心跳陈旧、看门狗闩着、采样率不符、没绑上……)
//           unbound  槽在用,这一刻环没绑上
//           rate     Input 报的采样率和 Output 不一样
//           layout   Input 改过声道布局,[M] 还没换绑
//           stale    环的代和起播之前最后一块看到的一样。两种来历:
//                    (1) 这次起播 Input 还没写过:没被调用、被旁路、排在 Output 后面、起播位置正好接着停着的那一块;
//                    (2) Input 写了,但它换代在 Output 最后一个停着的块之前(宿主让它先跑出去了),基线取到的已经是新的
//                        代。
//                    用同一行的 lead= 分(起播第一块那一刻的):小于一块(多半是负的)= (1);在一块到几块之间 = (2)。at 等
//                    于 parked 或 parked 加一块时分不开:停着写的那一块、接着写的那一块,lead 也正好是一块。远大于几块的
//                    是环里上一次放到后面留下的写头,仍是 (1)。
//           behind   Input 换代了,但写头还没盖过这一块,或者还停在起播之前的位置
//           offset   Input 领先超过一块,而这一轨只认一块:起播前最后一块时写头不在 Output 那一块的块尾(两边的位置对不
//                    齐,或 Input 停着时没被调用,或 Input 的块比 Output 长);或者 Input 说自己是从停着的位置后面起的、
//                    Output 却不是;或者这次起播里 Input 换代比 Output 晚几块、换了不止一次。领先多少看 lead=
//           ahead    两边对得齐,但 Input 比平时领先得多(超出 Output 这一块的块首或块尾比平时多):宿主把它先跑出去好几块
//           read     前面都满足,读环没读出来
//           noinput  一条在用的 Input 都没有
//           alloff   在用的轨全被面板关着
//         这三项 Output 每块都报;没人报过(单测直接喂 probe)就不写。
//
// 行里只有数字、插件格式和实例序号,没有路径、工程名、轨道名。文案一律 ASCII(理由见 VizRateSink.h)。
//
// 【线程】PlayStartProbe:[A] 写、[M] 读,全是原子量,[A] 不看表、不分配。PlayStartLog 与拼行只在非实时线程。
// header-only,不链接任何东西。

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>

#include "VizRateSink.h"

namespace scvb::diag
{

struct StreamLine
{
    const char* role = "?"; // "input" / "output"
    const char* event = "?"; // "prepare" / "release" / "nrt-change"
    int group = 0;
    int channel = 0; // 0 = 不写这一项
    bool nonRealtime = false;
    double sampleRate = 0.0;
    int block = 0;
};

inline std::string formatStreamLine(const std::string& tag, const StreamLine& s)
{
    std::string line = "stream ";
    line += s.role;
    line += ' ';
    line += tag;
    line += ' ';
    line += s.event;
    line += " group=" + std::to_string(s.group);
    if (s.channel > 0)
    {
        line += " ch=" + std::to_string(s.channel);
    }
    line += s.nonRealtime ? " nrt=1" : " nrt=0";
    line += " sr=" + std::to_string(static_cast<long long>(s.sampleRate));
    line += " block=" + std::to_string(s.block);
    return line;
}

// 没装日志时连行都不拼。
inline void reportStream(const std::string& tag, const StreamLine& s)
{
    if (vizRateSink() != nullptr)
    {
        reportVizRate(formatStreamLine(tag, s));
    }
}

// 起播时没能先接的原因(口径见文件头)。编号只在进程内用,日志里写的是词。
enum class EarlyWhy : std::uint32_t
{
    kNone = 0,
    kOffline,
    kOther,
    kNoSlot,
    kNoTime,
    kNoBase,
    kUnjudged,
    kReach,
    kUnbound,
    kRate,
    kLayout,
    kStale,
    kBehind,
    kOffset,
    kAhead,
    kRead,
    kNoInput,
    kAllOff
};

// 低 8 位 = 原因,再高 8 位 = 轨号(1 起,0 = 不是哪一轨的事)。
inline constexpr std::uint32_t earlyWhyCode(EarlyWhy why, std::uint32_t channel = 0) noexcept
{
    return static_cast<std::uint32_t>(why) | (channel << 8);
}

inline std::string earlyWhyText(std::uint32_t code)
{
    static constexpr const char* kWords[] = {"-",        "offline", "other",   "noslot", "notime",  "nobase",
                                             "unjudged", "reach",   "unbound", "rate",   "layout",  "stale",
                                             "behind",   "offset",  "ahead",   "read",   "noinput", "alloff"};
    const std::uint32_t why = code & 0xFFu;
    std::string text = why < std::size(kWords) ? kWords[why] : "?";
    if ((code >> 8) != 0)
    {
        text += '#';
        text += std::to_string(code >> 8);
    }
    return text;
}

// 起播第一块那一刻的现场(OutputSession::sampleStartScene 填,口径见文件头)。
struct PlayStartScene
{
    enum Field : std::size_t
    {
        kAt,
        kParked,
        kActive,
        kBound,
        kReachable,
        kStopped,
        kConnected,
        kMuted,
        kFresh,
        kLeadMin,
        kLeadMax,
        kFieldCount
    };
    std::array<std::int64_t, kFieldCount> values{};

    std::int64_t& operator[](Field f) noexcept { return values[f]; }
    std::int64_t operator[](Field f) const noexcept { return values[f]; }
};

// [A] 每次起播数一遍,[M] 每拍来取。
class PlayStartProbe
{
public:
    static constexpr std::int64_t kNone = -1;

    struct Snapshot
    {
        std::uint32_t run = 0; // 0 = 还没起播过
        bool running = false;
        bool playing = false;
        bool nonRealtime = false;
        int block = 0;
        std::int64_t mixAt = kNone;
        std::int64_t dataAt = kNone;
        std::int64_t rendered = 0;
        bool earlyNoted = false; // 报过先接的情况
        std::int64_t earlyAt = kNone;
        bool earlySnap = false; // 先接上的那一刻直接到位(否则是 80 ms 过渡)
        std::uint32_t earlyWhyFirst = 0; // earlyWhyCode
        std::uint32_t earlyWhyLast = 0;
        PlayStartScene scene;
    };

    // 音频流重起(prepareToPlay;宿主不让它和音频回调并发):之后第一个在跑的块另算一次。
    void restart() noexcept
    {
        runningNow_ = false;
        playingNow_ = false;
        running_.store(false, std::memory_order_relaxed);
    }

    // [A] 这一块算不算一次新的起播。停着时间线也在走的宿主,按下播放另算一次。
    bool startsRun(bool playing, bool advancing) const noexcept
    {
        return ((playing || advancing) && !runningNow_) || (playing && !playingNow_);
    }

    // [A] 块首。advancing = 这一块的时间线正好接着上一块(宿主没报在播、时间线却在走时用)。scene 只在新的起播时取用。
    void beginBlock(bool playing, bool advancing, bool nonRealtime, int block, const PlayStartScene& scene) noexcept
    {
        const bool running = playing || advancing;
        if (startsRun(playing, advancing))
        {
            renderedNow_ = 0;
            mixSeen_ = false;
            dataSeen_ = false;
            // 新的一次:这几样要一起换,读方按 seq 前后双读(写法同 PlayheadShot,只是字段本身也是原子量)。
            seq_.fetch_add(1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            playing_.store(playing, std::memory_order_relaxed);
            nonRealtime_.store(nonRealtime, std::memory_order_relaxed);
            block_.store(block, std::memory_order_relaxed);
            mixAt_.store(kNone, std::memory_order_relaxed);
            dataAt_.store(kNone, std::memory_order_relaxed);
            rendered_.store(0, std::memory_order_relaxed);
            earlyNoted_.store(false, std::memory_order_relaxed);
            earlyAt_.store(kNone, std::memory_order_relaxed);
            earlyWhyFirst_.store(0, std::memory_order_relaxed);
            earlyWhyLast_.store(0, std::memory_order_relaxed);
            for (std::size_t i = 0; i < scene_.size(); ++i)
            {
                scene_[i].store(scene.values[i], std::memory_order_relaxed);
            }
            running_.store(true, std::memory_order_relaxed);
            seq_.fetch_add(1, std::memory_order_release);
        }
        else if (!running && runningNow_)
        {
            running_.store(false, std::memory_order_relaxed);
        }
        runningNow_ = running;
        playingNow_ = playing;
    }

    // [A] 这一段的结果:replaced = 总线在往混音走;hasData = 至少一条注入轨读到了。
    void noteMix(int offset, bool replaced, bool hasData) noexcept
    {
        if (!runningNow_)
        {
            return;
        }
        if (replaced && !mixSeen_)
        {
            mixSeen_ = true;
            // release:[M] 看到接上了就写那一行,这时前面记的 early / why 也要看得到。
            mixAt_.store(renderedNow_ + offset, std::memory_order_release);
        }
        if (hasData && !dataSeen_)
        {
            dataSeen_ = true;
            dataAt_.store(renderedNow_ + offset, std::memory_order_relaxed);
        }
    }

    // [A] 起播时先接的情况。每块调:code = 这一块不满足的第一条(0 = 都满足)。接上之后(不管哪条路接的)不再改。
    void noteEarlyWhy(std::uint32_t code) noexcept
    {
        if (!runningNow_)
        {
            return;
        }
        if (code != 0 && !mixSeen_)
        {
            const bool first = earlyWhyFirst_.load(std::memory_order_relaxed) == 0;
            if (first)
            {
                earlyWhyFirst_.store(code, std::memory_order_relaxed);
            }
            // 一直没先接上、最后由别的路径接手:要留的是接手之前那一条,不是「别的路径接手了」。
            if (first || code != earlyWhyCode(EarlyWhy::kOther))
            {
                earlyWhyLast_.store(code, std::memory_order_relaxed);
            }
        }
        earlyNoted_.store(true, std::memory_order_relaxed);
    }

    // [A] 这一段先接上了。snap = 直接到位(false = 走 80 ms 过渡)。两样放在一个量里,[M] 读到的总是配套的。
    void noteEarlyTaken(int offset, bool snap) noexcept
    {
        if (runningNow_ && !mixSeen_)
        {
            earlyAt_.store((renderedNow_ + offset) * 2 + (snap ? 1 : 0), std::memory_order_relaxed);
        }
    }

    // [A] 块尾。
    void endBlock(int samples) noexcept
    {
        if (runningNow_)
        {
            renderedNow_ += samples;
            rendered_.store(renderedNow_, std::memory_order_relaxed);
        }
    }

    // [M] 返回 false = 正好撞上换到新的一次,下一拍再取。
    bool read(Snapshot& out) const noexcept
    {
        const std::uint32_t before = seq_.load(std::memory_order_acquire);
        if ((before & 1u) != 0u)
        {
            return false;
        }
        out.run = before / 2u;
        out.playing = playing_.load(std::memory_order_relaxed);
        out.nonRealtime = nonRealtime_.load(std::memory_order_relaxed);
        out.block = block_.load(std::memory_order_relaxed);
        out.mixAt = mixAt_.load(std::memory_order_acquire); // 配 noteMix 的 release
        out.dataAt = dataAt_.load(std::memory_order_relaxed);
        out.rendered = rendered_.load(std::memory_order_relaxed);
        out.running = running_.load(std::memory_order_relaxed);
        out.earlyNoted = earlyNoted_.load(std::memory_order_relaxed);
        const std::int64_t early = earlyAt_.load(std::memory_order_relaxed);
        out.earlyAt = early >= 0 ? early / 2 : kNone;
        out.earlySnap = early >= 0 && early % 2 != 0;
        out.earlyWhyFirst = earlyWhyFirst_.load(std::memory_order_relaxed);
        out.earlyWhyLast = earlyWhyLast_.load(std::memory_order_relaxed);
        for (std::size_t i = 0; i < scene_.size(); ++i)
        {
            out.scene.values[i] = scene_[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        return seq_.load(std::memory_order_relaxed) == before;
    }

private:
    std::atomic<std::uint32_t> seq_{0};
    std::atomic<bool> running_{false};
    std::atomic<bool> playing_{false};
    std::atomic<bool> nonRealtime_{false};
    std::atomic<int> block_{0};
    std::atomic<std::int64_t> mixAt_{kNone};
    std::atomic<std::int64_t> dataAt_{kNone};
    std::atomic<std::int64_t> rendered_{0};
    std::atomic<bool> earlyNoted_{false};
    std::atomic<std::int64_t> earlyAt_{kNone}; // 样本位置 × 2 + 直接到位,见 noteEarlyTaken
    std::atomic<std::uint32_t> earlyWhyFirst_{0};
    std::atomic<std::uint32_t> earlyWhyLast_{0};
    std::array<std::atomic<std::int64_t>, PlayStartScene::kFieldCount> scene_{};
    static_assert(std::atomic<std::int64_t>::is_always_lock_free && std::atomic<bool>::is_always_lock_free &&
                      std::atomic<int>::is_always_lock_free && std::atomic<std::uint32_t>::is_always_lock_free,
                  "PlayStartProbe must be lock-free (CLAUDE.md section 8)");
    // 只有 [A] 用。
    bool runningNow_ = false;
    bool playingNow_ = false;
    bool mixSeen_ = false;
    bool dataSeen_ = false;
    std::int64_t renderedNow_ = 0;
};

// [M] 每拍看一眼 probe,一次起播最多给一行。时刻由调用方传入。
class PlayStartLog
{
public:
    // 起播这么久还没接上,也写一行(mix-at=-)。
    static constexpr std::uint64_t kGiveUpMs = 3000;

    // 每次 prepare 调一次,run = 此刻 probe 里的起播号。之后才起的播不会早于这一刻:release 期间没有拍,拿上一拍当起点
    // 会把停着的那几秒、几分钟都算进去;一拍都还没来过时没有上一拍可用。
    void prepared(std::uint64_t nowMs, std::uint32_t run) noexcept
    {
        preparedMs_ = nowMs;
        runAtPrepare_ = run;
        prepared_ = true;
    }

    // 返回 true = line 里有一行。接上了(替换总线、读到数据都有了)、停了、或等满 kGiveUpMs 时给。
    bool onTick(std::uint64_t nowMs, const PlayStartProbe::Snapshot& s, const std::string& tag, double sampleRate,
                std::string& line)
    {
        const std::uint64_t prev = seen_ ? prevTickMs_ : (prepared_ ? preparedMs_ : nowMs);
        seen_ = true;
        prevTickMs_ = nowMs;
        if (s.run != run_)
        {
            run_ = s.run;
            done_ = false;
            mixSeen_ = false;
            // 上一拍还没起播,这一拍已经起了
            startLoMs_ = prepared_ && s.run != runAtPrepare_ && preparedMs_ > prev ? preparedMs_ : prev;
            startHiMs_ = nowMs;
        }
        if (run_ == 0 || done_)
        {
            return false;
        }
        if (!mixSeen_ && s.mixAt >= 0)
        {
            mixSeen_ = true;
            wallMinMs_ = prev > startHiMs_ ? prev - startHiMs_ : 0;
            wallMaxMs_ = nowMs - startLoMs_;
        }
        if (!(mixSeen_ && s.dataAt >= 0) && s.running && nowMs - startHiMs_ < kGiveUpMs)
        {
            return false;
        }
        done_ = true;

        const auto position = [](std::int64_t v) { return v >= 0 ? std::to_string(v) : std::string("-"); };
        line = "play-start output " + tag;
        line += " run=" + std::to_string(run_);
        line += s.nonRealtime ? " nrt=1" : " nrt=0";
        line += s.playing ? " playing=1" : " playing=0";
        line += " sr=" + std::to_string(static_cast<long long>(sampleRate));
        line += " block=" + std::to_string(s.block);
        line += " mix-at=" + position(s.mixAt);
        line += " data-at=" + position(s.dataAt);
        line += " wall=";
        line += mixSeen_ ? std::to_string(wallMinMs_) + "-" + std::to_string(wallMaxMs_) + "ms" : std::string("-");
        line += " rendered=" + std::to_string(s.rendered);
        line += " elapsed=" + std::to_string(nowMs - startLoMs_) + "ms";
        appendScene(line, s.scene);
        if (s.earlyNoted)
        {
            line += " early=" + position(s.earlyAt);
            line += s.earlyAt < 0 ? " snap=-" : (s.earlySnap ? " snap=1" : " snap=0");
            line += " why=" + earlyWhyText(s.earlyWhyFirst);
            if (s.earlyWhyLast != s.earlyWhyFirst)
            {
                line += "," + earlyWhyText(s.earlyWhyLast);
            }
        }
        return true;
    }

private:
    static void appendScene(std::string& line, const PlayStartScene& s)
    {
        const auto mask = [&](const char* name, PlayStartScene::Field f) {
            static constexpr char kHex[] = "0123456789abcdef";
            line += name;
            for (int shift = 12; shift >= 0; shift -= 4)
            {
                line += kHex[(s[f] >> shift) & 0xF];
            }
        };
        line += " at=" + std::to_string(s[PlayStartScene::kAt]);
        line += " parked=";
        line += s[PlayStartScene::kParked] >= 0 ? std::to_string(s[PlayStartScene::kParked]) : std::string("-");
        mask(" act=", PlayStartScene::kActive);
        mask(" bound=", PlayStartScene::kBound);
        mask(" reach=", PlayStartScene::kReachable);
        mask(" stop=", PlayStartScene::kStopped);
        mask(" conn=", PlayStartScene::kConnected);
        mask(" mute=", PlayStartScene::kMuted);
        mask(" fresh=", PlayStartScene::kFresh);
        line += " lead=";
        line += s[PlayStartScene::kBound] != 0
                    ? std::to_string(s[PlayStartScene::kLeadMin]) + ".." + std::to_string(s[PlayStartScene::kLeadMax])
                    : std::string("-");
    }

    bool seen_ = false;
    std::uint64_t prevTickMs_ = 0;
    std::uint64_t preparedMs_ = 0;
    std::uint32_t runAtPrepare_ = 0;
    bool prepared_ = false;
    std::uint32_t run_ = 0;
    bool done_ = false;
    bool mixSeen_ = false;
    std::uint64_t startLoMs_ = 0;
    std::uint64_t startHiMs_ = 0;
    std::uint64_t wallMinMs_ = 0;
    std::uint64_t wallMaxMs_ = 0;
};

} // namespace scvb::diag
