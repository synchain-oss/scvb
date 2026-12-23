// SPDX-License-Identifier: GPL-3.0-or-later
// =============================================================================
// 页面级冒烟 / 探针 / 截图脚本共用:**建浏览器配置目录、收浏览器、删目录**。
//
// 为什么要它:各脚本原来都是 `chrome.kill()` 之后立刻 `rmSync`,报错被空 `catch {}` 吞掉。
// Windows 上实测 26 套里 17 套这一步失败(`EBUSY … Default\Account Web Data`):`kill()` 只是发出终止请求,
// 不等进程退出,而且只管主进程 —— 存储、网络等子进程那时还占着文件。失败一次就留下一个目录。
//
// 全程**同步**:`process.on("exit")` 里只能做同步收尾,而成功、失败、异常三条路最后都过那里。
//
// 边界:本进程自己被强杀时(`taskkill /F`、SIGKILL)什么都跑不到,那种情况仍会留下目录。
// =============================================================================
import { spawnSync } from "node:child_process";
import { mkdtempSync, rmSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";

// 本进程自己建出来的目录。删除只认这张表,绝不按名字去找。
const owned = new Set();

const REMOVE_DEADLINE_MS = 20000;
const REMOVE_STEP_MS = 50;
// 「还有人占着 / 还在写」这一类才值得等;别的错误等也没用。
const BUSY = new Set(["EBUSY", "EPERM", "EACCES", "ENOTEMPTY"]);

/**
 * 在系统临时目录下建一个本次专用的浏览器配置目录,并记下它归本进程所有。
 *
 * ⚠ `prefix` 必须在**调用处**写成 `"scvb-<套名>-"` 这样的双引号字面量:`scripts/gates.ps1`(3e)
 * 与 `.github/workflows/format.yml` 靠抓源码里的这个字面量,把残留的浏览器进程归到具体某一套。
 * 改成变量、模板串或在这里自动拼,那道归属判断就会失效(残留只报不判负)。
 */
export function createProfileDir(prefix) {
    const dir = mkdtempSync(join(tmpdir(), prefix));
    owned.add(dir);
    return dir;
}

/**
 * 结束**本脚本 spawn 出来的**浏览器。已退出 / 没起来过则什么都不做。
 * Windows 上结束整棵进程树;POSIX 上只给主进程发信号,子进程与它断开后自己退 ——
 * 那一小段时间里目录可能还在被写,由下面 removeDir 的轮询兜住。
 */
function killTree(child) {
    // exitCode / signalCode 都还空着 ⇒ node 仍持有这个进程的句柄,pid 不会被系统挪给别人。
    if (!child?.pid || child.exitCode !== null || child.signalCode !== null)
        return;
    if (process.platform === "win32") {
        // 必须先于 child.kill():主进程一没,/T 就找不到它的子进程了。
        spawnSync(
            join(
                process.env.SystemRoot || "C:\\Windows",
                "System32",
                "taskkill.exe",
            ),
            ["/PID", String(child.pid), "/T", "/F"],
            { stdio: "ignore", windowsHide: true, timeout: 10000 },
        );
    }
    // POSIX 走 SIGKILL:SIGTERM 会让 Chrome 边退边往配置目录里写,和下面的删除打架。
    child.kill("SIGKILL");
}

/** 删目录;被占用就轮询到放开为止(有上界)。返回 null = 删掉了,否则是最后一次的错误。 */
function removeDir(dir) {
    const t0 = Date.now();
    for (;;) {
        try {
            rmSync(dir, { recursive: true, force: true });
            return null;
        } catch (e) {
            if (!BUSY.has(e.code) || Date.now() - t0 > REMOVE_DEADLINE_MS)
                return e;
        }
        // 同步等一拍(exit 处理器里没有事件循环可等)。
        Atomics.wait(
            new Int32Array(new SharedArrayBuffer(4)),
            0,
            0,
            REMOVE_STEP_MS,
        );
    }
}

/**
 * 收掉浏览器并删掉它的配置目录。可重复调用;**从不抛错**,也不改退出码 ——
 * 删不掉只打印一行提醒:残留目录不是被测行为,不该让用例变红,但也不能没人知道。
 */
export function disposeBrowser(child, dir) {
    try {
        killTree(child);
    } catch (e) {
        console.warn(`  [WARN] 结束浏览器进程失败:${e.message}`);
    }
    if (!owned.has(dir)) return;
    owned.delete(dir);
    const err = removeDir(dir);
    if (err)
        console.warn(
            `  [WARN] 浏览器临时目录没删掉,请手动删除:${dir}(${err.code || ""} ${err.message})`,
        );
}

/** 给没有自己 `teardown()` 的脚本用:正常结束、抛错、Ctrl+C 都会收掉浏览器和目录。 */
export function disposeBrowserOnExit(child, dir) {
    process.on("exit", () => disposeBrowser(child, dir));
    for (const sig of ["SIGINT", "SIGTERM"])
        process.on(sig, () => process.exit(130));
}
