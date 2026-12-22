// SPDX-License-Identifier: GPL-3.0-or-later
// test_host_sched_scenarios —— 宿主调度复现场景 LS-1…15(A 线 A-4);LS-16(B 线 M-inv-lsdrop)。
//
// 处理器级复现:真 ScvbOutputAudioProcessor + 真 ScvbInputAudioProcessor、真共享内存、真 Output 混音路径
// (tests/host/sched/SchedRig.h),逐轨在场判据(tests/support/presence_meter.h)。A-3 已在读方层面
// (tests/core/test_mix_source_provenance.cpp)证实 / 钉住的几族,这里在整条混音路径上复现并量化;
// 读方层面推不出来的(看门狗、注入仲裁、墙钟门限、Input 侧的静音 / 直通仲裁)也只有这里看得见。
//
// 本文件里的用例一律打 `[.][sched]`(理由见 test_host_sched.cpp 头注):主条目 `scvb_host_tests`
// 默认不跑,ctest 条目 `scvb_host_sched_tests` 显式选中。
//
// ## 判据(三层,设计稿 §3.2)
//
//   1. 逐轨在场位图:Output 录音按时间线对齐的 1024 样本帧逐轨判 Present / Absent / Wrong / Partial,
//      并按 L/R 能量比分 SCVB 混音(Mix,居中)与未平衡原声(Raw,宿主侧只进 L)。
//   2. 理想调度差分:同一份走带脚本在「全 live、Δ=0、按图顺序」的台上再跑一遍,两边按「脚本起点之后的
//      Output 游标」逐帧对齐;理想台上 Present、被测台上不是的帧记「丢失」。只有声明过的过渡窗不计
//      (例:LS-3 宿主自己跳过渲染的那一段 —— 那里正确的输出本来就是静音)。墙钟门限类场景(LS-11/12/
//      14/15)的「理想」就是源信号本身(第一帧就该在场),不另跑一台。
//   3. 计数器 / 告警断言之前先 REQUIRE 前提成立(交接确实走完、轨确实注入、圈确实回绕、怪癖确实被
//      消费、Output 确实被停调 …),沿用 SL-254 写法。
//   另有环可用性 oracle(LS-4,见 ringOracle):按 LaneBlock / OutBlock 的处理顺序号重放各 Input 的写环,
//   判「Output 读这一帧的那一刻,环里是不是正好写着本位置的有声数据」。任何 I1 安全的读方都只能读到
//   这些帧,所以它是在场率的物理上界:oracle 说读得到、被测读方没读到的帧,缺陷在读方,不在调度。
//   [A-16] 读方预拷贝之后,环里已被新一圈换掉、读方回绕之前拷下了的帧也读得到,物理上界换成无限环可用性 oracle
//   (LS-4b,见 infOracle):这一遍写方已为这个位置写好有声数据(环无限长时读得到)。
//
// ## [!shouldfail] 约定(同 A-3)
//
//   修复前预期失败的格打 `[!shouldfail]`(Catch2:用例失败 = 通过;用例**通过**反而判红 —— 判据一旦
//   空转、或缺陷被别的改动顺手修掉,这里当场红,逼着修复卡去掉标记)。每条配一条同名「- precondition」
//   普通用例:REQUIRE 场景确实跑到,且只断言**修复前后都成立**的事实,修复卡去掉标记时它不用动。
//   同一族里只有部分格出错时按格拆开:[!shouldfail] 只收实测出错的格,其余格进普通用例 —— 否则族里
//   现在安全的格以后退化了,会被同一条 shouldfail 吞掉。
//   [A-5] E1 读方换代处理落地后去掉了标记的(现在是必须绿的普通用例):LS-3 跳跃组、LS-4、LS-6 k≥1、
//   LS-8 垃圾值、LS-12 的错音(H4,含领先离线 6 s 格)、LS-13 的两次定位 / ε<0 / 几何三条。其余的标记也都已翻转:
//   LS-11a(H5)由 A-7;LS-12 的句首(E2-a / E2-b)由 A-8;N2b 与 LS-14(H3)由 A-6。LS-12 领先轨的
//   句首判据随 A-5 改成「最多丢一个写方块」(checkLs12LeadHead,设计稿 §8 第 4 条),领先实时 1 s 格挪进 E2-a;
//   A-8 之后领先实时 1 s / 6 s 两格也按它判(实测各丢 1 帧)。
//   下面各场景注释里描述的「修前」现象指 A-5 / A-6 / A-8 之前的实现,保留作证据。
//   [M-inv-lsdrop] 新增的 LS-16(宿主在 Output 自己的位置上重算预取轨,修前丢两个写方块,按「至多一个」判)由 A-13
//   改读方后翻转(实测每条预取轨丢一个写方块),见 LS-16 头注。
//
// ## 场景结果缓存与节拍
//
//   每个场景只跑一次(函数内 static),同名的判据用例与前提用例共用结果;单独跑其中一条时按需计算。
//   跑场景的函数不断言(建台里的 REQUIRE 除外),结果全进 Run;断言都在用例里。
//   纯时间线场景用 pace=16(kFastPace,见其注释;定义见 SchedRig.h 头注);跨墙钟门限的场景(LS-11、
//   LS-12 实时格、LS-13 几何格的改布局段、LS-14、LS-15)用 pace=1;离线格 LS-10 用 pace=10、LS-12 用
//   pace=5(见各自注释)。
//   另:settle 之后统一再放 0.1 s 才进脚本(见 runScenario),交接期的总线交叉不混进判定。
//
// ## 数字
//
//   每个前提用例(以及几条普通用例)都用 WARN 打摘要(Catch2 的 WARN 不判红、恒输出)。PR 里的结论表
//   从这里抄:`scvb_host_tests "[sched]" --reporter compact`。
//
// 运行期文案一律 ASCII(本机 CP936 上中文字面量会触发 C4819);中文只在注释里。

#include <catch2/catch_test_macros.hpp>

#include <juce_audio_processors/juce_audio_processors.h>

// 同机独占守卫:本二进制已由 test_host_harness.cpp 引入一次;这里再引一次是为了让本文件的用例不依赖
// 「别的 TU 恰好引过」(头注:每进程至多取一次锁,重复引入安全)。[B 线 M12b] 两平台都有这把锁
// (Windows 命名互斥体;macOS 按 uid 的 flock,M12a),不再只在 Windows 上引。
#include "support/exclusive_guard.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "sched/SchedRig.h"
#include "support/presence_meter.h"

namespace
{

namespace presence = scvb::testsupport::presence;
namespace sched = scvb::testsupport::sched;

using presence::Source;
using presence::Verdict;
using sched::SchedRig;

constexpr std::int64_t kF = presence::kFrame;
constexpr std::int64_t kRing = presence::kRingR;
constexpr std::int64_t kBig = sched::kFar;

std::int64_t sec(double s)
{
    return sched::secondsToSamples(s);
}

// 帧对齐的时间线位置(向下取到 1024 的整数倍;只用于 s >= 0)。
std::int64_t alignedSec(double s)
{
    return (sec(s) / kF) * kF;
}

double toSec(std::int64_t samples)
{
    return static_cast<double>(samples) / sched::kSchedSr;
}

// 纯时间线场景的节拍。不用 pace=0(每周期 runDispatchLoopUntil(1)):那一档每周期至少睡一次,开发中
// 整套先后量到 193 s / 210 s / 660 s(其间用例略有增减),660 s 那次块长 64 的台连交接都没走完 ——
// 推断是那一次睡眠吃系统计时器粒度(15.6 ms 时每个 1024 样本的周期都被拖成约 16 ms ≈ 实时;未单独验证)。
// pace>0 按墙钟**绝对时刻**对齐(SchedRig::paceAfterCycle):某次睡过头,后面几个周期就不睡、只每
// 10 ms 泵一次,平均速度不吃计时器粒度(改了之后 ctest 三轮相差不到 1 s)。16 倍:纯时间线场景不跨任何
// 墙钟门限(最长的一段读失败也只有约 3 s 音频 ≈ 0.19 s 墙钟,远低于 500 ms 的停滞门限)。
constexpr double kFastPace = 16.0;

// n 条 live lane。
sched::SchedCfg lanesCfg(int n, double pace)
{
    sched::SchedCfg c = sched::liveLanes(n);
    c.pace = pace;
    c.unpacedPumpMs = 1;
    return c;
}

void makePrefetch(sched::SchedCfg& c, int lane, std::int64_t lead, int blockIn = 1024)
{
    sched::LaneCfg& l = c.lanes[static_cast<std::size_t>(lane)];
    l.live = false;
    l.lead = lead;
    l.blockIn = blockIn;
}

// ===========================================================================
// 一次场景运行的全部记录
// ===========================================================================

// 一次 Input 侧采样(bridgeTickSnapshot):这一轨此刻是否「交给 Output 了」(connected_mask 本位)、
// 输出级目标档是不是直通。LS-11 / LS-15 要看 Input 那一侧的仲裁,Output 的计数器看不到它。
struct InputSample
{
    std::int64_t rel = 0;
    double wall = 0.0;
    std::vector<char> maskBit;
    std::vector<char> passthrough;
};

struct Run
{
    std::string name;
    bool settled = false;
    int lanes = 0;
    std::int64_t c0 = 0; // 脚本起点(交接走完之后)的 Output 游标;下面所有 rel 都相对它
    std::int64_t c1 = 0;
    double scriptWallMs = 0.0;
    sched::Analysis out; // Output 录音 [c0, c1) 的逐帧判定
    std::vector<sched::OutBlock> outBlocks; // 只含 c0 之后的块(clearRecording)
    std::vector<std::vector<sched::LaneBlock>> laneLogs; // 全程(含交接期:环可用性 oracle 要重放它)
    std::vector<sched::MBeat> beats; // c0 之后的 [M] 拍
    sched::InvariantStats inv;
    std::int64_t busUnderflow = 0;
    std::vector<sched::Range> outputSuspend; // 绝对游标
    std::vector<sched::Range> chainSuspend;
    std::map<std::string, std::int64_t> mark; // 脚本里记下的相对游标
    std::map<std::string, double> wall; // 脚本里记下的墙钟时刻(ms)
    std::map<std::string, std::int64_t> val; // 脚本里记下的其他数值(例:定位目标的时间线位置)
    std::vector<InputSample> inputs;
    std::function<void(SchedRig&)> sampler; // sampleInputs 的自续调度体(只在脚本运行期间被调用)
    // [M-inv-lsdrop] 脚本开始那一刻 Output 下一块要报的时间线位置,以及开场定位因为对谁是空操作而先多跑了几块
    // (见 runScenario;0 = 没撞上)。
    std::int64_t tAtScript = 0;
    int openingNudged = 0;
    // [A-14] 开场定位撞上的是哪一条(openingSeekNoop 的返回值,按位):1 = 落在 Output 生效那一块要报的位置上;
    // 2 = 落在某条要被冲刷的轨(预取轨)写方下一块要写的位置上。0 = 没撞上。
    int openingNoop = 0;
};

using Script = std::function<void(SchedRig&, Run&)>;

// 本进程里是否已有一台交接没走完。交接正常 0.3–0.7 s 走完(预算 8 s,与 SchedRig::settle 的默认值同);
// 一旦有一台走不完,多半是全局性的(组号撞车、段建不出来),后面每台都会等满预算 —— 一百多台 × 8 s 会把
// 整套拖过 ctest 上界,真正的失败原文反而来不及打出来。所以第一台失败之后,后面的台只给 1.5 s。
bool gSettleFailed = false;

// [A-14] 该轨 Input 下一块报的位置不等于它就换代:InputProcessor 的 expectedNext_ = 上一次被调用的块报的位置 + 块长
// (只看宿主真的调用了的块;从没被调用过 ⇒ 下一块必换代,返回 -kBig)。
std::int64_t writerExpectedNext(const SchedRig& r, int lane)
{
    const std::vector<sched::LaneBlock>& log = r.laneLog(lane);
    for (auto it = log.rbegin(); it != log.rend(); ++it)
    {
        if (it->reason == sched::CallReason::Called)
        {
            return it->tReported + it->n;
        }
    }
    return -kBig;
}

// 开场定位(目标 target,在 Output 游标 effectiveAt 生效)对谁是空操作(见 runScenario 头注),按位返回:
//   1 = Output:生效那一块 Output 要报的位置就是 target(时间线连续,读方代号不变)—— M-inv-lsdrop;
//   2 = [A-14] 某条要被冲刷的轨的写方:游标已超过生效点(预取轨)的轨会被冲刷回生效点、从 target 重新渲染,它的写方
//       下一块本来就要写 target 时不换代。游标没超过生效点的轨(live 轨)走到生效点时接着的是 Output 那一格,归第 1 条。
//       「游标已超过生效点」这一条目前没有删除式证据:去掉它只会把 live 轨也纳进来,而 live 轨写方的下一块恒等于 Output
//       那一格,与第 1 条重合,现有脚本分不出来(评审第 1 轮)。
// 0 = 对谁都是真跳变。
int openingSeekNoop(const SchedRig& r, std::int64_t target, std::int64_t effectiveAt)
{
    int why = r.outReportedAt(effectiveAt) == target ? 1 : 0;
    for (int i = 0; i < r.laneCount(); ++i)
    {
        if (r.laneCursor(i) > effectiveAt && writerExpectedNext(r, i) == target)
        {
            why |= 2;
        }
    }
    return why;
}

// 开场定位撞上之后最多多跑几个 Output 周期(见 runScenario 头注)。写方最多隔「预取块长 / Output 块长」个周期就往前写
// 一块,本文件里这个比值最大是 1024 / 32 = 32(LS-9);多跑的周期数记在 Run::openingNudged。
constexpr int kOpeningNudgeMax = 256;

// 建台 → 交接走完(settle)→ 丢掉交接期录音 → 跑脚本 → 判定。不断言:交接没走完时 settled=false,
// 由前提用例 REQUIRE。
//
// [M-inv-lsdrop] 开场定位必须是 Output 的一次真跳变。几乎每个脚本的第一个动作都是 seek(kNow, 绝对位置),
// 意思是「把各轨对齐到同一个位置、从这里开始」。脚本起点的时间线位置却由交接走了多久决定(墙钟量:settle 等到
// 交接走完,pace 下墙钟越长、走过的样本越多)。它若恰好就是开场定位的目标,这一下定位对 Output 是空操作
// (时间线连续,读方代号不变),而预取轨照样被冲刷、从这里重新渲染 —— 场景悄悄变成了另一个:「宿主在 Output
// 自己的位置上重算预取轨」(写方单独换代、读方没跳,见 LS-16)。这种重合 Windows 上碰不到(M-inv-lsdrop 的
// 一次性诊断:Windows CI 160 次,脚本起点全落在 72704–76800),mac CI 上脚本起点散在 46080–204800(中位 98304),
// 同一诊断把 LS-1 的开场在 mac 上重复 160 次撞上 1 次(那次脚本起点正好是 95232),表现为 LS-1 / LS-2 / LS-4 的
// 预取轨在开场后丢 2 帧(A-13 改读方之后这一形丢 1 帧;守卫照样要 —— LS-1 判的是 0 帧,而且它测的本来就是「定位」)。
// 所以:开场定位应用之前若发现目标就是它生效那一块 Output 要报的位置(带在途旧块时是
// 放完旧块之后那一块),先多跑一块,让这次定位成为往回跳一块的真定位,并把脚本起点(c0、录音、[M] 拍、墙钟)
// 挪到这一块之后 —— 各判据、理想调度差分的对齐都只看 c0 之后,不受影响。没撞上时(绝大多数台)什么都不做。
// [A-14] 第二条判别:目标正好是某条要被冲刷的轨(游标已超过生效点,即预取轨)写方下一块要写的位置。这一下定位对 Output
// 是真跳变,对那条轨的写方却是空操作:它冲刷后从目标重新渲染,报的位置接着上一块,InputProcessor 不换代;
// 宿主却在同一代里一口气补渲染到「游标 + 提前量 + 块长」,读方把这口突发当成一步,在途保护被放大到突发长度并带进下一圈
// —— 场景同样悄悄变了(A-13 附带调查:Windows CI 上 LS-4 lead=48000 loop=12s 第 0 圈两条预取轨各丢 47 帧;本机仿 mac
// 泵复现,脚本起点 96256 时开场定位目标 144384 正好是预取轨的下一块,次次丢。读方层面的同一形状见 test_mix_source
// [a14],产品层面待裁定)。撞上这一条时同样先多跑:写方往前写了一块,这次定位对它就是往回跳一块、换代。预取块长大于 Output
// 块长时,写方在一个 Output 周期里可能还没往前写,就接着跑,直到这次定位对 Output 与每条要冲刷的轨都不再是空操作(上界
// kOpeningNudgeMax 个周期)。
// 边界:脚本在开场定位**之前**已经做掉的事(例如 sampleInputs 的第一次采样、markNow)发生在多跑的那几块之前;
// 它们已记下的相对游标(run.inputs、run.mark)随 c0 一起平移,落到 c0 之前,如实反映它们发生的时刻(run.wall 记的是墙钟,
// 不平移,同样是它们真实发生的时刻)。在开场定位之前**挂**到将来的事件(markAt(rel)、rig.at(run.c0 + X, …))是按旧 c0
// 算出的绝对游标,撞上时会比新 c0 早触发(多跑了几块就早几块)—— 现在没有脚本这样写;要这样写,先做开场定位、再挂事件。
// preRollFrom ≥ 0 只给框架自测用:交接走完后先定位到这里再跑 0.1 s,让脚本起点落在一个确定的位置上。
Run runScenario(const std::string& name, const sched::SchedCfg& cfg, const Script& script,
                const presence::Thresholds& th = presence::Thresholds{}, std::int64_t preRollFrom = -1)
{
    Run run;
    run.name = name;
    run.lanes = static_cast<int>(cfg.lanes.size());
    SchedRig rig(cfg);
    run.settled = rig.settle(gSettleFailed ? 1500 : 8000);
    if (!run.settled)
    {
        gSettleFailed = true;
        return run;
    }
    // settle() 只要求连续 8 个周期「读得到且总线已静音」,不保证 Output 那道 80 ms 的总线交叉已走完 ——
    // 块长 256 时 8 个周期只有 43 ms,脚本起点那几帧还在交叉里,幅度核对会判 Partial(实测:理想调度
    // 同样出现,与调度无关)。再放 0.1 s 让交叉走完,脚本从稳态起步。
    if (preRollFrom >= 0)
    {
        rig.seek(sched::kNow, preRollFrom);
    }
    rig.runFor(sec(0.1));
    rig.clearRecording();
    run.c0 = rig.outCursor();
    run.tAtScript = rig.outReportedNow();
    std::size_t beat0 = rig.beats().size();
    double w0 = sched::wallMs();
    rig.armOpeningSeekGuard([&run, &beat0, &w0](SchedRig& r, std::int64_t target, std::int64_t effectiveAt) {
        const int why = openingSeekNoop(r, target, effectiveAt);
        if (why == 0)
        {
            return; // 开场定位本来就是一次真跳变
        }
        // 先多跑一块;对某条要冲刷的轨仍是空操作(预取块长大于 Output 块长,写方这一块里还没往前写)就接着跑。
        // 定位生效点始终是「当时的 Output 游标 + 在途旧块」。
        const std::int64_t stale = effectiveAt - r.outCursor();
        int extra = 0;
        do
        {
            r.runCycles(1);
            ++extra;
        } while (extra < kOpeningNudgeMax && openingSeekNoop(r, target, r.outCursor() + stale) != 0);
        if (openingSeekNoop(r, target, r.outCursor() + stale) != 0)
        {
            // 跑满上界仍是空操作:场景照样会悄悄退化,不能当成「本来就是真跳变」放过去 —— 这一台判负(评审第 1 轮)。
            FAIL_CHECK(run.name << ": opening seek guard exhausted after " << extra << " cycles, the opening seek to "
                                << target << " is still a no-op for the Output or a prefetched writer");
        }
        r.clearRecording();
        const std::int64_t shift = r.outCursor() - run.c0;
        run.c0 = r.outCursor();
        for (InputSample& s : run.inputs)
        {
            s.rel -= shift; // 开场定位之前已采的样本:相对游标跟着 c0 平移(见头注「边界」)
        }
        for (auto& m : run.mark)
        {
            m.second -= shift;
        }
        beat0 = r.beats().size();
        w0 = sched::wallMs();
        run.openingNudged = extra;
        run.openingNoop = why;
    });
    script(rig, run);
    run.scriptWallMs = sched::wallMs() - w0;
    // sampleInputs 的自续闭包按引用捕获了本函数里的 run;Run 随后按值返回、被搬进各缓存,闭包里的引用就
    // 失效了。脚本跑完立刻清掉,免得以后有人在用例里复用它(那就是悬垂引用)。
    run.sampler = nullptr;
    run.c1 = rig.outCursor();
    run.out = rig.analyzeOutput(run.c0, run.c1, th);
    run.outBlocks = rig.outBlocks();
    for (int i = 0; i < rig.laneCount(); ++i)
    {
        run.laneLogs.push_back(rig.laneLog(i));
    }
    run.beats.assign(rig.beats().begin() + static_cast<std::ptrdiff_t>(beat0), rig.beats().end());
    run.inv = rig.invariant();
    run.busUnderflow = rig.busUnderflowSamples();
    run.outputSuspend = rig.outputSuspendLog();
    run.chainSuspend = rig.chainSuspendLog();
    return run;
}

// 在相对游标 rel 处(落在 Output 块格上)记一个标记与当时的墙钟。
void markAt(SchedRig& rig, Run& run, const std::string& key, std::int64_t rel)
{
    rig.at(run.c0 + rel, [&run, key](SchedRig& r) {
        run.mark[key] = r.outCursor() - run.c0;
        run.wall[key] = sched::wallMs();
    });
}

void markNow(SchedRig& rig, Run& run, const std::string& key)
{
    run.mark[key] = rig.outCursor() - run.c0;
    run.wall[key] = sched::wallMs();
}

// 每 period 个样本(落在 Output 块格上)采一次各 Input 的 bridgeTickSnapshot,直到相对游标 untilRel。
void sampleInputs(SchedRig& rig, Run& run, std::int64_t period, std::int64_t untilRel)
{
    run.sampler = [&run, period, untilRel](SchedRig& r) {
        InputSample s;
        s.rel = r.outCursor() - run.c0;
        s.wall = sched::wallMs();
        for (int i = 0; i < r.laneCount(); ++i)
        {
            const ScvbInputAudioProcessor::BridgeTickSnapshot snap = r.input(i).bridgeTickSnapshot();
            s.maskBit.push_back(static_cast<char>(snap.conn.maskBit ? 1 : 0));
            s.passthrough.push_back(static_cast<char>(snap.passthrough ? 1 : 0));
        }
        run.inputs.push_back(std::move(s));
        if (r.outCursor() - run.c0 + period < untilRel)
        {
            r.at(r.outCursor() + period, run.sampler);
        }
    };
    rig.at(sched::kNow, run.sampler);
}

// ===========================================================================
// 逐帧统计
// ===========================================================================

struct Tally
{
    int total = 0;
    int present = 0;
    int absent = 0;
    int wrong = 0;
    int partial = 0;
    int mixPresent = 0;
    int rawPresent = 0;
    int rawAny = 0; // 来源判成 Raw 的帧(不论判定)
};

bool inWindow(const Run& r, const sched::FrameVerdict& f, std::int64_t rel0, std::int64_t rel1)
{
    const std::int64_t rel = f.cursor - r.c0;
    return rel >= rel0 && rel + kF <= rel1;
}

Tally tally(const Run& r, int lane, std::int64_t rel0 = -kBig, std::int64_t rel1 = kBig, bool skipEdge = true)
{
    Tally t;
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane != lane || !inWindow(r, f, rel0, rel1) || (skipEdge && f.edge))
        {
            continue;
        }
        ++t.total;
        t.present += f.verdict == Verdict::Present ? 1 : 0;
        t.absent += f.verdict == Verdict::Absent ? 1 : 0;
        t.wrong += f.verdict == Verdict::Wrong ? 1 : 0;
        t.partial += f.verdict == Verdict::Partial ? 1 : 0;
        t.mixPresent += (f.verdict == Verdict::Present && f.source == Source::Mix) ? 1 : 0;
        t.rawPresent += (f.verdict == Verdict::Present && f.source == Source::Raw) ? 1 : 0;
        t.rawAny += f.source == Source::Raw ? 1 : 0;
    }
    return t;
}

std::string str(const Tally& t)
{
    std::ostringstream os;
    os << "P" << t.present << "/" << t.total << " (mix " << t.mixPresent << " raw " << t.rawPresent << ") A" << t.absent
       << " W" << t.wrong << " Pa" << t.partial << " rawAny " << t.rawAny;
    return os.str();
}

double pctOf(int a, int b)
{
    return b > 0 ? 100.0 * static_cast<double>(a) / static_cast<double>(b) : 0.0;
}

// 窗口内不是「Mix 在场」的帧(诊断用,最多 maxN 帧):相对游标@时间线位置:判定/原因/来源。
std::string describeNonMix(const Run& r, int lane, std::int64_t rel0 = -kBig, std::int64_t rel1 = kBig, int maxN = 8)
{
    std::ostringstream os;
    int n = 0;
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane != lane || !inWindow(r, f, rel0, rel1) || (f.verdict == Verdict::Present && f.source == Source::Mix))
        {
            continue;
        }
        if (n++ < maxN)
        {
            os << " " << (f.cursor - r.c0) << "@" << f.t << ":" << presence::toString(f.verdict) << "/"
               << presence::toString(f.why) << "/" << presence::toString(f.source) << (f.edge ? "/edge" : "");
        }
    }
    if (n > maxN)
    {
        os << " ...(+" << (n - maxN) << ")";
    }
    return os.str();
}

// 窗口内第一个满足 pred 的帧的相对游标;没有返回 -1。帧按游标递增排列(Analysis 逐段、段内逐帧)。
template<typename Pred>
std::int64_t firstFrame(const Run& r, int lane, std::int64_t rel0, std::int64_t rel1, Pred pred)
{
    std::int64_t best = -1;
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane != lane || !inWindow(r, f, rel0, rel1) || f.edge || !pred(f))
        {
            continue;
        }
        const std::int64_t rel = f.cursor - r.c0;
        if (best < 0 || rel < best)
        {
            best = rel;
        }
    }
    return best;
}

bool isMix(const sched::FrameVerdict& f)
{
    return f.verdict == Verdict::Present && f.source == Source::Mix;
}

bool isRaw(const sched::FrameVerdict& f)
{
    return f.verdict == Verdict::Present && f.source == Source::Raw;
}

// 理想调度差分:按相对游标对齐(同一份走带脚本 ⇒ 同一游标上是同一时间线位置,对不上的帧另计)。
struct Diff
{
    int idealPresent = 0; // 理想台上 Present 的帧(分母)
    int lost = 0; // 理想 Present、被测不是
    int wrong = 0; // 被测 Wrong(不论理想是什么)
    int unmatched = 0; // 被测帧在理想台上找不到同游标同位置的帧
    std::int64_t firstLostRel = -1;
    std::int64_t lastLostRel = -1;
};

Diff diffVsIdeal(const Run& ideal, int idealLane, const Run& tested, int testedLane, std::int64_t rel0 = -kBig,
                 std::int64_t rel1 = kBig, const std::vector<sched::Range>& excused = {})
{
    std::map<std::int64_t, const sched::FrameVerdict*> at;
    for (const sched::FrameVerdict& f : ideal.out.frames)
    {
        if (f.lane == idealLane && !f.edge)
        {
            at[f.cursor - ideal.c0] = &f;
        }
    }
    Diff d;
    for (const sched::FrameVerdict& f : tested.out.frames)
    {
        if (f.lane != testedLane || !inWindow(tested, f, rel0, rel1) || f.edge)
        {
            continue;
        }
        const std::int64_t rel = f.cursor - tested.c0;
        d.wrong += f.verdict == Verdict::Wrong ? 1 : 0;
        const auto it = at.find(rel);
        if (it == at.end() || it->second->t != f.t)
        {
            ++d.unmatched;
            continue;
        }
        if (it->second->verdict != Verdict::Present)
        {
            continue;
        }
        const bool isExcused = std::any_of(excused.begin(), excused.end(),
                                           [rel](const sched::Range& x) { return x.overlaps(rel, rel + kF); });
        if (isExcused)
        {
            continue;
        }
        ++d.idealPresent;
        if (f.verdict != Verdict::Present)
        {
            ++d.lost;
            d.firstLostRel = d.firstLostRel < 0 ? rel : d.firstLostRel;
            d.lastLostRel = rel;
        }
    }
    return d;
}

std::string str(const Diff& d)
{
    std::ostringstream os;
    os << "lost " << d.lost << "/" << d.idealPresent << " wrong " << d.wrong;
    if (d.unmatched != 0)
    {
        os << " unmatched " << d.unmatched;
    }
    if (d.firstLostRel >= 0)
    {
        os << " lostRel[" << d.firstLostRel << "," << d.lastLostRel << "]";
    }
    return os.str();
}

// 相对游标 rel 处(帧起点)该轨的判定;没有这一帧返回 nullptr。
const sched::FrameVerdict* frameAt(const Run& r, int lane, std::int64_t rel)
{
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane == lane && f.cursor - r.c0 == rel)
        {
            return &f;
        }
    }
    return nullptr;
}

// Output 报给插件的位置与总线位置不一致的块(宿主时间戳怪癖)所覆盖的相对游标区间。这些块里读方
// 交出的是**它被告知的那个位置**的数据,按总线时间判定必然对不上 —— 错位是宿主造成的,不归读方。
std::vector<sched::Range> mislabeledBlocks(const Run& r)
{
    std::vector<sched::Range> out;
    for (const sched::OutBlock& b : r.outBlocks)
    {
        if (b.reason == sched::CallReason::Called && b.tReported != b.tBus)
        {
            out.push_back(sched::Range{b.cursor - r.c0, b.cursor - r.c0 + b.n});
        }
    }
    return out;
}

// 窗口内、且不与 excused 区间重叠的 Wrong 帧数。
int wrongOutside(const Run& r, int lane, std::int64_t rel0, std::int64_t rel1, const std::vector<sched::Range>& excused)
{
    int n = 0;
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane != lane || !inWindow(r, f, rel0, rel1) || f.edge || f.verdict != Verdict::Wrong)
        {
            continue;
        }
        const std::int64_t rel = f.cursor - r.c0;
        const bool isExcused = std::any_of(excused.begin(), excused.end(),
                                           [rel](const sched::Range& x) { return x.overlaps(rel, rel + kF); });
        n += isExcused ? 0 : 1;
    }
    return n;
}

// Output 时间线往回跳(循环回绕、回跳定位)的相对游标。
std::vector<std::int64_t> outputBackJumps(const Run& r)
{
    std::vector<std::int64_t> out;
    for (std::size_t i = 1; i < r.outBlocks.size(); ++i)
    {
        const sched::OutBlock& a = r.outBlocks[i - 1];
        const sched::OutBlock& b = r.outBlocks[i];
        if (a.playingBus && b.playingBus && b.tBus < a.tBus)
        {
            out.push_back(b.cursor - r.c0);
        }
    }
    return out;
}

// 失准:窗口 [rel0, rel1) 内各拍该轨 misalignCount 的最大值。
std::uint32_t maxMisalign(const Run& r, int lane, std::int64_t rel0 = -kBig, std::int64_t rel1 = kBig)
{
    std::uint32_t m = 0;
    for (const sched::MBeat& b : r.beats)
    {
        const std::int64_t rel = b.outCursor - r.c0;
        if (rel >= rel0 && rel < rel1)
        {
            m = std::max(m, b.lanes[static_cast<std::size_t>(lane)].misalign);
        }
    }
    return m;
}

std::uint32_t maxMisalignAll(const Run& r)
{
    std::uint32_t m = 0;
    for (int lane = 0; lane < r.lanes; ++lane)
    {
        m = std::max(m, maxMisalign(r, lane));
    }
    return m;
}

// 某条 lane 的块日志里,c0 之后时间线第一次「往回跳」(游标前进而位置后退)的那一块;没有返回 nullptr。
const sched::LaneBlock* laneFirstBackJump(const Run& r, int lane)
{
    const std::vector<sched::LaneBlock>& log = r.laneLogs[static_cast<std::size_t>(lane)];
    const sched::LaneBlock* prev = nullptr;
    for (const sched::LaneBlock& b : log)
    {
        if (b.cursor < r.c0)
        {
            prev = nullptr;
            continue;
        }
        if (prev != nullptr && b.cursor > prev->cursor && b.tBus < prev->tBus)
        {
            return &b;
        }
        prev = &b;
    }
    return nullptr;
}

// 某条 lane 在 c0 之后(按处理顺序)第一次渲染时间线位置 t 的那一块;没有返回 nullptr。定位冲刷
// 让游标往回退,laneFirstBackJump 认不出它,定位类场景用这个。
const sched::LaneBlock* laneFirstBlockAt(const Run& r, int lane, std::int64_t t, std::int64_t afterSeq = -1)
{
    for (const sched::LaneBlock& b : r.laneLogs[static_cast<std::size_t>(lane)])
    {
        if (b.cursor >= r.c0 && b.tBus == t && b.seq > afterSeq)
        {
            return &b;
        }
    }
    return nullptr;
}

// 处理顺序号 seq 之后、最先处理的那个 Output 块的相对游标(「这件事发生时 Output 走到了哪」)。
std::int64_t outRelAtSeq(const Run& r, std::int64_t seq)
{
    for (const sched::OutBlock& b : r.outBlocks)
    {
        if (b.seq > seq)
        {
            return b.cursor - r.c0;
        }
    }
    return -1;
}

int countLaneReason(const Run& r, int lane, sched::CallReason reason, std::int64_t rel0, std::int64_t rel1)
{
    int n = 0;
    for (const sched::LaneBlock& b : r.laneLogs[static_cast<std::size_t>(lane)])
    {
        const std::int64_t rel = b.cursor - r.c0;
        if (rel >= rel0 && rel < rel1 && b.reason == reason)
        {
            ++n;
        }
    }
    return n;
}

int countOutReason(const Run& r, sched::CallReason reason, std::int64_t rel0, std::int64_t rel1)
{
    int n = 0;
    for (const sched::OutBlock& b : r.outBlocks)
    {
        const std::int64_t rel = b.cursor - r.c0;
        if (rel >= rel0 && rel < rel1 && b.reason == reason)
        {
            ++n;
        }
    }
    return n;
}

// ===========================================================================
// 环可用性 oracle(LS-4)
// ===========================================================================
//
// 按处理顺序号(seq)把各 lane 的写环与 Output 的读环重放一遍:lane 块被调用 ⇒ 它报给插件的位置
// [t, t+n) 写进该 lane 的环槽(t & (R-1));Output 块被调用 ⇒ 判这一刻环槽里是不是正好写着本位置
// 的有声数据。这是 Input 写环协议(InputProcessor.cpp:291-298 按段 AudioRing::write)在样本级的
// 投影,不看 epoch / 写头 —— 那些是读方用来**推断**环槽内容的元数据,oracle 直接看内容本身。
// 只支持「报给插件的位置 == 总线位置、且 >= 0」的脚本(没有怪癖、没有负 t0、没有读方偏移);
// 超出建模范围时 supported=false,调用方 REQUIRE 它。
struct Oracle
{
    bool supported = true;
    std::vector<std::vector<char>> avail; // [lane][rel]:Output 读这个样本时环里是本位置的有声数据
};

Oracle ringOracle(const Run& r)
{
    Oracle o;
    const std::int64_t len = r.c1 - r.c0;
    const std::size_t nl = static_cast<std::size_t>(r.lanes);
    o.avail.assign(nl, std::vector<char>(static_cast<std::size_t>(std::max<std::int64_t>(len, 0)), 0));
    // 环槽里写着的位置;-1 = 没写过,-2 = 写的是静音(源信号不在放)。
    std::vector<std::vector<std::int64_t>> slot(nl, std::vector<std::int64_t>(static_cast<std::size_t>(kRing), -1));
    std::vector<std::size_t> next(nl, 0);
    const std::int64_t mask = kRing - 1;

    const auto apply = [&](std::size_t lane, const sched::LaneBlock& b) {
        if (b.reason != sched::CallReason::Called)
        {
            return;
        }
        if (b.quirked || b.tReported != b.tBus || b.tReported < 0)
        {
            o.supported = false;
            return;
        }
        for (std::int64_t i = 0; i < b.n; ++i)
        {
            slot[lane][static_cast<std::size_t>((b.tReported + i) & mask)] = b.contentActive ? b.tReported + i : -2;
        }
    };

    for (const sched::OutBlock& ob : r.outBlocks)
    {
        for (std::size_t lane = 0; lane < nl; ++lane)
        {
            const std::vector<sched::LaneBlock>& log = r.laneLogs[lane];
            while (next[lane] < log.size() && log[next[lane]].seq < ob.seq)
            {
                apply(lane, log[next[lane]]);
                ++next[lane];
            }
        }
        if (ob.reason != sched::CallReason::Called || !ob.playingReported)
        {
            continue;
        }
        if (ob.quirked || ob.tReported != ob.tBus || ob.tReported < 0)
        {
            o.supported = false;
            continue;
        }
        for (std::size_t lane = 0; lane < nl; ++lane)
        {
            for (std::int64_t i = 0; i < ob.n; ++i)
            {
                const std::int64_t rel = ob.cursor + i - r.c0;
                if (rel < 0 || rel >= len)
                {
                    continue;
                }
                const std::int64_t p = ob.tReported + i;
                o.avail[lane][static_cast<std::size_t>(rel)] =
                    static_cast<char>(slot[lane][static_cast<std::size_t>(p & mask)] == p ? 1 : 0);
            }
        }
    }
    return o;
}

// [A-16] 无限环可用性 oracle(LS-4b):同样按处理顺序号重放,判「Output 读这一帧的那一刻,该 lane 在 Output 上一次读
// 这个位置之后、已经为它写过有声数据」—— 环无限长时读得到(环槽后来有没有被新一圈换掉不管)。同样只支持 ringOracle
// 支持的脚本。
Oracle infOracle(const Run& r)
{
    Oracle o;
    const std::int64_t len = r.c1 - r.c0;
    const std::size_t nl = static_cast<std::size_t>(r.lanes);
    o.avail.assign(nl, std::vector<char>(static_cast<std::size_t>(std::max<std::int64_t>(len, 0)), 0));
    std::int64_t maxPos = 0;
    for (const std::vector<sched::LaneBlock>& log : r.laneLogs)
    {
        for (const sched::LaneBlock& b : log)
        {
            maxPos = std::max(maxPos, b.tReported + b.n);
        }
    }
    for (const sched::OutBlock& ob : r.outBlocks)
    {
        maxPos = std::max(maxPos, ob.tReported + ob.n);
    }
    // 每个位置:该 lane 最近一次写有声数据的处理顺序号(-1 = 没写过 / 写的是静音),Output 最近一次读它的处理顺序号。
    std::vector<std::vector<std::int64_t>> written(nl,
                                                   std::vector<std::int64_t>(static_cast<std::size_t>(maxPos + 1), -1));
    std::vector<std::int64_t> lastRead(static_cast<std::size_t>(maxPos + 1), -1);
    std::vector<std::size_t> next(nl, 0);
    for (const sched::OutBlock& ob : r.outBlocks)
    {
        for (std::size_t lane = 0; lane < nl; ++lane)
        {
            const std::vector<sched::LaneBlock>& log = r.laneLogs[lane];
            while (next[lane] < log.size() && log[next[lane]].seq < ob.seq)
            {
                const sched::LaneBlock& b = log[next[lane]];
                ++next[lane];
                if (b.reason != sched::CallReason::Called)
                {
                    continue;
                }
                if (b.quirked || b.tReported != b.tBus || b.tReported < 0)
                {
                    o.supported = false;
                    continue;
                }
                for (std::int64_t i = 0; i < b.n; ++i)
                {
                    written[lane][static_cast<std::size_t>(b.tReported + i)] = b.contentActive ? b.seq : -1;
                }
            }
        }
        if (ob.reason != sched::CallReason::Called || !ob.playingReported)
        {
            continue;
        }
        if (ob.quirked || ob.tReported != ob.tBus || ob.tReported < 0)
        {
            o.supported = false;
            continue;
        }
        for (std::int64_t i = 0; i < ob.n; ++i)
        {
            const std::size_t p = static_cast<std::size_t>(ob.tReported + i);
            const std::int64_t rel = ob.cursor + i - r.c0;
            if (rel >= 0 && rel < len)
            {
                for (std::size_t lane = 0; lane < nl; ++lane)
                {
                    o.avail[lane][static_cast<std::size_t>(rel)] =
                        static_cast<char>(written[lane][p] >= 0 && written[lane][p] > lastRead[p] ? 1 : 0);
                }
            }
            lastRead[p] = ob.seq;
        }
    }
    return o;
}

// 窗口内(帧对齐)oracle 判「整帧可读」的帧数与帧总数。
std::pair<int, int> oracleFrames(const Run& r, const Oracle& o, int lane, std::int64_t rel0, std::int64_t rel1)
{
    int ok = 0;
    int total = 0;
    for (const sched::FrameVerdict& f : r.out.frames)
    {
        if (f.lane != lane || !inWindow(r, f, rel0, rel1) || f.edge)
        {
            continue;
        }
        ++total;
        const std::int64_t rel = f.cursor - r.c0;
        bool all = true;
        for (std::int64_t i = 0; i < kF && all; ++i)
        {
            all = o.avail[static_cast<std::size_t>(lane)][static_cast<std::size_t>(rel + i)] != 0;
        }
        ok += all ? 1 : 0;
    }
    return {ok, total};
}

// ===========================================================================
// LS-1 稳态提前量对照
// ===========================================================================
//
// lane 0 live;lane 1、2 预取(块长 1024)提前 L。无 Cycle、无定位(脚本起点那一次定位把各轨对齐到
// 同一位置),写方稳态领先读方 L < R:读方每块要的数据都已写好且没被套圈 ⇒ 全在场。
struct Ls1Cell
{
    std::int64_t lead = 0;
    int outBlock = 0;
    Run run;
};

Run runLs1(const std::string& name, const sched::SchedCfg& cfg, int outBlock)
{
    const std::int64_t s0 = alignedSec(2.0);
    const std::int64_t dur = outBlock == 64 ? sec(1.0) : sec(2.0);
    return runScenario(name, cfg, [s0, dur](SchedRig& rig, Run&) {
        rig.seek(sched::kNow, s0);
        rig.runFor(dur);
    });
}

// 每个 Output 块长一台理想调度(全 live、同一份脚本)。
const std::vector<Run>& ls1Ideal()
{
    static const std::vector<Run> ideal = [] {
        std::vector<Run> out;
        for (const int b : {64, 256, 1024})
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            cfg.outBlock = b;
            std::ostringstream os;
            os << "LS-1 ideal bout=" << b;
            out.push_back(runLs1(os.str(), cfg, b));
        }
        return out;
    }();
    return ideal;
}

const Run& ls1IdealFor(int outBlock)
{
    return ls1Ideal()[outBlock == 64 ? 0u : (outBlock == 256 ? 1u : 2u)];
}

const std::vector<Ls1Cell>& ls1Cells()
{
    static const std::vector<Ls1Cell> cells = [] {
        std::vector<Ls1Cell> out;
        for (const std::int64_t lead : {0, 1024, 4096, 16384})
        {
            for (const int b : {64, 256, 1024})
            {
                sched::SchedCfg cfg = lanesCfg(3, kFastPace);
                cfg.outBlock = b;
                makePrefetch(cfg, 1, lead);
                makePrefetch(cfg, 2, lead);
                std::ostringstream os;
                os << "LS-1 lead=" << lead << " bout=" << b;
                out.push_back(Ls1Cell{lead, b, runLs1(os.str(), cfg, b)});
            }
        }
        return out;
    }();
    return cells;
}

// ===========================================================================
// LS-2 起播突发
// ===========================================================================
//
// 放 1 s → 停走带 3 块 → 从 20 s 起播:预取轨在起播那一个周期里一口气渲染 lead + b_out(突发)。
// 起播点在停住的位置之后,Input 的 epoch 一次加 2(InputProcessor:挡 LS-17 skip-after-stop 那种读出旧内容的形状),
// 读方按隔了一代处理:预取的写方要先等写头确认(R3),第一帧读不到。live 的写方是锁步的,不受影响。
struct Ls2Cell
{
    std::int64_t lead = 0;
    Run run;
};

const std::vector<Ls2Cell>& ls2Cells()
{
    static const std::vector<Ls2Cell> cells = [] {
        std::vector<Ls2Cell> out;
        for (const std::int64_t lead : {4096, 48000})
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            makePrefetch(cfg, 1, lead);
            makePrefetch(cfg, 2, lead);
            std::ostringstream os;
            os << "LS-2 lead=" << lead;
            out.push_back(Ls2Cell{lead, runScenario(os.str(), cfg, [](SchedRig& rig, Run& run) {
                                      rig.seek(sched::kNow, alignedSec(2.0));
                                      rig.runFor(sec(1.0));
                                      markNow(rig, run, "stop");
                                      rig.stop();
                                      rig.runCycles(3);
                                      markNow(rig, run, "start");
                                      rig.startFrom(alignedSec(20.0));
                                      rig.runFor(sec(2.0));
                                  })});
        }
        return out;
    }();
    return cells;
}

// ===========================================================================
// LS-3 live ⇄ 预取切换
// ===========================================================================
//
// lane 0 live、lane 2 预取提前 4096(对照);lane 1 是被切换的那条,提前量 8192。先连放 11.5 s(> R,
// 环里每个槽都写过「上一圈」的有声数据 —— 读方若错读旧槽,判据看得出来是 Wrong 而不只是 Absent),
// 然后每 1 s 切一次。
//   · 平滑组(A):Rewind → live、Drain → 预取、Drain → live、Drain → 预取、Rewind → live。
//     Rewind:超前的游标退回 Output 游标(Input 看到时间线回跳、换代,重写一遍已写过的位置);
//     Drain:游标不动(时间线连续,不换代)。
//   · 跳跃组(B):Jump → 预取(游标直接跳到 Output + 8192:宿主跳过了这一轨 [C_O, C_O+8192) 的渲染,
//     总线上这一段本来就是静音 —— 这是声明过的过渡窗,不计丢失;但读方若把这段的旧环槽当新数据读出来,
//     那是错音)、Jump → live、Jump → 预取。
struct Ls3Run
{
    Run ideal;
    Run tested;
    std::vector<std::int64_t> switches; // 相对游标
    std::vector<sched::Range> excused; // 宿主跳过渲染的过渡窗(相对游标)
};

Ls3Run runLs3(bool jumpGroup)
{
    Ls3Run out;
    const std::int64_t s0 = alignedSec(1.0);
    const std::int64_t preRoll = sec(11.5);
    struct Sw
    {
        bool live;
        sched::LiveSwitch mode;
    };
    const std::vector<Sw> plan = jumpGroup ? std::vector<Sw>{{false, sched::LiveSwitch::Jump},
                                                             {true, sched::LiveSwitch::Jump},
                                                             {false, sched::LiveSwitch::Jump}}
                                           : std::vector<Sw>{{true, sched::LiveSwitch::Rewind},
                                                             {false, sched::LiveSwitch::Drain},
                                                             {true, sched::LiveSwitch::Drain},
                                                             {false, sched::LiveSwitch::Drain},
                                                             {true, sched::LiveSwitch::Rewind}};
    const std::int64_t lead1 = 8192;
    for (const bool ideal : {true, false})
    {
        sched::SchedCfg cfg = lanesCfg(3, kFastPace);
        if (!ideal)
        {
            cfg.lanes[1].lead = lead1;
            cfg.lanes[1].live = jumpGroup; // 平滑组从预取起步(第一切是 Rewind → live),跳跃组从 live 起步
            makePrefetch(cfg, 2, 4096);
        }
        std::vector<std::int64_t> switches;
        Run r = runScenario(ideal ? "LS-3 ideal" : (jumpGroup ? "LS-3 jump" : "LS-3 smooth"), cfg,
                            [&](SchedRig& rig, Run& run) {
                                rig.seek(sched::kNow, s0);
                                rig.runFor(preRoll);
                                for (const Sw& sw : plan)
                                {
                                    switches.push_back(rig.outCursor() - run.c0);
                                    if (!ideal)
                                    {
                                        rig.setLive(1, sw.live, sw.mode);
                                    }
                                    rig.runFor(sec(1.0));
                                }
                            });
        if (ideal)
        {
            out.ideal = std::move(r);
        }
        else
        {
            out.tested = std::move(r);
            out.switches = switches;
        }
    }
    if (jumpGroup)
    {
        // Jump → 预取那两切:宿主跳过了 [切换点, 切换点 + lead) 的渲染(再加一帧对齐余量)。
        for (std::size_t i = 0; i < out.switches.size(); ++i)
        {
            if (!plan[i].live)
            {
                out.excused.push_back(sched::Range{out.switches[i], out.switches[i] + lead1 + kF});
            }
        }
    }
    return out;
}

const Ls3Run& ls3Smooth()
{
    static const Ls3Run r = runLs3(false);
    return r;
}

const Ls3Run& ls3Jump()
{
    static const Ls3Run r = runLs3(true);
    return r;
}

// ===========================================================================
// LS-4 Cycle + 混合提前量(H1)
// ===========================================================================
//
// lane 0 live(对照);lane 1、2 预取(块长 1024)提前 Δ。Cycle [B, B+len),B 帧对齐。预取轨比 Output
// 早 Δ 跨过循环点 ⇒ 写方先换代;读方此时还在上一圈的尾段 [E−Δ, E),把本代有效起点锚在自己的 t0 ≈ E−Δ
// (ShmRingMixSource.cpp:98-106),回到 B 之后 t0 < validFrom_,整圈读不到;又因 primed_ 在换代时清零,
// 失败一律不计失准(:125-137)。
struct Ls4Cell
{
    std::int64_t lead = 0;
    std::int64_t loopLen = 0;
    int laps = 0;
    Run run;
};

struct Ls4Family
{
    std::vector<Run> ideal; // 每个圈长一台(全 live)
    std::vector<Ls4Cell> cells;
};

constexpr std::int64_t kLs4LoopB = 141 * kF; // ≈ 3.008 s,帧对齐

int ls4Laps(std::int64_t loopLen)
{
    return loopLen <= sec(2.0) ? 4 : 3;
}

Run runLoop(const std::string& name, const sched::SchedCfg& cfg, std::int64_t loopB, std::int64_t loopLen, int laps)
{
    return runScenario(name, cfg, [loopB, loopLen, laps](SchedRig& rig, Run&) {
        rig.seek(sched::kNow, loopB);
        rig.cycle(loopB, loopB + loopLen);
        rig.runFor(static_cast<std::int64_t>(laps) * loopLen);
    });
}

const Ls4Family& ls4()
{
    static const Ls4Family fam = [] {
        Ls4Family f;
        const std::vector<std::int64_t> lens = {sec(2.0), sec(8.0), sec(12.0)};
        for (const std::int64_t len : lens)
        {
            std::ostringstream os;
            os << "LS-4 ideal loop=" << toSec(len) << "s";
            f.ideal.push_back(runLoop(os.str(), lanesCfg(3, kFastPace), kLs4LoopB, len, ls4Laps(len)));
        }
        for (const std::int64_t lead : {1024, 4096, 48000})
        {
            for (const std::int64_t len : lens)
            {
                sched::SchedCfg cfg = lanesCfg(3, kFastPace);
                makePrefetch(cfg, 1, lead);
                makePrefetch(cfg, 2, lead);
                std::ostringstream os;
                os << "LS-4 lead=" << lead << " loop=" << toSec(len) << "s";
                f.cells.push_back(
                    Ls4Cell{lead, len, ls4Laps(len), runLoop(os.str(), cfg, kLs4LoopB, len, ls4Laps(len))});
            }
        }
        return f;
    }();
    return fam;
}

const Run& ls4IdealFor(std::int64_t loopLen)
{
    const Ls4Family& f = ls4();
    const std::size_t i = loopLen <= sec(2.0) ? 0u : (loopLen <= sec(8.0) ? 1u : 2u);
    return f.ideal[i];
}

// 一圈 = Output 两次回绕之间(第 0 圈从脚本起点到第一次回绕)。
std::vector<sched::Range> lapsOf(const Run& r)
{
    std::vector<sched::Range> laps;
    std::int64_t begin = 0;
    for (const std::int64_t w : outputBackJumps(r))
    {
        laps.push_back(sched::Range{begin, w});
        begin = w;
    }
    laps.push_back(sched::Range{begin, r.c1 - r.c0});
    return laps;
}

// ===========================================================================
// [A-16] LS-4b 圈长落在环长整数倍前后一个提前量一带(读方预拷贝)
// ===========================================================================
//
// LS-4 的台子(lane 0 live 对照,lane 1、2 预取提前 lead,Cycle [B, B + len),三圈),圈长换成 A-16 那一带:
//   ③'    lead 48000、len = R − 24000:数据全在环里,环路径判据保守,A-16 之前每圈丢约一个提前量;
//   物理段 lead 48000、len = R + 24000 / lead 9600、len = R + 4800 / lead 48000、len = 2R + 24000:上一圈尾段在 Output
//          读到之前已被新一圈换掉了 m = len − k·R 帧(环装不下「一圈 + 提前量」);
//   ②     lead 48000、len = R + 49152 + 512:余量 512,在途保护让开下一笔写。
// 读方预拷贝之后,上一圈尾段由读方回绕之前拷下的副本交出(ShmRingMixSource 头注「读方预拷贝」),每圈只剩换圈处那一截。
struct Ls4bCell
{
    std::int64_t lead = 0;
    std::int64_t loopLen = 0;
    std::int64_t physical = 0; // 上一圈尾段在读之前被新一圈换掉的帧数(物理段;其余格 0)
    int laps = 0;
    Run run;
    Run ideal;
};

const std::vector<Ls4bCell>& ls4b()
{
    static const std::vector<Ls4bCell> cells = [] {
        struct Shape
        {
            std::int64_t lead;
            std::int64_t len;
            std::int64_t physical;
        };
        const Shape shapes[] = {
            {48000, kRing - 24000, 0},  {48000, kRing + 24000, 24000},     {48000, kRing + 49152 + 512, 0},
            {9600, kRing + 4800, 4800}, {48000, 2 * kRing + 24000, 24000},
        };
        std::vector<Ls4bCell> out;
        for (const Shape& sh : shapes)
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            makePrefetch(cfg, 1, sh.lead);
            makePrefetch(cfg, 2, sh.lead);
            std::ostringstream os;
            os << "LS-4b lead=" << sh.lead << " loop=" << sh.len;
            std::ostringstream is;
            is << "LS-4b ideal loop=" << sh.len;
            const int laps = 3;
            out.push_back(Ls4bCell{sh.lead, sh.len, sh.physical, laps, runLoop(os.str(), cfg, kLs4LoopB, sh.len, laps),
                                   runLoop(is.str(), lanesCfg(3, kFastPace), kLs4LoopB, sh.len, laps)});
        }
        return out;
    }();
    return cells;
}

// ===========================================================================
// LS-5 Cycle,各轨同一提前量(对照)
// ===========================================================================
//
// 「同一提前量」= Input 与 Output 以同一提前量处理 ⇒ 相对提前量 Δ = 0。本台的提前量都是相对 Output
// 的,所以就是全 live;另加一格「全部预取、提前 0、预取块 1024 > Output 块 256」:块粒度不同,但相对
// 提前量仍是 0(预取轨的块在循环点处切开,跨循环点的那一块与 Output 同周期处理)。
struct Ls5Cell
{
    Run run;
};

const std::vector<Ls5Cell>& ls5Cells()
{
    static const std::vector<Ls5Cell> cells = [] {
        std::vector<Ls5Cell> out;
        out.push_back(Ls5Cell{runLoop("LS-5 all-live loop=2s", lanesCfg(3, kFastPace), kLs4LoopB, sec(2.0), 4)});
        out.push_back(Ls5Cell{runLoop("LS-5 all-live loop=8s", lanesCfg(3, kFastPace), kLs4LoopB, sec(8.0), 3)});
        sched::SchedCfg cfg = lanesCfg(3, kFastPace);
        cfg.outBlock = 256;
        for (int lane = 0; lane < 3; ++lane)
        {
            makePrefetch(cfg, lane, 0);
        }
        out.push_back(
            Ls5Cell{runLoop("LS-5 all-prefetch lead=0 bin=1024 bout=256 loop=2s", cfg, kLs4LoopB, sec(2.0), 4)});
        return out;
    }();
    return cells;
}

// ===========================================================================
// LS-6 / LS-7 播放中定位(回跳 / 前跳),k 个在途旧块,写方领先
// ===========================================================================
//
// 从 12 s 放 2 s,在 14 s 处定位:回跳到 11 s(LS-6)或前跳到 20 s(LS-7)。Output 先放完 k 个在途旧块
// 再换位置;预取轨在定位那一周期就被冲刷回生效点、在新位置上重新渲染(先换代)。
//   回跳 + k ≥ 1:读方在旧位置上看到换代,锚在旧位置(≈14 s);新位置 11 s < 锚点 ⇒ 读方重新走过 14 s
//   之前一直读不到(设计稿 LS-6「读方越过原位置前一直静音」)。k = 0 时读写同块跳变,不丢。
struct SeekCell
{
    std::int64_t lead = 0;
    int stale = 0;
    Run run;
};

struct SeekFamily
{
    std::vector<Run> ideal; // 每个 k 一台(全 live,同一份脚本)
    std::vector<SeekCell> cells;
    std::int64_t from = 0;
    std::int64_t to = 0;
};

constexpr int kStaleKs[] = {0, 1, 3};

SeekFamily runSeekFamily(bool back)
{
    SeekFamily fam;
    const std::int64_t s0 = alignedSec(12.0);
    fam.from = s0 + alignedSec(2.0);
    fam.to = back ? alignedSec(11.0) : alignedSec(20.0);
    const std::int64_t to = fam.to;
    const auto script = [s0, to](int k) {
        return [s0, to, k](SchedRig& rig, Run& run) {
            rig.seek(sched::kNow, s0);
            rig.runFor(alignedSec(2.0));
            markNow(rig, run, "seek");
            rig.seek(sched::kNow, to, k);
            rig.runFor(sec(4.0));
        };
    };
    for (const int k : kStaleKs)
    {
        std::ostringstream os;
        os << (back ? "LS-6" : "LS-7") << " ideal k=" << k;
        fam.ideal.push_back(runScenario(os.str(), lanesCfg(3, kFastPace), script(k)));
    }
    for (const std::int64_t lead : {4096, 48000})
    {
        for (const int k : kStaleKs)
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            makePrefetch(cfg, 1, lead);
            makePrefetch(cfg, 2, lead);
            std::ostringstream os;
            os << (back ? "LS-6" : "LS-7") << " lead=" << lead << " k=" << k;
            fam.cells.push_back(SeekCell{lead, k, runScenario(os.str(), cfg, script(k))});
        }
    }
    return fam;
}

const SeekFamily& ls6()
{
    static const SeekFamily f = runSeekFamily(true);
    return f;
}

const SeekFamily& ls7()
{
    static const SeekFamily f = runSeekFamily(false);
    return f;
}

const Run& seekIdealFor(const SeekFamily& f, int k)
{
    for (std::size_t i = 0; i < std::size(kStaleKs); ++i)
    {
        if (kStaleKs[i] == k)
        {
            return f.ideal[i];
        }
    }
    return f.ideal.front();
}

// ===========================================================================
// LS-8 起播怪癖(H1′)
// ===========================================================================
//
// 放 1 s → 停走带 3 块 → 压入怪癖 → 从 0 起播放 3 s。lane 0、1 live,lane 2 预取提前 4096。
//   garbage(540544, k):起播头 k 块报一个离谱的大位置(Logic 论坛 66945);
//   offByOne(−179, 1868):头两块报 −179、1868(两者之差不等于块长)。
// Output 拿到垃圾值 ⇒ 读方在那一块看到换代、把本代有效起点锚在 540544(≈11.26 s),之后的真实位置
// 全在锚点之前 ⇒ 这一遍所有轨读不到,且不计失准(从没 primed 过)。
struct Ls8Cell
{
    std::string label;
    SchedRig::Target target = SchedRig::Target::Output;
    sched::Quirk quirk;
    Run run;
};

struct Ls8Family
{
    Run ideal;
    std::vector<Ls8Cell> cells;
};

sched::SchedCfg ls8Cfg()
{
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 2, 4096);
    return cfg;
}

Run runLs8(const std::string& name, bool withQuirk, SchedRig::Target target, const sched::Quirk& q)
{
    return runScenario(name, ls8Cfg(), [withQuirk, target, q](SchedRig& rig, Run& run) {
        rig.seek(sched::kNow, alignedSec(2.0));
        rig.runFor(sec(1.0));
        rig.stop();
        rig.runCycles(3);
        if (withQuirk)
        {
            rig.quirk(target, q);
        }
        markNow(rig, run, "start");
        rig.startFrom(0);
        rig.runFor(sec(3.0));
    });
}

const Ls8Family& ls8()
{
    static const Ls8Family fam = [] {
        Ls8Family f;
        f.ideal = runLs8("LS-8 ideal", false, SchedRig::Target::Output, sched::Quirk{});
        const sched::Quirk g1 = sched::Quirk::garbage(540544, 1);
        const sched::Quirk g2 = sched::Quirk::garbage(540544, 2);
        const sched::Quirk ob = sched::Quirk::offByOne(-179, 1868);
        const std::vector<std::pair<std::string, std::pair<SchedRig::Target, sched::Quirk>>> plan = {
            {"output garbage x1", {SchedRig::Target::Output, g1}},
            {"output garbage x2", {SchedRig::Target::Output, g2}},
            {"inputs garbage x1", {SchedRig::Target::AllInputs, g1}},
            {"all garbage x1", {SchedRig::Target::All, g1}},
            {"output -179/1868", {SchedRig::Target::Output, ob}},
            {"inputs -179/1868", {SchedRig::Target::AllInputs, ob}},
            {"all -179/1868", {SchedRig::Target::All, ob}},
        };
        for (const auto& p : plan)
        {
            Ls8Cell c;
            c.label = p.first;
            c.target = p.second.first;
            c.quirk = p.second.second;
            c.run = runLs8("LS-8 " + p.first, true, c.target, c.quirk);
            f.cells.push_back(std::move(c));
        }
        return f;
    }();
    return fam;
}

// ===========================================================================
// LS-9 预取块 1024 > prepare 512(SL-523),Output 块 32
// ===========================================================================
const Run& ls9()
{
    static const Run r = [] {
        sched::SchedCfg cfg = lanesCfg(3, kFastPace);
        cfg.outBlock = 32;
        for (int lane : {1, 2})
        {
            makePrefetch(cfg, lane, 4096, 1024);
            cfg.lanes[static_cast<std::size_t>(lane)].prepareBlock = 512;
        }
        return runScenario("LS-9 bin=1024 prepare=512 bout=32", cfg, [](SchedRig& rig, Run&) {
            rig.seek(sched::kNow, alignedSec(2.0));
            rig.runFor(sec(1.0));
        });
    }();
    return r;
}

// ===========================================================================
// LS-10 离线导出对照
// ===========================================================================
//
// 全 live(离线导出是同步调度)、setNonRealtime(true)、块长 1024 / 2048 / 4096,与实时理想调度
// (块长 1024)逐帧对比。离线格按 pace=10 跑(离线宿主不按墙钟走;这里只要求它比实时快)。
struct Ls10Cell
{
    int block = 0;
    Run run;
};

struct Ls10Family
{
    Run realtime;
    std::vector<Ls10Cell> cells;
};

Run runLs10(const std::string& name, int block, bool offline)
{
    sched::SchedCfg cfg = lanesCfg(3, offline ? 10.0 : kFastPace);
    cfg.outBlock = block;
    cfg.offline = offline;
    return runScenario(name, cfg, [](SchedRig& rig, Run&) {
        rig.seek(sched::kNow, alignedSec(2.0));
        rig.runFor(sec(5.0));
    });
}

const Ls10Family& ls10()
{
    static const Ls10Family fam = [] {
        Ls10Family f;
        f.realtime = runLs10("LS-10 realtime b=1024", 1024, false);
        for (const int b : {1024, 2048, 4096})
        {
            std::ostringstream os;
            os << "LS-10 offline b=" << b;
            f.cells.push_back(Ls10Cell{b, runLs10(os.str(), b, true)});
        }
        return f;
    }();
    return fam;
}

// 按时间线位置逐帧对比两次运行(块长不同,游标块格不同,但时间线位置一一对应)。
int verdictMismatchesByT(const Run& a, const Run& b, int lane)
{
    std::map<std::int64_t, Verdict> at;
    for (const sched::FrameVerdict& f : a.out.frames)
    {
        if (f.lane == lane)
        {
            at[f.t] = f.verdict;
        }
    }
    int mism = 0;
    int matched = 0;
    for (const sched::FrameVerdict& f : b.out.frames)
    {
        if (f.lane != lane)
        {
            continue;
        }
        const auto it = at.find(f.t);
        if (it == at.end())
        {
            continue;
        }
        ++matched;
        mism += it->second != f.verdict ? 1 : 0;
    }
    return matched > 0 ? mism : -1;
}

// ===========================================================================
// LS-11a Output 被停调、Input 仍在写(H5)
// ===========================================================================
//
// 3 条 live,pace=1。放 1 s → 宿主停调 Output 7 s(Live 停用设备 / FL smart disable 一类,总线直通)→
// 恢复调用 2.5 s。停调期间 Output 的录音就是总线输入(直通):Input 若切回直通,这里听得到原声(Raw)。
// KI-6 文档写「约 5.5 s 后转未平衡原声」:看门狗 0.5 s 判停摆清 connected_mask,Input 再按 5 s 滞回
// 切直通。H5(A-4 证实):看门狗只清一拍,下一拍 evaluateChannels 又把位置回,Input 永远等不满 5 s
// ⇒ 停调期间一直无声(修前 329/329 帧缺席)。A-7 修法:CtrlPlane 的 hold 掩码在停摆期间闩住全部位,
// evaluateChannels 的在线与注入都服从它;恢复后按 §4.3-b 每 >= 200 ms 放一轨(逐轨接回)。判据未改,
// 只摘掉 [!shouldfail];接回顺序与 J32 叠加窗由 test_output_session.cpp 的 [KI6] 端到端用例钉。
constexpr double kLs11SuspendS = 7.0;

const Run& ls11a()
{
    static const Run r = [] {
        return runScenario("LS-11a", lanesCfg(3, 1.0), [](SchedRig& rig, Run& run) {
            sampleInputs(rig, run, 2 * 1024, sec(1.0 + kLs11SuspendS + 2.5));
            rig.runFor(sec(1.0));
            markNow(rig, run, "suspend");
            rig.suspendOutput(true);
            rig.runFor(sec(kLs11SuspendS));
            markNow(rig, run, "resume");
            rig.suspendOutput(false);
            rig.runFor(sec(2.5));
        });
    }();
    return r;
}

// ===========================================================================
// LS-11b 总线静音即停调 Output / 整链停调(只表征)
// ===========================================================================
//
// (A) outputSilenceTail(0.5 s):总线输入连续静音 0.5 s 就不调 Output、总线直通(Logic / FL 式)。
//     各 Input 交给 Output 之后自己是静音的 ⇒ 总线必然静音 ⇒ Output 必然被停调(H2,硬约束 3 的直接后果)。
// (B) chainSuspend(0.5 s, by=In):全部轨源信号静音 0.5 s 后整条链(Input + Output)都不调用,宿主直通。
//     脚本:2 s 处起放,[3 s, 6 s) 全部轨静音,6 s 后恢复。
// 只打印周期、无声时长、恢复后的句首,只断言「场景确实跑到」。
const Run& ls11bTail()
{
    static const Run r = [] {
        return runScenario("LS-11b output-silence-tail", lanesCfg(3, 1.0), [](SchedRig& rig, Run& run) {
            sampleInputs(rig, run, 2 * 1024, sec(9.0));
            rig.runFor(sec(0.5));
            markNow(rig, run, "on");
            rig.outputSilenceTail(sec(0.5));
            rig.runFor(sec(8.0));
            rig.outputSilenceTail(-1);
        });
    }();
    return r;
}

const Run& ls11bChain()
{
    static const Run r = [] {
        return runScenario("LS-11b chain-suspend", lanesCfg(3, 1.0), [](SchedRig& rig, Run& run) {
            const std::int64_t s0 = alignedSec(2.0);
            const std::int64_t g0 = alignedSec(3.0);
            const std::int64_t g1 = alignedSec(6.0);
            for (int lane = 0; lane < rig.laneCount(); ++lane)
            {
                rig.silentRegion(lane, g0, g1);
            }
            rig.chainSuspend(sec(0.5), sched::ChainBy::In);
            sampleInputs(rig, run, 2 * 1024, (g1 - s0) + sec(2.0));
            rig.seek(sched::kNow, s0);
            run.mark["g0"] = g0 - s0;
            run.mark["g1"] = g1 - s0;
            rig.runFor((g1 - s0) + sec(2.0));
        });
    }();
    return r;
}

// ===========================================================================
// LS-12 Input 无 region(E2-a / E2-b / H4)
// ===========================================================================
//
// lane 0 live(对照);lane 2 预取提前 8192(对照);lane 1 是被测轨:同步格 live、领先格预取提前 8192,
// 时间线 [g0, g1) 内宿主不调用它(无 region)。g0 之前从 1 s 连放 11.5 s(> R + 8192:间隙末尾那 8192
// 个环槽里写着上一圈的有声数据 —— 读方若把它们当新数据读出来,判 Wrong)。
//   实时格:间隙前 0.6 s 起按 pace=1 跑(写头冻结 500 ms、[M] 一拍、5 s 滞回都是墙钟量)。
//   离线格:setNonRealtime(true),全程 pace=5(离线时间线跑在墙钟前面;6 s 间隙 ≈ 1.2 s 墙钟,稳稳跨过
//   500 ms 的停滞门限,1 s 间隙 ≈ 0.2 s 墙钟,跨不过。pace=10 时 6 s 间隙只有约 0.6 s 墙钟,贴着门限 ——
//   格的含义不能随机器快慢翻转)。
//   领先的离线格恢复时是错读(H4)还是缺席(E2-b),取决于把该轨重新放回注入集的那一拍 [M] 落在读方
//   走到 g1 之前还是之后(写方领先 8192 ≈ 34 ms 墙钟):两种结果都是缺陷,H4 的判据只看错音,确定性靠
//   实时领先格(领先 ≈ 170 ms 墙钟,远大于一拍 40 ms,恢复那一拍必然落在读方到 g1 之前)。
//   另有一格单轨(solo):间隙里 Output 一条注入轨都没有,总线原样直通 —— 只有这时 Input 切回直通的
//   原声听得见(多轨时总线被其余轨的混音整体替换,这一轨的原声被吃掉,表现为缺席)。
// 判据只看被测轨间隙之后(以及间隙尾段)的帧:第一帧就该是 Mix 在场,不该有原声,不该有错音。
struct Ls12Cell
{
    double gapS = 0.0;
    bool lead = false;
    bool offline = false;
    bool solo = false; // 只有被测这一条轨(其余轨都不存在):Output 在间隙里一条注入轨都没有
    int testLane = 1;
    std::int64_t g0Rel = 0;
    std::int64_t g1Rel = 0;
    Run run;
};

constexpr std::int64_t kLs12Lead = 8192;

Ls12Cell runLs12(double gapS, bool lead, bool offline, bool solo = false)
{
    Ls12Cell c;
    c.gapS = gapS;
    c.lead = lead;
    c.offline = offline;
    c.solo = solo;
    c.testLane = solo ? 0 : 1;
    sched::SchedCfg cfg = lanesCfg(solo ? 1 : 3, offline ? 5.0 : kFastPace);
    cfg.offline = offline;
    if (!solo)
    {
        if (lead)
        {
            makePrefetch(cfg, 1, kLs12Lead);
        }
        makePrefetch(cfg, 2, kLs12Lead);
    }
    const int testLane = c.testLane;
    const std::int64_t s0 = alignedSec(1.0);
    const std::int64_t g0 = s0 + alignedSec(11.5);
    const std::int64_t g1 = g0 + alignedSec(gapS);
    c.g0Rel = g0 - s0;
    c.g1Rel = g1 - s0;
    std::ostringstream os;
    os << "LS-12 gap=" << gapS << "s " << (lead ? "lead=8192" : "sync") << " " << (offline ? "offline" : "realtime")
       << (solo ? " solo" : "");
    c.run = runScenario(os.str(), cfg, [=](SchedRig& rig, Run& run) {
        rig.noRegion(testLane, g0, g1);
        rig.seek(sched::kNow, s0);
        markAt(rig, run, "g0", g0 - s0);
        markAt(rig, run, "g1", g1 - s0);
        if (offline)
        {
            rig.runFor((g1 - s0) + sec(2.5));
            return;
        }
        rig.runFor((g0 - s0) - sec(0.6));
        rig.setPace(1.0);
        rig.runFor(sec(0.6) + (g1 - g0) + sec(2.5));
    });
    return c;
}

const std::vector<Ls12Cell>& ls12Cells()
{
    static const std::vector<Ls12Cell> cells = [] {
        std::vector<Ls12Cell> out;
        for (const bool offline : {false, true})
        {
            for (const bool lead : {false, true})
            {
                for (const double gap : {1.0, 6.0})
                {
                    out.push_back(runLs12(gap, lead, offline));
                }
            }
        }
        // 单轨:间隙里 Output 一条注入轨都没有 ⇒ 它把总线原样直通,Input 若已切回直通,句首的原声听得见
        // (多轨时总线被其余轨的混音整体替换,这一轨的原声被吃掉,表现为缺席 —— 见上面 3 轨的格)。
        out.push_back(runLs12(6.0, false, false, true));
        return out;
    }();
    return cells;
}

struct Ls12Metrics
{
    std::int64_t headRel = -1; // 间隙后第一帧 Mix 在场的相对游标
    int headLostFrames = -1; // g1 起到第一帧 Mix 在场之间的帧数(-1 = 2.5 s 内都没有)
    int rawAfter = 0; // [g1, g1 + 2.5 s) 里来源是原声的帧
    int wrongNear = 0; // [g1 − 0.5 s, g1 + 2.5 s) 里的 Wrong 帧
    int lostAfter = 0; // [g1, g1 + 2.5 s) 里不是 Present 的帧
    Tally after;
};

Ls12Metrics ls12Metrics(const Ls12Cell& c)
{
    Ls12Metrics m;
    const std::int64_t end = c.g1Rel + sec(2.5);
    m.headRel = firstFrame(c.run, c.testLane, c.g1Rel, end, isMix);
    m.headLostFrames = m.headRel < 0 ? -1 : static_cast<int>((m.headRel - c.g1Rel) / kF);
    m.after = tally(c.run, c.testLane, c.g1Rel, end);
    m.rawAfter = m.after.rawAny;
    m.lostAfter = m.after.total - m.after.present;
    m.wrongNear = tally(c.run, c.testLane, c.g1Rel - sec(0.5), end).wrong;
    return m;
}

std::string str(const Ls12Cell& c, const Ls12Metrics& m)
{
    std::ostringstream os;
    os << c.run.name << ": headLost=" << m.headLostFrames << " frames ("
       << (m.headLostFrames < 0 ? -1.0 : 1000.0 * toSec(m.headLostFrames * kF)) << " ms) rawAfter=" << m.rawAfter
       << " wrongNear=" << m.wrongNear << " lostAfter=" << m.lostAfter << " after[" << str(m.after) << "] gapWall="
       << (c.run.wall.count("g1") != 0 && c.run.wall.count("g0") != 0 ? c.run.wall.at("g1") - c.run.wall.at("g0")
                                                                      : -1.0)
       << " ms";
    return os.str();
}

// ===========================================================================
// LS-13 对抗安全
// ===========================================================================
//
// 都先连放 11.5 s(> R),让每个环槽里都有「上一圈」的有声数据,错读才判得出 Wrong。
//   (a) near-ring:写方领先 Δ,定位跨度 ≈ R − Δ(回跳 R−Δ、R−Δ/2,前跳 R−Δ),k = Δ/1024 个在途旧块
//       (写方比读方早 Δ 到达定位点,与 A-3 的模型同形)。A-3 读方层面实测安全。
//   (b) two-seeks-across-ring:Δ = 4096、k = 4:第一次往前定位到 X + R − Δ + m,两块后又定位回来
//       (X + 2048 撤销式,或 X − 1024);读方在旧位置上看到第二次换代、锚在自己的 t0,前方 m 帧的环槽
//       已被换成下一圈的数据。A-3 读方层面实测出错。m ∈ {Δ/4, Δ/2}(见 ls13() 里的注释)。
//   (c) mismatch:全 live,定位到从没放过的 20 s,Output 那一块报 20 s + ε(读写目标不一致)。
//       ε < 0:[S+ε, S) 本代没写过,读方锚在 S+ε、写头已覆盖 ⇒ 交出旧环槽(A-3 实测出错);ε > 0 不出错。
//       判据见 mismatchSafe。另两格写方领先 4096:本台定位时预取轨被冲刷回定位点、与读方同周期跳变,
//       A-3 读方层面「领先时读方锚在旧位置、反而挡住了」那一支在这里不成立(那一支要 k ≥ 1 个在途旧块)。
//   (d) geometry:Cycle 12 s(> R)第二圈开头把 lane 1 mono → stereo 重新 prepare,0.5 s 后改回 mono。
//       Output 按 25 Hz 比对段头几何换绑(OutputSession.cpp:180-205),换绑之前读方拿旧快照的声道步长
//       解新布局的数据。圈长必须 > R 且改布局要落在第二圈前 R 之内:短圈里旧快照按 mono 步长读到的
//       恰好是**上一圈同一位置**的 mono 数据(循环每圈写的是同一批位置),内容碰巧是对的,判不出来
//       (实测 2 s 圈 0 错帧);圈长 > R 时那个环槽里最后写的是本圈后段 p + R 的数据,错读即反相。
struct Ls13Cell
{
    std::string label;
    bool expectWrongNow = false; // A-3 读方层面已实测出错的形状
    Run run;
};

Run runNearRing(std::int64_t lead, std::int64_t span, bool back)
{
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 1, lead);
    makePrefetch(cfg, 2, lead);
    const int k = static_cast<int>(lead / 1024);
    std::ostringstream os;
    os << "LS-13 near-ring lead=" << lead << " " << (back ? "back " : "fwd ") << span;
    return runScenario(os.str(), cfg, [span, back, k](SchedRig& rig, Run& run) {
        rig.seek(sched::kNow, alignedSec(1.0));
        rig.runFor(sec(11.5));
        const std::int64_t x = rig.map().at(rig.outCursor()).t + static_cast<std::int64_t>(k) * 1024;
        markNow(rig, run, "seek");
        rig.seek(sched::kNow, back ? x - span : x + span, k);
        rig.runFor(sec(1.5));
    });
}

Run runTwoSeeks(std::int64_t lead, std::int64_t m, bool undo)
{
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 1, lead);
    makePrefetch(cfg, 2, lead);
    const int k = static_cast<int>(lead / 1024);
    std::ostringstream os;
    os << "LS-13 two-seeks-across-ring lead=" << lead << " m=" << m
       << (undo ? " back-to=X+lead/2" : " back-to=X-lead/4");
    return runScenario(os.str(), cfg, [lead, m, undo, k](SchedRig& rig, Run& run) {
        rig.seek(sched::kNow, alignedSec(1.0));
        rig.runFor(sec(11.5));
        const std::int64_t a = rig.outCursor();
        const std::int64_t x = rig.map().at(a).t + static_cast<std::int64_t>(k) * 1024; // 写方在定位生效点上的位置
        markNow(rig, run, "seek1");
        run.val["s1"] = x + kRing - lead + m;
        run.val["s2"] = undo ? x + lead / 2 : x - lead / 4;
        rig.seek(sched::kNow, run.val["s1"], k);
        const int h = k / 2; // 写方 Δ/2 之后再定位一次
        rig.runCycles(h);
        markNow(rig, run, "seek2");
        rig.seek(sched::kNow, run.val["s2"], k);
        rig.runFor(sec(1.5));
    });
}

// 读写目标不一致的判据:Output 报 S+ε 的那一块,[S+ε, S+ε+n) 不全是本代写过的位置(ε < 0 时
// [S+ε, S) 本代没写,ε > 0 时 [S+n, S+ε+n) 写方还没写到)。read() 整块要么交出要么不交 —— I1 安全的
// 读方在这一块只能交出空(Absent)。交出东西(哪怕按总线时间判成 Present)就是把不属于该位置的环槽
// 当新数据读了出来。其余帧照常不许 Wrong。
bool mismatchSafe(const Run& r, int lane)
{
    const sched::FrameVerdict* f = frameAt(r, lane, r.mark.at("seek"));
    return f != nullptr && f->verdict == Verdict::Absent && tally(r, lane).wrong == 0;
}

Run runMismatch(std::int64_t eps, std::int64_t lead)
{
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    if (lead > 0)
    {
        makePrefetch(cfg, 1, lead);
        makePrefetch(cfg, 2, lead);
    }
    std::ostringstream os;
    os << "LS-13 mismatch lead=" << lead << " eps=" << eps;
    return runScenario(os.str(), cfg, [eps](SchedRig& rig, Run& run) {
        rig.seek(sched::kNow, alignedSec(1.0));
        rig.runFor(sec(11.5));
        const std::int64_t s = alignedSec(20.0);
        sched::Quirk q;
        q.reported = {s + eps};
        markNow(rig, run, "seek");
        rig.seek(sched::kNow, s);
        rig.quirk(SchedRig::Target::Output, q);
        rig.runFor(sec(1.5));
    });
}

// 不核幅度:同一轨 mono 与 stereo 两种布局在 SCVB 混音里的增益本来就不同(单声道等功率声像 vs 双声道
// 声像),仪器按段取幅度中位数做参考(presence_meter.h「不覆盖的」第三条),一段里两种布局各占一部分时
// 少数那部分会被判成幅度不符 —— 那不是错读。本格要抓的是错读(相关 < 0.5 判 Wrong),与幅度无关。
presence::Thresholds geometryThresholds()
{
    presence::Thresholds th;
    th.ampTol = -1.0;
    return th;
}

constexpr std::int64_t kGeoLoopLen = 576000; // 12 s

Run runGeometry()
{
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    return runScenario(
        "LS-13 geometry mono<->stereo mid-cycle", cfg,
        [](SchedRig& rig, Run& run) {
            rig.seek(sched::kNow, kLs4LoopB);
            rig.cycle(kLs4LoopB, kLs4LoopB + kGeoLoopLen);
            rig.runFor(kGeoLoopLen + sec(0.1));
            rig.setPace(1.0); // 25 Hz 换绑是墙钟量:旧快照窗口按实时节拍才是真实宽度
            rig.runFor(sec(0.2));
            markNow(rig, run, "toStereo");
            run.val["tStereo"] = rig.map().at(rig.outCursor()).t;
            rig.geometryRewrite(1, true);
            rig.runFor(sec(0.5));
            markNow(rig, run, "toMono");
            rig.geometryRewrite(1, false);
            rig.runFor(sec(1.0));
        },
        geometryThresholds());
}

struct Ls13Family
{
    std::vector<Ls13Cell> nearRing;
    std::vector<Ls13Cell> twoSeeks;
    std::vector<Ls13Cell> mismatch;
    Ls13Cell geometry;
};

const Ls13Family& ls13()
{
    static const Ls13Family fam = [] {
        Ls13Family f;
        for (const std::int64_t lead : {4096, 48000})
        {
            f.nearRing.push_back(Ls13Cell{"near-ring back R-lead", false, runNearRing(lead, kRing - lead, true)});
            f.nearRing.push_back(Ls13Cell{"near-ring back R-lead/2", false, runNearRing(lead, kRing - lead / 2, true)});
            f.nearRing.push_back(Ls13Cell{"near-ring fwd R-lead", false, runNearRing(lead, kRing - lead, false)});
        }
        // m = Δ/4、Δ/2:读方在旧位置上读到的那几块整块都换成了下一圈的数据(反相,判 Wrong)。m = Δ/8 时
        // 被换掉的只有半块,那一帧判成 Partial —— 仪器按帧判定的粒度够不着,不放进来(PR 里如实写)。
        for (const std::int64_t m : {1024, 2048})
        {
            for (const bool undo : {true, false})
            {
                f.twoSeeks.push_back(Ls13Cell{"two-seeks", true, runTwoSeeks(4096, m, undo)});
            }
        }
        for (const std::int64_t eps : {-4096, -1868, -179, 179, 1868})
        {
            f.mismatch.push_back(Ls13Cell{"mismatch sync", eps < 0, runMismatch(eps, 0)});
        }
        // 写方领先 4096:定位冲刷让预取轨与读方在同一周期跳变(本台没有在途旧块),领先挡不住 ——
        // A-3 读方层面「领先时读方锚在旧位置、反而挡住了」那一支对应的是 k >= 1 个在途旧块。
        for (const std::int64_t eps : {-4096, -1868})
        {
            f.mismatch.push_back(Ls13Cell{"mismatch lead", true, runMismatch(eps, 4096)});
        }
        f.geometry = Ls13Cell{"geometry", true, runGeometry()};
        return f;
    }();
    return fam;
}

int wrongAll(const Run& r)
{
    int w = 0;
    for (int lane = 0; lane < r.lanes; ++lane)
    {
        w += tally(r, lane).wrong;
    }
    return w;
}

std::string wrongByLane(const Run& r)
{
    std::ostringstream os;
    for (int lane = 0; lane < r.lanes; ++lane)
    {
        os << " l" << lane << "[" << str(tally(r, lane)) << "]";
    }
    return os.str();
}

// ===========================================================================
// LS-14 持续先算 Output / 读方偏移超前(H3)
// ===========================================================================
//
// 3 条 live,pace=1。条件在一次定位的同一周期开始 —— 定位让各轨换代、读方 primed_ 清零,于是条件
// 「从这一代一开始就成立」:读方永远领先写头、永远 primed 不了、失败一律不计失准(H3 的形状)。
// 条件持续 3 s 后撤掉,再放 2 s。
//   (a) outputFirst:Output 先于各 Input 处理(N2 的持续版);
//   (b) readerOffset 4096:Output 报给插件的位置比总线超前 4096(Aux 位置没做延迟补偿一类)。
// 另有 (c) 不经定位、播放中途才开始 outputFirst:读方此前已 primed,第二块起就计失准 —— 这是 A-6 之前
// 也「会报」的那一半,但失准把它踢出注入集、1 s 后「无新缺口」就撤下横幅,随即又亮(断续)。
// [A-6] 修复后:(a)(b) 持续读不到超过 200 ms 宽限即计失准;三格的告警都要求本轨读到过数据才撤下,
// 条件持续期间不再断续(c 格从「只表征」改成普通判据用例)。告警期间本轨被判持续读不到、踢出注入集(#459 起
// 告警之后再确认 kMisalignExcludeConfirmMs 才踢:这段时间里一块都没读到、读方又计过至少两笔缺口),约 1 s 一次放回又踢出,
// 所以三格撤掉条件之后的恢复都要等最多一个 1 s 失准窗。
struct Ls14Cell
{
    std::string label;
    bool atGenerationStart = true;
    Run run;
};

constexpr double kLs14CondS = 3.0;

Run runLs14(const std::string& label, sched::GraphViolationKind kind, bool withSeek)
{
    return runScenario("LS-14 " + label, lanesCfg(3, 1.0), [kind, withSeek](SchedRig& rig, Run& run) {
        rig.runFor(sec(0.5));
        markNow(rig, run, "on");
        if (withSeek)
        {
            rig.seek(sched::kNow, alignedSec(30.0));
        }
        rig.violateGraphOrder(
            sched::GraphViolation{kind, -1, kind == sched::GraphViolationKind::ReaderOffset ? 4096 : 0, true});
        rig.runFor(sec(kLs14CondS));
        markNow(rig, run, "off");
        rig.violateGraphOrder(sched::GraphViolation{});
        rig.runFor(sec(2.0));
    });
}

const std::vector<Ls14Cell>& ls14Cells()
{
    static const std::vector<Ls14Cell> cells = [] {
        std::vector<Ls14Cell> out;
        out.push_back(Ls14Cell{"outputFirst from a seek", true,
                               runLs14("outputFirst from a seek", sched::GraphViolationKind::OutputFirst, true)});
        out.push_back(
            Ls14Cell{"readerOffset=4096 from a seek", true,
                     runLs14("readerOffset=4096 from a seek", sched::GraphViolationKind::ReaderOffset, true)});
        out.push_back(Ls14Cell{"outputFirst mid-stream", false,
                               runLs14("outputFirst mid-stream", sched::GraphViolationKind::OutputFirst, false)});
        return out;
    }();
    return cells;
}

// 告警时序(按 [M] 拍的墙钟):条件开始后第一次 misalign>0 的延迟、告警亮起后条件持续期间熄灭的拍数、
// 条件撤掉后告警撤下的延迟。-1 = 没发生。
struct AlarmTiming
{
    double onsetMs = -1.0;
    int flickerBeats = 0;
    int beatsDuring = 0;
    double clearMs = -1.0;
};

AlarmTiming alarmTiming(const Run& r, int lane)
{
    AlarmTiming a;
    const double on = r.wall.at("on");
    const double off = r.wall.at("off");
    bool lit = false;
    for (const sched::MBeat& b : r.beats)
    {
        const bool alarm = b.lanes[static_cast<std::size_t>(lane)].misalign > 0;
        if (b.wallMs >= on && b.wallMs < off)
        {
            ++a.beatsDuring;
            if (alarm && !lit)
            {
                lit = true;
                a.onsetMs = a.onsetMs < 0.0 ? b.wallMs - on : a.onsetMs;
            }
            else if (!alarm && lit)
            {
                ++a.flickerBeats;
            }
        }
        else if (b.wallMs >= off && a.clearMs < 0.0 && !alarm)
        {
            a.clearMs = b.wallMs - off;
        }
    }
    return a;
}

std::string str(const AlarmTiming& a)
{
    std::ostringstream os;
    os << "onset " << a.onsetMs << " ms, flicker " << a.flickerBeats << "/" << a.beatsDuring << " beats, clear "
       << a.clearMs << " ms";
    return os.str();
}

// ===========================================================================
// LS-16 宿主在 Output 自己的位置上重算预取轨(Output 的时间线不跳)
// ===========================================================================
//
// lane 0 live;lane 1、2 预取(块长 1024)提前 L。交接走完后先放 1 s(不做开场定位),然后**定位到 Output 下一块
// 正要报的那个位置**:Output 的时间线连续,读方代号不变(读方没跳);预取轨照样被冲刷回 Output 游标、从这里重新渲染到
// C_O + L + b_out —— 写方单独往回跳了一个提前量、换了一代。真实宿主上的对应:播放中宿主把某条预取轨已经算好的
// 音频作废、从当前播放位置重算(例如编辑了还没播到的 region),或者定位到恰好就是当前播放的位置。
// 读方手里只有 epoch 与写头:换代后第一次看到的写头正好比上一代最后观测到的头多一个步长。A-13 之前「远超一步」暂定
// 要求严格大于,这一下不成立,要等写头再动一次确认后按保守规则锚在那时的写头上;上一代窗只接到上一代最后观测到的头,
// 中间 [上一代最后观测到的头, 确认时的写头) 这两块(2 × 1024)两个窗都不认。A-13 把「正好多一步」也纳进暂定(锚在
// 这个头上,写头第一次动时按上一代最小步长复核,见 ShmRingMixSource 头注 R5),只剩 [上一代最后观测到的头, 这个头)
// 那一块读方证明不了 —— 数据其实就在环里(环 oracle 全可读),是读方信息上分不出「写方往回重算」与「写方往前跳了
// 不到一步」(后者那一段是上一圈的旧数据),只能不读(与 LS-12 领先轨句首同一条裁定:至多一个写方块)。
// M-inv-lsdrop 在 mac CI 上查到的那一族偶发红就是这个形状:开场定位碰巧落在脚本起点上(见 runScenario 头注),
// LS-1 / LS-2 / LS-4 的开场于是变成了这里的「原地重算」。
// 这一下定位是脚本里第一个定位、而它之前已经跑过周期:runScenario 的开场定位守卫不碰它(守卫只管第一个周期之前
// 的定位),这一格同时钉住了这一点。
// 判据分两条:前提用例钉场景与安全面(Output 不跳、预取轨确实原地重算、oracle 全可读、不错音、live 轨不丢、预取轨
// 至多丢一块、不误报);判据用例按 LS-12 领先轨句首已裁定的「至多丢一个写方块」判(A-13 起是普通用例,修前丢两块时
// 打着 [!shouldfail])。
struct Ls16Cell
{
    std::int64_t lead = 0;
    Run run;
};

const std::vector<Ls16Cell>& ls16Cells()
{
    static const std::vector<Ls16Cell> cells = [] {
        std::vector<Ls16Cell> out;
        for (const std::int64_t lead : {4096, 48000})
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            makePrefetch(cfg, 1, lead);
            makePrefetch(cfg, 2, lead);
            std::ostringstream os;
            os << "LS-16 lead=" << lead;
            out.push_back(Ls16Cell{lead, runScenario(os.str(), cfg, [](SchedRig& rig, Run& run) {
                                       rig.runFor(alignedSec(1.0));
                                       markNow(rig, run, "reloc");
                                       run.val["relocT"] = rig.outReportedNow();
                                       rig.seek(sched::kNow, rig.outReportedNow());
                                       rig.runFor(sec(1.5));
                                   })});
        }
        return out;
    }();
    return cells;
}

// c0 之后 Output 总线时间线的不连续处(相邻两块 tBus 不接续)个数,从相对游标 rel0 起数。
int outputDiscontinuities(const Run& r, std::int64_t rel0)
{
    int n = 0;
    for (std::size_t i = 1; i < r.outBlocks.size(); ++i)
    {
        const sched::OutBlock& a = r.outBlocks[i - 1];
        const sched::OutBlock& b = r.outBlocks[i];
        if (a.cursor - r.c0 >= rel0 && b.tBus != a.tBus + a.n)
        {
            ++n;
        }
    }
    return n;
}

// ===========================================================================
// LS-15 停走带 / 起播 + 写方领先(E2 的边界)
// ===========================================================================
//
// lane 0 live,lane 1、2 预取提前 8192;pace=1。放 1.3 s → 停走带 D(宿主照常调用各实例,报 isPlaying
// = false、位置冻结)→ 原地起播 → 放 2 s。D = 0.25 s(不到 500 ms 停滞门限)与 2 s(跨过门限:写头
// 冻结 ⇒ suspended ⇒ 该轨退出 connected_mask)。A-8 改「挂起 ≠ 掉线」只在走带**在跑**时生效,
// 停走带沿用 500 ms 规则 —— 这里钉住现行行为,A-8 之后必须不变。
struct Ls15Cell
{
    double stopS = 0.0;
    Run run;
};

const std::vector<Ls15Cell>& ls15Cells()
{
    static const std::vector<Ls15Cell> cells = [] {
        std::vector<Ls15Cell> out;
        for (const double d : {0.25, 2.0})
        {
            sched::SchedCfg cfg = lanesCfg(3, kFastPace);
            makePrefetch(cfg, 1, 8192);
            makePrefetch(cfg, 2, 8192);
            std::ostringstream os;
            os << "LS-15 stop=" << d << "s";
            out.push_back(Ls15Cell{d, runScenario(os.str(), cfg, [d](SchedRig& rig, Run& run) {
                                       rig.seek(sched::kNow, alignedSec(2.0));
                                       rig.runFor(sec(1.0));
                                       rig.setPace(1.0);
                                       sampleInputs(rig, run, 2 * 1024, rig.outCursor() - run.c0 + sec(0.3 + d + 2.0));
                                       rig.runFor(sec(0.3));
                                       markNow(rig, run, "stop");
                                       rig.stop();
                                       rig.runFor(sec(d));
                                       markNow(rig, run, "start");
                                       rig.start();
                                       rig.runFor(sec(2.0));
                                   })});
        }
        return out;
    }();
    return cells;
}

// Input 采样里,相对游标 [rel0, rel1) 内该轨 maskBit 为 0 的采样数 / 采样总数。
std::pair<int, int> maskOffSamples(const Run& r, int lane, std::int64_t rel0, std::int64_t rel1)
{
    int off = 0;
    int total = 0;
    for (const InputSample& s : r.inputs)
    {
        if (s.rel >= rel0 && s.rel < rel1)
        {
            ++total;
            off += s.maskBit[static_cast<std::size_t>(lane)] == 0 ? 1 : 0;
        }
    }
    return {off, total};
}

std::pair<int, int> passthroughSamples(const Run& r, int lane, std::int64_t rel0, std::int64_t rel1)
{
    int on = 0;
    int total = 0;
    for (const InputSample& s : r.inputs)
    {
        if (s.rel >= rel0 && s.rel < rel1)
        {
            ++total;
            on += s.passthrough[static_cast<std::size_t>(lane)] != 0 ? 1 : 0;
        }
    }
    return {on, total};
}

// ===========================================================================
// E2 旁路(A-8,用户裁定 U3(b)-ii)
// ===========================================================================
//
// 宿主旁路一条 Input(不调用它、把它的源信号原样送进总线 —— JUCE 默认的 processBlockBypassed 就是直通):
// 写头冻结、心跳照常。A-8 起走带在跑时它保持在线、保持注入(挂起 ≠ 掉线)。pace=1(500 ms 停滞门限是墙钟量)。
// 放 1 s → 旁路 3 s → 解除旁路 2 s。
//   · solo:只有这一条轨 —— 注入轨全部停滞,而总线输入里有它旁路出来的原声 ⇒ Output 经 80 ms 交叉回到原声
//     (修前:500 ms 后掉线、总线直通,听感相同);解除旁路后接回混音。80 ms 交叉的样本级形状由
//     test_host_harness.cpp 的「HOST A-8 U3(b)-ii」钉。
//   · 3 轨里旁路 lane 1:只有它停滞 ⇒ Output 照常替换总线,它退出混音(缺席),总线不回原声。
// 两格都 REQUIRE 墙钟跨得过门限;判据只看旁路段与解除之后。
Run runBypass(bool solo)
{
    const sched::SchedCfg cfg = lanesCfg(solo ? 1 : 3, 1.0);
    const int lane = solo ? 0 : 1;
    return runScenario(solo ? "E2 bypass solo" : "E2 bypass lane 1 of 3", cfg, [lane](SchedRig& rig, Run& run) {
        sampleInputs(rig, run, 2 * 1024, sec(6.0));
        rig.runFor(sec(1.0));
        markNow(rig, run, "bypass");
        rig.bypassInput(lane, true);
        rig.runFor(sec(3.0));
        markNow(rig, run, "unbypass");
        rig.bypassInput(lane, false);
        rig.runFor(sec(2.0));
    });
}

const Run& bypassSolo()
{
    static const Run r = runBypass(true);
    return r;
}

const Run& bypassOneOfThree()
{
    static const Run r = runBypass(false);
    return r;
}

// [M] 拍里该轨报 suspended 的拍数(相对游标窗)。
int suspendedBeats(const Run& r, int lane, std::int64_t rel0, std::int64_t rel1)
{
    int n = 0;
    for (const sched::MBeat& b : r.beats)
    {
        const std::int64_t rel = b.outCursor - r.c0;
        n += (rel >= rel0 && rel < rel1 && b.lanes[static_cast<std::size_t>(lane)].suspended) ? 1 : 0;
    }
    return n;
}

// 旁路格的共同前提:交接走完、旁路前该轨在场、旁路段宿主一块都没调用它、墙钟跨得过 500 ms 门限。
void requireBypassScenario(const Run& r, int lane)
{
    INFO(r.name);
    REQUIRE(r.settled);
    const std::int64_t b = r.mark.at("bypass");
    const std::int64_t u = r.mark.at("unbypass");
    REQUIRE(r.wall.at("unbypass") - r.wall.at("bypass") >= 2400.0);
    const Tally before = tally(r, lane, b - sec(0.5), b);
    REQUIRE(before.total >= 20);
    REQUIRE(before.mixPresent == before.total);
    REQUIRE(countLaneReason(r, lane, sched::CallReason::Bypassed, b, u) > 100);
    REQUIRE(countLaneReason(r, lane, sched::CallReason::Called, b, u) == 0);
    REQUIRE(countLaneReason(r, lane, sched::CallReason::Called, u, kBig) > 50);
    REQUIRE(r.inputs.size() >= 50u);
}

// [A-14] 该轨被开场定位冲刷之后、从时间线位置 t 重新渲染的第一块(游标 = 脚本起点 c0),按 InputProcessor 的规则是不是一次
// 换代:报的位置不接着它前一个被调用的块(writerExpectedNext 同一条规则)。找不到这一块返回 false。
bool writerJumpedAtRerender(const Run& r, int lane, std::int64_t t)
{
    const sched::LaneBlock* prev = nullptr;
    for (const sched::LaneBlock& b : r.laneLogs[static_cast<std::size_t>(lane)])
    {
        if (b.reason != sched::CallReason::Called)
        {
            continue;
        }
        if (b.cursor == r.c0 && b.tReported == t)
        {
            return prev != nullptr && prev->tReported + prev->n != b.tReported;
        }
        prev = &b;
    }
    return false;
}

} // namespace

// ###########################################################################
// 用例
// ###########################################################################

TEST_CASE("SCHED scenarios scaffold: a lane read one ring lap stale is judged Wrong inside the host target",
          "[.][sched]")
{
    constexpr int kFrames = 16;
    const std::int64_t len = kFrames * static_cast<std::int64_t>(presence::kFrame);
    const std::int64_t t0 = 2 * presence::kRingR;

    std::vector<float> left(static_cast<std::size_t>(len), 0.0f);
    std::vector<float> right(static_cast<std::size_t>(len), 0.0f);
    // lane 0 正常;lane 1 的内容来自时间线 t - R(环里上一圈留下的旧数据)。
    presence::addLane(0, t0, left.data(), len, 0.7);
    presence::addLane(0, t0, right.data(), len, 0.7);
    presence::addLane(1, t0 - presence::kRingR, left.data(), len, 0.7);
    presence::addLane(1, t0 - presence::kRingR, right.data(), len, 0.7);

    const presence::CombReport rep = presence::analyze(presence::Span{left.data(), right.data(), t0, len}, {0, 1});
    REQUIRE(rep.lanes.size() == 2u);
    REQUIRE(rep.frameStarts.size() == static_cast<std::size_t>(kFrames));
    CHECK(rep.lanes[0].count(presence::Verdict::Present) == kFrames);
    CHECK(rep.lanes[1].count(presence::Verdict::Wrong) == kFrames);
}

// [M-inv-lsdrop] runScenario 的开场定位守卫(见其头注)。交接走完后先把时间线放到「再跑 0.1 s 正好落在开场定位
// 目标上」的地方(preRollFrom),确定地造出 mac CI 上偶发的那种重合;守卫要把开场定位变回一次真定位,判据与
// LS-1 lead=4096 bout=1024 同一套(理想调度差分不丢帧、不错音)。没有守卫时这一格红在 `d.lost == 0`(预取轨丢 2 帧)。
// 脚本在开场定位之前先记一个标记、采一次 Input:守卫多跑一块之后,它们的相对游标要跟着 c0 平移到 -1024。
TEST_CASE("SCHED scenarios scaffold: an opening seek that lands on the script start position is still a real "
          "transport jump for the Output",
          "[.][sched]")
{
    const std::int64_t s0 = alignedSec(2.0);
    const std::int64_t preRoll = ((sec(0.1) + 1023) / 1024) * 1024; // runFor(0.1 s) 按整块走(块长 1024)
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 1, 4096);
    makePrefetch(cfg, 2, 4096);
    const Run run = runScenario(
        "scaffold opening seek on the start position", cfg,
        [s0](SchedRig& rig, Run& run) {
            markNow(rig, run, "beforeSeek");
            sampleInputs(rig, run, 8 * 1024, sec(1.0));
            rig.seek(sched::kNow, s0);
            rig.runFor(sec(2.0));
        },
        presence::Thresholds{}, s0 - preRoll);
    REQUIRE(run.settled);
    REQUIRE(run.tAtScript == s0); // 重合确实造出来了(这一条与守卫无关)
    const Run& ideal = ls1IdealFor(1024);
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Tally t = tally(run, lane);
        REQUIRE(t.total >= 90);
        const Diff d = diffVsIdeal(ideal, lane, run, lane);
        CHECK(d.unmatched == 0);
        CHECK(d.lost == 0);
        CHECK(t.wrong == 0);
    }
    CHECK(run.openingNudged == 1);
    CHECK(run.openingNoop == 1); // 撞上的是 Output 那一条
    CHECK(run.mark.at("beforeSeek") == -1024);
    REQUIRE(!run.inputs.empty());
    CHECK(run.inputs.front().rel == -1024);
    WARN(run.name << ": tAtScript " << run.tAtScript << " nudged " << run.openingNudged << " beforeSeek "
                  << run.mark.at("beforeSeek") << " firstInput " << run.inputs.front().rel << " | lane1 "
                  << str(tally(run, 1)) << " non-mix l1" << describeNonMix(run, 1));
}

// 同上,开场定位带一个在途旧块(seek(kNow, s0, 1)):Output 先放完旧块才换位置,空操作的条件是「旧块之后那一块
// 报的位置 == 目标」。脚本起点放在目标前一块上,造出这种重合;守卫按生效游标判,照样把它变回真定位。旧块那一段
// 与理想调度对不上游标,这里按逐帧在场判(全程 Mix 在场、不错音)。
TEST_CASE("SCHED scenarios scaffold: an opening seek with a stale Output block that lands on the position after it "
          "is still a real transport jump for the Output",
          "[.][sched]")
{
    const std::int64_t s0 = alignedSec(2.0);
    const std::int64_t preRoll = ((sec(0.1) + 1023) / 1024) * 1024;
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 1, 4096);
    makePrefetch(cfg, 2, 4096);
    const Run run = runScenario(
        "scaffold opening seek with a stale block", cfg,
        [s0](SchedRig& rig, Run&) {
            rig.seek(sched::kNow, s0, 1);
            rig.runFor(sec(2.0));
        },
        presence::Thresholds{}, s0 - preRoll - 1024);
    REQUIRE(run.settled);
    REQUIRE(run.tAtScript == s0 - 1024); // 旧块之后那一块正好是目标(与守卫无关)
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Tally t = tally(run, lane);
        REQUIRE(t.total >= 90);
        CHECK(t.mixPresent == t.total);
        CHECK(t.wrong == 0);
    }
    CHECK(run.openingNudged == 1);
    CHECK(run.openingNoop == 1);
    WARN(run.name << ": tAtScript " << run.tAtScript << " nudged " << run.openingNudged << " | lane1 "
                  << str(tally(run, 1)) << " non-mix l1" << describeNonMix(run, 1));
}

// [A-14] 开场定位守卫的第二条判别(见 runScenario 头注):开场定位目标正好是预取轨写方下一块要写的位置。Windows CI 上
// LS-4 lead=48000 loop=12s 第 0 圈两条预取轨各丢 47 帧就是这一形(A-13 附带调查;本机仿 mac 泵复现时,脚本起点 96256
// 次次丢)。这里用 preRollFrom 把脚本起点放在「预取轨写方下一块 = 开场定位目标」上(脚本起点 96256、目标 144384,
// 与那一次逐数相同),确定地造出重合,不靠计时器。守卫要先多跑一块,让写方往回跳一块、换代;LS-4 那一格的判据(每圈至多丢一
// 帧、不错音,环里确实有数据)照样成立。没有这条判别时红在 `openingNoop == 2`、`openingNudged == 1`、两条预取轨的
// `writerJumpedAtRerender`,以及第 0 圈的 `d.lost <= 1`(两条预取轨各丢约 47 帧)。读方层面的同一形状与产品层面的证据见
// test_mix_source [a14]。
TEST_CASE("SCHED scenarios scaffold: an opening seek that lands on the prefetched writers' next block is still a real "
          "jump for those writers (LS-4 lead=48000 loop=12s does not degrade)",
          "[.][sched]")
{
    constexpr std::int64_t kLead = 48000;
    const std::int64_t len = sec(12.0);
    const int laps = ls4Laps(len);
    const std::int64_t preRoll = ((sec(0.1) + 1023) / 1024) * 1024; // runFor(0.1 s) 按整块走(块长 1024)
    // 稳态时预取轨写方的下一块领先 Output 的下一块 ceil(L / 1024) 块:每个周期开头推到「Output 游标 + L + b_out」之上,
    // 整块推。
    const std::int64_t writerAhead = ((kLead + 1023) / 1024) * 1024;
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    makePrefetch(cfg, 1, kLead);
    makePrefetch(cfg, 2, kLead);
    const Run run = runScenario(
        "scaffold opening seek on the prefetched writers' next block", cfg,
        [len, laps](SchedRig& rig, Run& run) {
            for (int lane : {1, 2})
            {
                run.val["writerNext" + std::to_string(lane)] = writerExpectedNext(rig, lane);
            }
            rig.seek(sched::kNow, kLs4LoopB);
            rig.cycle(kLs4LoopB, kLs4LoopB + len);
            rig.runFor(static_cast<std::int64_t>(laps) * len);
        },
        presence::Thresholds{}, kLs4LoopB - writerAhead - preRoll);
    REQUIRE(run.settled);
    // 重合确实造出来了(与守卫无关):开场定位对 Output 是真跳变,对两条预取轨的写方却是空操作。
    REQUIRE(run.tAtScript == kLs4LoopB - writerAhead); // 96256
    for (int lane : {1, 2})
    {
        REQUIRE(run.val.at("writerNext" + std::to_string(lane)) == kLs4LoopB);
    }
    // 守卫按写方那一条命中,多跑了一块;之后两条预取轨冲刷后重新渲染的第一块确实换代。
    CHECK(run.openingNoop == 2);
    CHECK(run.openingNudged == 1);
    for (int lane : {1, 2})
    {
        INFO("lane " << lane);
        CHECK(writerJumpedAtRerender(run, lane, kLs4LoopB));
    }
    // 场景不退化:LS-4 lead=48000 loop=12s 同一套判据。
    const Run& ideal = ls4IdealFor(len);
    const std::vector<sched::Range> lapRanges = lapsOf(run);
    REQUIRE(static_cast<int>(lapRanges.size()) == laps);
    const Oracle o = ringOracle(run);
    REQUIRE(o.supported);
    std::ostringstream os;
    os << run.name << ": tAtScript " << run.tAtScript << " noop " << run.openingNoop << " nudged " << run.openingNudged;
    for (std::size_t li = 0; li < lapRanges.size(); ++li)
    {
        const sched::Range& lap = lapRanges[li];
        for (int lane : {1, 2})
        {
            INFO("lane " << lane << " lap " << li << " [" << lap.begin << "," << lap.end << ")");
            // 环可用性:Output 读的那一刻环里写着本位置的有声数据(除换圈处至多一帧)—— 丢的帧只能怪读方。
            const std::pair<int, int> av = oracleFrames(run, o, lane, lap.begin, lap.end);
            REQUIRE(av.second >= 90);
            REQUIRE(av.first >= av.second - 1);
            const Diff d = diffVsIdeal(ideal, lane, run, lane, lap.begin, lap.end);
            REQUIRE(d.unmatched == 0);
            CHECK(d.lost <= 1);
            CHECK(d.wrong == 0);
            os << " | lap" << li << " lane" << lane << " " << str(d) << " oracle " << av.first << "/" << av.second;
        }
    }
    const Diff ctl = diffVsIdeal(ideal, 0, run, 0);
    CHECK(ctl.lost == 0); // 对照轨(live)全在场
    WARN(os.str() << " | lane0 " << str(ctl) << " | maxMisalign " << maxMisalignAll(run));
}

// [A-14] 同上,但预取块长(1024)大于 Output 块长(256):写方每 4 个 Output 周期才往前写一块,多跑一个周期之后它的下一块还是
// 定位目标(仍是空操作),守卫要接着跑,直到它往前写了为止。形状取 LS-1 lead=4096 bout=256 那一格,判据也与它相同(理想调度差
// 分不丢帧、不错音)。只多跑一个周期时红在 `openingNudged == 2` 与两条预取轨的 `writerJumpedAtRerender`。
TEST_CASE("SCHED scenarios scaffold: with prefetch blocks longer than the Output block the guard keeps running "
          "until the opening seek is a real jump for the prefetched writers",
          "[.][sched]")
{
    const std::int64_t s0 = alignedSec(2.0);
    const std::int64_t preRoll = ((sec(0.1) + 255) / 256) * 256; // runFor(0.1 s) 按整块走(块长 256)
    // 交接走完后定位到 preRollFrom、Output 又跑了 k = preRoll / 256 块:预取轨写方(提前 4096、块长 1024,
    // 每个周期开头推到「Output 游标 + 4096 + 256」之上,整块推)此时下一块领先 Output 的下一块 4096 + 1024·ceil(k / 4) −
    // 256·k。
    const std::int64_t k = preRoll / 256;
    const std::int64_t writerAhead = 4096 + 1024 * ((k + 3) / 4) - 256 * k;
    sched::SchedCfg cfg = lanesCfg(3, kFastPace);
    cfg.outBlock = 256;
    makePrefetch(cfg, 1, 4096);
    makePrefetch(cfg, 2, 4096);
    const Run run = runScenario(
        "scaffold opening seek on the prefetched writers' next block bout=256", cfg,
        [s0](SchedRig& rig, Run& run) {
            for (int lane : {1, 2})
            {
                run.val["writerNext" + std::to_string(lane)] = writerExpectedNext(rig, lane);
            }
            rig.seek(sched::kNow, s0);
            rig.runFor(sec(2.0));
        },
        presence::Thresholds{}, s0 - writerAhead - preRoll);
    REQUIRE(run.settled);
    REQUIRE(run.tAtScript == s0 - writerAhead); // 重合确实造出来了(与守卫无关)
    for (int lane : {1, 2})
    {
        REQUIRE(run.val.at("writerNext" + std::to_string(lane)) == s0);
    }
    CHECK(run.openingNoop == 2);
    CHECK(run.openingNudged == 2); // 多跑一个周期写方还停在 s0 上,第二个周期才往前写
    for (int lane : {1, 2})
    {
        INFO("lane " << lane);
        CHECK(writerJumpedAtRerender(run, lane, s0));
    }
    const Run& ideal = ls1IdealFor(256);
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Tally t = tally(run, lane);
        REQUIRE(t.total >= 90);
        const Diff d = diffVsIdeal(ideal, lane, run, lane);
        CHECK(d.unmatched == 0);
        CHECK(d.lost == 0);
        CHECK(t.wrong == 0);
    }
    WARN(run.name << ": tAtScript " << run.tAtScript << " noop " << run.openingNoop << " nudged " << run.openingNudged
                  << " | lane1 " << str(tally(run, 1)) << " non-mix l1" << describeNonMix(run, 1));
}

// ---------------------------------------------------------------------------
// LS-1
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-1: steady leads L in {0,1024,4096,16384} x Output blocks {64,256,1024} stay fully present",
          "[.][sched]")
{
    const std::vector<Ls1Cell>& cells = ls1Cells();
    REQUIRE(cells.size() == 12u);
    // 理想调度全在场 —— 差分的分母可信。
    for (const Run& ideal : ls1Ideal())
    {
        INFO(ideal.name);
        REQUIRE(ideal.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            const Tally t = tally(ideal, lane);
            REQUIRE(t.total >= 45);
            REQUIRE(t.wrong == 0);
            REQUIRE(t.mixPresent == t.total);
        }
        WARN(ideal.name << ": lane0 " << str(tally(ideal, 0)) << " non-mix l0" << describeNonMix(ideal, 0));
    }
    for (const Ls1Cell& c : cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const Run& ideal = ls1IdealFor(c.outBlock);
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const Tally t = tally(c.run, lane);
            REQUIRE(t.total >= (c.outBlock == 64 ? 45 : 90));
            const Diff d = diffVsIdeal(ideal, lane, c.run, lane);
            CHECK(d.unmatched == 0);
            CHECK(d.lost == 0);
            CHECK(t.wrong == 0);
        }
        CHECK(maxMisalignAll(c.run) == 0);
        CHECK(c.run.inv.undeclared == 0);
        WARN(c.run.name << ": lane1 " << str(tally(c.run, 1)) << " misalign " << maxMisalignAll(c.run) << " nudged "
                        << c.run.openingNudged << " | non-mix l0" << describeNonMix(c.run, 0) << " l1"
                        << describeNonMix(c.run, 1));
    }
}

// ---------------------------------------------------------------------------
// LS-2
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-2: a start burst of the prefetched lanes neither raises misalign nor leaves the bus silent",
          "[.][sched]")
{
    for (const Ls2Cell& c : ls2Cells())
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t start = c.run.mark.at("start");
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const Tally before = tally(c.run, lane, 0, c.run.mark.at("stop"));
            const Tally after = tally(c.run, lane, start, kBig);
            REQUIRE(before.total >= 40);
            REQUIRE(after.total >= 85);
            CHECK(before.mixPresent == before.total);
            // live 的轨起播第一帧起就在场;预取的轨最多缺第一帧(见上),第二帧起都在(不是全零)。
            const Tally rest = tally(c.run, lane, start + kF, kBig);
            CHECK(rest.mixPresent == rest.total);
            CHECK(after.mixPresent >= after.total - (lane == 0 ? 0 : 1));
            CHECK(after.wrong == 0);
        }
        CHECK(maxMisalignAll(c.run) == 0); // 突发不误报
        WARN(c.run.name << ": after start lane1 " << str(tally(c.run, 1, start, kBig)) << " misalign "
                        << maxMisalignAll(c.run) << " nudged " << c.run.openingNudged);
    }
}

// ---------------------------------------------------------------------------
// LS-3
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-3: smooth live/prefetch switches (rewind, drain) lose at most one frame each and read no stale "
          "audio",
          "[.][sched]")
{
    const Ls3Run& r = ls3Smooth();
    REQUIRE(r.ideal.settled);
    REQUIRE(r.tested.settled);
    REQUIRE(r.switches.size() == 5u);
    const std::int64_t w0 = r.switches.front() - sec(1.0);
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Diff d = diffVsIdeal(r.ideal, lane, r.tested, lane, w0, kBig);
        REQUIRE(d.idealPresent >= 250);
        CHECK(d.unmatched == 0);
        CHECK(d.wrong == 0);
        CHECK(d.lost <= (lane == 1 ? static_cast<int>(r.switches.size()) : 0));
        WARN("LS-3 smooth lane " << lane << ": " << str(d));
    }
    CHECK(maxMisalignAll(r.tested) == 0);
}

TEST_CASE("SCHED LS-3: jumping a lane's cursor ahead (host skips its render) reads no stale ring audio", "[.][sched]")
{
    const Ls3Run& r = ls3Jump();
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Diff d = diffVsIdeal(r.ideal, lane, r.tested, lane, r.switches.front() - sec(1.0), kBig, r.excused);
        CHECK(d.wrong == 0);
        CHECK(d.lost <= (lane == 1 ? static_cast<int>(r.switches.size()) : 0));
    }
}

TEST_CASE("SCHED LS-3: jumping a lane's cursor ahead (host skips its render) reads no stale ring audio - "
          "precondition",
          "[.][sched]")
{
    const Ls3Run& r = ls3Jump();
    REQUIRE(r.ideal.settled);
    REQUIRE(r.tested.settled);
    REQUIRE(r.switches.size() == 3u);
    REQUIRE(r.excused.size() == 2u);
    // 切换前 11.5 s 连放 > R:环里每个槽都写过上一圈的有声数据。
    REQUIRE(r.switches.front() >= kRing + 8192);
    // lane 1 在第一切之前确实被注入、在场(否则「错读旧槽」无从谈起)。
    const Tally before = tally(r.tested, 1, r.switches.front() - sec(1.0), r.switches.front());
    REQUIRE(before.total >= 40);
    REQUIRE(before.mixPresent == before.total);
    // 第一切确实让 lane 1 的游标往前跳了一个提前量(块日志里出现一处游标缺口)。
    bool sawJump = false;
    const std::vector<sched::LaneBlock>& log = r.tested.laneLogs[1];
    for (std::size_t i = 1; i < log.size(); ++i)
    {
        sawJump = sawJump || (log[i].cursor - (log[i - 1].cursor + log[i - 1].n) == 8192);
    }
    REQUIRE(sawJump);
    // 理想台在切换段全在场(差分的分母可信)。
    const Tally ideal = tally(r.ideal, 1, r.switches.front(), kBig);
    REQUIRE(ideal.total >= 130);
    REQUIRE(ideal.mixPresent == ideal.total);
    for (int lane = 0; lane < 3; ++lane)
    {
        const Diff d = diffVsIdeal(r.ideal, lane, r.tested, lane, r.switches.front() - sec(1.0), kBig, r.excused);
        WARN("LS-3 jump lane " << lane << ": " << str(d) << " | tested "
                               << str(tally(r.tested, lane, r.switches.front(), kBig)));
    }
}

// ---------------------------------------------------------------------------
// LS-4(H1)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-4 (H1): with Cycle and mixed leads every lap of a led lane loses at most one frame and reads no "
          "stale audio",
          "[.][sched]")
{
    for (const Ls4Cell& c : ls4().cells)
    {
        INFO(c.run.name);
        const Run& ideal = ls4IdealFor(c.loopLen);
        for (const sched::Range& lap : lapsOf(c.run))
        {
            for (int lane : {1, 2})
            {
                INFO("lane " << lane << " lap [" << lap.begin << "," << lap.end << ")");
                const Diff d = diffVsIdeal(ideal, lane, c.run, lane, lap.begin, lap.end);
                CHECK(d.lost <= 1);
                CHECK(d.wrong == 0);
            }
        }
    }
}

TEST_CASE("SCHED LS-4 (H1): with Cycle and mixed leads every lap of a led lane loses at most one frame and reads no "
          "stale audio - precondition",
          "[.][sched]")
{
    const Ls4Family& fam = ls4();
    REQUIRE(fam.ideal.size() == 3u);
    REQUIRE(fam.cells.size() == 9u);
    for (const Run& ideal : fam.ideal)
    {
        INFO(ideal.name);
        REQUIRE(ideal.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            const Tally t = tally(ideal, lane);
            REQUIRE(t.total >= 360);
            REQUIRE(t.mixPresent == t.total); // 理想调度每圈全在场:差分的分母可信
        }
    }
    for (const Ls4Cell& c : fam.cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::vector<sched::Range> laps = lapsOf(c.run);
        REQUIRE(static_cast<int>(laps.size()) == c.laps); // 圈确实回绕了 laps-1 次
        const Run& ideal = ls4IdealFor(c.loopLen);
        const Oracle o = ringOracle(c.run);
        REQUIRE(o.supported);
        std::ostringstream os;
        os << c.run.name << ":";
        for (int lane : {1, 2})
        {
            INFO("lane " << lane);
            // 写方确实比读方早约 Δ 跨过循环点(预取轨先回绕)。
            const sched::LaneBlock* wrap = laneFirstBackJump(c.run, lane);
            REQUIRE(wrap != nullptr);
            REQUIRE(wrap->tBus == kLs4LoopB);
            const std::int64_t outAtWrap = outRelAtSeq(c.run, wrap->seq);
            const std::int64_t leadObserved = laps[1].begin - outAtWrap;
            REQUIRE(leadObserved >= c.lead);
            REQUIRE(leadObserved <= c.lead + 2048);
            // 第 0 圈写方回绕之前那一段在场:轨确实注入、读方确实读得到这条轨。
            const Tally head = tally(c.run, lane, 0, outAtWrap);
            REQUIRE(head.total >= 30);
            REQUIRE(head.mixPresent == head.total);
            os << " lane" << lane << " leadObserved=" << leadObserved;
            for (std::size_t li = 0; li < laps.size(); ++li)
            {
                const sched::Range& lap = laps[li];
                INFO("lap " << li);
                // 环可用性:每圈(除换圈处至多一帧)Output 读的那一刻环里都写着本位置的有声数据 ——
                // 读不到是读方的缺陷,不是调度把数据弄没了。修复前后都成立。
                const std::pair<int, int> av = oracleFrames(c.run, o, lane, lap.begin, lap.end);
                REQUIRE(av.second >= 90);
                REQUIRE(av.first >= av.second - 1);
                const Diff d = diffVsIdeal(ideal, lane, c.run, lane, lap.begin, lap.end);
                REQUIRE(d.unmatched == 0);
                const Tally t = tally(c.run, lane, lap.begin, lap.end);
                os << " | lap" << li << " present " << pctOf(t.present, t.total) << "% (" << t.present << "/" << t.total
                   << ") oracle " << av.first << "/" << av.second << " " << str(d);
            }
        }
        // 对照轨(live)每圈全在场。
        const Diff ctl = diffVsIdeal(ideal, 0, c.run, 0);
        REQUIRE(ctl.lost == 0);
        os << " | lane0 " << str(ctl) << " | maxMisalign " << maxMisalignAll(c.run) << " nudged "
           << c.run.openingNudged;
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// [A-16] LS-4b
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-4b: loops within one lead of a whole number of ring lengths lose at most one frame per lap on the "
          "led lanes and read no stale audio",
          "[.][sched]")
{
    for (const Ls4bCell& c : ls4b())
    {
        INFO(c.run.name);
        for (const sched::Range& lap : lapsOf(c.run))
        {
            for (int lane : {1, 2})
            {
                INFO("lane " << lane << " lap [" << lap.begin << "," << lap.end << ")");
                const Diff d = diffVsIdeal(c.ideal, lane, c.run, lane, lap.begin, lap.end);
                CHECK(d.lost <= 1);
                CHECK(d.wrong == 0);
            }
        }
        const Diff ctl = diffVsIdeal(c.ideal, 0, c.run, 0);
        CHECK(ctl.lost == 0); // live 轨
        CHECK(maxMisalignAll(c.run) == 0u);
    }
}

TEST_CASE("SCHED LS-4b: loops within one lead of a whole number of ring lengths lose at most one frame per lap on the "
          "led lanes and read no stale audio - precondition",
          "[.][sched]")
{
    const std::vector<Ls4bCell>& cells = ls4b();
    REQUIRE(cells.size() == 5u);
    for (const Ls4bCell& c : cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        REQUIRE(c.ideal.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            const Tally t = tally(c.ideal, lane);
            REQUIRE(t.total >= 360);
            REQUIRE(t.mixPresent == t.total); // 理想调度每圈全在场:差分的分母可信
        }
        const std::vector<sched::Range> laps = lapsOf(c.run);
        REQUIRE(static_cast<int>(laps.size()) == c.laps); // 圈确实回绕了 laps-1 次
        const Oracle ring = ringOracle(c.run);
        const Oracle inf = infOracle(c.run);
        REQUIRE(ring.supported);
        REQUIRE(inf.supported);
        std::ostringstream os;
        os << c.run.name << ":";
        for (int lane : {1, 2})
        {
            INFO("lane " << lane);
            // 写方确实比读方早约一个提前量跨过循环点(预取轨先回绕)。
            const sched::LaneBlock* wrap = laneFirstBackJump(c.run, lane);
            REQUIRE(wrap != nullptr);
            REQUIRE(wrap->tBus == kLs4LoopB);
            const std::int64_t outAtWrap = outRelAtSeq(c.run, wrap->seq);
            const std::int64_t leadObserved = laps[1].begin - outAtWrap;
            REQUIRE(leadObserved >= c.lead);
            REQUIRE(leadObserved <= c.lead + 2048);
            os << " lane" << lane << " leadObserved=" << leadObserved;
            for (std::size_t li = 0; li < laps.size(); ++li)
            {
                const sched::Range& lap = laps[li];
                INFO("lap " << li);
                // 无限环:这一遍写方已写好的帧每圈全可读(换圈处至多一帧)—— 被测读方的物理上界。
                const std::pair<int, int> avInf = oracleFrames(c.run, inf, lane, lap.begin, lap.end);
                REQUIRE(avInf.second >= 90);
                REQUIRE(avInf.first >= avInf.second - 1);
                // 环:物理段那几格每圈确实有帧在读之前就被新一圈换掉了(最后一圈不判:那一圈尾段要看写方停之前写到了
                // 哪)—— 丢的是数据,不只是判据;其余格环里全可读(A-16 之前丢的是判据)。
                const std::pair<int, int> avRing = oracleFrames(c.run, ring, lane, lap.begin, lap.end);
                if (c.physical == 0)
                {
                    REQUIRE(avRing.first >= avRing.second - 1);
                }
                else if (li + 1 < laps.size())
                {
                    REQUIRE(avRing.second - avRing.first >= static_cast<int>(c.physical / kF) - 1);
                }
                const Diff d = diffVsIdeal(c.ideal, lane, c.run, lane, lap.begin, lap.end);
                REQUIRE(d.unmatched == 0);
                os << " | lap" << li << " inf " << avInf.first << "/" << avInf.second << " ring " << avRing.first << "/"
                   << avRing.second << " " << str(d);
            }
        }
        const Diff ctl = diffVsIdeal(c.ideal, 0, c.run, 0);
        os << " | lane0 " << str(ctl) << " | maxMisalign " << maxMisalignAll(c.run) << " nudged "
           << c.run.openingNudged;
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// LS-5
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-5: Cycle with the same lead on every instance (relative lead 0) stays fully present every lap",
          "[.][sched]")
{
    for (const Ls5Cell& c : ls5Cells())
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::vector<sched::Range> laps = lapsOf(c.run);
        REQUIRE(laps.size() >= 3u);
        for (const sched::Range& lap : laps)
        {
            for (int lane = 0; lane < 3; ++lane)
            {
                const Tally t = tally(c.run, lane, lap.begin, lap.end);
                REQUIRE(t.total >= 60);
                CHECK(t.mixPresent == t.total);
                CHECK(t.wrong == 0);
            }
        }
        CHECK(maxMisalignAll(c.run) == 0);
        WARN(c.run.name << ": laps " << laps.size() << " lane1 " << str(tally(c.run, 1)));
    }
}

// ---------------------------------------------------------------------------
// LS-6
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-6: a back seek in the same block as the writer's (k=0 stale blocks) loses at most one frame",
          "[.][sched]")
{
    const SeekFamily& f = ls6();
    for (const SeekCell& c : f.cells)
    {
        if (c.stale != 0)
        {
            continue;
        }
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        for (int lane : {1, 2})
        {
            const Diff d = diffVsIdeal(seekIdealFor(f, 0), lane, c.run, lane);
            REQUIRE(d.idealPresent >= 250);
            CHECK(d.lost <= 1);
            CHECK(d.wrong == 0);
            WARN(c.run.name << " lane " << lane << ": " << str(d));
        }
    }
}

TEST_CASE("SCHED LS-6: a back seek with stale Output blocks and a leading writer loses at most one frame", "[.][sched]")
{
    const SeekFamily& f = ls6();
    for (const SeekCell& c : f.cells)
    {
        if (c.stale == 0)
        {
            continue;
        }
        INFO(c.run.name);
        for (int lane : {1, 2})
        {
            const Diff d = diffVsIdeal(seekIdealFor(f, c.stale), lane, c.run, lane);
            CHECK(d.lost <= 1);
            CHECK(d.wrong == 0);
        }
    }
}

TEST_CASE("SCHED LS-6: a back seek with stale Output blocks and a leading writer loses at most one frame - "
          "precondition",
          "[.][sched]")
{
    const SeekFamily& f = ls6();
    REQUIRE(f.cells.size() == 6u);
    for (const Run& ideal : f.ideal)
    {
        INFO(ideal.name);
        REQUIRE(ideal.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            const Tally t = tally(ideal, lane);
            REQUIRE(t.total >= 270);
            REQUIRE(t.mixPresent == t.total);
        }
    }
    for (const SeekCell& c : f.cells)
    {
        if (c.stale == 0)
        {
            continue;
        }
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t seek = c.run.mark.at("seek");
        // Output 先放完 k 个旧块,再落到新位置(块表上那一次回跳正好在 seek + k·b_out)。
        const std::vector<std::int64_t> jumps = outputBackJumps(c.run);
        REQUIRE(jumps.size() == 1u);
        REQUIRE(jumps.front() == seek + static_cast<std::int64_t>(c.stale) * 1024);
        std::ostringstream os;
        os << c.run.name << ":";
        for (int lane : {1, 2})
        {
            // 定位前在场;写方在读方之前就已在新位置上重新渲染(先换代)。
            const Tally before = tally(c.run, lane, 0, seek);
            REQUIRE(before.mixPresent == before.total);
            REQUIRE(before.total >= 90);
            const sched::LaneBlock* first = laneFirstBlockAt(c.run, lane, f.to);
            REQUIRE(first != nullptr);
            REQUIRE(outRelAtSeq(c.run, first->seq) <= seek); // 写方在定位那一周期就换了代
            const Diff d = diffVsIdeal(seekIdealFor(f, c.stale), lane, c.run, lane);
            REQUIRE(d.unmatched == 0);
            os << " lane" << lane << " " << str(d) << " (" << 1000.0 * toSec(d.lost * kF) << " ms)";
        }
        os << " maxMisalign " << maxMisalignAll(c.run);
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// LS-7
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-7: a forward seek with a leading writer reads no stale audio and is present right after the jump",
          "[.][sched]")
{
    const SeekFamily& f = ls7();
    REQUIRE(f.cells.size() == 6u);
    for (const SeekCell& c : f.cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t seek = c.run.mark.at("seek");
        const std::int64_t jumpRel = seek + static_cast<std::int64_t>(c.stale) * 1024;
        for (int lane : {1, 2})
        {
            INFO("lane " << lane);
            const Diff all = diffVsIdeal(seekIdealFor(f, c.stale), lane, c.run, lane);
            const Diff afterJump = diffVsIdeal(seekIdealFor(f, c.stale), lane, c.run, lane, jumpRel, kBig);
            REQUIRE(afterJump.idealPresent >= 180);
            CHECK(all.wrong == 0);
            CHECK(afterJump.lost <= 1);
            CHECK(all.lost <= c.stale + 1);
            WARN(c.run.name << " lane " << lane << ": " << str(all));
        }
    }
}

// ---------------------------------------------------------------------------
// LS-8(H1′)
// ---------------------------------------------------------------------------
namespace
{
// A-3 读方层面与本台实测出错的格:Output 拿到垃圾值(只 Output / 两者都拿)。
bool ls8KnownBad(const Ls8Cell& c)
{
    const bool garbage = !c.quirk.reported.empty() && c.quirk.reported.front() == 540544;
    return garbage && (c.target == SchedRig::Target::Output || c.target == SchedRig::Target::All);
}

// 判据:起播后相对理想调度丢失 <= 2 帧;Wrong 帧只许落在宿主给错时间戳的那几块里(那里读方交出的是
// 它被告知的位置的数据,见 mislabeledBlocks),其余位置一帧都不许错。
void checkLs8Start(const Ls8Family& f, const Ls8Cell& c)
{
    INFO(c.run.name);
    const std::int64_t start = c.run.mark.at("start");
    const std::vector<sched::Range> mislabeled = mislabeledBlocks(c.run);
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Diff d = diffVsIdeal(f.ideal, lane, c.run, lane, start, kBig);
        CHECK(d.lost <= 2);
        CHECK(wrongOutside(c.run, lane, start, kBig, mislabeled) == 0);
    }
}
} // namespace

TEST_CASE("SCHED LS-8: start quirks that leave the Output's first position sane lose at most two frames", "[.][sched]")
{
    const Ls8Family& f = ls8();
    REQUIRE(f.ideal.settled);
    int n = 0;
    for (const Ls8Cell& c : f.cells)
    {
        if (ls8KnownBad(c))
        {
            continue;
        }
        ++n;
        REQUIRE(c.run.settled);
        checkLs8Start(f, c);
        for (int lane = 0; lane < 3; ++lane)
        {
            WARN(c.run.name << " lane " << lane << ": "
                            << str(diffVsIdeal(f.ideal, lane, c.run, lane, c.run.mark.at("start"), kBig)));
        }
    }
    CHECK(n == 4);
}

TEST_CASE("SCHED LS-8 (H1'): a garbage start position on the Output loses at most two frames", "[.][sched]")
{
    const Ls8Family& f = ls8();
    for (const Ls8Cell& c : f.cells)
    {
        if (ls8KnownBad(c))
        {
            checkLs8Start(f, c);
        }
    }
}

TEST_CASE("SCHED LS-8 (H1'): a garbage start position on the Output loses at most two frames - precondition",
          "[.][sched]")
{
    const Ls8Family& f = ls8();
    REQUIRE(f.ideal.settled);
    REQUIRE(f.cells.size() == 7u);
    const std::int64_t idealStart = f.ideal.mark.at("start");
    for (int lane = 0; lane < 3; ++lane)
    {
        const Tally t = tally(f.ideal, lane, idealStart, kBig);
        REQUIRE(t.total >= 135);
        REQUIRE(t.mixPresent == t.total);
    }
    int bad = 0;
    for (const Ls8Cell& c : f.cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t start = c.run.mark.at("start");
        // 停走带之前在场(轨确实注入)。
        for (int lane = 0; lane < 3; ++lane)
        {
            const Tally before = tally(c.run, lane, 0, start);
            REQUIRE(before.mixPresent == before.total);
        }
        // 怪癖确实在起播头几块被消费:目标实例报出了怪癖位置。
        const std::int64_t want = c.quirk.reported.front();
        bool outQuirked = false;
        for (const sched::OutBlock& b : c.run.outBlocks)
        {
            outQuirked = outQuirked || (b.quirked && b.tReported == want && b.cursor - c.run.c0 >= start);
        }
        bool laneQuirked = false;
        for (const sched::LaneBlock& b : c.run.laneLogs[0])
        {
            laneQuirked = laneQuirked || (b.quirked && b.tReported == want && b.cursor - c.run.c0 >= start);
        }
        const bool wantOut = c.target == SchedRig::Target::Output || c.target == SchedRig::Target::All;
        const bool wantLane = c.target == SchedRig::Target::AllInputs || c.target == SchedRig::Target::All;
        REQUIRE(outQuirked == wantOut);
        REQUIRE(laneQuirked == wantLane);
        bad += ls8KnownBad(c) ? 1 : 0;
        std::ostringstream os;
        os << c.run.name << ":";
        const std::vector<sched::Range> mislabeled = mislabeledBlocks(c.run);
        for (int lane = 0; lane < 3; ++lane)
        {
            os << " lane" << lane << " " << str(diffVsIdeal(f.ideal, lane, c.run, lane, start, kBig))
               << " wrongOutsideMislabeled " << wrongOutside(c.run, lane, start, kBig, mislabeled);
        }
        os << " mislabeledOutputBlocks " << mislabeled.size() << " maxMisalign " << maxMisalignAll(c.run);
        WARN(os.str());
    }
    REQUIRE(bad == 3);
}

// ---------------------------------------------------------------------------
// LS-9
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-9: prefetch blocks of 1024 over a 512 prepare with Output blocks of 32 stay fully present (SL-523)",
          "[.][sched]")
{
    const Run& r = ls9();
    REQUIRE(r.settled);
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const Tally t = tally(r, lane);
        REQUIRE(t.total >= 45);
        CHECK(t.mixPresent == t.total);
        CHECK(t.wrong == 0);
    }
    CHECK(maxMisalignAll(r) == 0);
    CHECK(r.inv.undeclared == 0);
    WARN(r.name << ": lane1 " << str(tally(r, 1)));
}

// ---------------------------------------------------------------------------
// LS-10
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-10: offline export with blocks 1024-4096 matches the realtime ideal schedule frame by frame",
          "[.][sched]")
{
    const Ls10Family& f = ls10();
    REQUIRE(f.realtime.settled);
    for (const Ls10Cell& c : f.cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const Tally t = tally(c.run, lane);
            REQUIRE(t.total >= 230);
            CHECK(t.mixPresent == t.total);
            CHECK(verdictMismatchesByT(f.realtime, c.run, lane) == 0);
        }
        CHECK(maxMisalignAll(c.run) == 0);
        WARN(c.run.name << ": lane1 " << str(tally(c.run, 1)) << " wall " << c.run.scriptWallMs << " ms");
    }
}

// ---------------------------------------------------------------------------
// LS-11a(H5)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-11a (H5): with the Output not called the vocals fall back to raw passthrough after 5.5 +/- 0.5 s "
          "and rejoin lane by lane",
          "[.][sched]")
{
    const Run& r = ls11a();
    const std::int64_t susp = r.mark.at("suspend");
    const std::int64_t resume = r.mark.at("resume");
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        const std::int64_t firstRaw = firstFrame(r, lane, susp, resume, isRaw);
        CHECK(firstRaw >= susp + sec(5.0));
        CHECK(firstRaw <= susp + sec(6.0));
        if (firstRaw >= 0)
        {
            const Tally raw = tally(r, lane, firstRaw + 4 * kF, resume);
            CHECK(raw.rawPresent >= raw.total - 2);
        }
        const std::int64_t back = firstFrame(r, lane, resume, kBig, isMix);
        CHECK(back >= 0);
        CHECK(back <= resume + sec(2.0));
    }
}

TEST_CASE("SCHED LS-11a (H5): with the Output not called the vocals fall back to raw passthrough after 5.5 +/- 0.5 s "
          "and rejoin lane by lane - precondition",
          "[.][sched]")
{
    const Run& r = ls11a();
    REQUIRE(r.settled);
    const std::int64_t susp = r.mark.at("suspend");
    const std::int64_t resume = r.mark.at("resume");
    // 停调前在场;停调确实持续了 >= 6.5 s 墙钟(看门狗 0.5 s 与 5 s 滞回都跨得过)。
    REQUIRE(resume - susp >= sec(kLs11SuspendS) - 1024);
    REQUIRE(r.wall.at("resume") - r.wall.at("suspend") >= 6500.0);
    for (int lane = 0; lane < 3; ++lane)
    {
        const Tally before = tally(r, lane, sec(0.2), susp);
        REQUIRE(before.total >= 30);
        REQUIRE(before.mixPresent == before.total);
    }
    // 停调期间 Output 一块都没被调用,各 Input 照常被调用、源信号在放(写头在推进)。
    const int outCalled = countOutReason(r, sched::CallReason::Called, susp, resume);
    const int outSuspended = countOutReason(r, sched::CallReason::HostSuspended, susp, resume);
    REQUIRE(outCalled == 0);
    REQUIRE(outSuspended >= 320);
    for (int lane = 0; lane < 3; ++lane)
    {
        REQUIRE(countLaneReason(r, lane, sched::CallReason::Called, susp, resume) >= 320);
    }
    REQUIRE(r.inputs.size() >= 100u);
    std::ostringstream os;
    os << "LS-11a: suspended " << toSec(resume - susp) << " s (wall " << r.wall.at("resume") - r.wall.at("suspend")
       << " ms)";
    for (int lane = 0; lane < 3; ++lane)
    {
        const std::pair<int, int> m = maskOffSamples(r, lane, susp, resume);
        const std::pair<int, int> p = passthroughSamples(r, lane, susp, resume);
        const Tally during = tally(r, lane, susp, resume);
        const std::int64_t firstRaw = firstFrame(r, lane, susp, resume, isRaw);
        os << " | lane" << lane << " during[" << str(during) << "] input maskBit off " << m.first << "/" << m.second
           << " passthrough " << p.first << "/" << p.second << " firstRaw " << firstRaw << " (+"
           << (firstRaw >= 0 ? toSec(firstRaw - susp) : -1.0) << " s after suspend)"
           << " firstMixAfterResume " << firstFrame(r, lane, resume, kBig, isMix) - resume;
    }
    WARN(os.str());
}

// ---------------------------------------------------------------------------
// LS-11b(只表征)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-11b: bus-silence Output suspension and whole-chain suspension are characterised", "[.][sched]")
{
    {
        const Run& r = ls11bTail();
        REQUIRE(r.settled);
        const std::int64_t on = r.mark.at("on");
        // 场景确实跑到:Output 至少被停调过一回,停调期间各 Input 照常被调用。
        REQUIRE_FALSE(r.outputSuspend.empty());
        REQUIRE(countOutReason(r, sched::CallReason::OutputSilenceTail, on, kBig) > 0);
        REQUIRE(countLaneReason(r, 0, sched::CallReason::Called, on, kBig) > 300);
        std::ostringstream os;
        os << "LS-11b tail: episodes " << r.outputSuspend.size();
        for (const sched::Range& e : r.outputSuspend)
        {
            os << " [" << toSec(e.begin - r.c0) << "s +" << toSec(e.end - e.begin) << "s]";
        }
        for (int s = 0; s < 8; ++s)
        {
            const std::int64_t a = on + sec(static_cast<double>(s));
            const Tally t = tally(r, 0, a, a + sec(1.0));
            os << " | " << s << "s:mix" << t.mixPresent << "/raw" << t.rawPresent << "/A" << t.absent;
        }
        const std::pair<int, int> m = maskOffSamples(r, 0, on, kBig);
        const std::pair<int, int> p = passthroughSamples(r, 0, on, kBig);
        os << " | lane0 maskBit off " << m.first << "/" << m.second << " passthrough " << p.first << "/" << p.second;
        WARN(os.str());
    }
    {
        const Run& r = ls11bChain();
        REQUIRE(r.settled);
        const std::int64_t g0 = r.mark.at("g0");
        const std::int64_t g1 = r.mark.at("g1");
        REQUIRE_FALSE(r.chainSuspend.empty());
        REQUIRE(countOutReason(r, sched::CallReason::ChainSuspended, g0, g1) > 0);
        REQUIRE(countLaneReason(r, 0, sched::CallReason::ChainSuspended, g0, g1) > 0);
        std::ostringstream os;
        os << "LS-11b chain: episodes " << r.chainSuspend.size();
        for (const sched::Range& e : r.chainSuspend)
        {
            os << " [" << toSec(e.begin - r.c0) << "s +" << toSec(e.end - e.begin) << "s]";
        }
        for (int lane = 0; lane < 3; ++lane)
        {
            const std::int64_t head = firstFrame(r, lane, g1, kBig, isMix);
            const Tally after = tally(r, lane, g1, g1 + sec(1.0));
            os << " | lane" << lane << " headLost " << (head < 0 ? -1 : (head - g1) / kF) << " frames after1s["
               << str(after) << "]";
        }
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// LS-12(E2-a / E2-b / H4)
// ---------------------------------------------------------------------------
namespace
{
// 按格分组(每组的归属都是实测确定的;墙钟门限两侧的余量由前提用例 REQUIRE):
//   · syncRealtime:同步实时(含单轨)—— 写头冻结 ≥ 500 ms ⇒ 挂起、退出注入集,恢复时句首缺席(E2-a);
//   · syncOfflineLong:同步离线 6 s(墙钟约 1.2 s)—— 同上,按倍速放大(E2-b);
//   · syncOfflineShort:同步离线 1 s(墙钟约 0.2 s,跨不过门限)—— 一直在注入集里,实测无损;
//   · leadRealtimeShort:领先实时 1 s —— Input 还在静音档、muted 位一直在,恢复那一拍即注入,必然落在读方到
//     g1 之前;但间隙 ≥ 500 ms 期间它被判挂起、退出了注入集(E2-a),读方断读之后重新接上;
//   · leadOfflineShort:领先离线 1 s —— 跨不过门限、一直在注入集里;
//     这两格在 A-5 之前读方锚在自己的 t0,把 [t0, g1) 的旧环槽当新数据读出(H4),句首「在场」是连旧带新一起读的;
//   · leadRealtimeLong:领先实时 6 s —— 错读同上(必然);但间隙 > 5.5 s 时 Input 已切直通,重新注入要等
//     muted 握手(最多两拍),80 ms 淡入可能压到 g1 上:句首丢 0–2 帧取决于拍点相位(E2-a 那一族);
//   · leadOfflineLong:领先离线 6 s —— 错读还是缺席取决于恢复那一拍落在读方到 g1 之前还是之后(写方领先
//     ≈ 34 ms 墙钟,与 [M] 一拍同量级),两种结果都是缺陷。
// [A-5] 领先四格的错音都并进 H4 那条(已翻转);句首改按领先轨判据 checkLs12LeadHead(见那里的注释)。
// [A-8] 上面「判挂起、退出注入集」那几组的成因都是 E2(挂起即掉线):走带在跑时写头冻结不再让轨掉线
// (OutputSession::evaluateChannels),于是这几组的轨也「一直在注入集里」,句首判据全部翻转 —— 同步各格第一帧
// 在场,领先各格最多丢一个写方块;单轨格的间隙里总线输入是数字静音,不触发「全部停滞回原声」(U3(b)-ii,见
// OutputProcessor::renderSpan),句首同样第一帧在场。分组保留,数字见各前提用例的 WARN。
enum class Ls12Group
{
    SyncRealtime,
    SyncOfflineLong,
    SyncOfflineShort,
    LeadRealtimeShort,
    LeadOfflineShort,
    LeadRealtimeLong,
    LeadOfflineLong
};

Ls12Group ls12Group(const Ls12Cell& c)
{
    const bool longGap = c.gapS >= 2.0;
    if (!c.lead)
    {
        return !c.offline ? Ls12Group::SyncRealtime
                          : (longGap ? Ls12Group::SyncOfflineLong : Ls12Group::SyncOfflineShort);
    }
    if (!longGap)
    {
        return c.offline ? Ls12Group::LeadOfflineShort : Ls12Group::LeadRealtimeShort;
    }
    return c.offline ? Ls12Group::LeadOfflineLong : Ls12Group::LeadRealtimeLong;
}

double ls12GapWall(const Ls12Cell& c)
{
    return c.run.wall.at("g1") - c.run.wall.at("g0");
}

// 格的归属依赖墙钟门限(500 ms 停滞判定)落在哪一侧:跨不过门限的离线格墙钟必须 < 400 ms,该跨过的
// 必须 >= 600 ms,实时格必须按实时走。机器一慢、某格翻到门限另一侧时,这里先红,而不是在判据用例里
// 红得像一次回归。普通判据用例与前提用例调它;`[!shouldfail]` 的判据用例**不调** —— 在那里 REQUIRE 失败会被
// 当成「预期失败」吞掉,前提没成立反而看不出来。
void requireLs12WallSide(const Ls12Cell& c)
{
    INFO(c.run.name << " gapWall " << ls12GapWall(c) << " ms");
    if (!c.offline)
    {
        REQUIRE(ls12GapWall(c) >= 0.8 * 1000.0 * c.gapS);
    }
    else if (c.gapS < 2.0)
    {
        REQUIRE(ls12GapWall(c) < 400.0);
    }
    else
    {
        REQUIRE(ls12GapWall(c) >= 600.0);
    }
}

// 句首判据:恢复后第一帧就是 Mix 在场,没有原声过渡,之后也不丢。
void checkLs12Head(const Ls12Cell& c)
{
    const Ls12Metrics m = ls12Metrics(c);
    INFO(str(c, m));
    CHECK(m.headLostFrames == 0);
    CHECK(m.rawAfter == 0);
    CHECK(m.lostAfter == 0);
}

// 领先轨的句首判据(A-5 起)。写方领先时从间隙恢复,读方本地不知道写方新一代从哪一帧开始写(b_new):
// 新一代第一段发布之后,写头之下哪一段是本代写的、哪一段是间隙里没写过的旧环槽,单看 epoch 与写头分不出来,
// 读方只能锚在确认过的写头上(设计稿 §3.3 保守规则 / 残余风险 R4、§8 第 4 条)—— 句首最多丢一个写方块
// (本台预取块 1024 样本 = 一个分析帧),不出原声、之后不再丢。A-5 之前领先短间隙两格的句首「在场」,
// 是因为读方锚在自己的 t0、连同 [t0, g1) 的旧环槽一起读了(那就是 H4 的错音)。
void checkLs12LeadHead(const Ls12Cell& c)
{
    const Ls12Metrics m = ls12Metrics(c);
    INFO(str(c, m));
    CHECK(m.headLostFrames >= 0);
    CHECK(m.headLostFrames <= 1);
    CHECK(m.rawAfter == 0);
    CHECK(m.lostAfter <= 1);
}

// 全部判据:句首 + 不出现错音(间隙尾段与恢复之后)。
void checkLs12(const Ls12Cell& c)
{
    checkLs12Head(c);
    const Ls12Metrics m = ls12Metrics(c);
    INFO(str(c, m));
    CHECK(m.wrongNear == 0);
}

int ls12Count(Ls12Group g)
{
    int n = 0;
    for (const Ls12Cell& c : ls12Cells())
    {
        n += ls12Group(c) == g ? 1 : 0;
    }
    return n;
}

void ls12Precondition(const Ls12Cell& c)
{
    INFO(c.run.name);
    REQUIRE(c.run.settled);
    REQUIRE(c.run.mark.at("g0") == c.g0Rel);
    REQUIRE(c.run.mark.at("g1") == c.g1Rel);
    // 间隙前连放 > R + 提前量:间隙尾段的环槽里写着上一圈的有声数据。
    REQUIRE(c.g0Rel >= kRing + kLs12Lead + kF);
    // 被测轨间隙前在场(确实注入),间隙内宿主一块都没调用它,间隙后照常调用。
    const int lane = c.testLane;
    const Tally before = tally(c.run, lane, c.g0Rel - sec(1.0), c.g0Rel);
    REQUIRE(before.total >= 40);
    REQUIRE(before.mixPresent == before.total);
    REQUIRE(countLaneReason(c.run, lane, sched::CallReason::Called, c.g0Rel, c.g1Rel) == 0);
    REQUIRE(countLaneReason(c.run, lane, sched::CallReason::NoRegion, -kBig, kBig) > 0);
    REQUIRE(countLaneReason(c.run, lane, sched::CallReason::Called, c.g1Rel, kBig) > 50);
    // 对照轨(不受间隙影响)全程在场。
    if (!c.solo)
    {
        for (int other : {0, 2})
        {
            const Tally t = tally(c.run, other, c.g0Rel - sec(1.0), kBig);
            REQUIRE(t.mixPresent == t.total);
        }
    }
    requireLs12WallSide(c);
    WARN(str(c, ls12Metrics(c)));
}
} // namespace

TEST_CASE("SCHED LS-12: lanes that stay injected through a no-region gap are present right after it (a leading "
          "lane at most one writer block late)",
          "[.][sched]")
{
    // 同步离线 1 s(全部判据:第一帧就在场)与领先离线 1 s(领先轨句首判据;错音归 H4 那条)。
    // [A-5] 领先实时 1 s 原先也在这里(只看句首),现挪进 E2-a 那条:它在间隙里被判挂起、退出注入集,
    // 重新接上时多丢的那几帧归 E2-a(A-8);只剩一个写方块的那部分是领先轨固有的(checkLs12LeadHead)。
    REQUIRE(ls12Count(Ls12Group::SyncOfflineShort) == 1);
    REQUIRE(ls12Count(Ls12Group::LeadOfflineShort) == 1);
    for (const Ls12Cell& c : ls12Cells())
    {
        const Ls12Group g = ls12Group(c);
        if (g != Ls12Group::SyncOfflineShort && g != Ls12Group::LeadOfflineShort)
        {
            continue;
        }
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        requireLs12WallSide(c);
        if (g == Ls12Group::SyncOfflineShort)
        {
            checkLs12(c);
        }
        else
        {
            checkLs12LeadHead(c);
        }
    }
}

TEST_CASE("SCHED LS-12 (E2-a): a realtime lane suspended over a no-region gap is present on the first frame after "
          "it, with no raw transition",
          "[.][sched]")
{
    // [A-8] 翻转(摘掉 [!shouldfail]):走带在跑时写头冻结的轨保持在线、保持注入,写方一恢复读方同一块就读到。
    // 修前(本机 A-8 开工时复跑):同步 1 s / 6 s 句首丢 4 / 6 帧,单轨 6 s 丢 6 帧且出 4 帧原声;领先 1 s / 6 s
    // 丢 4 / 8 帧。三类分开判:同步各格(含单轨)全部判据;领先两格按领先轨判据(最多丢一个写方块)。
    int sync = 0;
    int lead = 0;
    for (const Ls12Cell& c : ls12Cells())
    {
        const Ls12Group g = ls12Group(c);
        if (g != Ls12Group::SyncRealtime && g != Ls12Group::LeadRealtimeLong && g != Ls12Group::LeadRealtimeShort)
        {
            continue;
        }
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        requireLs12WallSide(c);
        if (g == Ls12Group::SyncRealtime)
        {
            ++sync;
            checkLs12(c);
        }
        else
        {
            // 错音归 H4 那条;句首按领先轨判据(见 checkLs12LeadHead)。
            ++lead;
            checkLs12LeadHead(c);
        }
    }
    CHECK(sync == 3);
    CHECK(lead == 2);
}

TEST_CASE("SCHED LS-12 (H4): a leading lane resuming after a no-region gap reads no stale ring audio", "[.][sched]")
{
    // [A-5] 翻转:读方不再把恢复点之前的旧环槽当新数据(设计稿 §3.3 保守规则)。领先离线 6 s 那一格的
    // 错音判据也并到这里 —— 它原先和句首判据捆在下面那条 [!shouldfail] 里;句首归 E2-b(A-8),留在那条。
    int n = 0;
    for (const Ls12Cell& c : ls12Cells())
    {
        const Ls12Group g = ls12Group(c);
        if (g == Ls12Group::LeadRealtimeShort || g == Ls12Group::LeadOfflineShort || g == Ls12Group::LeadRealtimeLong ||
            g == Ls12Group::LeadOfflineLong)
        {
            ++n;
            const Ls12Metrics m = ls12Metrics(c);
            INFO(str(c, m));
            CHECK(m.wrongNear == 0);
        }
    }
    CHECK(n == 4);
}

TEST_CASE("SCHED LS-12 (E2-b): an offline export loses nothing after a long no-region gap", "[.][sched]")
{
    // [A-8] 翻转:离线导出走同一条「走带在跑 ⇒ 挂起不掉线」规则,恢复时同块读到(修前本机 9 帧 / 192 ms)。
    REQUIRE(ls12Count(Ls12Group::SyncOfflineLong) == 1);
    for (const Ls12Cell& c : ls12Cells())
    {
        if (ls12Group(c) == Ls12Group::SyncOfflineLong)
        {
            INFO(c.run.name);
            REQUIRE(c.run.settled);
            requireLs12WallSide(c);
            checkLs12(c);
        }
    }
}

TEST_CASE("SCHED LS-12 (E2-b): a leading offline lane after a long gap does not miss its head", "[.][sched]")
{
    // A-4 时这条连错音带句首一起判(H4 / E2-b 二者必居其一);[A-5] 修掉了错音(并进上面 H4 那条),
    // 这里只留句首,按领先轨判据(最多丢一个写方块,见 checkLs12LeadHead)。[A-8] 翻转(修前本机 6 帧)。
    REQUIRE(ls12Count(Ls12Group::LeadOfflineLong) == 1);
    for (const Ls12Cell& c : ls12Cells())
    {
        if (ls12Group(c) == Ls12Group::LeadOfflineLong)
        {
            INFO(c.run.name);
            REQUIRE(c.run.settled);
            requireLs12WallSide(c);
            checkLs12LeadHead(c);
        }
    }
}

TEST_CASE("SCHED LS-12: no-region gaps (E2-a / E2-b / H4) - precondition", "[.][sched]")
{
    const std::vector<Ls12Cell>& cells = ls12Cells();
    REQUIRE(cells.size() == 9u);
    REQUIRE(ls12Count(Ls12Group::SyncRealtime) == 3);
    REQUIRE(ls12Count(Ls12Group::SyncOfflineLong) == 1);
    REQUIRE(ls12Count(Ls12Group::SyncOfflineShort) == 1);
    REQUIRE(ls12Count(Ls12Group::LeadRealtimeShort) == 1);
    REQUIRE(ls12Count(Ls12Group::LeadOfflineShort) == 1);
    REQUIRE(ls12Count(Ls12Group::LeadRealtimeLong) == 1);
    REQUIRE(ls12Count(Ls12Group::LeadOfflineLong) == 1);
    for (const Ls12Cell& c : cells)
    {
        ls12Precondition(c);
    }
}

// ---------------------------------------------------------------------------
// LS-13
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-13: near-ring seeks with a leading writer read no stale audio", "[.][sched]")
{
    const Ls13Family& f = ls13();
    REQUIRE(f.nearRing.size() == 6u);
    for (const Ls13Cell& c : f.nearRing)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        REQUIRE(c.run.mark.at("seek") >= kRing);
        CHECK(wrongAll(c.run) == 0);
        WARN(c.run.name << ":" << wrongByLane(c.run));
    }
}

TEST_CASE("SCHED LS-13: two seeks within the lead, the first nearly a ring forward, read no stale audio", "[.][sched]")
{
    for (const Ls13Cell& c : ls13().twoSeeks)
    {
        INFO(c.run.name);
        CHECK(wrongAll(c.run) == 0);
    }
}

TEST_CASE("SCHED LS-13: two seeks within the lead, the first nearly a ring forward, read no stale audio - "
          "precondition",
          "[.][sched]")
{
    const Ls13Family& f = ls13();
    REQUIRE(f.twoSeeks.size() == 4u);
    for (const Ls13Cell& c : f.twoSeeks)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        REQUIRE(c.run.mark.at("seek1") >= kRing);
        // 写方在读方自己跳变之前换了两次代:预取轨先在 S1、再在 S2 上渲染,两次都发生在 Output 还在旧位置上
        // 放在途旧块的时候(读方自己的第一次跳变在 seek1 + k·b_out)。
        const std::int64_t readerJump = c.run.mark.at("seek1") + 4 * 1024;
        for (int lane : {1, 2})
        {
            const sched::LaneBlock* w1 = laneFirstBlockAt(c.run, lane, c.run.val.at("s1"));
            REQUIRE(w1 != nullptr);
            const sched::LaneBlock* w2 = laneFirstBlockAt(c.run, lane, c.run.val.at("s2"), w1->seq);
            REQUIRE(w2 != nullptr);
            REQUIRE(w1->seq < w2->seq);
            REQUIRE(outRelAtSeq(c.run, w2->seq) < readerJump);
        }
        WARN(c.run.name << ":" << wrongByLane(c.run));
    }
}

TEST_CASE("SCHED LS-13: reader/writer target mismatch reads no stale audio where the current reader is safe",
          "[.][sched]")
{
    int n = 0;
    for (const Ls13Cell& c : ls13().mismatch)
    {
        if (c.expectWrongNow)
        {
            continue;
        }
        ++n;
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane << describeNonMix(c.run, lane));
            CHECK(mismatchSafe(c.run, lane));
        }
        WARN(c.run.name << ":" << wrongByLane(c.run));
    }
    CHECK(n == 2);
}

TEST_CASE("SCHED LS-13: reader/writer target mismatch with the Output target before the writer's reads no stale "
          "audio",
          "[.][sched]")
{
    for (const Ls13Cell& c : ls13().mismatch)
    {
        if (c.expectWrongNow)
        {
            for (int lane = 0; lane < 3; ++lane)
            {
                INFO(c.run.name << " lane " << lane << describeNonMix(c.run, lane));
                CHECK(mismatchSafe(c.run, lane));
            }
        }
    }
}

TEST_CASE("SCHED LS-13: reader/writer target mismatch with the Output target before the writer's reads no stale "
          "audio - precondition",
          "[.][sched]")
{
    int n = 0;
    for (const Ls13Cell& c : ls13().mismatch)
    {
        if (!c.expectWrongNow)
        {
            continue;
        }
        ++n;
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        REQUIRE(c.run.mark.at("seek") >= kRing);
        // Output 那一块确实报了 S+ε(怪癖被消费),之后回到 S 起的正常位置。
        bool quirked = false;
        for (const sched::OutBlock& b : c.run.outBlocks)
        {
            quirked = quirked || (b.quirked && b.tBus == alignedSec(20.0));
        }
        REQUIRE(quirked);
        // [S+ε, S) 的环槽里确实是上一圈的有声数据(S − R + ε 落在先前连放过的那一段里)。
        REQUIRE(alignedSec(20.0) - 4096 - kRing >= alignedSec(1.0));
        REQUIRE(alignedSec(20.0) - kRing < alignedSec(1.0) + sec(11.5));
        std::ostringstream os;
        os << c.run.name << ":" << wrongByLane(c.run) << " | seek frame";
        for (int lane = 0; lane < 3; ++lane)
        {
            const sched::FrameVerdict* fr = frameAt(c.run, lane, c.run.mark.at("seek"));
            os << " l" << lane << "="
               << (fr == nullptr ? "none"
                                 : std::string(presence::toString(fr->verdict)) + "/" + presence::toString(fr->why));
        }
        WARN(os.str());
    }
    REQUIRE(n == 5);
}

TEST_CASE("SCHED LS-13: re-preparing a lane mono<->stereo mid-cycle reads no stale or mis-strided audio", "[.][sched]")
{
    const Ls13Cell& c = ls13().geometry;
    INFO(c.run.name);
    CHECK(wrongAll(c.run) == 0);
}

TEST_CASE("SCHED LS-13: re-preparing a lane mono<->stereo mid-cycle reads no stale or mis-strided audio - "
          "precondition",
          "[.][sched]")
{
    const Ls13Cell& c = ls13().geometry;
    INFO(c.run.name);
    REQUIRE(c.run.settled);
    REQUIRE(c.run.mark.count("toStereo") == 1u);
    REQUIRE(c.run.mark.count("toMono") == 1u);
    // 改布局落在第二圈、且在圈首之后不到 R:那个环槽里最后写的是本圈后段 p + R 的 mono 数据(上一圈写的),
    // 旧快照错读即判得出来。
    REQUIRE(lapsOf(c.run).size() == 2u);
    REQUIRE(c.run.mark.at("toStereo") > lapsOf(c.run)[1].begin);
    REQUIRE(c.run.val.at("tStereo") + sec(0.6) + kRing < kLs4LoopB + kGeoLoopLen);
    // 改布局前后被测轨都在场过(轨确实注入、改完确实接回)。
    INFO("lane1 before toStereo:" << describeNonMix(c.run, 1, 0, c.run.mark.at("toStereo"), 30));
    const Tally before = tally(c.run, 1, 0, c.run.mark.at("toStereo"));
    REQUIRE(before.total >= 500);
    REQUIRE(before.mixPresent == before.total);
    const Tally tail = tally(c.run, 1, c.run.c1 - c.run.c0 - sec(0.5), kBig);
    REQUIRE(tail.total >= 20);
    REQUIRE(tail.mixPresent == tail.total);
    std::ostringstream os;
    os << c.run.name << ":" << wrongByLane(c.run) << " | lane1 around toStereo["
       << str(tally(c.run, 1, c.run.mark.at("toStereo"), c.run.mark.at("toStereo") + sec(1.0))) << "] around toMono["
       << str(tally(c.run, 1, c.run.mark.at("toMono"), c.run.mark.at("toMono") + sec(1.0))) << "]";
    WARN(os.str());
}

// ---------------------------------------------------------------------------
// LS-14(H3)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-14 (H3): a reader that stays ahead of the writers from a generation start raises misalign within "
          "0.5 s, steadily, and clears within 1.5 s",
          "[.][sched]")
{
    for (const Ls14Cell& c : ls14Cells())
    {
        if (!c.atGenerationStart)
        {
            continue;
        }
        for (int lane = 0; lane < 3; ++lane)
        {
            const AlarmTiming a = alarmTiming(c.run, lane);
            INFO(c.run.name << " lane " << lane << ": " << str(a));
            CHECK(a.onsetMs >= 0.0);
            CHECK(a.onsetMs <= 500.0);
            CHECK(a.flickerBeats == 0);
            CHECK(a.clearMs >= 0.0);
            CHECK(a.clearMs <= 1500.0);
        }
    }
}

TEST_CASE("SCHED LS-14 (H3): a reader that stays ahead of the writers from a generation start raises misalign within "
          "0.5 s, steadily, and clears within 1.5 s - precondition",
          "[.][sched]")
{
    const std::vector<Ls14Cell>& cells = ls14Cells();
    REQUIRE(cells.size() == 3u);
    for (const Ls14Cell& c : cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t on = c.run.mark.at("on");
        const std::int64_t off = c.run.mark.at("off");
        REQUIRE(off - on >= sec(kLs14CondS) - 1024);
        REQUIRE(c.run.wall.at("off") - c.run.wall.at("on") >= 0.8 * 1000.0 * kLs14CondS);
        // 条件确实在每个周期都成立(标注过的图依赖违反),一个未标注的都没有。
        REQUIRE(c.run.inv.declared >= (off - on) / 1024 - 1);
        REQUIRE(c.run.inv.undeclared == 0);
        std::ostringstream os;
        os << c.run.name << ":";
        for (int lane = 0; lane < 3; ++lane)
        {
            // 真实状态:条件持续期间该轨在 Output 上读不到(Absent);撤掉之后恢复在场。
            const Tally during = tally(c.run, lane, on + sec(0.1), off);
            // 条件期间该轨被判持续读不到、踢出注入集(中途才开始的那一格一直如此;[A-6] 起从一代开始的两格也一样;
            // #459 起告警之后再确认 kMisalignExcludeConfirmMs 才踢),撤掉条件时可能正处在 1 s 的失准恢复窗里,从
            // off + 1.5 s 起看恢复。
            const Tally after = tally(c.run, lane, off + sec(1.5), kBig);
            REQUIRE(during.total >= 100);
            REQUIRE(after.total >= 20);
            if (c.atGenerationStart)
            {
                REQUIRE(during.absent == during.total);
            }
            REQUIRE(after.mixPresent == after.total);
            os << " | lane" << lane << " during[" << str(during) << "] alarm " << str(alarmTiming(c.run, lane))
               << " maxMisalign " << maxMisalign(c.run, lane, on, off);
        }
        WARN(os.str());
    }
}

// [A-6] (c) 格:播放中途才开始先算 Output(读方这一代已经读到过数据)。A-6 之前它会报,但随失准踢出注入集而断续
// (A-4 实测约 64–78 ms 亮、之后每约 1 s 熄一次);A-6 起恢复要求正向在场,条件持续期间不再熄。
TEST_CASE("SCHED LS-14: a reader that starts leading mid-stream keeps misalign on steadily and clears within 1.5 s",
          "[.][sched]")
{
    for (const Ls14Cell& c : ls14Cells())
    {
        if (c.atGenerationStart)
        {
            continue;
        }
        for (int lane = 0; lane < 3; ++lane)
        {
            const AlarmTiming a = alarmTiming(c.run, lane);
            INFO(c.run.name << " lane " << lane << ": " << str(a));
            CHECK(a.onsetMs >= 0.0);
            CHECK(a.onsetMs <= 500.0);
            CHECK(a.flickerBeats == 0);
            CHECK(a.clearMs >= 0.0);
            CHECK(a.clearMs <= 1500.0);
        }
    }
}

// ---------------------------------------------------------------------------
// [A-6] 零误报:「持续读不到」与「恢复要求正向在场」不得让任何本来就该读得到的场景亮「路由失准」。
// 逐族扫一遍已缓存的场景结果(与各族自己的判据用例共用同一次运行,不另跑):LS-1/2/3/4/5/6/7/8/9/10/12/13
// 全部格(含理想调度台;LS-4 含 12 s 圈 × Δ=48000)。LS-11(停调 Output)、LS-14(本来就该报)、LS-15(自己有
// 同一条判据)不在内。harness 里的 L-6a / L6 定位 / P1-7 / P0-2 / L-6b / N2a / SL-254 各自断言失准为 0。
// ---------------------------------------------------------------------------
TEST_CASE("SCHED A-6: no scenario that should stay readable raises misalign", "[.][sched]")
{
    std::vector<const Run*> runs;
    for (const Ls1Cell& c : ls1Cells())
    {
        runs.push_back(&c.run);
    }
    for (const Run& r : ls1Ideal())
    {
        runs.push_back(&r);
    }
    for (const Ls2Cell& c : ls2Cells())
    {
        runs.push_back(&c.run);
    }
    runs.push_back(&ls3Smooth().ideal);
    runs.push_back(&ls3Smooth().tested);
    runs.push_back(&ls3Jump().ideal);
    runs.push_back(&ls3Jump().tested);
    for (const Ls4Cell& c : ls4().cells)
    {
        runs.push_back(&c.run);
    }
    for (const Run& r : ls4().ideal)
    {
        runs.push_back(&r);
    }
    for (const Ls5Cell& c : ls5Cells())
    {
        runs.push_back(&c.run);
    }
    for (const SeekFamily* f : {&ls6(), &ls7()})
    {
        for (const SeekCell& c : f->cells)
        {
            runs.push_back(&c.run);
        }
        for (const Run& r : f->ideal)
        {
            runs.push_back(&r);
        }
    }
    runs.push_back(&ls8().ideal);
    for (const Ls8Cell& c : ls8().cells)
    {
        runs.push_back(&c.run);
    }
    runs.push_back(&ls9());
    runs.push_back(&ls10().realtime);
    for (const Ls10Cell& c : ls10().cells)
    {
        runs.push_back(&c.run);
    }
    for (const Ls12Cell& c : ls12Cells())
    {
        runs.push_back(&c.run);
    }
    for (const std::vector<Ls13Cell>* v : {&ls13().nearRing, &ls13().twoSeeks, &ls13().mismatch})
    {
        for (const Ls13Cell& c : *v)
        {
            runs.push_back(&c.run);
        }
    }
    runs.push_back(&ls13().geometry.run);

    bool sawLongLeadCell = false;
    for (const Ls4Cell& c : ls4().cells)
    {
        sawLongLeadCell = sawLongLeadCell || (c.lead == 48000 && c.loopLen == sec(12.0));
    }
    REQUIRE(sawLongLeadCell); // 前提:12 s 圈 × Δ=48000 那一格确实在扫描面里
    int scanned = 0;
    for (const Run* r : runs)
    {
        INFO(r->name);
        REQUIRE(r->settled);
        REQUIRE_FALSE(r->beats.empty()); // 前提:[M] 拍真的采到了(否则 0 是空跑出来的)
        CHECK(maxMisalignAll(*r) == 0);
        ++scanned;
    }
    WARN("A-6 zero-false-alarm sweep: " << scanned << " runs, all misalign 0 expected");
}

// ---------------------------------------------------------------------------
// LS-15(守住 E2 的边界)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-15: stopping and restarting the transport with leading writers keeps the current behaviour",
          "[.][sched]")
{
    const std::vector<Ls15Cell>& cells = ls15Cells();
    REQUIRE(cells.size() == 2u);
    for (const Ls15Cell& c : cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t stop = c.run.mark.at("stop");
        const std::int64_t start = c.run.mark.at("start");
        const double stopWall = c.run.wall.at("start") - c.run.wall.at("stop");
        INFO("stop wall " << stopWall << " ms");
        REQUIRE(stopWall >= 0.8 * 1000.0 * c.stopS);
        // 短停格成立的前提是停走带墙钟跨不过 500 ms 的停滞门限:机器一慢翻到另一侧时这里先红。
        if (c.stopS < 1.0)
        {
            REQUIRE(stopWall < 400.0);
        }
        REQUIRE(c.run.inputs.size() >= 20u);
        const bool longStop = c.stopS >= 1.0;
        std::ostringstream os;
        os << c.run.name << ":";
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const Tally before = tally(c.run, lane, stop - sec(0.3), stop);
            REQUIRE(before.mixPresent == before.total);
            const std::int64_t head = firstFrame(c.run, lane, start, kBig, isMix);
            REQUIRE(head >= 0);
            const int headLost = static_cast<int>((head - start) / kF);
            const Tally after = tally(c.run, lane, start, kBig);
            CHECK(after.wrong == 0);
            CHECK(after.rawAny == 0); // 起播不出原声
            // 短停(< 500 ms 停滞门限):第一帧起在场;长停:该轨在停走带期间按 500 ms 规则退出
            // connected_mask,起播后约一拍 [M] 内接回(含 80 ms 淡入)。
            CHECK(headLost <= (longStop ? 12 : 1));
            const Tally settledAfter = tally(c.run, lane, head + 6 * kF, kBig);
            CHECK(settledAfter.mixPresent == settledAfter.total);
            const std::pair<int, int> m = maskOffSamples(c.run, lane, stop + sec(0.6), start);
            if (longStop)
            {
                CHECK(m.first > 0); // 停走带 >= 0.5 s:写头冻结 ⇒ 退出 connected_mask(现行 500 ms 规则)
                const std::pair<int, int> back = maskOffSamples(c.run, lane, start + sec(1.0), kBig);
                CHECK(back.first == 0);
            }
            else
            {
                const std::pair<int, int> whole = maskOffSamples(c.run, lane, stop, kBig);
                CHECK(whole.first == 0);
            }
            os << " | lane" << lane << " headLost " << headLost << " after[" << str(after) << "] maskOff(stop) "
               << m.first << "/" << m.second;
        }
        CHECK(maxMisalignAll(c.run) == 0);
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// LS-17(实时起播:停走带过了 500 ms 门限、没过 5 秒回原声门限,再按播放)
// ---------------------------------------------------------------------------
//
// lane 0、1 live,lane 2 预取提前 4096;pace=1(500 ms 是墙钟)。先放一圈之外的位置,让环里 [P, P+1 s) 留着一圈之前的
// 内容:读到写方这一代没写过的地方,出来的就是相位不对的旧音频,判 Wrong。然后停走带、定位到 P、停 1.2 s(轨退出注入),
// 从 P 起播。
//
// 第一格是产品要的:第一帧起就在,全程不出原声。后面三格是 Input 不是从 P 起写的形状,读方这时如果放宽下锚,就会把
// 旧内容读出来,所以只钉 Wrong == 0(起播判定或者读方的门应该挡下,退回 [M] 接手):
//  · input-quirk:Input 头两块报 P-179、P+1868(块长 1024),环里 [P+845, P+1868) 这一代没写过;
//  · output-quirk:Output 第一块比 Input 早 179 帧,压在淡入上也算错;
//  · no-region:起播点开始的 4096 帧宿主不调用 lane 0 的 Input,这个位置停着时也不调用,写头冻在别处,这段时间读方照计
//    缺口。#459 之前这条轨要约 1.1 s 才回来(报失准之后恢复期 1 s),这一格为此多跑 2 s;#459 起实时下一笔缺口不再把轨
//    踢出去 1 s,按代码推 Input 恢复之后很快就回来,多跑的 2 s 留作余量;
//  · skip-after-stop:停着时照常调用预取的 lane 2,走带一起却跳过起播点开始的 2048 帧。判定看不出来,靠 Input 的
//    epoch 一次加 2 挡。
constexpr std::int64_t kLs17Quirk1 = -179;
constexpr std::int64_t kLs17Quirk2 = 1868;

namespace
{
const Run& ls17Run(const std::string& cell)
{
    static std::map<std::string, Run> runs;
    const auto hit = runs.find(cell);
    if (hit != runs.end())
    {
        return hit->second;
    }
    sched::SchedCfg cfg = lanesCfg(3, 1.0);
    makePrefetch(cfg, 2, 4096, cfg.outBlock);
    Run r = runScenario("LS-17 " + cell, cfg, [cell](SchedRig& rig, Run& run) {
        const std::int64_t p = alignedSec(3.0);
        rig.seek(sched::kNow, p + kRing);
        rig.runFor(sec(1.0));
        rig.stop();
        rig.runFor(sec(0.1));
        if (cell == "no-region")
        {
            rig.noRegion(0, p, p + 4096);
        }
        rig.seek(sched::kNow, p);
        sampleInputs(rig, run, 2 * 1024, rig.outCursor() - run.c0 + sec(1.2 + 3.0));
        rig.runFor(sec(1.2));
        if (cell == "skip-after-stop")
        {
            rig.noRegion(2, p, p + 2048);
        }
        if (cell == "input-quirk")
        {
            rig.quirk(SchedRig::Target::AllInputs, sched::Quirk::offByOne(p + kLs17Quirk1, p + kLs17Quirk2));
        }
        else if (cell == "output-quirk")
        {
            sched::Quirk q;
            q.reported = {p + kLs17Quirk1};
            rig.quirk(SchedRig::Target::Output, q);
        }
        markNow(rig, run, "start");
        rig.startFrom(p);
        rig.runFor(sec(cell == "no-region" ? 3.0 : 1.0));
    });
    return runs.emplace(cell, std::move(r)).first->second;
}
} // namespace

// 前提:起播之前轨确实退出了 connected_mask,Input 还在静音。短停时 [M] 根本没断开,测不到这条路。
static void requireLs17Dropped(const Run& r, int lane)
{
    const std::int64_t start = r.mark.at("start");
    const std::pair<int, int> m = maskOffSamples(r, lane, start - sec(0.3), start);
    REQUIRE(m.second > 0);
    REQUIRE(m.first > 0);
}

// 反向 = 判定恒为 0 或读方不放宽 ⇒ 第一帧晚 ⇒ 这里红。
TEST_CASE("SCHED LS-17: pressing play within the raw-return window has every lane present from the first frame",
          "[.][sched]")
{
    const Run& r = ls17Run("normal");
    REQUIRE(r.settled);
    const std::int64_t start = r.mark.at("start");
    std::ostringstream os;
    os << r.name << ":";
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        requireLs17Dropped(r, lane);
        const std::int64_t head = firstFrame(r, lane, start, kBig, isMix);
        REQUIRE(head >= 0);
        const Tally after = tally(r, lane, start, kBig);
        CHECK((head - start) / kF <= 4); // 第一帧就有声音,还在 80 ms 淡入里:Partial,不是 Absent
        CHECK(after.absent == 0);
        CHECK(after.wrong == 0);
        CHECK(after.rawAny == 0);
        const Tally settledAfter = tally(r, lane, head + 6 * kF, kBig);
        CHECK(settledAfter.mixPresent == settledAfter.total);
        os << " | lane" << lane << " head +" << (head - start) / kF << " frames [" << str(after) << "]";
    }
    CHECK(maxMisalignAll(r) == 0);
    WARN(os.str());
}

// 反向 = 判定不看起播位置 ⇒ output-quirk 红(压在淡入上算错);Input 不做一次加 2 ⇒ input-quirk、skip-after-stop 红。
// no-region 那一格不看停着时的轨掩码也挡得住(写头在别处,near 不成立),它钉的是轨一定会回来。
TEST_CASE("SCHED LS-17: a start the writers did not begin at never reads stale ring contents", "[.][sched]")
{
    for (const char* cell : {"input-quirk", "output-quirk", "no-region", "skip-after-stop"})
    {
        const Run& r = ls17Run(cell);
        INFO(r.name);
        REQUIRE(r.settled);
        const std::int64_t start = r.mark.at("start");
        std::ostringstream os;
        os << r.name << ": misalign " << maxMisalignAll(r);
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            requireLs17Dropped(r, lane);
            const Tally after = tally(r, lane, start, kBig);
            CHECK(after.wrong == 0);
            const std::int64_t head = firstFrame(r, lane, start, kBig, isMix);
            CHECK(head >= 0);
            const Tally settledAfter = tally(r, lane, head + 12 * kF, kBig);
            os << " | lane" << lane << " head +" << (head - start) / kF << " frames [" << str(after) << "] settled["
               << str(settledAfter) << "]";
        }
        WARN(os.str());
    }
}

// ---------------------------------------------------------------------------
// LS-16(M-inv-lsdrop)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED LS-16: re-rendering the prefetched lanes at the Output's own position (no transport jump for the "
          "Output) loses at most one writer block - precondition",
          "[.][sched]")
{
    const std::vector<Ls16Cell>& cells = ls16Cells();
    REQUIRE(cells.size() == 2u);
    for (const Ls16Cell& c : cells)
    {
        INFO(c.run.name);
        REQUIRE(c.run.settled);
        const std::int64_t reloc = c.run.mark.at("reloc");
        const std::int64_t relocT = c.run.val.at("relocT");
        // Output 的时间线在脚本里一处不连续都没有:那次「定位」对 Output 是空操作(也没被开场定位守卫改成真定位)。
        REQUIRE(outputDiscontinuities(c.run, 0) == 0);
        // 预取轨确实从 Output 的位置重新渲染了一遍(同一个时间线位置渲染了两次);live 轨没有。
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const sched::LaneBlock* first = laneFirstBlockAt(c.run, lane, relocT);
            REQUIRE(first != nullptr);
            const sched::LaneBlock* again = laneFirstBlockAt(c.run, lane, relocT, first->seq);
            REQUIRE((again != nullptr) == (lane != 0));
        }
        // 环可用性:重算之后 Output 读的那一刻环里都写着本位置的有声数据 —— 丢的帧是读方没认,不是数据不在。
        const Oracle o = ringOracle(c.run);
        REQUIRE(o.supported);
        std::ostringstream os;
        os << c.run.name << ": nudged " << c.run.openingNudged;
        for (int lane = 0; lane < 3; ++lane)
        {
            INFO("lane " << lane);
            const std::pair<int, int> av = oracleFrames(c.run, o, lane, reloc, kBig);
            REQUIRE(av.second >= 60);
            REQUIRE(av.first == av.second);
            const Tally pre = tally(c.run, lane, 0, reloc);
            const Tally post = tally(c.run, lane, reloc, kBig);
            REQUIRE(pre.total >= 40);
            CHECK(pre.mixPresent == pre.total); // 重算之前全在场
            CHECK(pre.wrong == 0);
            CHECK(post.wrong == 0); // I1:读方不认的那两块也没有被读成别的位置的数据
            CHECK(post.total - post.mixPresent <= (lane == 0 ? 0 : 1));
            os << " | lane" << lane << " post " << str(post) << " oracle " << av.first << "/" << av.second << " non-mix"
               << describeNonMix(c.run, lane, reloc, kBig);
        }
        CHECK(maxMisalignAll(c.run) == 0); // 读方不认的那一块不报失准
        WARN(os.str());
    }
}

TEST_CASE("SCHED LS-16: re-rendering the prefetched lanes at the Output's own position (no transport jump for the "
          "Output) loses at most one writer block",
          "[.][sched]")
{
    // [A-13] 翻转(摘掉 [!shouldfail]):修前每条预取轨丢两块(2 × 1024),A-13 起一块。判据与 LS-12 领先轨句首已裁定的
    // 一样(至多一个写方块,checkLs12LeadHead 同口径),见 LS-16 头注。
    for (const Ls16Cell& c : ls16Cells())
    {
        INFO(c.run.name);
        const std::int64_t reloc = c.run.mark.at("reloc");
        for (int lane : {1, 2})
        {
            INFO("lane " << lane);
            const Tally post = tally(c.run, lane, reloc, kBig);
            CHECK(post.total - post.mixPresent <= 1);
        }
    }
}

// ---------------------------------------------------------------------------
// E2 旁路(A-8,U3(b)-ii)
// ---------------------------------------------------------------------------
TEST_CASE("SCHED E2 (U3(b)-ii): bypassing the only Input brings the bus back to raw, un-bypassing rejoins the mix",
          "[.][sched]")
{
    const Run& r = bypassSolo();
    requireBypassScenario(r, 0);
    const std::int64_t b = r.mark.at("bypass");
    const std::int64_t u = r.mark.at("unbypass");
    // 旁路后:要等 [M] 坐实停滞(写头冻结 500 ms 墙钟)才回原声 —— 不是当块就切(与修前掉线的时刻同量级);
    // 一旦回到原声,到解除旁路为止每一帧都是原声。
    const std::int64_t firstRaw = firstFrame(r, 0, b, u, isRaw);
    CHECK(firstRaw >= b + sec(0.4));
    CHECK(firstRaw <= b + sec(1.0)); // ← 删掉「全部停滞回原声」时这里没有原声(-1)
    if (firstRaw >= 0)
    {
        const Tally raw = tally(r, 0, firstRaw + 4 * kF, u);
        CHECK(raw.total >= 80);
        CHECK(raw.rawPresent == raw.total);
    }
    // 解除旁路:接回混音(80 ms 交叉 ≈ 3.75 帧),之后全是混音;全程没有错音。
    const std::int64_t back = firstFrame(r, 0, u, kBig, isMix);
    CHECK(back >= 0);
    CHECK(back <= u + 6 * kF);
    if (back >= 0)
    {
        const Tally after = tally(r, 0, back + 4 * kF, kBig);
        CHECK(after.total >= 60);
        CHECK(after.mixPresent == after.total);
    }
    CHECK(tally(r, 0).wrong == 0);
    // 挂起不掉线(U3(c)):旁路期间 Input 侧 connected_mask 本位一直在;「挂起」照常上桥;不是失准。
    const std::pair<int, int> m = maskOffSamples(r, 0, b, kBig);
    CHECK(m.first == 0);
    CHECK(suspendedBeats(r, 0, b + sec(1.0), u) > 0);
    CHECK(maxMisalignAll(r) == 0);
    WARN(r.name << ": firstRaw +" << toSec(firstRaw - b) << " s after bypass, mix back +" << (back - u) / kF
                << " frames after un-bypass, during[" << str(tally(r, 0, b, u)) << "] after["
                << str(tally(r, 0, u, kBig)) << "] maskOff " << m.first << "/" << m.second);
}

TEST_CASE("SCHED E2 (U3(b)-ii): bypassing one of three Inputs only drops that lane, the bus does not fall back to raw",
          "[.][sched]")
{
    const Run& r = bypassOneOfThree();
    requireBypassScenario(r, 1);
    const std::int64_t b = r.mark.at("bypass");
    const std::int64_t u = r.mark.at("unbypass");
    // lane 1:旁路期间(切换处一帧之后)一直缺席 —— 只是退出混音,它旁路出来的原声被 Output 的替换盖住。
    const Tally during = tally(r, 1, b + 2 * kF, u);
    CHECK(during.total >= 100);
    CHECK(during.absent == during.total);
    // lane 0/2 全程 Mix 在场;三条轨一帧原声都没有(多轨时部分停滞不触发回原声)。
    for (const int other : {0, 2})
    {
        INFO("lane " << other);
        const Tally t = tally(r, other, b - sec(0.5), kBig);
        CHECK(t.mixPresent == t.total);
    }
    for (int lane = 0; lane < 3; ++lane)
    {
        INFO("lane " << lane);
        CHECK(tally(r, lane).rawAny == 0);
        CHECK(tally(r, lane).wrong == 0);
    }
    // 解除旁路:它一直在注入集里(逐轨淡变保持在 1),写方一恢复就接回。
    const std::int64_t back = firstFrame(r, 1, u, kBig, isMix);
    CHECK(back >= 0);
    CHECK(back <= u + kF);
    const std::pair<int, int> m = maskOffSamples(r, 1, b, kBig);
    CHECK(m.first == 0);
    CHECK(suspendedBeats(r, 1, b + sec(1.0), u) > 0);
    CHECK(maxMisalignAll(r) == 0);
    WARN(r.name << ": lane1 during[" << str(during) << "] back +" << (back - u) / kF << " frames, lane0 "
                << str(tally(r, 0, b, kBig)) << " maskOff " << m.first << "/" << m.second);
}
