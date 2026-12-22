# issue #24:gate 7 / gate 8 共用的「本次构建出了哪几个正式插件 bundle」查找(单一真源)。
# 由 scripts/gates.ps1 dot-source;判据的自测在 scripts/check-vst3-bundles.ps1。

# 应当恰好找到的 bundle 数:SCVB Input / SCVB Output / SCVB Monitor([J75])。
$ScvbVst3BundleCount = 3

function Find-ScvbVst3Bundle {
  <#
  .DESCRIPTION
    只认 JUCE 的正式产物位置 `src/<插件>/<目标>_artefacts/<配置>/VST3/<名字>.vst3`,且
    <配置> 必须等于 -Config。Visual Studio 与 Ninja Multi-Config 都是多配置生成器:同一个
    构建目录先后编过 Release 与 RelWithDebInfo 时两份产物并存,不按配置过滤就会数出 6 个。
  #>
  param(
    [Parameter(Mandatory)][string]$BuildDir,
    [Parameter(Mandatory)][string]$Config
  )
  $where = '[\\/]src[\\/](input|output|monitor)[\\/][^\\/]+_artefacts[\\/]' + [regex]::Escape($Config) + '[\\/]VST3[\\/][^\\/]+$'
  Get-ChildItem -Path $BuildDir -Recurse -Filter '*.vst3' -Directory |
    Where-Object { $_.Name -in @('SCVB Input.vst3', 'SCVB Output.vst3', 'SCVB Monitor.vst3') -and $_.FullName -match $where }
}
