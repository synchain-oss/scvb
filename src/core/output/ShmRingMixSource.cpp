// SPDX-License-Identifier: GPL-3.0-or-later
#include "output/ShmRingMixSource.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <new>
#include <utility>

namespace scvb::output
{

namespace
{

// 写头与时间线位置一律按 int64 运算。写头是 u64,真实取值远小于 2^62;夹到 int64 上限的 1/4,
// 后面的加减(写头 + 在途保护、位置 + 环长)不会溢出。
constexpr u64 kMaxPos = static_cast<u64>(std::numeric_limits<int64_t>::max() / 4);

int64_t asPos(u64 v) noexcept
{
    return static_cast<int64_t>(v < kMaxPos ? v : kMaxPos);
}

int64_t floorMod(int64_t a, int64_t m) noexcept
{
    const int64_t r = a % m;
    return r < 0 ? r + m : r;
}

// read() 每块 volatile 读一次段头 channels(只比对、不寻址)。它是 plain u32(布局冻结,不能改成 atomic),
// 靠「对齐的 32 位读写在 x86 / ARMv8 上是单次访问原子的」。把这个前提钉在编译期(偏移 16 本身由
// SegmentLayout.h 的 static_assert 钉住)。
static_assert(sizeof(AudioRingHeader::channels) == 4, "header channels must be a 32-bit field");
static_assert(offsetof(AudioRingHeader, channels) % alignof(u32) == 0, "header channels must be 4-byte aligned");
static_assert(alignof(AudioRingHeader) >= alignof(u32), "AudioRingHeader alignment must cover u32");

constexpr u64 kLinear = ~u64{0}; // dst 不取模(读进调用方的块缓冲)

// 时间线位置 [x0, x1) 的帧:从 src 的 ((x & srcMask) × nch) 拷到 dst 的 (((x − dstBase) & dstMask) × nch)。
// 读环(dst 线性)、交私有副本、预拷贝(dst 按私有容量取模)三处共用。按「两边都不回绕」切成连续段,每段是一个
// 逐元素的连续循环(交给编译器向量化;interleaved 声道在段内本来就连续)。
void copyFrames(float* dst, int64_t dstBase, u64 dstMask, const float* src, u64 srcMask, u32 nch, int64_t x0,
                int64_t x1) noexcept
{
    int64_t x = x0;
    while (x < x1)
    {
        const u64 from = static_cast<u64>(x) & srcMask;
        const u64 to = static_cast<u64>(x - dstBase) & dstMask;
        u64 run = std::min<u64>(static_cast<u64>(x1 - x), srcMask - from + 1u);
        if (dstMask != kLinear)
        {
            run = std::min<u64>(run, dstMask - to + 1u);
        }
        const float* s = src + static_cast<std::size_t>(from) * nch;
        float* d = dst + static_cast<std::size_t>(to) * nch;
        const std::size_t count = static_cast<std::size_t>(run) * nch;
        for (std::size_t i = 0; i < count; ++i)
        {
            d[i] = s[i];
        }
        x += static_cast<int64_t>(run);
    }
}

} // namespace

void ShmRingMixSource::bind(AudioRingHeader* header, float* data) noexcept
{
    if (header == nullptr || data == nullptr)
    {
        binding_.store(nullptr, std::memory_order_release);
        return;
    }

    // [A-16] 私有副本的存储:第一次真绑定时一次分配(非实时线程;bind 只从持 lifecycleMutex_ 的 [M] 路径调),
    // 写指针先于下面那次 release 发布,音频线程 acquire 到绑定之后才读它。只试一次:失败就一直关着(pcCap_ 恒 0,
    // 行为与 A-16 之前相同),之后的 bind 不再写这个指针。bind 是 noexcept,用 nothrow new;值初始化(清零)顺带把
    // 每一页都摸一遍,音频线程第一次往里拷时不再撞缺页。
    if (!pcAllocTried_ && pcFrames_ > 0)
    {
        pcAllocTried_ = true;
        pcStore_.reset(new (std::nothrow) float[static_cast<std::size_t>(pcFrames_) * 4u]());
    }

    // 构造不可变绑定:magic/abi 校验 + 几何快照(bind 时读一次,此后寻址只用快照,绝不按段头几何寻址;
    // [A-5] read() 每块只按值比对段头 channels,见那里)。
    auto b = std::make_unique<AudioRingBinding>();
    b->header = header;
    b->data = data;
    const bool magicOk = header->magic.load(std::memory_order_acquire) == kScvbMagic;
    const bool abiOk = header->abi.load(std::memory_order_acquire) == kScvbAbi;
    const u32 sr = header->sample_rate;
    const u32 frames = header->ring_frames;
    const u32 channels = header->channels;
    const bool framesPow2 = frames != 0 && (frames & (frames - 1)) == 0;
    b->geo = AudioRingGeometry{sr, frames, channels};
    b->bound = magicOk && abiOk && framesPow2 && (channels == 1 || channels == 2);

    binding_.store(b.get(), std::memory_order_release);
    owned_.push_back(std::move(b));
}

void ShmRingMixSource::unbind() noexcept
{
    // 发布 nullptr(防悬垂);不触碰音频线程独占的代际状态
    // (由 read() 经绑定指针变化自行重置,避免 [M]/[A] 数据竞争)。
    binding_.store(nullptr, std::memory_order_release);
}

bool ShmRingMixSource::bound() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return b != nullptr && b->bound;
}

u32 ShmRingMixSource::channels() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return b != nullptr ? b->geo.channels : 0;
}

u32 ShmRingMixSource::sampleRate() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return b != nullptr ? b->geo.sampleRate : 0;
}

u32 ShmRingMixSource::ringFrames() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return b != nullptr ? b->geo.ringFrames : 0;
}

u64 ShmRingMixSource::writeHead() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return (b != nullptr && b->bound) ? b->header->write_head_samples.load(std::memory_order_acquire) : 0;
}

u64 ShmRingMixSource::epoch() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    return (b != nullptr && b->bound) ? b->header->epoch.load(std::memory_order_acquire) : 0;
}

// ---------------------------------------------------------------------------
// 代际状态
// ---------------------------------------------------------------------------

int64_t ShmRingMixSource::anchorLeadRef() const noexcept
{
    return leadUnbounded_.load(std::memory_order_relaxed) ? -1 : leadHiRef(); // 见 setLeadUnbounded
}

int64_t ShmRingMixSource::leadHiRef() const noexcept
{
    if (leadPrev_.samples > 0)
    {
        return leadPrev_.hi;
    }
    return leadCur_.samples > 0 ? leadCur_.hi : -1;
}

int64_t ShmRingMixSource::earlyOverRef(bool newGen, int64_t hostLen) const noexcept
{
    // 取的是 read() 换代之后 leadHiRef 会用的那一份:newGen = 写方已经换代、读方还没看到,本代的测量到 newGeneration 才
    // 收尾。
    // 离线时照样量提前量(宽限和上一代窗要用),跨代、跨重绑都留着,导出完第一次实时起播取到的可能就是它。写方那时可以一口
    // 气领先任意多块,认它等于没有上界。
    const LeadStat& s = leadPrev_.samples > 0 && !(newGen && leadCur_.samples > 0) ? leadPrev_ : leadCur_;
    // 后一项 = 写头超出块首也不多于平时(起播的块比平时长时才收得更紧),见 setEarlyStart。
    return s.samples > 0 && !s.unbounded ? std::min(s.over, std::max<int64_t>(s.hi - hostLen, 0)) : 0;
}

ShmRingMixSource::EarlyHead ShmRingMixSource::earlyHead(int64_t t0, int n, int64_t hostBlockEnd,
                                                        bool blockOnly) const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    if (b == nullptr || !b->bound || b->header == nullptr)
    {
        return EarlyHead::kBehind;
    }
    const u64 e = b->header->epoch.load(std::memory_order_acquire);
    const int64_t w = asPos(b->header->write_head_samples.load(std::memory_order_acquire));
    if (w < t0 + n)
    {
        return EarlyHead::kBehind;
    }
    const int64_t hostEnd = std::max(hostBlockEnd, t0 + n);
    const int64_t over = blockOnly ? 0 : earlyOverRef(/*newGen=*/e != gen_, hostEnd - t0);
    return w - hostEnd <= over ? EarlyHead::kReady : EarlyHead::kAhead;
}

bool ShmRingMixSource::layoutCurrent() const noexcept
{
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    if (b == nullptr || !b->bound || b->header == nullptr)
    {
        return false;
    }
    // plain u32,对齐的 32 位读是单次访问,同 read() 里的 channels 比对。
    const volatile AudioRingHeader* const h = b->header;
    return h->channels == b->geo.channels && h->ring_frames == b->geo.ringFrames;
}

int64_t ShmRingMixSource::spanBound(int64_t prevN, int64_t ring) const noexcept
{
    // 新一代在读方首次看到它之前最多已写了多少帧。读方逐块观测(相邻两次 read() 之间只隔一块):
    // 写方换代发生在上一次观测之后,而写方相对读方的提前量不超过实测上界 —— 所以新一代的跨度
    // ≤ 上界 + 上一块的块长。宿主定位时冲刷预取轨重渲染的那一口(A-4 LS-6/LS-7)也在这个界内:
    // 冲刷后预取轨重新渲染到「Output 游标 + 提前量」为止。没量到过提前量时退到一个环长(等于不设界,
    // 上一代窗因此用不上)。
    const int64_t lead = leadHiRef();
    return (lead >= 0 ? lead : ring) + prevN;
}

void ShmRingMixSource::clearWindows() noexcept
{
    curAnchored_ = false;
    curVf_ = 0;
    anchorOnUnconfirmed_ = false;
    anchorFromStart_ = false;
    anchorOnOldHead_ = false;
    anchorAtStepHead_ = false;
    prevOn_ = false;
    prevBLowKnown_ = false;
    refHiValid_ = false;
    pcCur_.on = false; // [A-16] 写头归 0 / 重绑:私有副本跟着两个窗一起作废(旧布局 / 旧采样率 / 另一个写方)
    pcPrev_.on = false;
}

void ShmRingMixSource::onRebind() noexcept
{
    // 新绑定 = 新的不可变快照(几何可能变了):两个窗都作废,代际从头来。读方自身时间线与跨代测量
    // (提前量、写方步长)保留 —— 它们描述的是宿主的调度关系,不是这条环里的内容。
    if (leadCur_.samples > 0)
    {
        leadPrev_ = leadCur_;
    }
    if (stepMaxCur_ > 0)
    {
        stepMaxPrev_ = stepMaxCur_;
        stepMinPrev_ = stepMinCur_;
    }
    leadCur_ = LeadStat{};
    stepMaxCur_ = 0;
    stepMinCur_ = 0;
    clearWindows();
    genSeen_ = false;
    gen_ = 0;
    headConfirmed_ = false;
    headTentative_ = false;
    headAtStep_ = false;
    headZero_ = false;
    headMonotonic_ = true;
    firstSeen_ = false;
    lastW_ = 0;
    curHi_ = 0;
    jumpedInGen_ = false;
    jumpedAtGenStart_ = false;
    syncUsed_ = false;
    genBacklog_ = 0;
    contiguousInGen_ = true;
    framesSinceGen_ = 0;
    primed_ = false;
    sawFail_ = false;
    lastFailWriteHead_ = 0;
    unreadRun_ = false; // [A-6] 新绑定:「持续读不到」重新起算
}

void ShmRingMixSource::confirmHead(int64_t w, int64_t prevN, int64_t ring) noexcept
{
    headConfirmed_ = true;
    headZero_ = false;
    curHi_ = std::max(curHi_, w);
    // 新一代起点的下界:首次观测时它最多写了 spanBound 帧,此后读方又走了 framesSinceGen_ 帧,
    // 写方在这期间写的也算进去(写方相对读方的提前量有上界)。中间漏读过块就界定不了 ⇒ 上一代窗作废。
    if (prevOn_ && !prevBLowKnown_)
    {
        if (contiguousInGen_)
        {
            prevBLowKnown_ = true;
            prevBLow_ = w - spanBound(prevN, ring) - framesSinceGen_;
        }
        else
        {
            prevOn_ = false;
        }
    }
}

void ShmRingMixSource::firstObservation(int64_t w, bool jumped, bool skipped, int64_t prevN, int64_t ring) noexcept
{
    firstSeen_ = true;
    lastW_ = w;
    if (w == 0)
    {
        // 规则 5:写头为 0 = 几何改写 / 新段(先写头归零、再 epoch+1,InputSession.cpp)。旧数据按旧布局
        // 写的,两个窗都清空;写头此后一动就一定是本代写的。
        clearWindows();
        headZero_ = true;
        headConfirmed_ = true;
        return;
    }
    if (refHiValid_ && w < refHi_)
    {
        // 规则 3 保守规则前半:同一代里写头只增不减,写头低于上一代最后观测到的头 ⇒ 一定是换代之后写的。
        confirmHead(w, prevN, ring);
    }
    else if (refHiValid_ && !jumped && !skipped &&
             (w > refHi_ + stepMaxPrev_ || (stepMaxPrev_ > 0 && w == refHi_ + stepMaxPrev_)))
    {
        // 上一次观测就在一块之前,上一代在一块之内一般走不了这么远 ⇒ 多半是新一代的头。但 stepMaxPrev_
        // 只是观测到的最大步长、不是上界:新一代第一段发布之前(R1)看到的也可能是上一代在最后一次观测
        // 之后又多写了一大笔的旧头(R5)。所以只「暂定」:保守规则可以先按它锚,写头第一次动时复核
        // (sameGeneration,与锚在未确认写头上同一套);别名判的跨度照样按它估(certify)。
        // [A-13] 「正好多一步」(= 上一代最大步长;P1,原来要求严格大于)也纳进来:宿主原地重算预取轨(LS-16)、位置
        // 连续的换代时,新一代的头恰好比上一代最后观测到的头多一个写方块 —— 不纳进来就要等写头再动一次、锚在那时的头上,
        // 多丢一块。可这一档也是 R1 窗口里最常见的形状(上一代恰好又写了一步、随后换代、新一代还没发布:看到的是上一代
        // 的旧头),所以另记 headAtStep_,写头第一次动时锚点再按上一代的最小步长抬一次(sameGeneration)。还没量到过步长
        // (stepMaxPrev_ == 0)时不纳:那时「正好多一步」就是写头根本没动。
        headTentative_ = true;
        headAtStep_ = w == refHi_ + stepMaxPrev_;
        curHi_ = w;
    }
    else
    {
        // 规则 3 保守规则后半:可能是 bump 之后、写之前的旧头 —— 先不确认,等它在新一代里动一次。
        curHi_ = w;
    }
}

void ShmRingMixSource::newGeneration(u64 e, int64_t w, bool flux, bool jumped, bool skipped, int64_t prevN,
                                     int64_t ring) noexcept
{
    const bool had = genSeen_;
    const u64 d = had ? e - gen_ : 0;

    // 旧代的测量收尾(跨代保留)。
    if (leadCur_.samples > 0)
    {
        leadPrev_ = leadCur_;
    }
    if (stepMaxCur_ > 0)
    {
        stepMaxPrev_ = stepMaxCur_;
        stepMinPrev_ = stepMinCur_;
    }
    leadCur_ = LeadStat{};
    stepMaxCur_ = 0;
    stepMinCur_ = 0;

    // 规则 3 首句:观测到换代时先把当前窗降为上一代窗。条件:正好隔一代、当前窗已锚定且非空、
    // 写头不是 0(几何改写的旧数据不能再读),外加这次观测与上一次之间读方没有跳、也没有漏读 ——
    // 否则新一代在首次观测之前写了多少无从界定,别名判据做不了。
    // 先接窗口里读到第一块之前也不降:那是这次起播之前的内容(见 setEarlyStart)。
    const bool demote =
        had && d == 1 && curAnchored_ && curHi_ > curVf_ && w > 0 && !jumped && !skipped && (!earlyStart_ || earlyGot_);
    if (demote)
    {
        // 上一代在最后一次被观测之后最多又写了一个步长(没观测到的尾段),它会覆盖
        // [hi + 步长 − 环长) 以下那些位置的同槽 —— 窗的下沿让开这一段。
        prevLo_ = std::max(curVf_, curHi_ + stepMaxPrev_ - ring);
        prevHi_ = curHi_;
        prevOn_ = prevLo_ < prevHi_;
        // [A-16] 私有副本与上一代窗同一刻、同一判据交接(交换两个缓冲)。pcCur_ ⊂ [curVf_, curHi_):只在写头确认之后拷,
        // 确认之后锚点只降不升、curHi_ 只增。它不受上一代窗下沿 prevLo_ 约束 —— 那一截环槽可能已被上一代自己没观测到的
        // 尾段换掉,副本是在那之前拷的。
        std::swap(pcCur_.buf, pcPrev_.buf);
        pcPrev_.on = pcCur_.on && pcCur_.lo < pcCur_.hi;
        pcPrev_.lo = pcCur_.lo;
        pcPrev_.hi = pcCur_.hi;
    }
    else
    {
        prevOn_ = false;
        pcPrev_.on = false; // [A-16] 隔了不止一代 / 读方这一块跳了或漏读了 / 上一代没锚定 / 写头 0:副本不交接
    }
    pcCur_.on = false; // [A-16] 新一代从头拷
    prevBLowKnown_ = false;
    refHiValid_ = had && d == 1 && headConfirmed_ && headMonotonic_ && curHi_ > 0;
    refHi_ = curHi_;
    headMonotonic_ = true;

    gen_ = e;
    genSeen_ = true;
    genBacklog_ = had ? d : 0;
    curAnchored_ = false;
    curVf_ = 0;
    anchorOnUnconfirmed_ = false;
    anchorFromStart_ = false;
    anchorOnOldHead_ = false;
    anchorAtStepHead_ = false;
    headConfirmed_ = false;
    headTentative_ = false;
    headAtStep_ = false;
    headZero_ = false;
    firstSeen_ = false;
    curHi_ = 0;
    lastW_ = 0;
    jumpedInGen_ = jumped;
    jumpedAtGenStart_ = jumped;
    startWindowSawGen_ = startWindowSawGen_ || startWindow_;
    syncUsed_ = false;
    contiguousInGen_ = true;
    framesSinceGen_ = 0;
    // 新一代要重新等写方追上,交接期同样不算失准(旧实现同款)。
    primed_ = false;
    sawFail_ = false;
    lastFailWriteHead_ = 0;
    unreadRun_ = false; // [A-6] 换代:「持续读不到」重新起算(新一代的交接期另给一份宽限)

    if (flux)
    {
        return; // 规则 2:装载期间正在换代,写头归属不明 —— 本块只按上一代窗读、不确认、不锚定
    }
    firstObservation(w, jumped, skipped, prevN, ring);
}

void ShmRingMixSource::sameGeneration(int64_t w, bool flux, bool jumped, bool skipped, int64_t prevN, int64_t ring,
                                      int64_t hostEnd) noexcept
{
    if (jumped)
    {
        jumpedInGen_ = true; // 推迟锚定的前提:读方在写方单独换代之后自己跳了
    }
    if (skipped)
    {
        contiguousInGen_ = false;
    }
    if (flux)
    {
        return;
    }
    if (!firstSeen_)
    {
        firstObservation(w, jumped, skipped, prevN, ring); // 本代首次观测时写头归属不明,这是第一次明确的观测
        return;
    }
    if (w == 0)
    {
        if (lastW_ != 0)
        {
            // 规则 5:同一代里写头归 0 = 几何改写进行中(写头已归零、epoch 还没 +1)。清空所有窗。
            clearWindows();
            headZero_ = true;
            headConfirmed_ = true;
            headTentative_ = false;
            headAtStep_ = false;
            curHi_ = 0;
        }
        lastW_ = 0;
        return;
    }
    if (w == lastW_)
    {
        return;
    }
    if (headZero_ || !headConfirmed_)
    {
        // 换代(或归零)之后写头第一次动:此后的写头一定是本代写的。暂定的头(R5)也在这里复核。
        const int64_t anchorLead = anchorLeadRef();
        const bool tooFar = anchorFromStart_ ? anchorOnOldHead_ && w > hostEnd // 见 setEarlyStart
                                             : w - lastW_ > (anchorLead >= 0 ? anchorLead : ring) + prevN;
        if (curAnchored_ && anchorOnUnconfirmed_ && (w < lastW_ || tooFar))
        {
            // 锚是对着一个可能属于上一代的写头下的,写头这一动(往回、或一下子远远超过提前量上界)
            // 与「那就是本代的头」对不上 ⇒ 这个锚不可信,按规则重来。
            curAnchored_ = false;
            curHi_ = 0;
        }
        else if (curAnchored_ && anchorAtStepHead_)
        {
            // [A-13] 锚是保守规则对着本代第一次看到的那个「正好多一步」的暂定头 h(= lastW_)下的。h 只有两种来历:
            // 新一代的头(新一代起点 ≤ h),或 R1 窗口里上一代的旧头 —— 那样的话新一代是在 h 之后才开始发布的,到这一次
            // 至少已经发布了一笔;一笔的长度按上一代里量到过的最小步长估(观测值,不是上界),新一代起点就 ≤ w − 最小步长。
            // 锚点抬到不低于 w − 最小步长:两种来历下都不低于新一代起点(I2)。原地重算 / 位置连续的换代(写方这一步就是
            // 一块)锚点还是 h,只丢 [上一代最后观测到的头, h) 那一块;R1 窗口里新一代往前跳了不到 spanBound(上面那道
            // 复核拦不住)时,锚点被抬到新一代起点之上。只抬保守规则下的这种锚(显式记在 anchorAtStepHead_,不靠锚点数值
            // 相等去猜):锁步 / 同步 / 推迟锚定按读方自己的位置论证过本代起点,不动 —— 同步宿主上读方块会在事件点被切短,
            // 最小步长可能远小于一块,照抬会把读方正在读的块抬出当前窗(A-3 同步族实测:成功集合 ⊇ 旧读方当场不成立;锁步锚
            // 恰好落在 h 上的那一形见 test_mix_source [a13] (5))。残余见头注 R5。
            curVf_ = std::max(curVf_, stepMinPrev_ > 0 ? w - stepMinPrev_ : w);
        }
        anchorOnUnconfirmed_ = false;
        anchorFromStart_ = false;
        anchorOnOldHead_ = false;
        anchorAtStepHead_ = false;
        // 确认之前记下的写头(firstObservation 的 curHi_ = w)可能是上一代的旧头,不能算进本代的最大写头。
        curHi_ = 0;
        headTentative_ = false;
        headAtStep_ = false;
        confirmHead(w, prevN, ring);
    }
    else if (w < lastW_)
    {
        // 规则 5「其余回退」:同一代里写头往回走(不是 0)。写方协议里只有一个来源 —— 停走带静止重写:
        // 走带停着、宿主给的 t0 与上一块相同时写方不换代,照样写 [t0, t0+n) 并把写头发布到 t0+n
        // (InputProcessor 的跳变检测),这一块比上一块短,写头就往回退(A-3 同步族实测到)。写过的位置
        // 仍是这些位置的数据(时间线寻址),当前窗与本代最大写头 curHi_ 照旧,与旧实现逐块同读(I4)。
        // 但这一代的写头从此不再单调:换代后「新写头低于上一代最后观测到的头 ⇒ 一定是新一代写的」
        // (规则 3 保守规则前半)的前提没了 —— 上一代的旧头可能又退到了更低处。本代结束时不交出 refHi。
        headMonotonic_ = false;
        pcCur_.on = false; // [A-16] 写方同代原地重写过:之前拷下的版本可能已不是最后一次写入,从头拷
    }
    else
    {
        const int64_t step = w - lastW_;
        if (!startQuiet()) // 起播那一下的突发不算写方的常态,不带进下一代的上界。提前量同理,见 read 末尾。
        {
            // 读方漏读过(面板关掉这条轨一阵)的那一步是漏掉的整段,不是写方一次写的:算进来的话,漏得比一圈环还久时在途
            // 保护(inflightGuard)也比环还长,之后一块都读不到。读方自己跳变时照量:那可能真是写方一口气补渲染的;超过半圈
            // 环的不算,那是宿主停调 Output 期间写方走的整段。
            if (!skipped && !(jumped && step > ring / 2))
            {
                stepMaxCur_ = std::max(stepMaxCur_, step);
                stepMinCur_ = stepMinCur_ > 0 ? std::min(stepMinCur_, step) : step;
            }
        }
        if (prevOn_ && step > spanBound(prevN, ring))
        {
            prevOn_ = false; // 规则 6 末句:写方单块产出超过上界 ⇒ 本代禁用上一代窗
        }
        curHi_ = std::max(curHi_, w);
    }
    lastW_ = w;
}

void ShmRingMixSource::tryAnchor(int64_t t0, int64_t w, int n, int64_t slack, int64_t ring) noexcept
{
    // 「写头相对读方的位置不超过实测提前量上界」:读方跳到的位置就是写方本代的起点时,写头只能领先
    // 它一个提前量;领先得更多,说明写方本代起点在读方前面(读写目标不一致)或者这个头根本不是本代的。
    // 没量到过提前量(刚绑定)时退到旧实现的套圈界(一个环长)。slack = 本段之后这一宿主块还剩的长度
    // (超长块分段读,SL-523):写方已经写完整个宿主块,写头相对本段自然多领先这一截。
    const bool syncRule = jumpedAtGenStart_;
    const bool deferredRule = jumpedInGen_ && !jumpedAtGenStart_;
    const bool startSync = startWindow_ && syncRule && genBacklog_ < 2; // 见 setStartWindow(每代只用一次由下面那道门管)
    // 先接窗口:界是这一宿主块的尾(slack 就是本段之后到那里的长度)加上平时超出的量,不退到一个环长;读到第一块之前,同步
    // 规则不要求写头已确认、也不怕隔代。
    // 「写方这次起播写过」由 OutputSession 证明过了,见 setEarlyStart。
    const bool earlySync = earlyStart_ && !earlyGot_ && syncRule;
    const int64_t lim = startSync     ? -1
                        : earlyStart_ ? n + (earlyBlockOnly_ ? 0 : earlyOverRef(/*newGen=*/false, n + slack))
                                      : anchorLeadRef();
    const bool near = t0 <= w && (w - t0) <= (lim >= 0 ? lim : ring) + slack;
    // 锁步 = 上一代里写头从不领先读方超过一块(写方一次产出或读方一块,取大者),且曾恰好停在读方块尾。
    // 两条都要:写方领先时停调,读方追上冻住的写头那几块里「停在块尾」也会成立(那是追上,不是锁步)。
    // 锁步写方每次只比读方多写一块,「写头不超过上界」对它是精确的:写头领先读方 ≤ 上界 ⇔ 本代起点 ≤ t0。
    const bool lockstep = leadPrev_.samples > 0 && leadPrev_.lo <= 0 &&
                          leadPrev_.hi <= std::max<int64_t>(stepMaxPrev_, static_cast<int64_t>(n));

    // 规则 3 同步规则(读方在首次看到本代的那一块也跳了)与规则 4 推迟锚定(写方单独换代之后,读方
    // 第一次自己跳变):锚在读方自己的跳变落点之后的当前位置。每代只用一次 —— 读方之后的跳变与写方
    // 本代起点无关。积压了 ≥2 代时(中间有没见过的代),非锁步的写方先等写头确认是本代的再判(R3)。
    if ((syncRule || deferredRule) && !syncUsed_ && near &&
        (genBacklog_ < 2 || headConfirmed_ || lockstep || earlySync))
    {
        if (!curAnchored_)
        {
            anchorOnUnconfirmed_ = !headConfirmed_;
            anchorFromStart_ = startSync || earlySync;
            anchorOnOldHead_ = earlySync && earlyBlockOnly_ && w == earlyOldHead_;
        }
        curVf_ = curAnchored_ ? std::min(curVf_, t0) : t0;
        curAnchored_ = true;
        anchorAtStepHead_ = false; // [A-13] 锚改按读方自己的落点论证,不再是对着暂定头下的
        syncUsed_ = true;
        return;
    }
    if (curAnchored_)
    {
        return;
    }
    // 锁步写方单独换代(读方没跳:写方恢复调用 / 重新 prepare / 新实例接手):锁步的写方与读方处理同一个
    // 宿主块,它的新一代就从读方当前所在的块开始(I4,旧实现在同步宿主上就是这样读的)。「锁步」=
    // 上一代里写头从不领先读方超过一块、且曾恰好停在读方块尾(见上面 lockstep);写方领先(预取)时不走这条 —— 那正是 H4。
    if (!jumpedInGen_ && lockstep && near)
    {
        curVf_ = t0;
        curAnchored_ = true;
        anchorOnUnconfirmed_ = !headConfirmed_;
        anchorAtStepHead_ = false;
        return;
    }
    // 规则 3 保守规则:写头已确认是本代写的,就锚在它上面(它之下的本代数据从哪开始无从得知,
    // 能接住的由上一代窗接)。只是暂定的头(R5)也先锚,但记成「锚在未确认写头上」,写头第一次动时复核。
    if ((headConfirmed_ || headTentative_) && !headZero_)
    {
        curVf_ = w;
        curAnchored_ = true;
        anchorOnUnconfirmed_ = !headConfirmed_;
        anchorAtStepHead_ = headAtStep_ && !headConfirmed_; // [A-13] 对着「正好多一步」的暂定头下的锚
    }
}

// ---------------------------------------------------------------------------
// 认证:一块要读的每一帧都在当前窗里,或在上一代窗里且无别名
// ---------------------------------------------------------------------------

bool ShmRingMixSource::prevAliasFree(int64_t a0, int64_t a1, int64_t bLow, int64_t wN, int64_t ring) const noexcept
{
    // 新一代可能写过的位置 ⊆ [bLow, wN)(wN = 写头 + 在途保护)。上一代窗里的一帧 x 只在「新一代写过某个
    // 与 x 同槽、却不是 x 的位置」时才会被换掉:[bLow, wN) 里与 x 同余(mod 环长)的点只有一个,
    // 它不是 x 本身 ⇔ x 落在 [bLow, wN) 之外、且 (x − bLow) mod 环长 < wN − bLow。
    // x 落在 [bLow, wN) 本身时,那一格就算被新一代写过,写的也是 x 自己(时间线寻址),照读。
    // 这就是设计稿规则 6 的「p−w < R − (2·上界 + 余量) 或 p−w ≥ R」的精确形式(两支分别对应
    // 余数落在 wN − bLow 之上的前后两段)。
    const int64_t lw = wN - bLow;
    if (lw >= ring)
    {
        return false; // 新一代可能已经写满一整圈:上一代窗里没有哪一帧还保得住
    }
    const auto clear = [lw, ring, bLow](int64_t p0, int64_t p1) {
        if (p1 <= p0)
        {
            return true;
        }
        const int64_t r = floorMod(p0 - bLow, ring);
        return r >= lw && r + (p1 - p0) <= ring;
    };
    const int64_t m0 = std::max(a0, bLow);
    const int64_t m1 = std::min(a1, wN);
    if (m1 > m0)
    {
        return clear(a0, m0) && clear(m1, a1);
    }
    return clear(a0, a1);
}

ShmRingMixSource::AliasRef ShmRingMixSource::aliasRef(int64_t w, int64_t prevN, int64_t ring) const noexcept
{
    // 上一代窗别名判的参照,certify(拷贝前,写头 w)与 read() 的拷贝后复核(写头 w2)共用这一份 —— [A-6] 起收成一处,
    // 两处的判法不会各改各的(A-5 删除式 D15 那一格从此一处就同时打到两处)。
    // 新一代可能写过的跨度下界:写头已确认 → confirmHead 记下的界;还没确认(R1 / 暂定的头 R5):
    //   · 写头还停在上一代最后观测到的头(prevHi_)上:新一代一段都还没发布 —— 就算恰好发布到同一个值,它写的
    //     位置也都在这个头之下,与上一代窗里同位置同槽,换不掉别的位置 ⇒ 只剩在途那第一段落点不明(R1),不判;
    //   · 写头变了:可能是新一代发布了(也可能是上一代最后又多写了一笔),按「眼前这个写头就是新一代的」暂定
    //     估 —— 它若其实是上一代的旧头,这样估只会更保守;不估就会放过新一代已经换掉的槽。
    // 读方中间漏读过块时界定不了新一代写了多少,上一代窗不可用(bLowOk 为假)。
    AliasRef a;
    a.r1Trust = !prevBLowKnown_ && w == prevHi_;
    a.bLowOk = prevBLowKnown_ || contiguousInGen_;
    a.bLow = prevBLowKnown_ ? prevBLow_ : w - spanBound(prevN, ring) - framesSinceGen_;
    return a;
}

ShmRingMixSource::Cover ShmRingMixSource::certify(int64_t t0, int64_t t1, int64_t w, int64_t guard, int64_t prevN,
                                                  int64_t ring) const noexcept
{
    Cover c;
    // 当前窗 [vf, w),且本代在途的写(写头之后最多一个写方步长)不得套圈到窗里:位置 ≥ w + 保护 − 环长。
    // 旧实现的 `w − t0 ≤ 环长` 没算在途那一段;多了这道保护,写方领先接近一个环长时也不会读到被写了一半的槽。
    int64_t rest0 = t0;
    int64_t rest1 = t1;
    int64_t restB0 = 0;
    int64_t restB1 = 0;
    if (curAnchored_)
    {
        const int64_t cLo = std::max(curVf_, w + guard - ring);
        const int64_t i0 = std::max(t0, cLo);
        const int64_t i1 = std::min(t1, w);
        if (i1 > i0)
        {
            c.curLo = i0;
            c.curLen = i1 - i0;
            rest1 = i0; // 当前窗下方那一段
            restB0 = i1; // 当前窗上方那一段
            restB1 = t1;
        }
    }
    // [A-16] 私有段:上一代副本覆盖的那一段不查环。read() 的闩死判定没把副本作废时,本块整个在新一代已发布的最高写头
    // 之上,所以不会与当前窗相交(curLen == 0);万一相交就不用副本(只会少读,不会读错)。
    if (pcPrev_.on && c.curLen == 0)
    {
        const int64_t q0 = std::max(t0, pcPrev_.lo);
        const int64_t q1 = std::min(t1, pcPrev_.hi);
        if (q1 > q0)
        {
            c.privLo = q0;
            c.privLen = q1 - q0;
            rest0 = t0; // 副本下方那一段
            rest1 = q0;
            restB0 = q1; // 副本上方那一段
            restB1 = t1;
        }
    }
    // 新一代已发布过的最高写头:停走带静止重写会让写头退回,但退回之前写到过的位置照样换掉了同槽内容。
    const int64_t newHi = std::max(w, curHi_);
    // 新一代可能写过的跨度下界(别名判据用),判法见 aliasRef。
    const AliasRef a = aliasRef(w, prevN, ring);
    const auto prevCovers = [this, newHi, a, guard, ring](int64_t p0, int64_t p1) {
        if (p1 <= p0)
        {
            return true;
        }
        if (!prevOn_ || p0 < prevLo_ || p1 > prevHi_)
        {
            return false;
        }
        return a.r1Trust || (a.bLowOk && prevAliasFree(p0, p1, a.bLow, newHi + guard, ring));
    };
    if (!prevCovers(rest0, rest1) || !prevCovers(restB0, restB1))
    {
        return c;
    }
    c.prevA0 = rest0;
    c.prevA1 = rest1;
    c.prevB0 = restB0;
    c.prevB1 = restB1;
    c.ok = true;
    return c;
}

void ShmRingMixSource::countGap() noexcept
{
    gapCount_.fetch_add(1, std::memory_order_relaxed);
    readOkSinceGap_.store(false, std::memory_order_relaxed); // [A-6] 正向在场从这一笔缺口起重新算
}

int64_t ShmRingMixSource::unreadGrace(int64_t n, u32 sampleRate) const noexcept
{
    // 宽限 = max(200 ms 读方时间线, 2·实测提前量上界 + 本块长)(设计稿 §3.4;A-4 实测定案:N2a 那种「只在交接前后
    // 先算 Output」的已注入却读不到 < 150 ms,必须压在宽限之内;LS-14 / N2b 的告警要 ≤ 0.5 s)。按样本计:离线导出
    // 跑在墙钟前面多少倍都是同一条规则。没量到过提前量(本代之前一块都没在当前窗里读成功过)时只剩 200 ms 那一项。
    // 提前量那一项按设计稿的取值保留、不封顶:代价是写方领先很多的轨(预取提前量 L)上 H3 告警要约 2L 才亮 ——
    // 「≤ 0.5 s 告警」只在提前量约 200 ms 以内的轨上成立(LS-14 / N2b 都是 live 轨)。
    // 采样率取绑定时的快照(0 = 段头没写过,按 48 kHz 估;只影响宽限长短,不影响读不读)。
    const int64_t sr = sampleRate > 0 ? static_cast<int64_t>(sampleRate) : 48000;
    const int64_t floorSamples = sr * kUnreadGraceMs / 1000;
    const int64_t lead = leadHiRef();
    const int64_t byLead = lead >= 0 ? 2 * lead + n : 0;
    return std::max(floorSamples, byLead);
}

void ShmRingMixSource::countFailure(int64_t t0, int64_t t1, int64_t w, int64_t guard, int64_t ring,
                                    u32 sampleRate) noexcept
{
    // 旧实现的失准 / 饿读判别(P1-7),逐字保留:
    // 写方套圈(要读的数据已被覆盖)无条件算真失准。写头停滞 = 写方根本没在写(宿主在静音段挂起 Input /
    // bypass / 轨未激活),归 OutputSession 的 CH_SUSPENDED 管,不计失准。**本轮第一次失败不表态**:
    // 只有一个写头采样,判不出写方是在推进还是冻着,等下一块再比。本代还没在当前窗里读到过数据
    // (primed 之前)的失败这里不计 —— 空环 / 起播瞬间 / 宿主先渲染 Output / 换代交接中(ADR-002);
    // [A-6] 唯一的例外是同一段失败持续超过宽限(H3,见本函数末尾与头注「持续读不到」)。
    if (startQuiet())
    {
        handoverLossCount_.fetch_add(1, std::memory_order_relaxed); // 不计,也不给窗口之后留痕迹,见 setStartWindow
        return;
    }
    const u64 wu = static_cast<u64>(w);
    const bool lapped = w > t0 && (w - t0 > ring || w + guard - t0 > ring);
    const bool producerAdvancing = sawFail_ && wu != lastFailWriteHead_;
    lastFailWriteHead_ = wu;
    sawFail_ = true;
    if (primed_ && (lapped || producerAdvancing))
    {
        countGap(); // 缺口→该轨该块静音+失准计数
    }
    else if (primed_)
    {
        // 写头停滞造成的失败读:不计失准,但如实留痕 —— CH_SUSPENDED 靠它区分
        // 「写方停了」与「走带停了」(后者读得到数据,一次都不会走到这儿)。
        stallFailCount_.fetch_add(1, std::memory_order_relaxed);
    }

    // [A-5] 失败成因分流(只计数)。
    if (!curAnchored_)
    {
        handoverLossCount_.fetch_add(1, std::memory_order_relaxed); // 本代还锚不上:交接中
    }
    else if (t0 >= curVf_)
    {
        if (t1 > w && !lapped && producerAdvancing)
        {
            unprimedFailCount_.fetch_add(1, std::memory_order_relaxed); // (a) 写方在推进,却还没写到块尾
        }
    }
    else if (curVf_ <= w && producerAdvancing)
    {
        stuckBelowAnchorCount_.fetch_add(1, std::memory_order_relaxed); // (b) 块在锚点之下,上一代窗也接不住
    }
    else
    {
        handoverLossCount_.fetch_add(1, std::memory_order_relaxed);
    }

    // [A-6] 持续读不到(E1b,见头注)。只管 primed 之前:primed 之后的失败上面已按旧口径计过。
    if (!primed_)
    {
        if (!unreadRun_)
        {
            unreadRun_ = true;
            unreadFrom_ = t0;
        }
        // 这一块属于哪一形、给多长宽限。(a) 读方在锚点之上、写方还没写到块尾:宽限 G。(b) 读方在锚点之下、上一代
        // 窗接不住:读方要走完「锚点 − 自己」这一段才进当前窗,这一段不超过实测提前量上界(锚点 ≤ 写头,写头领先
        // 读方不超过上界),所以宽限是「上界 + G」—— 超过它还在锚点之下,就是锚错了(H1 的安全网)。其余形状
        // (还锚不上 / 锚点在写头之上 / 被套圈)不在 E1b 的口径里:它们不会在写方推进时持续(写头一动就能锚)。
        const int64_t graceA = unreadGrace(t1 - t0, sampleRate);
        int64_t limit = -1;
        if (curAnchored_ && t0 >= curVf_ && t1 > w && !lapped)
        {
            limit = graceA; // (a)
        }
        else if (curAnchored_ && t0 < curVf_ && curVf_ <= w)
        {
            limit = std::max<int64_t>(leadHiRef(), 0) + graceA; // (b)
        }
        // 写方停着的块不计(P1-7:那是挂起,不是失准);写方一动,这一块照计。
        if (limit >= 0 && producerAdvancing && t1 - unreadFrom_ > limit)
        {
            countGap(); // 缺口→失准计数(「路由失准」横幅)
            persistentFailCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

ShmRingMixSource::PreCopyPlan ShmRingMixSource::planPreCopy(const AudioRingBinding& b, int64_t w, bool flux,
                                                            int n) noexcept
{
    // [A-16] 拷贝条件比读当前窗更严:写头已确认是本代的、当前窗已锚定且锚点不是对着未确认写头下的、写头不是 0、
    // 写头归属明确(没有 flux)。确认之后锚点只降不升,所以拷下的帧恒在当时与此后的 [curVf_, curHi_) 里。
    PreCopyPlan plan;
    if (pcCap_ <= 0 || flux || w <= 0 || !curAnchored_ || !headConfirmed_ || headZero_ || anchorOnUnconfirmed_)
    {
        return plan;
    }
    // 区间:下沿 max(锚点, 写头 − P)(不是「写头 + 在途保护 − 环长」:本代在途写都在写头之上,P ≤ 环长/4 时踩不到
    // 这一段,见头注 DEP-2),上沿写头;接着 pcCur_ 往后拷,接不上(头一回 / 中间隔了超过 P)就从下沿重新起。
    // 每块至多拷 C = min(P, max(4096, 16 × 本块长)) 帧:突发之后分几块追平,不让一块的开销打爆小块长。
    const int64_t lo0 = std::max(curVf_, w - pcCap_);
    plan.restart = !(pcCur_.on && pcCur_.hi >= lo0);
    plan.a = plan.restart ? lo0 : pcCur_.hi;
    const int64_t budget = std::min<int64_t>(pcCap_, std::max<int64_t>(4096, int64_t{16} * n));
    plan.b = std::min(w, plan.a + budget);
    plan.on = plan.b > plan.a;
    if (plan.on)
    {
        copyFrames(pcCur_.buf, 0, static_cast<u64>(pcCap_ - 1), b.data, static_cast<u64>(b.geo.ringFrames) - 1u,
                   b.geo.channels, plan.a, plan.b);
    }
    return plan;
}

void ShmRingMixSource::commitPreCopy(const PreCopyPlan& plan, bool commit) noexcept
{
    if (!plan.on)
    {
        return;
    }
    if (commit)
    {
        if (plan.restart)
        {
            pcCur_.lo = plan.a;
        }
        pcCur_.hi = plan.b;
        pcCur_.lo = std::max(pcCur_.lo, plan.b - pcCap_); // 环形缓冲:新拷的这一截换掉了 P 帧之前的旧槽
        pcCur_.on = true;
        preCopyFrameCount_.fetch_add(static_cast<u64>(plan.b - plan.a), std::memory_order_relaxed);
        return;
    }
    // 拷贝期间换了代 / 写头往回走了 / 写方前进超过半环:这一截不可信,作废。接着往后拷的那种,缓冲里被这一截写坏的旧槽
    // 也让出(hi 不动);重新起的那种整个清空。
    if (plan.restart)
    {
        pcCur_.on = false;
    }
    else
    {
        pcCur_.lo = std::max(pcCur_.lo, plan.b - pcCap_);
        pcCur_.on = pcCur_.lo < pcCur_.hi;
    }
    preCopyDiscardCount_.fetch_add(1, std::memory_order_relaxed);
}

bool ShmRingMixSource::read(int64_t t0, float* dst, int n, u64 readerEpoch, int64_t hostBlockEnd) noexcept
{
    // 硬约束:本方法 acquire 的绑定裸指针只在「本块」内有效 —— 底层共享内存段由 OutputSession 的
    // SegmentHandle 500ms 宽限期(kReleaseGraceMs > 单块 wall-clock)保活,不得跨块持有裸指针(S1 验收)。
    const AudioRingBinding* b = binding_.load(std::memory_order_acquire);
    if (b == nullptr || !b->bound || dst == nullptr || n <= 0 || t0 < 0)
    {
        return false;
    }
    readAttemptCount_.fetch_add(1, std::memory_order_relaxed); // [A-6] 这一轨这一块确实被读了(成败不论)

    // 绑定指针变化(重绑 / 换环)→ 清窗、代际重来。换的是另一条环(attach / 改组)时与首次绑定同样
    // 处理(旧实现在这里把有效起点直接放在本块起点);同一条环重绑(几何改写)不当读方跳变。
    // 旧绑定由 owned_ 保活,比较 header 指针值是安全的(只比值,不解引用)。
    if (b != lastBinding_)
    {
        const bool otherRing = lastBinding_ == nullptr || lastBinding_->header != b->header;
        lastBinding_ = b;
        onRebind();
        // [A-16] 私有副本的容量按新绑定的环长重算(P = min(上限, 环长/4),见头注 DEP-2);onRebind 已清掉两个副本窗。
        pcCap_ = 0;
        if (pcStore_ != nullptr && pcFrames_ > 0)
        {
            pcCap_ = std::min<int64_t>(pcFrames_, static_cast<int64_t>(b->geo.ringFrames) / 4);
            pcCur_.buf = pcStore_.get();
            pcPrev_.buf = pcStore_.get() + pcFrames_ * 2;
        }
        if (otherRing)
        {
            // 另一条环 = 另一个写方:上一条环上量到的提前量与步长不属于它。
            podSeen_ = false;
            leadPrev_ = LeadStat{};
            stepMaxPrev_ = 0;
            stepMinPrev_ = 0;
        }
    }

    const int64_t ring = static_cast<int64_t>(b->geo.ringFrames);
    const int64_t t1 = t0 + n;

    // 规则 1:读方自身跳变只看自己的时间线代号。代号没变而时间线不连续 = 中间有块没读(本轨暂时
    // 不在注入集),不是跳变;代号没变、t0 也没变 = 停走带静止重读。
    const bool jumped = !podSeen_ || readerEpoch != pod_;
    const bool reread = !jumped && t0 == lastT0_;
    const bool skipped = !jumped && !reread && t0 != end_;
    const int64_t prevN = lastN_ > 0 ? lastN_ : n;
    podSeen_ = true;
    pod_ = readerEpoch;
    lastT0_ = t0;
    end_ = t1;
    lastN_ = n;
    if (jumped || skipped)
    {
        // [A-6] 读方自己跳了 / 中间漏读了块(本轨被移出注入集一段时间又回来):这一段读不到的时间线不连续,
        // 「持续读不到」重新起算(漏读期间读没读得到无从得知,不把它算进宽限)。停走带静止重读不在此列。
        unreadRun_ = false;
    }
    // [A-16] 私有副本的失效(头注「读方预拷贝」):读方跳了 / 漏读了 / 静止重读 ⇒ 离开了做上一代副本的那一遍,上一代副本
    // 作废;漏读 / 静止重读 ⇒ 写方可能在读方没看见的时候同代原地重写过,本代副本也清空(读方跳变不清它:写方本代写的
    // 照旧是这些位置的数据)。
    if (jumped || skipped || reread)
    {
        pcPrev_.on = false;
    }
    if (skipped || reread)
    {
        pcCur_.on = false;
    }

    // 规则 2:装载顺序 epoch → 写头 → epoch。两次 epoch 不同 = 装载期间正在换代,写头属于哪一代不明。
    AudioRingHeader* const h = b->header;
    const u64 e1 = h->epoch.load(std::memory_order_acquire);
    const int64_t w = asPos(h->write_head_samples.load(std::memory_order_acquire));
    const u64 e1b = h->epoch.load(std::memory_order_acquire);

    // 段头 channels 与快照比对(geometry-25hz,统筹定案 (a))。几何改写的顺序是「写 channels → 写头归零 →
    // epoch+1 → 写方按新布局写」,而 [M] 换绑最多晚 40ms:这期间按旧快照的声道步长读新布局的数据就是撕裂。
    // 段头值**只比对、不寻址**,寻址仍只用快照(几何纪律)。channels 是 plain u32(布局冻结,不能改成
    // atomic):偏移 16、4 字节对齐(SegmentLayout.h static_assert),x86 与 ARMv8 上对齐的 32 位读写
    // 都是单次访问原子的,读到的只会是改写前或改写后的整值;volatile 防止编译器把这次读拆开或合并到别处。
    // 读到旧值:写方还没换代、还没按新布局写,本块读到的仍是旧布局数据,读后的 epoch 复核接住期间的换代;
    // 读到新值(或任何不等于快照的值):整块不读。
    const u32 hdrChannels = *static_cast<const volatile u32*>(&h->channels);
    if (hdrChannels != b->geo.channels)
    {
        // [A-6] 单独计(A-5 时混在 handoverLoss 里)。它不是失准,也不碰「持续读不到」的计时:正在进行的那段连续
        // 失败不重新起算(几何改写不能掩盖真的读不到),但这一块不算进它的长度(几何改写的短暂丢失不能凑满宽限)——
        // 起点往后挪一块,「t1 − 起点」只剩真正读不到的那几块。[M] 换绑之后(≤ 一拍)由 onRebind 重新起算。
        // 起点可能被挪过之后几块的 t1(差为负)⇒ 那几块不计,方向安全;这里是有符号运算,别改成无符号差。
        layoutMismatchCount_.fetch_add(1, std::memory_order_relaxed);
        if (unreadRun_)
        {
            unreadFrom_ += n;
        }
        return false;
    }

    const bool flux = e1 != e1b;
    const u64 e = e1b;
    if (!genSeen_ || e != gen_)
    {
        newGeneration(e, w, flux, jumped, skipped, prevN, ring);
    }
    else
    {
        sameGeneration(w, flux, jumped, skipped, prevN, ring, std::max(t1, hostBlockEnd));
    }
    if (startWindow_ && !startWindowSawGen_)
    {
        // 这次起播写方还没写过(被旁路了,或者排在 Output 后面)。环里只有停走带时留下的东西,不读。见 setStartWindow。
        handoverLossCount_.fetch_add(1, std::memory_order_relaxed);
        framesSinceGen_ += n;
        return false;
    }
    if (!flux && w > 0)
    {
        tryAnchor(t0, w, n, hostBlockEnd > t1 ? hostBlockEnd - t1 : 0, ring);
    }

    const int64_t guard = inflightGuard();
    // [A-16] 闩死判定:新一代已发布的最高写头 + λ 没有落到本块起点之下(新一代发布到了读方附近:原地重算 / 位置连续的
    // 换代 / 前跳 / 停调恢复 / R1),或者还没量到过提前量 ⇒ 上一代副本作废,本代不再打开。
    // λ = min(P, 提前量上界 + 本块长)。
    if (pcPrev_.on)
    {
        const int64_t lead = leadHiRef();
        const int64_t newHi = std::max(w, curHi_);
        if (lead < 0 || newHi + std::min<int64_t>(pcCap_, lead + n) > t0)
        {
            pcPrev_.on = false;
            privateLatchOffCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const Cover c = certify(t0, t1, w, guard, prevN, ring);

    // 读样本(重叠语义:同一时间线位置后写覆盖先写 → 按地址读到的即「时间线正确者」)。
    // [J57] 按快照 channels(1|2)解码:stereo = interleaved LR(契约 v1.4)。[A-16] 私有段从上一代副本拷。
    const u64 mask = static_cast<u64>(b->geo.ringFrames) - 1u;
    const u32 nch = b->geo.channels;
    if (c.ok)
    {
        const int64_t p0 = c.privLen > 0 ? c.privLo : t1;
        const int64_t p1 = c.privLen > 0 ? c.privLo + c.privLen : t1;
        copyFrames(dst, t0, kLinear, b->data, mask, nch, t0, p0);
        copyFrames(dst, t0, kLinear, pcPrev_.buf, static_cast<u64>(pcCap_ - 1), nch, p0, p1);
        copyFrames(dst, t0, kLinear, b->data, mask, nch, p1, t1);
    }
    // [A-16] 预拷贝:成败都做(读不出这一块不妨碍把本代刚发布的帧备下)。
    const PreCopyPlan plan = planPreCopy(*b, w, flux, n);

    // 规则 7 撕裂复核:先 acquire 栅栏(让上面的数据读不会被挪到下面两次装载之后 —— 弱内存序平台
    // 上 seqlock 读侧的必要条件;x86 上它是空指令),再读 epoch 与写头。拷贝期间换了代,或本代在途的写
    // 套圈到了当前窗里那一段,整块弃用;上一代窗认领的段在新写头下重判一次别名。[A-16] 同一次 epoch / 写头决定
    // 预拷贝这一截提不提交;私有段不复核(私有缓冲没有并发写方)。
    u64 e2 = 0;
    int64_t w2 = 0;
    if (c.ok || plan.on)
    {
        std::atomic_thread_fence(std::memory_order_acquire);
        e2 = h->epoch.load(std::memory_order_relaxed);
        w2 = asPos(h->write_head_samples.load(std::memory_order_relaxed));
    }
    commitPreCopy(plan, e2 == e && w2 >= w && w2 - w <= ring / 2);
    if (!c.ok)
    {
        countFailure(t0, t1, w, guard, ring, b->geo.sampleRate);
        framesSinceGen_ += n;
        return false;
    }
    bool ok = e2 == e;
    if (ok && c.curLen > 0)
    {
        ok = w2 + guard <= c.curLo + ring;
    }
    const bool prevUsed = c.prevA1 > c.prevA0 || c.prevB1 > c.prevB0;
    if (ok && prevUsed)
    {
        // 上一代窗认领的段在拷贝之后的写头 w2 下重判一次别名(与 certify 同一个 aliasRef:w2 还停在上一代最后
        // 观测到的头上就不判,变了就按 w2 暂定)。写头已确认时 curHi_ 是本代发布过的最高写头;没确认时它可能是
        // 上一代的旧头,不算。
        const AliasRef a2 = aliasRef(w2, prevN, ring);
        const int64_t hi2 = prevBLowKnown_ ? std::max(w2, curHi_) : w2;
        ok = a2.r1Trust || (a2.bLowOk && prevAliasFree(c.prevA0, c.prevA1, a2.bLow, hi2 + guard, ring) &&
                            prevAliasFree(c.prevB0, c.prevB1, a2.bLow, hi2 + guard, ring));
    }
    framesSinceGen_ += n;
    if (!ok)
    {
        if (primed_)
        {
            countGap();
        }
        handoverLossCount_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    earlyGot_ = earlyStart_;
    if (c.curLen > 0 && !startQuiet())
    {
        primed_ = true; // 本代已在当前窗里确有可读数据,此后当前窗里的失败即真缺口
    }
    if (c.curLen == n && !startQuiet())
    {
        // 整块都在当前窗里:量一次「写头相对读方」的提前量(同步规则 / 锁步判别的尺子)。
        const int64_t ahead = w - t0;
        const int64_t past = w - t1;
        leadCur_.hi = leadCur_.samples > 0 ? std::max(leadCur_.hi, ahead) : ahead;
        leadCur_.lo = leadCur_.samples > 0 ? std::min(leadCur_.lo, past) : past;
        leadCur_.over = std::max(leadCur_.over, w - std::max(t1, hostBlockEnd));
        leadCur_.unbounded = leadCur_.unbounded || leadUnbounded_.load(std::memory_order_relaxed);
        ++leadCur_.samples;
    }
    if (c.privLen > 0)
    {
        privateReadCount_.fetch_add(1, std::memory_order_relaxed);
        privateFrameCount_.fetch_add(static_cast<u64>(c.privLen), std::memory_order_relaxed);
    }
    sawFail_ = false; // 成功一块即清停滞账:下一次失败重新从「写头是否在动」问起
    unreadRun_ = false; // [A-6] 读到了(哪个窗都算):「持续读不到」重新起算
    readOkSinceGap_.store(true, std::memory_order_relaxed); // [A-6] 正向在场(失准恢复的前提)
    readOkCount_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

} // namespace scvb::output
