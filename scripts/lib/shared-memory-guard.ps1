# issue #493:会加载真插件、或会写 SCVB 真实共享内存段的步骤,运行前后都要确认没有别的进程在用这些段。
# 由 scripts/gates.ps1(gate 6/7/8)、scripts/with-ipc-lock.ps1、scripts/build.ps1、scripts/s1-preflight.ps1 dot-source;
# 自测在 scripts/check-shared-memory-guard.ps1。
#
# 为什么需要:段名全机唯一,插件默认在组 1。开着加载了 SCVB 的 DAW 时跑 pluginval,会写进那个会话
# 正在用的段。IPC 测试锁挡不住 DAW —— DAW 不认识这把锁。
#
# 两条判据,任一命中就算「有人在用」:
#   ① 段存在:按名字只读打开(OpenFileMapping + FILE_MAP_READ),立刻关掉。不创建、不映射、不读写内容。
#      Windows 上段的寿命 = 还有没有句柄,所以「打得开」就是「此刻有进程开着它」。
#      打不开的原因只要不是「不存在」(例如权限不足:DAW 以管理员身份运行),一律按有人在用算。
#   ② 模块:本登录会话里有别的进程加载着 SCVB 的插件文件。只有 ① 会漏掉「插件已经加载、还没建段」
#      的宿主(例如没选 channel 的 Input);也靠它说出该关掉哪个程序。
#
# 例外:juce_vst3_helper 不算。它是编译时生成 moduleinfo.json 的 JUCE 工具,会短暂加载刚编出来的插件、
# 只读工厂信息;而别的 agent 编译本来就允许与 gate 6/7/8 并行(CLAUDE.md §2)。
#
# 查不出来的情形:
#   · 宿主以管理员身份运行(模块列表读不到)且此刻一个段都没开;
#   · 插件文件被改了名,且此刻一个段都没开;
#   · 检查通过之后才打开的宿主 —— 由 Invoke-ScvbExclusive 在运行期间每隔几秒重查 ②,结束后再查 ①②。
#     两次重查之间(几秒)对方的段可能已经被写过;运行期间开了又关掉的宿主可能漏掉。

# 与 src/core/ipc/SegmentLayout.h 的 segmentLogicalName / kMaxGroups / kMaxChannels 对应;自测逐项对拍。
$ScvbSegmentPrefix = 'SynchainSCVB.v1.'
$ScvbSegmentGroups = 8
$ScvbSegmentChannels = 15
$ScvbPluginModulePattern = '^SCVB (Input|Output|Monitor)\.(vst3|aaxplugin)$'
$ScvbIgnoredHosts = @('juce_vst3_helper')

function Get-ScvbSegmentName {
  param([string]$Prefix = $ScvbSegmentPrefix)
  foreach ($g in 1..$ScvbSegmentGroups) {
    foreach ($kind in @('registry', 'ctrl', 'viz')) { '{0}g{1}.{2}' -f $Prefix, $g, $kind }
    foreach ($n in 1..$ScvbSegmentChannels) {
      '{0}g{1}.audio.ch{2}' -f $Prefix, $g, $n
      '{0}g{1}.feat.ch{2}' -f $Prefix, $g, $n
    }
  }
}

function Initialize-ScvbNativeProbe {
  if ('ScvbGuard.Native' -as [type]) { return }
  # 模块枚举不用 [Diagnostics.Process]::Modules:它对每个模块多取好几项信息,六百多个进程实测要 27 秒;
  # Toolhelp 快照约 3 秒。
  Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;

namespace ScvbGuard
{
    // 边跑边收子进程的两路输出,按到达顺序排队。
    public sealed class OutputSink
    {
        readonly ConcurrentQueue<string> lines = new ConcurrentQueue<string>();
        readonly CountdownEvent open = new CountdownEvent(2);

        public OutputSink(Process p)
        {
            p.OutputDataReceived += OnLine;
            p.ErrorDataReceived += OnLine;
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
        }

        void OnLine(object sender, DataReceivedEventArgs e)
        {
            if (e.Data == null) open.Signal(); else lines.Enqueue(e.Data);
        }

        public string[] Take()
        {
            var got = new List<string>();
            string line;
            while (lines.TryDequeue(out line)) got.Add(line);
            return got.ToArray();
        }

        public bool WaitClosed(int milliseconds) { return open.Wait(milliseconds); }
    }

    public static class Native
    {
        const uint FILE_MAP_READ = 0x0004;
        const uint PROCESS_QUERY_INFORMATION = 0x0400;
        const uint PROCESS_VM_READ = 0x0010;
        const uint LIST_MODULES_ALL = 0x03;
        const uint TH32CS_SNAPMODULE = 0x08;
        const uint TH32CS_SNAPMODULE32 = 0x10;

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern IntPtr OpenFileMappingW(uint access, bool inherit, string name);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern IntPtr OpenProcess(uint access, bool inherit, int pid);
        [DllImport("kernel32.dll")]
        static extern bool CloseHandle(IntPtr h);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern bool K32EnumProcessModulesEx(IntPtr process, [Out] IntPtr[] modules, uint cb, out uint needed, uint filter);
        [DllImport("kernel32.dll", SetLastError = true)]
        static extern IntPtr CreateToolhelp32Snapshot(uint flags, int pid);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool Module32FirstW(IntPtr snapshot, ref ModuleEntry entry);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        static extern bool Module32NextW(IntPtr snapshot, ref ModuleEntry entry);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct ModuleEntry
        {
            public uint Size, ModuleId, ProcessId, GlobalUsage, ProcessUsage;
            public IntPtr BaseAddress;
            public uint BaseSize;
            public IntPtr Module;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Name;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string Path;
        }

        // 上一次扫描没命中的进程 → 当时的模块总字节数。总数没变就不重读模块名(读名字占绝大部分时间)。
        // 只对同一个匹配模式有效,换了模式就清空。
        static readonly Dictionary<int, uint> clean = new Dictionary<int, uint>();
        static string cleanPattern;

        // 0 = 段存在;2(ERROR_FILE_NOT_FOUND)= 不存在;其余 = 打不开的原因。
        public static int ProbeSegment(string name)
        {
            IntPtr h = OpenFileMappingW(FILE_MAP_READ, false, name);
            if (h == IntPtr.Zero) return Marshal.GetLastWin32Error();
            CloseHandle(h);
            return 0;
        }

        // 返回 "pid|进程名|模块名"。读不了的进程(权限不足、刚退出)跳过。
        // onlyChanged:只重读模块数变过的进程,给运行期间的反复检查用;起跑前和结束后的检查不用它。
        public static string[] FindModules(string pattern, bool onlyChanged)
        {
            var re = new Regex(pattern, RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
            var hits = new List<string>();
            if (cleanPattern != pattern) { clean.Clear(); cleanPattern = pattern; }
            int session = Process.GetCurrentProcess().SessionId;
            foreach (Process p in Process.GetProcesses())
            {
                using (p)
                {
                    try
                    {
                        if (p.SessionId != session) continue;
                        uint size = ModuleBytes(p.Id);
                        uint last;
                        if (onlyChanged && size != 0 && clean.TryGetValue(p.Id, out last) && last == size) continue;
                        List<string> names = ModuleNames(p.Id);
                        if (names == null) { clean.Remove(p.Id); continue; } // 没读到不等于没有,下次要重读
                        int found = hits.Count;
                        foreach (string m in names)
                            if (re.IsMatch(m)) hits.Add(p.Id + "|" + p.ProcessName + "|" + m);
                        if (hits.Count == found) clean[p.Id] = size; else clean.Remove(p.Id);
                    }
                    catch (InvalidOperationException) { }
                    catch (Win32Exception) { }
                }
            }
            return hits.ToArray();
        }

        static uint ModuleBytes(int pid)
        {
            IntPtr h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, false, pid);
            if (h == IntPtr.Zero) return 0;
            uint needed;
            bool ok = K32EnumProcessModulesEx(h, new IntPtr[1], (uint)IntPtr.Size, out needed, LIST_MODULES_ALL);
            CloseHandle(h);
            return ok ? needed : 0;
        }

        // 读不到时返回 null。
        static List<string> ModuleNames(int pid)
        {
            var names = new List<string>();
            var invalid = new IntPtr(-1);
            IntPtr snap = invalid;
            // 进程正在加载模块时会报 ERROR_BAD_LENGTH(24),官方文档要求重试。
            for (int i = 0; i < 20 && snap == invalid; i++)
            {
                snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
                if (snap == invalid && Marshal.GetLastWin32Error() != 24) return null;
                if (snap == invalid) Thread.Sleep(10);
            }
            if (snap == invalid) return null;
            var e = new ModuleEntry();
            e.Size = (uint)Marshal.SizeOf(typeof(ModuleEntry));
            for (bool ok = Module32FirstW(snap, ref e); ok; ok = Module32NextW(snap, ref e)) names.Add(e.Name);
            CloseHandle(snap);
            return names;
        }
    }
}
'@
}

# 判据 ①。返回说明文字的数组,空 = 没有人开着任何一个段。
function Get-ScvbSegmentInUse {
  param([string]$Prefix = $ScvbSegmentPrefix)
  Initialize-ScvbNativeProbe
  foreach ($n in (Get-ScvbSegmentName -Prefix $Prefix)) {
    $rc = [ScvbGuard.Native]::ProbeSegment("Local\$n")
    if ($rc -eq 0) { '共享内存段 {0} 正被某个进程使用' -f $n }
    elseif ($rc -ne 2) { '共享内存段 {0} 打不开(Win32 错误 {1}),按「有人在用」处理' -f $n, $rc }
  }
}

# 判据 ②。-OwnRootId:由我们自己启动的进程,它和它的子孙不算。
function Get-ScvbPluginHost {
  param([int]$OwnRootId = 0, [switch]$OnlyChanged, [string]$Pattern = $ScvbPluginModulePattern)
  Initialize-ScvbNativeProbe
  $hits = @([ScvbGuard.Native]::FindModules($Pattern, [bool]$OnlyChanged))
  if ($hits.Count -eq 0) { return }
  $parent = @{}
  if ($OwnRootId -ne 0 -and @($hits | Where-Object { [int]($_ -split '\|')[0] -ne $OwnRootId }).Count -gt 0) {
    # 查不到父子关系时宁可算成别人的:多中止一次,好过漏掉一个宿主。
    Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId -ErrorAction SilentlyContinue |
      ForEach-Object { $parent[[int]$_.ProcessId] = [int]$_.ParentProcessId }
  }
  foreach ($h in $hits) {
    $procId, $procName, $module = $h -split '\|'
    if ($procName -in $ScvbIgnoredHosts) { continue }
    # 扫描之后、查父子关系之前就退出了的进程:多半是我们自己启动的 pluginval 刚跑完,已经查不到它的父进程。
    # 已经退出的宿主不再占着段,不算;进程表整个查不到时($parent 为空)不走这一条。
    if ($parent.Count -gt 0 -and -not $parent.ContainsKey([int]$procId)) { continue }
    $own = $false
    $at = [int]$procId
    for ($i = 0; $OwnRootId -ne 0 -and $i -lt 32; $i++) {
      if ($at -eq $OwnRootId) { $own = $true; break }
      if (-not $parent.ContainsKey($at)) { break }
      $at = $parent[$at]
    }
    if (-not $own) { '{0}(pid {1})加载着 {2}' -f $procName, $procId, $module }
  }
}

# 两条判据合起来。段在上一个进程退出后可能晚一点才消失,所以命中时等一等、再查一次才定论。
function Get-ScvbSharedMemoryUse {
  param([int]$SettleSeconds = 2, [string]$Prefix = $ScvbSegmentPrefix)
  if ((@(Get-ScvbPluginHost) + @(Get-ScvbSegmentInUse -Prefix $Prefix)).Count -eq 0) { return }
  Start-Sleep -Seconds $SettleSeconds
  Get-ScvbPluginHost
  $segments = @(Get-ScvbSegmentInUse -Prefix $Prefix)
  if ($segments.Count -eq 0) { return }
  # 占着段的也可能是本仓自己的测试程序(例如 ctest 超时留下的),它们不加载插件文件,单独点名。
  Get-Process -Name 'scvb_*' -ErrorAction SilentlyContinue |
    ForEach-Object { '{0}(pid {1})是本仓的测试程序,可能是它占着下面的段' -f $_.ProcessName, $_.Id }
  $segments
}

function Write-ScvbSharedMemoryUse {
  param([string[]]$Use, [string]$Headline)
  Write-Host ('  [shm-guard] {0}' -f $Headline) -ForegroundColor Red
  $Use | Select-Object -First 8 | ForEach-Object { Write-Host ('    ' + $_) -ForegroundColor Red }
  if ($Use.Count -gt 8) { Write-Host ('    …… 共 {0} 条' -f $Use.Count) -ForegroundColor Red }
  Write-Host '    请先关掉加载了 SCVB 的 DAW(上面列了程序名的就关那一个;scvb_* 是测试残留或别人正在跑的测试),再重跑。只移除插件不一定够:DAW 可能还占着段。' -ForegroundColor Yellow
}

# 在「没有别人用 SCVB 共享内存」的前提下跑一个外部命令。
#
# 返回对象:
#   Status   'ok'     = 前、中、后三次检查都没发现别人(命令本身成没成功看 ExitCode)
#            'before' = 起跑前就有人在用,命令没有执行
#            'during' = 运行期间有别的进程加载了插件,已中止我们启动的命令
#            'after'  = 命令跑完了,但还有别人开着段,结果作废
#            'error'  = 检查本身或启动失败,命令没有执行或已中止
#            'override' = 给了 -Allow 而且确实发现有人在用;命令照跑,结果不可信
#   Use / ExitCode / Output 按字面;Output 按到达顺序混合两路输出。-Echo 时边跑边打印(仍会放进 Output)。
# 调用方只有在 Status 是 'ok'(或显式放行的 'override')时才能看 ExitCode。
#
# -FindUse / -FindHost 只给自测换成假探针用。
function Invoke-ScvbExclusive {
  param(
    [Parameter(Mandatory)][string]$FilePath,
    [string[]]$ArgumentList = @(),
    [switch]$Allow,
    [switch]$Echo,
    [double]$PollSeconds = 2,
    [scriptblock]$FindUse = { Get-ScvbSharedMemoryUse },
    [scriptblock]$FindHost = { param($ownRootId) Get-ScvbPluginHost -OwnRootId $ownRootId -OnlyChanged }
  )
  $r = [pscustomobject]@{ Status = 'error'; Use = @(); ExitCode = $null; Output = @() }
  $proc = $null
  $captured = [System.Collections.Generic.List[string]]::new()
  $drain = { foreach ($line in $sink.Take()) { $captured.Add($line); if ($Echo) { Write-Host $line } } }
  try {
    Initialize-ScvbNativeProbe
    $before = @(& $FindUse)
    if ($before.Count -gt 0) {
      $r.Use = $before
      if (-not $Allow) {
        $r.Status = 'before'
        Write-ScvbSharedMemoryUse -Use $before -Headline '有别的进程在用 SCVB 共享内存,这一步没有执行:'
        return $r
      }
      Write-ScvbSharedMemoryUse -Use $before -Headline '有别的进程在用 SCVB 共享内存;已显式放行,照跑(会写进那个会话,结果不可信):'
    }

    $psi = [System.Diagnostics.ProcessStartInfo]::new($FilePath)
    foreach ($a in $ArgumentList) { $psi.ArgumentList.Add($a) }
    $psi.WorkingDirectory = (Get-Location).ProviderPath
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    $sink = [ScvbGuard.OutputSink]::new($proc)

    $foreign = @()
    while (-not $proc.WaitForExit([int]($PollSeconds * 1000))) {
      . $drain
      if ($Allow) { continue }
      $foreign = @(& $FindHost $proc.Id)
      if ($foreign.Count -gt 0) {
        try { $proc.Kill($true) } catch {}   # 扫描的几秒里它可能已经自己退出了
        [void]$proc.WaitForExit(10000)
        break
      }
    }
    # 孙进程可能还握着管道,所以要有上界;到点时已经收到的照样保留。
    $closed = $sink.WaitClosed(30000)
    . $drain
    if (-not $closed) { $captured.Add('[shm-guard] 命令已退出,但输出管道 30 秒内没有关闭,上面的输出可能不全') }
    $r.Output = $captured.ToArray()
    $r.ExitCode = $proc.ExitCode

    if ($foreign.Count -gt 0) {
      $r.Status = 'during'
      $r.Use = $foreign
      Write-ScvbSharedMemoryUse -Use $foreign -Headline '运行期间有别的进程加载了 SCVB,已中止这一步。那个会话的共享内存可能已经被写过,请重新打开它的工程:'
      return $r
    }
    $after = @(& $FindUse)
    if ($Allow) {
      $r.Use = @(@($r.Use) + $after | Select-Object -Unique)
      $r.Status = if ($r.Use.Count -gt 0) { 'override' } else { 'ok' }
      return $r
    }
    if ($after.Count -gt 0) {
      $r.Status = 'after'
      $r.Use = $after
      Write-ScvbSharedMemoryUse -Use $after -Headline '命令跑完后还有别的进程在用 SCVB 共享内存,这一步的结果作废。那个会话的共享内存可能已经被写过,请重新打开它的工程:'
      return $r
    }
    $r.Status = 'ok'
    return $r
  }
  catch {
    # 检查做不了就等于不知道有没有人在用:不放行。
    $r.Status = 'error'
    Write-Host ('  [shm-guard] 检查或启动失败,这一步不算通过:{0}' -f $_.Exception.Message) -ForegroundColor Red
    return $r
  }
  finally {
    if ($null -ne $proc) {
      if (-not $proc.HasExited) { try { $proc.Kill($true) } catch {} }
      $proc.Dispose()
    }
  }
}

# 汇总表标签的后缀;'ok' 时为空串。
function Get-ScvbExclusiveNote {
  param([string]$Status)
  switch ($Status) {
    'ok' { '' }
    'before' { '(有程序在用 SCVB 共享内存,未执行)' }
    'during' { '(运行中有程序加载了 SCVB,已中止)' }
    'after' { '(运行期间有程序打开了 SCVB 共享内存,结果作废)' }
    'override' { '(-AllowOpenDaw 放行:有程序在用 SCVB 共享内存,结果不可信)' }
    default { '(SCVB 共享内存检查失败)' }
  }
}
