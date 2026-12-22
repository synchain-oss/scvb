// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// [#31] 真实共享内存测试的组号约定:**g1 / g2 留给正在运行的宿主会话,测试一律不碰**。
//
// 段名 `SynchainSCVB.v1.g{G}.…` 全机唯一,而插件默认就落在 g1。测试若也用 g1 / g2:宿主开着时
// claim 会撞上活的槽位(误报失败),`resetRegistry` 还会把那个会话的登记段整段清零。
// exclusive_guard.h 的互斥只挡测试进程互撞,挡不住宿主。
//
// 各套实际占用哪些组,见 exclusive_guard.h 头注那张表(g3-g8 跨套件都有重叠,靠那把互斥串行);
// 这里只管「不许用哪两个」。边界:用户把宿主切到 g3-g8 时仍可能相撞,这里不管。
//
// 约束分两处生效,都是运行期、在碰到段**之前**就拒绝:
//   · 本进程:用 TestSegmentBackend 代替 PlatformSegmentBackend,可写打开 g1 / g2 的段会抛异常;
//   · 对端进程:scvb_ipc_peer 收到 g1 / g2(或漏传 --group)时直接退出,退出码 kPeerReservedGroupExit。
//
// 异常文案一律 ASCII(理由见 exclusive_guard.h)。

#include <cstddef>
#include <stdexcept>
#include <string>

#include "ipc/PlatformSegmentBackend.h"
#include "ipc/SegmentLayout.h"

namespace scvb::testsupport
{

inline constexpr u32 kFirstTestGroup = 3; // g1 / g2 归宿主会话
inline constexpr int kPeerReservedGroupExit = 64;

constexpr bool isTestGroup(long long group)
{
    return group >= static_cast<long long>(kFirstTestGroup) && group <= static_cast<long long>(kMaxGroups);
}

// 对端命令行的组号参数。
inline std::string groupArg(u32 group)
{
    return "--group=" + std::to_string(group);
}

// PlatformSegmentBackend 的转发壳:可写打开 g1 / g2 的段时抛异常,其余行为不变。
// 只读打开不拦(不建段、不写段,打扰不到宿主)。
class TestSegmentBackend final : public ISegmentBackend
{
public:
    InitResult createOrOpen(const std::wstring& name, std::size_t size, SegmentView& view) override
    {
        refuseReserved(name);
        return real_.createOrOpen(name, size, view);
    }
    InitResult openExisting(const std::wstring& name, SegmentView& view) override
    {
        refuseReserved(name);
        return real_.openExisting(name, view);
    }
    InitResult openExistingReadOnly(const std::wstring& name, SegmentView& view) override
    {
        return real_.openExistingReadOnly(name, view);
    }
    void unmap(SegmentView& view) override { real_.unmap(view); }
    void tryLock(const SegmentView& view) override { real_.tryLock(view); }

private:
    static void refuseReserved(const std::wstring& name)
    {
        for (u32 g = 1; g < kFirstTestGroup; ++g)
        {
            if (name.find(L"SynchainSCVB.v1.g" + std::to_wstring(g) + L".") != std::wstring::npos)
            {
                throw std::logic_error("[#31] tests must not open g1/g2 segments: a running host session may own them");
            }
        }
    }

    PlatformSegmentBackend real_;
};

} // namespace scvb::testsupport
