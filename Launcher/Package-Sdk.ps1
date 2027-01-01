[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$PayloadRoot = (Join-Path $PSScriptRoot 'artifacts/installer-build/payload'),
    [string]$DependencySourceDirectory = (Join-Path $PSScriptRoot 'artifacts/dependencies'),
    [string]$OutputPath = (Join-Path $PSScriptRoot 'dist/WiiCompiled-SDK-win-x64.zip'),
    # empty takes the version of Directory.Build.props
    [string]$Version = ''
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')
$PayloadRoot = (Get-Item -LiteralPath $PayloadRoot).FullName
$nativePrebuilt = Join-Path (Get-Item -LiteralPath $DependencySourceDirectory).FullName 'native_prebuilt'
$OutputPath = [IO.Path]::GetFullPath($OutputPath)

# use only the files verified by the installer, leaving out its game projects and host.
$inventory = Get-Content -Raw -LiteralPath (Join-Path $PayloadRoot 'payload-inventory.json') | ConvertFrom-Json
$files = [Collections.Generic.Dictionary[string,string]]::new([StringComparer]::OrdinalIgnoreCase)
function Add-SdkFile([string]$Name, [string]$Source) {
    if ($Name -match '[\\:\x00-\x1f]|(?:^|/)(?:/|[^/]*[. ](?:/|$))|\.(?:dol|rel|rso|rvz|iso|wbfs)$') {
        throw "Invalid SDK path: $Name"
    }
    $files.Add($Name, $Source)
}
function Add-SdkFolder([string]$Name, [string]$Source) {
    $root = (Get-Item -LiteralPath $Source).FullName
    foreach ($file in Get-ChildItem -LiteralPath $root -Recurse -File) {
        Add-SdkFile "$Name$($file.FullName.Substring($root.Length).Replace('\', '/'))" $file.FullName
    }
}
foreach ($file in $inventory.Files) {
    $name = switch -Regex ($file.Path) {
        '^Toolkit/Translator/Translator\.Cli\.exe$' { 'translator/cli/Translator.Cli.exe' }
        '^Toolkit/((?:CMake|Ninja|llvm-mingw|Redist)/.+)$' { "Launcher/artifacts/portable-tools/$($Matches[1])" }
        '^BuildWorkspace/Dependencies/(.+)$' { "Launcher/artifacts/dependencies/$($Matches[1])" }
        '^BuildWorkspace/NativeBuildFlags\.ps1$' { 'Launcher/NativeBuildFlags.ps1' }
        '^BuildWorkspace/((?:runtime|aurora-main)/.+)$' { $Matches[1] }
    }
    # the installer only has Mario Kart Wii's game folder, all of them are added below
    if (!$name -or $name -eq 'runtime/native-index.json' -or
        $name -match '^(?:runtime/src|Launcher/artifacts/dependencies/native_prebuilt)/games/') { continue }
    Add-SdkFile $name (Join-Path $PayloadRoot $file.Path)
}
foreach ($license in Get-ChildItem -LiteralPath (Join-Path $PayloadRoot 'licenses') -File) {
    $files.Add("licenses/$($license.Name)", $license.FullName)
}
$catalog = 'translator/src/Translator.Core/NewGame/Signatures.jsonl'
$files.Add($catalog, (Join-Path $PSScriptRoot "../$catalog"))

$stage = Join-Path $PSScriptRoot 'artifacts/sdk-build'
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
$gameStage = Join-Path $stage 'games'
$cmake = Join-Path $PayloadRoot 'Toolkit/CMake/bin/cmake.exe'
Invoke-Checked $cmake @('-DACTION=stage', "-DOUTPUT_DIR=$(ConvertTo-MkwCMakePath $gameStage)",
    '-P', (Join-Path $PSScriptRoot '../runtime/cmake/GameFolders.cmake')) 'Staging the game folders' -LogPrefix 'MKWSDK'
Add-SdkFolder 'runtime/src/games' $gameStage

# the payload's prebuilt package left out the archives of the other games, so take all of them from the original
$payloadDependencies = Join-Path $PayloadRoot 'BuildWorkspace/Dependencies'
if ((Get-MkwFileSha256 (Join-Path $nativePrebuilt 'provenance.json')) -ne
    (Get-MkwFileSha256 (Join-Path $payloadDependencies 'native_prebuilt/provenance.json'))) {
    throw "The payload was made with another prebuilt package than $nativePrebuilt; run Build-Installer.ps1 again."
}
$gameArchives = Join-Path $nativePrebuilt 'games'
if (Test-Path -LiteralPath $gameArchives) {
    Add-SdkFolder 'Launcher/artifacts/dependencies/native_prebuilt/games' $gameArchives
}

$infoArguments = @('-DRID=win-x64',
    "-DTOOLCHAIN_DIR=$(ConvertTo-MkwCMakePath (Join-Path $PayloadRoot 'Toolkit'))",
    '-DTOOLCHAIN_FOLDERS=CMake;Ninja;llvm-mingw',
    "-DNATIVE_PREBUILT_DIR=$(ConvertTo-MkwCMakePath $nativePrebuilt)",
    "-DCPPWINRT_DIR=$(ConvertTo-MkwCMakePath (Join-Path $payloadDependencies 'cppwinrt'))",
    "-DOUTPUT_DIR=$(ConvertTo-MkwCMakePath $stage)")
if ($Version) { $infoArguments += "-DSDK_VERSION=$Version" }
Invoke-Checked $cmake ($infoArguments + @('-P', (Join-Path $PSScriptRoot 'SdkInfo.cmake'))) `
    'Writing sdk-info.json' -LogPrefix 'MKWSDK'
foreach ($name in @('sdk-info.json', 'netplay-build.txt')) { $files.Add($name, (Join-Path $stage $name)) }

foreach ($required in @(
    'sdk-info.json', 'netplay-build.txt', 'translator/cli/Translator.Cli.exe', $catalog, 'runtime/CMakeLists.txt', 'aurora-main/CMakeLists.txt',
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
