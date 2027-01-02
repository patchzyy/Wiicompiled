# a setup contains the SDK, its own host and licenses. no games, nothing made from one, and no build tools.
[CmdletBinding()]
param([Parameter(Mandatory)] [string]$PayloadRoot)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

$root = [IO.Path]::GetFullPath($PayloadRoot).TrimEnd('\')
if (-not (Test-Path -LiteralPath $root -PathType Container)) { throw "Payload does not exist: $root" }

$forbiddenNames = @(
    'WiiCompiled.exe', 'RetroRewind.exe', 'build.json', 'pack.json', 'payload.bin',
    'main.dol', 'StaticR.rel', 'Code.pul', 'boot.bin', 'fst.bin', 'base_translation_sources.bin',
    'game_data.bin', 'mod_data.bin', 'fastgen.tsv', 'RuntimeConfig.h', 'guest_symbols.inc',
    'guest_symbols_translated.inc', 'rel_modules.inc', 'dsp_programs.cpp'
)
$forbiddenExtensions = @(
    '.iso', '.gcm', '.gcz', '.ciso', '.wbfs', '.wia', '.rvz', '.dol', '.rel', '.rso', '.pul', '.szs',
    '.ps1', '.psm1', '.bat', '.cmd', '.sh', '.command', '.cmake', '.ninja', '.c', '.cpp', '.h', '.hpp', '.pch'
)
$buildTools = '^(clang|cmake|ctest|cpack|ninja|llvm-|lldb|x86_64-w64-mingw32-).*\.exe$'
$libraries = @('.obj', '.o', '.lib', '.a')

$violations = [Collections.Generic.List[string]]::new()
foreach ($file in Get-ChildItem -LiteralPath $root -Recurse -File -Force) {
    $relative = $file.FullName.Substring($root.Length + 1)
    if ($relative -notmatch '^(Sdk\\|licenses\\|host\\WiiCompiled-Setup\.exe$|payload-manifest\.json$)') {
        $violations.Add("$relative (not a part of a setup)")
    } elseif ($forbiddenNames -contains $file.Name -or $forbiddenExtensions -contains $file.Extension) {
        $violations.Add($relative)
    } elseif ($file.Name -match $buildTools) {
        $violations.Add("$relative (build tool)")
    } elseif ($libraries -contains $file.Extension -and -not $relative.StartsWith('Sdk\lib\', [StringComparison]::OrdinalIgnoreCase)) {
        $violations.Add("$relative (library outside Sdk\lib)")
    }
}
if ($violations.Count -gt 0) {
    throw "The payload contains files that must not ship:`n$($violations -join "`n")"
}

$required = @(
    'payload-manifest.json', 'host\WiiCompiled-Setup.exe', 'Sdk\sdk.json',
    'Sdk\tools\translator.exe', 'Sdk\tools\fastgen.exe', 'Sdk\tools\ld.lld.exe', 'Sdk\tools\nodtool.exe',
    'Sdk\lib\v2\link.json', 'Sdk\lib\v3\link.json',
    'licenses\WiiCompiled-LICENSE.txt', 'licenses\THIRD-PARTY-NOTICES.md', 'licenses\Aurora-LICENSE.txt',
    'licenses\nodtool-LICENSE-MIT.txt', 'licenses\LLVM-MinGW-LICENSE.txt', 'licenses\CppWinRT-LICENSE.txt',
    'licenses\Microsoft-VC-Runtime.txt'
)
$missing = @($required | Where-Object {
    $item = Get-Item -LiteralPath (Join-Path $root $_) -Force -ErrorAction SilentlyContinue
    -not $item -or $item.Length -eq 0
})
if ($missing.Count -gt 0) { throw "The payload is missing required files:`n$($missing -join "`n")" }
Write-Host 'Payload boundary audit passed: no game, generated data, build tool or script was packaged, and the licenses are there.'
