param(
    [Parameter(Mandatory = $true)]
    [string]$BuildDir
)

$ErrorActionPreference = 'Stop'
$path = Join-Path $BuildDir 'pulse.exe'
# Inspect the binary as well as build settings: /skipbuild can reuse an old EXE.
$bytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $path).Path)
$text = [Text.Encoding]::ASCII.GetString($bytes)
$marker = [Text.Encoding]::ASCII.GetString(
    [Text.Encoding]::Unicode.GetBytes('PULSE_SELFTEST_CASE'))
if ($text.Contains($marker)) {
    throw 'Release payload contains the embedded selftest suite. Rebuild with PULSE_WITH_SELFTEST=OFF before packaging.'
}
$customMarker = [Text.Encoding]::ASCII.GetString([Text.Encoding]::Unicode.GetBytes('PulseCustomMainWindow'))
if ($text.Contains($customMarker)) {
    # 自定义文件弹窗由用户选择启用；不再禁止其正式宿主入口。
    foreach ($retired in @('PulseCustom.Listary.Bridge.v1', 'listary://show-launcher', 'Pulse.Listary.Adapter.v1', 'Pulse.Listary.Picker', 'ListarySearchClient')) {
        $retiredMarker = [Text.Encoding]::ASCII.GetString([Text.Encoding]::Unicode.GetBytes($retired))
        if ($text.Contains($retiredMarker)) { throw "定制版仍包含已停用的 Listary 接入：$retired" }
    }
    $searchEntry = [Text.Encoding]::ASCII.GetString([Text.Encoding]::Unicode.GetBytes('shell:AppsFolder\LingCore.WinShun.Search'))
    if (-not $text.Contains($searchEntry)) { throw '定制版缺少 Win顺 搜索入口' }
    foreach ($projectLink in @('https://github.com/chenzai666/pulse', 'https://github.com/chenzai666/pulse/releases')) {
        $linkMarker = [Text.Encoding]::ASCII.GetString([Text.Encoding]::Unicode.GetBytes($projectLink))
        if (-not $text.Contains($linkMarker)) { throw "定制版项目入口未指向当前仓库：$projectLink" }
    }
}
Write-Output 'Release payload check passed: no embedded selftest dispatcher.'
