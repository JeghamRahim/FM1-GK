# SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
# Groove Keystone: build the flashable firmware (FM1_OFFICIAL_OPEN.fwsc) on a Mac.
# Runs sdk/Build.ps1 unchanged in its checks (SDK payload, toolchain hashes, image
# checks, packaging), with two adaptations: the JieLi Windows tools (clang.exe,
# pi32v2-ld.exe, llvm-nm.exe, llvm-objcopy.exe) run through Wine, and the path
# checks use the Mac's path separator.
#
#   pwsh -NoProfile -File tools/Build-Mac.ps1 -Toolchain ~/.cache/gk-tools/jl253/pi32
#   -Package -SourceUrl https://...: also the workbench page with this firmware inside
#   (build/official-web/FM1-Official-Open-Source.html; its Device Update flashes it).
[CmdletBinding()]
param([string]$Toolchain = $env:FM1_PI32_TOOLCHAIN, [string]$Wine = $env:FM1_WINE, [switch]$Package, [string]$SourceUrl = $env:FM1_SOURCE_URL)
$ErrorActionPreference = 'Stop'
if (!$Toolchain) { throw 'Pass -Toolchain (the JieLi 2.5.3 pi32 folder) or set FM1_PI32_TOOLCHAIN.' }
if (!$Wine) { foreach ($w in @('wine', 'wine64')) { $c = Get-Command $w -ErrorAction SilentlyContinue; if ($c) { $Wine = $c.Source; break } } }
if (!$Wine) { throw 'Wine not found: install it (brew install --cask wine-stable) or set FM1_WINE.' }
$env:WINEDEBUG = '-all'
$sdk = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../sdk'))
$text = [IO.File]::ReadAllText((Join-Path $sdk 'Build.ps1'))
$q = "'"
$edits = [ordered]@{
    '$PSScriptRoot' = $q + $sdk + $q
    '& $program @arguments' = '& $global:GkWine $program @arguments'
    "& (Join-Path `$bin 'llvm-nm.exe')" = "& `$global:GkWine (Join-Path `$bin 'llvm-nm.exe')"
    "`$sdk + '\'" = "`$sdk + '/'"
    "`$root + '\build\'" = "`$root + '/build/'"
    "'app/synth'))+'\'" = "'app/synth'))+'/'"
}
foreach ($e in $edits.GetEnumerator()) {
    if (!$text.Contains($e.Key)) { throw "sdk/Build.ps1 changed: cannot adapt '$($e.Key)'" }
    $text = $text.Replace($e.Key, $e.Value)
}
$global:GkWine = $Wine
$tmp = Join-Path ([IO.Path]::GetTempPath()) ('gk-build-mac-' + [Guid]::NewGuid().ToString('N') + '.ps1')
[IO.File]::WriteAllText($tmp, $text)
try { if ($Package) { & $tmp -Package -Toolchain $Toolchain -SourceUrl $SourceUrl } else { & $tmp -FirmwareOnly -Toolchain $Toolchain } }
finally { Remove-Item -LiteralPath $tmp -ErrorAction SilentlyContinue }
