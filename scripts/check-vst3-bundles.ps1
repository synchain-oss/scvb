<#
.SYNOPSIS  自测 gate 7 / gate 8 的 VST3 bundle 查找(scripts/lib/vst3-bundles.ps1;issue #24)。
.DESCRIPTION
  在临时目录里造假的构建产物(只有空目录,不需要真的编译),喂给 gates.ps1 用的同一个函数。
  执行者:gates.ps1 的 Gate 3i 与 format.yml 的 docs-truth(后者跑在 ubuntu 上,路径一律用 `/`)。
.EXAMPLE   pwsh scripts/check-vst3-bundles.ps1
#>
#Requires -Version 7.0
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'lib/vst3-bundles.ps1')

$fails = @()
$cells = 0
function Test-Cell {
  param([string]$Name, [string]$Config, [int]$Expected)
  $script:cells++
  $found = @(Find-ScvbVst3Bundle -BuildDir $root -Config $Config)
  if ($found.Count -ne $Expected) { $script:fails += ('{0}:期望 {1} 个,实得 {2} 个' -f $Name, $Expected, $found.Count) }
  $wrong = @($found | Where-Object { $_.FullName -notmatch ('[\\/]' + $Config + '[\\/]VST3[\\/]') })
  if ($wrong.Count -gt 0) { $script:fails += ('{0}:混进了别的配置的产物' -f $Name) }
}
function Add-Bundle {
  param([string]$RelPath)
  New-Item -ItemType Directory -Force (Join-Path $root $RelPath) | Out-Null
}

$root = Join-Path ([IO.Path]::GetTempPath()) ('scvb-vst3-bundles-' + [guid]::NewGuid().ToString('N'))
try {
  New-Item -ItemType Directory $root | Out-Null
  Test-Cell '空构建目录' 'Release' 0

  foreach ($p in @('Input', 'Output', 'Monitor')) {
    Add-Bundle ('src/{0}/SCVB{1}_artefacts/Release/VST3/SCVB {1}.vst3' -f $p.ToLowerInvariant(), $p)
  }
  Test-Cell '只编过 Release' 'Release' $ScvbVst3BundleCount
  Test-Cell '只编过 Release 时不得拿它顶 RelWithDebInfo' 'RelWithDebInfo' 0

  foreach ($p in @('Input', 'Output', 'Monitor')) {
    Add-Bundle ('src/{0}/SCVB{1}_artefacts/RelWithDebInfo/VST3/SCVB {1}.vst3' -f $p.ToLowerInvariant(), $p)
  }
  Test-Cell '两种配置并存' 'Release' $ScvbVst3BundleCount
  Test-Cell '两种配置并存' 'RelWithDebInfo' $ScvbVst3BundleCount

  Add-Bundle 'spikes/s2/S2_artefacts/Release/VST3/S2 Spike.vst3'
  Add-Bundle 'spikes/s2/S2_artefacts/Release/VST3/SCVB Input.vst3'
  Test-Cell '试验插件与同名 bundle 不计入' 'Release' $ScvbVst3BundleCount

  Remove-Item -Recurse -Force (Join-Path $root 'src/monitor/SCVBMonitor_artefacts/Release')
  Test-Cell '当前配置缺一个,不得由另一配置补位' 'Release' ($ScvbVst3BundleCount - 1)
}
finally {
  if (Test-Path $root) { Remove-Item -Recurse -Force $root }
}

if ($fails.Count -gt 0) {
  Write-Host '  [FAIL] check-vst3-bundles:' -ForegroundColor Red
  $fails | ForEach-Object { Write-Host ('    ' + $_) -ForegroundColor Red }
  exit 1
}
Write-Host ('  check-vst3-bundles:{0} 格全过' -f $cells)
exit 0
