# check the facts that both the setup and the games' recomp.yml contain.
[CmdletBinding()]
param([string]$RepositoryRoot, [object[]]$Releases)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

if ([string]::IsNullOrWhiteSpace($RepositoryRoot)) {
    $RepositoryRoot = Join-Path $PSScriptRoot '..'
}
$repoRoot = [IO.Path]::GetFullPath($RepositoryRoot)
$common = Join-Path $repoRoot 'Launcher\WiiCompiled.Setup.Common'

$failures = [Collections.Generic.List[string]]::new()
function Add-Failure([string]$Message) { $failures.Add($Message) }

function Read-SourceFile([string]$Path, [string]$Description) {
    Assert-File $Path $Description
    return [IO.File]::ReadAllText($Path)
}

function Get-CapturedValue([string]$Text, [string]$Pattern, [string]$Description) {
    $match = [regex]::Match($Text, $Pattern)
    if (-not $match.Success) { throw "$Description could not be located; update Test-PinnedFacts.ps1." }
    return $match.Groups[1].Value
}

function Compare-Set([string[]]$Expected, [string[]]$Actual, [string]$ExpectedName, [string]$ActualName) {
    $missing = @($Expected | Where-Object { $Actual -notcontains $_ })
    $extra = @($Actual | Where-Object { $Expected -notcontains $_ })
    if ($missing.Count -gt 0) { Add-Failure "$ActualName is missing: $($missing -join ', ') (present in $ExpectedName)." }
    if ($extra.Count -gt 0) { Add-Failure "$ActualName has entries $ExpectedName does not: $($extra -join ', ')." }
}

if (-not $Releases) {
    $translator = Join-Path $repoRoot 'translator\src\Translator.Cli\bin\Release\net8.0\Translator.Cli.exe'
    Assert-File $translator 'Release translator (build Translator.Cli first)'
    $Releases = @(Get-MkwReleases $translator $repoRoot)
}

$retroWfcPayload = Read-SourceFile (Join-Path $common 'RetroWfcPayload.cs') 'RetroWfcPayload.cs'
$payloadGames = @{}
foreach ($entry in [regex]::Matches((Get-CapturedValue $retroWfcPayload `
        '(?s)PayloadGames\s*=\s*new\([^)]*\)\s*\{(.*?)\};' 'The host Retro-WFC game table'),
        '\["([^"]+)"\]\s*=\s*"([^"]+)"')) {
    $payloadGames[$entry.Groups[1].Value] = $entry.Groups[2].Value
}
$uriTemplate = Get-CapturedValue $retroWfcPayload 'PayloadUri\(string gameId\)\s*=>\s*\$"([^"]+)"' `
    'The host Retro-WFC endpoint template'
Compare-Set ([string[]]@($releases.GameId)) ([string[]]@($payloadGames.Keys)) `
    'projects/mkwii*/recomp.yml' 'RetroWfcPayload.PayloadGames'
foreach ($release in $releases) {
    if (-not $payloadGames.ContainsKey($release.GameId)) { continue }
    $hostUri = $uriTemplate.Replace('{PayloadGame(gameId)}', $payloadGames[$release.GameId])
    if ($hostUri -cne $release.RetroWfcPayloadUri) {
        Add-Failure "RetroWfcPayload.PayloadUri($($release.GameId)) is '$hostUri' but $($release.Project) resolves to '$($release.RetroWfcPayloadUri)'."
    }
}
foreach ($key in @('GameId', 'DolSha256')) {
    foreach ($duplicate in @($releases | Group-Object $key | Where-Object Count -gt 1)) {
        Add-Failure "Several projects pin the same $($key) $($duplicate.Name)."
    }
}

if ($failures.Count -gt 0) {
    throw "Pinned facts disagree between their copies:`n  $($failures -join "`n  ")"
}
Write-Host "Pinned-fact audit passed: games $($releases.GameId -join ', ') and their Retro-WFC endpoints agree."
