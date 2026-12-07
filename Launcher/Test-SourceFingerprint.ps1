# Fails when the source fingerprints recorded in a native_prebuilt provenance stop being independent
# of the PowerShell edition and the OS locale. The package is harvested under pwsh (.NET ICU) and
# checked by the installed LocalBuild.ps1 under Windows PowerShell 5.1 (NLS); a culture-aware sort
# once made those two disagree, so every installation rejected a current package. Run it under both
# editions to cover both collation stacks; each run also cycles through several cultures.
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

# Names chosen so that ordinal order differs from culture-aware order: case ('B' before 'c'),
# punctuation that NLS ignores ('co-op'), '.' versus '_' (imgui.h / imgui_config.h, the pair that
# broke real packages) and '-' / '/' / '_' around a directory boundary. This is the byte order
# Prepare-NativePrebuilt.sh gets from `LC_ALL=C sort`.
$expectedOrder = @(
    '.hidden'
    'B.txt'
    'Index.txt'
    'co-op.txt'
    'coop.txt'
    'imgui.h'
    'imgui_config.h'
    'info.txt'
    'sub-file.txt'
    'sub/z.txt'
    'sub_a.txt'
)

$root = Join-Path ([IO.Path]::GetTempPath()) ("mkw-fingerprint-test-" + [Guid]::NewGuid().ToString('N'))
$savedCulture = [Threading.Thread]::CurrentThread.CurrentCulture
try {
    foreach ($relative in $expectedOrder + @('build/excluded.txt')) {
        $path = Join-Path $root $relative.Replace('/', '\')
        [void](New-Item -ItemType Directory -Force -Path (Split-Path -Parent $path))
        [IO.File]::WriteAllText($path, "content of $relative`n")
    }

    $manifest = [Text.StringBuilder]::new()
    foreach ($relative in $expectedOrder) {
        $hash = Get-MkwFileSha256 (Join-Path $root $relative.Replace('/', '\'))
        [void]$manifest.Append($relative).Append(' ').Append($hash).Append("`n")
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $bytes = $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes($manifest.ToString())) } finally { $sha.Dispose() }
    $expected = (($bytes | ForEach-Object { $_.ToString('x2') }) -join '')

    $failures = [Collections.Generic.List[string]]::new()
    foreach ($cultureName in @('en-US', 'tr-TR', 'de-DE', 'sv-SE', 'ja-JP')) {
        [Threading.Thread]::CurrentThread.CurrentCulture = [Globalization.CultureInfo]::GetCultureInfo($cultureName)

        # Guard against a vacuous fixture: the culture-aware order must actually differ here.
        $cultureOrder = @($expectedOrder | Sort-Object)
        if (($cultureOrder -join '|') -ceq ($expectedOrder -join '|')) {
            $failures.Add("$cultureName sorts the fixture ordinally; it no longer exercises the collation hazard")
        }

        $actual = Get-MkwTreeFingerprint $root -ExcludedTopLevel @('build') -IncludeHidden
        if ($actual -ne $expected) {
            $failures.Add("$cultureName fingerprint $actual, expected $expected")
        }
    }

    [IO.File]::AppendAllText((Join-Path $root 'imgui.h'), 'changed')
    if ((Get-MkwTreeFingerprint $root -ExcludedTopLevel @('build') -IncludeHidden) -eq $expected) {
        $failures.Add('a changed file did not change the fingerprint')
    }
} finally {
    [Threading.Thread]::CurrentThread.CurrentCulture = $savedCulture
    if (Test-Path -LiteralPath $root) { Remove-Item -LiteralPath $root -Recurse -Force }
}

if ($failures.Count -gt 0) {
    throw ("Source fingerprint check failed under PowerShell $($PSVersionTable.PSVersion):`n  " + ($failures -join "`n  "))
}
Write-Host "Source fingerprints are ordinal and culture-independent (PowerShell $($PSVersionTable.PSVersion))."
