[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$PayloadRoot = (Join-Path $PSScriptRoot 'artifacts/installer-build/payload'),
    [string]$OutputPath = (Join-Path $PSScriptRoot 'dist/WiiCompiled-SDK-win-x64.zip')
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
$PayloadRoot = (Get-Item -LiteralPath $PayloadRoot).FullName
$OutputPath = [IO.Path]::GetFullPath($OutputPath)

# use only the files verified by the installer, leaving out its game projects and host.
$inventory = Get-Content -Raw -LiteralPath (Join-Path $PayloadRoot 'payload-inventory.json') | ConvertFrom-Json
$files = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)
foreach ($file in $inventory.Files) {
    $name = switch -Regex ($file.Path) {
        '^Toolkit/Translator/Translator\.Cli\.exe$' { 'translator/cli/Translator.Cli.exe' }
        '^Toolkit/((?:CMake|Ninja|llvm-mingw|Redist)/.+)$' { "Launcher/artifacts/portable-tools/$($Matches[1])" }
        '^BuildWorkspace/Dependencies/(.+)$' { "Launcher/artifacts/dependencies/$($Matches[1])" }
        '^BuildWorkspace/NativeBuildFlags\.ps1$' { 'Launcher/NativeBuildFlags.ps1' }
        '^BuildWorkspace/((?:runtime|aurora-main)/.+)$' { $Matches[1] }
    }
    if (!$name -or $name -eq 'runtime/native-index.json') { continue }
    if ($name -match '[\\:\x00-\x1f]|(?:^|/)(?:/|[^/]*[. ](?:/|$))|\.(?:dol|rel|rso|rvz|iso|wbfs)$') {
        throw "Invalid SDK path: $name"
    }
    $files.Add($name, (Join-Path $PayloadRoot $file.Path))
}
foreach ($license in Get-ChildItem -LiteralPath (Join-Path $PayloadRoot 'licenses') -File) {
    $files.Add("licenses/$($license.Name)", $license.FullName)
}
$catalog = 'translator/src/Translator.Core/NewGame/Signatures.jsonl'
$files.Add($catalog, (Join-Path $PSScriptRoot "../$catalog"))

foreach ($required in @(
    'translator/cli/Translator.Cli.exe', $catalog, 'runtime/CMakeLists.txt', 'aurora-main/CMakeLists.txt',
    'Launcher/NativeBuildFlags.ps1', 'Launcher/artifacts/portable-tools/CMake/bin/cmake.exe',
    'Launcher/artifacts/portable-tools/Ninja/ninja.exe', 'Launcher/artifacts/portable-tools/llvm-mingw/bin/clang-22.exe',
    'Launcher/artifacts/dependencies/native_prebuilt/native_prebuilt.cmake',
    'Launcher/artifacts/dependencies/native_prebuilt/provenance.json',
    'Launcher/artifacts/dependencies/native_prebuilt/lib/libmkw_runtime.a'
)) {
    if (!$files.ContainsKey($required) -or !(Get-Item -LiteralPath $files[$required]).Length) {
        throw "Missing or empty SDK input: $required"
    }
}

[IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($OutputPath)) | Out-Null
$zip = [IO.Compression.ZipFile]::Open($OutputPath, [IO.Compression.ZipArchiveMode]::Create)
[long]$sizeBytes = 0
try {
    foreach ($entry in $files.GetEnumerator()) {
        $source = [IO.FileInfo]::new($entry.Value)
        $sizeBytes += $source.Length
        [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $source.FullName, $entry.Key) | Out-Null
    }
} finally {
    $zip.Dispose()
}
Write-Host "$OutputPath sizeBytes=$sizeBytes sha256=$((Get-FileHash -LiteralPath $OutputPath -Algorithm SHA256).Hash)"
