<#
.SYNOPSIS  自测「别的程序在用 SCVB 共享内存时,gate 6/7/8 不跑」(scripts/lib/shared-memory-guard.ps1;issue #493)。
.DESCRIPTION
  四组,都不加载插件、不碰真实段名:
    A 对拍:段名、组数、声道数与 src/core/ipc/SegmentLayout.h 一致;插件文件名的认法。
    B 流程:Invoke-ScvbExclusive 在前 / 中 / 后三个时刻发现占用、检查失败、显式放行时各怎么处理(假探针 + 真子进程)。
    C 接线:从 gates.ps1 取出 gate 6 / 7 / 8 的原文,换上假的执行函数跑一遍,看每种结果记成 PASS 还是 FAIL。
    D 真探针:子进程用测试专用的名字建段、加载改了名的系统 DLL,看查不查得到。只在 Windows 上跑。
  执行者:gates.ps1 的 Gate 3i(四组)与 format.yml 的 docs-truth(跑在 ubuntu 上,只有 A / B / C)。
.EXAMPLE   pwsh scripts/check-shared-memory-guard.ps1
#>
#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'lib/shared-memory-guard.ps1')
$RepoRoot = Split-Path -Parent $PSScriptRoot

$fails = @()
$cells = 0
function Assert-Cell {
  param([string]$Name, [bool]$Ok, [string]$Detail = '')
  $script:cells++
  if (-not $Ok) { $script:fails += ('{0} {1}' -f $Name, $Detail) }
}

$pwshExe = (Get-Process -Id $PID).Path
$tag = [guid]::NewGuid().ToString('N')
$tmp = Join-Path ([IO.Path]::GetTempPath()) "scvb-shm-guard-$tag"
$children = @()
function Start-Child {
  param([string]$Code)
  $psi = [System.Diagnostics.ProcessStartInfo]::new($pwshExe)
  foreach ($a in @('-NoProfile', '-Command', $Code)) { $psi.ArgumentList.Add($a) }
  $psi.UseShellExecute = $false
  $p = [System.Diagnostics.Process]::Start($psi)
  $script:children += $p
  return $p
}
function Wait-File {
  param([string]$Path)
  for ($i = 0; $i -lt 300 -and -not (Test-Path $Path); $i++) { Start-Sleep -Milliseconds 100 }
  if (-not (Test-Path $Path)) { throw "子进程 30 秒内没有就绪:$Path" }
}

try {
  New-Item -ItemType Directory $tmp | Out-Null

  # ---- A 对拍 ----
  $layout = Get-Content -Raw (Join-Path $RepoRoot 'src/core/ipc/SegmentLayout.h')
  Assert-Cell 'A 组数' ($layout -match 'kMaxGroups = (\d+);' -and [int]$Matches[1] -eq $ScvbSegmentGroups)
  Assert-Cell 'A 声道数' ($layout -match 'kMaxChannels = (\d+);' -and [int]$Matches[1] -eq $ScvbSegmentChannels)
  $fn = [regex]::Match($layout, '(?s)std::wstring segmentLogicalName\(.*?\n\}').Value
  $parts = @([regex]::Matches($fn, 'L"([^"]+)"') | ForEach-Object { $_.Groups[1].Value })
  $want = @(($ScvbSegmentPrefix + 'g'), '.', 'registry', 'audio.ch', 'feat.ch', 'ctrl', 'viz')
  Assert-Cell 'A 段名的组成' (($parts -join '|') -ceq ($want -join '|')) ("SegmentLayout.h 里是 " + ($parts -join '|'))
  # 探针查的是 `Local\` 命名空间,产品建段的每一处都得是它。
  $made = @(Get-ChildItem (Join-Path $RepoRoot 'src') -Recurse -File -Include '*.cpp', '*.h' | Select-String -Pattern 'return (.*)segmentLogicalName\(' |
      ForEach-Object { $_.Matches[0].Groups[1].Value })
  Assert-Cell 'A 命名空间' ($made.Count -gt 0 -and @($made | Where-Object { $_ -cne 'L"Local\\" + ' }).Count -eq 0) ($made -join ';')
  $names = @(Get-ScvbSegmentName)
  Assert-Cell 'A 段名个数' (@($names | Select-Object -Unique).Count -eq 8 * (3 + 2 * 15)) ("实得 {0}" -f $names.Count)
  foreach ($n in @('g1.registry', 'g1.ctrl', 'g8.viz', 'g1.audio.ch1', 'g8.feat.ch15')) {
    Assert-Cell "A 含 $n" ($names -ccontains ('SynchainSCVB.v1.' + $n))
  }
  foreach ($n in @('SCVB Input.vst3', 'SCVB Output.vst3', 'SCVB Monitor.vst3', 'SCVB Input.aaxplugin')) {
    Assert-Cell "A 认得 $n" ($n -match $ScvbPluginModulePattern)
  }
  foreach ($n in @('Synchain Bridge.vst3', 'SCVB Input.vst3.dll', 'My SCVB Input.vst3')) {
    Assert-Cell "A 不误认 $n" ($n -notmatch $ScvbPluginModulePattern)
  }

  # ---- B 流程 ----
  $none = { }
  $busy = { '假占用者' }
  $script:scan = 0
  $busyAfter = { if ($script:scan++ -gt 0) { '假占用者' } }
  function Invoke-Case {
    # 子进程写 started,睡 SleepMs,再写 finished,最后以 ExitCode 退出。
    param([int]$ExitCode = 0, [int]$SleepMs = 0, [switch]$Allow, [scriptblock]$FindUse = $none, [scriptblock]$FindHost = $none)
    $script:scan = 0
    Remove-Item (Join-Path $tmp 'started'), (Join-Path $tmp 'finished') -ErrorAction SilentlyContinue
    $code = "Set-Content '$tmp/started' x; 'to-out'; [Console]::Error.WriteLine('to-err'); Start-Sleep -Milliseconds $SleepMs; Set-Content '$tmp/finished' x; exit $ExitCode"
    $r = Invoke-ScvbExclusive -FilePath $pwshExe -ArgumentList @('-NoProfile', '-Command', $code) -Allow:$Allow -PollSeconds 0.5 -FindUse $FindUse -FindHost $FindHost 6>$null
    $r | Add-Member Started (Test-Path (Join-Path $tmp 'started'))
    $r | Add-Member Finished (Test-Path (Join-Path $tmp 'finished'))
    return $r
  }
  $r = Invoke-Case
  Assert-Cell 'B 没有占用:照跑' ($r.Status -eq 'ok' -and $r.ExitCode -eq 0 -and $r.Finished) "Status=$($r.Status)"
  Assert-Cell 'B 两路输出都要拿到' (($r.Output -contains 'to-out') -and ($r.Output -contains 'to-err')) ($r.Output -join '|')
  $echoed = @(Invoke-ScvbExclusive -Echo -FilePath $pwshExe -ArgumentList @('-NoProfile', '-Command', "'echo-me'") -FindUse $none -FindHost $none 6>&1 | Where-Object { "$_" -eq 'echo-me' })
  Assert-Cell 'B -Echo 要打印出来' ($echoed.Count -eq 1)
  $r = Invoke-Case -ExitCode 3
  Assert-Cell 'B 命令自己失败:退出码要透传' ($r.Status -eq 'ok' -and $r.ExitCode -eq 3) "ExitCode=$($r.ExitCode)"
  $r = Invoke-Case -FindUse $busy
  Assert-Cell 'B 起跑前有占用:不执行' ($r.Status -eq 'before' -and -not $r.Started -and $r.Use.Count -eq 1) "Status=$($r.Status) Started=$($r.Started)"
  $r = Invoke-Case -FindHost { if (Test-Path "$tmp/started") { '假宿主' } } -SleepMs 20000
  Assert-Cell 'B 运行期间冒出宿主:中止' ($r.Status -eq 'during' -and $r.Started -and -not $r.Finished) "Status=$($r.Status) Finished=$($r.Finished)"
  $r = Invoke-Case -FindUse $busyAfter
  Assert-Cell 'B 跑完还有占用:作废' ($r.Status -eq 'after' -and $r.Finished) "Status=$($r.Status)"
  $r = Invoke-Case -FindUse { throw '探针坏了' }
  Assert-Cell 'B 检查失败:不执行' ($r.Status -eq 'error' -and -not $r.Started) "Status=$($r.Status) Started=$($r.Started)"
  $r = Invoke-Case -FindHost { throw '探针坏了' } -SleepMs 20000
  Assert-Cell 'B 运行期间检查失败:中止' ($r.Status -eq 'error' -and -not $r.Finished) "Status=$($r.Status)"
  $r = Invoke-Case -FindUse $busy -Allow
  Assert-Cell 'B 显式放行且有占用:照跑但标出来' ($r.Status -eq 'override' -and $r.Finished -and $r.ExitCode -eq 0) "Status=$($r.Status)"
  $r = Invoke-Case -Allow
  Assert-Cell 'B 显式放行而没有占用:就是 ok' ($r.Status -eq 'ok') "Status=$($r.Status)"
  $r = Invoke-ScvbExclusive -FilePath (Join-Path $tmp 'no-such.exe') -FindUse $none -FindHost $none 6>$null
  Assert-Cell 'B 命令起不来:不算通过' ($r.Status -eq 'error') "Status=$($r.Status)"

  # ---- C 接线 ----
  $gatesPath = Join-Path $RepoRoot 'scripts/gates.ps1'
  $ast = [System.Management.Automation.Language.Parser]::ParseFile($gatesPath, [ref]$null, [ref]$null)
  # 直接调用 ctest / pluginval 就绕过了检查,不管写在哪里。
  foreach ($file in @('gates.ps1', 'build.ps1')) {
    $fileAst = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $PSScriptRoot $file), [ref]$null, [ref]$null)
    $direct = @($fileAst.FindAll({ param($n)
          $n -is [System.Management.Automation.Language.CommandAst] -and
          $n.CommandElements[0].Extent.Text -match '^["'']?(\$PluginvalExe|\$ctestCmd(\.Source)?|(.*[\\/])?(ctest|pluginval)(\.exe)?)["'']?$' }, $true))
    Assert-Cell "C $file 不得直接调用 ctest / pluginval" ($direct.Count -eq 0) (($direct | ForEach-Object { '行 ' + $_.Extent.StartLineNumber }) -join '、')
  }

  function Get-GateBlock {
    param([string]$Condition)
    $hit = @($ast.FindAll({ param($n)
          $n -is [System.Management.Automation.Language.IfStatementAst] -and $n.Clauses[0].Item1.Extent.Text -eq $Condition }, $true) |
        Where-Object { $_.Extent.Text -match 'Invoke-ScvbExclusive' })
    if ($hit.Count -ne 1) { throw ('gates.ps1 里「if ({0})」且调用 Invoke-ScvbExclusive 的块应当恰好一个,实得 {1}' -f $Condition, $hit.Count) }
    return $hit[0].Extent.Text
  }
  $gateBlocks = [ordered]@{
    '6 ctest'                = Get-GateBlock '-not $cmakeCmd -or -not $ctestCmd'
    '7 pluginval 非 GUI'      = Get-GateBlock '-not $runGate7'
    '8 pluginval 全量含 GUI' = Get-GateBlock '-not $runGate8'
  }
  function Invoke-GateBlock {
    param([string]$Text, [string]$FakeStatus, $FakeExit, [bool]$AllowOpenDaw, [string[]]$FakeOutput = @())
    # 下面这些名字都是 gate 原文要用到的;在本函数的作用域里换成替身。
    $BuildDir = Join-Path $tmp 'build'; $Config = 'Release'; $ScvbVst3BundleCount = 3; $NoIpcLock = $false
    $PluginvalExe = $pwshExe; $runGate7 = $true; $runGate8 = $true
    $cmakeCmd = $ctestCmd = [pscustomobject]@{ Source = $pwshExe }
    $calls = [System.Collections.Generic.List[object]]::new()
    $rows = [System.Collections.Generic.List[object]]::new()
    function Get-ScvbTestLeftover { return , @() }
    function Find-ScvbVst3Bundle { foreach ($n in 'Input', 'Output', 'Monitor') { [pscustomobject]@{ Name = "SCVB $n.vst3"; FullName = "x/SCVB $n.vst3" } } }
    function New-ScvbMutex { [System.Threading.Mutex]::new($false) }
    function Wait-ScvbMutex { param($Mutex) $Mutex.WaitOne() }
    function Set-Skip { param($Name) $rows.Add([pscustomobject]@{ Name = $Name; Pass = 'SKIP' }) }
    function Set-Gate { param($Name, [bool]$Pass) $rows.Add([pscustomobject]@{ Name = $Name; Pass = $Pass }) }
    function Invoke-ScvbExclusive {
      param($FilePath, $ArgumentList, [switch]$Allow, [switch]$Echo, $FindUse, $FindHost)
      $calls.Add([pscustomobject]@{ Allow = [bool]$Allow; Faked = ($null -ne $FindUse -or $null -ne $FindHost) })
      [pscustomobject]@{ Status = $FakeStatus; Use = @(); ExitCode = $FakeExit; Output = $FakeOutput }
    }
    $null = . ([scriptblock]::Create($Text)) 6>$null
    return [pscustomobject]@{ Rows = $rows; Calls = $calls }
  }
  foreach ($gate in $gateBlocks.Keys) {
    foreach ($case in @(
        @{ S = 'ok'; X = 0; Pass = $true }, @{ S = 'ok'; X = 1; Pass = $false },
        @{ S = 'before'; X = $null; Pass = $false }, @{ S = 'during'; X = 0; Pass = $false },
        @{ S = 'after'; X = 0; Pass = $false }, @{ S = 'error'; X = $null; Pass = $false },
        @{ S = 'override'; X = 0; Pass = $true }, @{ S = 'override'; X = 1; Pass = $false })) {
      $allow = $case.S -eq 'override'
      $g = Invoke-GateBlock -Text $gateBlocks[$gate] -FakeStatus $case.S -FakeExit $case.X -AllowOpenDaw $allow
      $what = 'C gate {0} / {1} / 退出码 {2}' -f $gate, $case.S, $case.X
      Assert-Cell $what ($g.Rows.Count -eq 1 -and $g.Rows[0].Pass -is [bool] -and $g.Rows[0].Pass -eq $case.Pass) (($g.Rows | ForEach-Object { "$($_.Name)=$($_.Pass)" }) -join ';')
      if ($case.S -ne 'ok') {
        Assert-Cell "$what 要在汇总标签里写明" ($g.Rows[0].Name.EndsWith((Get-ScvbExclusiveNote $case.S))) $g.Rows[0].Name
      }
      Assert-Cell "$what 的参数" ($g.Calls.Count -gt 0 -and @($g.Calls | Where-Object { $_.Allow -ne $allow -or $_.Faked }).Count -eq 0)
    }
  }
  $g = Invoke-GateBlock -Text $gateBlocks['6 ctest'] -FakeStatus 'after' -FakeExit 8 -AllowOpenDaw $false -FakeOutput @(
    '86% tests passed, 1 tests failed out of 7', 'The following tests FAILED:', '  3 - scvb_host_tests (Timeout)')
  Assert-Cell 'C ctest 失败且结果作废:失败用例名仍要进汇总表' ($g.Rows[0].Name -match 'scvb_host_tests' -and -not $g.Rows[0].Pass) $g.Rows[0].Name
  $notes = @('before', 'during', 'after', 'override', 'error' | ForEach-Object { Get-ScvbExclusiveNote $_ })
  Assert-Cell 'C 各种结果的标签互不相同且非空' (@($notes | Where-Object { $_ } | Select-Object -Unique).Count -eq 5)

  # ---- D 真探针 ----
  if ($IsWindows) {
    $prefix = "ScvbGuardSelfTest.$tag."
    Assert-Cell 'D 段不存在时查不到' (@(Get-ScvbSegmentInUse -Prefix $prefix).Count -eq 0)
    Assert-Cell 'D 检查本身不得建段' (@(Get-ScvbSegmentInUse -Prefix $prefix).Count -eq 0)
    $p = Start-Child "`$m = [IO.MemoryMappedFiles.MemoryMappedFile]::CreateNew('Local\${prefix}g8.feat.ch15', 4096); Set-Content '$tmp/seg' x; Start-Sleep 120"
    Wait-File "$tmp/seg"
    $use = @(Get-ScvbSegmentInUse -Prefix $prefix)
    Assert-Cell 'D 别的进程开着段' ($use.Count -eq 1 -and $use[0] -match 'g8\.feat\.ch15') ($use -join ';')
    $p.Kill(); $p.WaitForExit()
    Assert-Cell 'D 对方退出后段消失' (@(Get-ScvbSegmentInUse -Prefix $prefix).Count -eq 0)
    # 名字存在但打不开(这里用同名互斥体造出来)不能当成「没有人用」。
    $other = [System.Threading.Mutex]::new($false, "Local\${prefix}g1.registry")
    Assert-Cell 'D 打不开也算有人在用' (@(Get-ScvbSegmentInUse -Prefix $prefix).Count -eq 1)
    $other.Dispose()

    # 模块:系统 DLL 复制成测试专用的名字,由子进程加载。
    $dll = Join-Path $tmp "scvb-guard-$tag.vst3"
    $pattern = '^' + [regex]::Escape([IO.Path]::GetFileName($dll)) + '$'
    Copy-Item (Join-Path $env:SystemRoot 'System32\version.dll') $dll
    $load = "[void][Runtime.InteropServices.NativeLibrary]::Load('$dll')"
    $p = Start-Child "Set-Content '$tmp/idle' x; while (-not (Test-Path '$tmp/go')) { Start-Sleep -Milliseconds 100 }; $load; Set-Content '$tmp/loaded' x; Start-Sleep 120"
    Wait-File "$tmp/idle"
    Assert-Cell 'D 没加载插件的进程不算' (@(Get-ScvbPluginHost -Pattern $pattern).Count -eq 0)
    Set-Content "$tmp/go" x
    Wait-File "$tmp/loaded"
    $changed = @(Get-ScvbPluginHost -Pattern $pattern -OnlyChanged)
    Assert-Cell 'D 上次扫描之后才加载,运行期间的检查要查到' ($changed.Count -eq 1 -and $changed[0] -match "pid $($p.Id)") ($changed -join ';')
    Assert-Cell 'D 全量检查要查到' (@(Get-ScvbPluginHost -Pattern $pattern).Count -eq 1)
    $null = Get-ScvbPluginHost -Pattern '^no-such-module$'
    Assert-Cell 'D 用别的模式扫过之后,-OnlyChanged 仍要查到' (@(Get-ScvbPluginHost -Pattern $pattern -OnlyChanged).Count -eq 1)
    $ScvbIgnoredHosts += (Get-Process -Id $p.Id).ProcessName
    Assert-Cell 'D 例外名单里的程序不算' (@(Get-ScvbPluginHost -Pattern $pattern).Count -eq 0)
    $ScvbIgnoredHosts = @('juce_vst3_helper')
    Assert-Cell 'D 不相干的 -OwnRootId 不得排除它' (@(Get-ScvbPluginHost -Pattern $pattern -OwnRootId 4).Count -eq 1)
    Assert-Cell 'D 自己启动的进程不算' (@(Get-ScvbPluginHost -Pattern $pattern -OwnRootId $p.Id).Count -eq 0)
    Assert-Cell 'D 自己启动的进程的子孙也不算' (@(Get-ScvbPluginHost -Pattern $pattern -OwnRootId $PID).Count -eq 0)
    # 扫描命中之后、查进程表之前退出的进程(gate 7 真跑时出现过:刚跑完的 pluginval 被当成别的程序)。
    function Get-CimInstance { [pscustomobject]@{ ProcessId = 4; ParentProcessId = 0 } }
    Assert-Cell 'D 查进程表时已经退出的不算' (@(Get-ScvbPluginHost -Pattern $pattern -OwnRootId 4).Count -eq 0)
    function Get-CimInstance { }
    Assert-Cell 'D 进程表查不到时仍算有人在用' (@(Get-ScvbPluginHost -Pattern $pattern -OwnRootId 4).Count -eq 1)
    Remove-Item function:Get-CimInstance
    $p.Kill(); $p.WaitForExit()

    # 两样接起来:命令运行期间,另一个进程才加载插件。
    $r = Invoke-ScvbExclusive -FilePath $pwshExe -PollSeconds 0.5 -FindUse $none 6>$null `
      -FindHost { param($id) if (-not $script:late) { $script:late = Start-Child "$load; Set-Content '$tmp/late' x; Start-Sleep 120"; Wait-File "$tmp/late" }; Get-ScvbPluginHost -Pattern $pattern -OwnRootId $id -OnlyChanged } `
      -ArgumentList @('-NoProfile', '-Command', "Start-Sleep 60; Set-Content '$tmp/ran-on' x")
    Assert-Cell 'D 运行期间才打开的宿主:中止' ($r.Status -eq 'during' -and -not (Test-Path "$tmp/ran-on")) "Status=$($r.Status)"
  }
}
catch { $fails += ('自测中途出错:{0}(行 {1})' -f $_.Exception.Message, $_.InvocationInfo.ScriptLineNumber) }
finally {
  # 只结束本脚本自己启动的子进程。
  foreach ($p in $children) { if (-not $p.HasExited) { try { $p.Kill($true); [void]$p.WaitForExit(5000) } catch {} }; $p.Dispose() }
  if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue }
}

if ($fails.Count -gt 0) {
  Write-Host '  [FAIL] check-shared-memory-guard:' -ForegroundColor Red
  $fails | ForEach-Object { Write-Host ('    ' + $_) -ForegroundColor Red }
  exit 1
}
$scope = if ($IsWindows) { '' } else { '(不是 Windows:D 组真探针没有跑)' }
Write-Host ('  check-shared-memory-guard:{0} 格全过{1}' -f $cells, $scope)
