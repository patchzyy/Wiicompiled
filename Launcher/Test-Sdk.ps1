# Tests a finished Windows SDK, and uses it the way WiiWizard does: the toolchain moves to another
# folder than the rest, and a made-up game is translated, built and started.
# test-sdk.sh does the same for Linux and macOS.
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$SdkPath = (Join-Path $PSScriptRoot 'dist/WiiCompiled-SDK-win-x64.zip'),
    [Parameter(Mandatory = $true)] [string]$WorkDirectory
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
Add-Type -AssemblyName System.IO.Compression.FileSystem

$SdkPath = (Get-Item -LiteralPath $SdkPath).FullName
$work = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($WorkDirectory)
if (Test-Path -LiteralPath $work) { throw "$work already exists" }

# only windows itself, so nothing that happens to be installed can help
$env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"

$first = Join-Path $work "first $([char]0xE9)"
$sdk = Join-Path $first 'sdk'
$toolchain = Join-Path $first 'toolchain'
[IO.Directory]::CreateDirectory($first) | Out-Null
[IO.Compression.ZipFile]::ExtractToDirectory($SdkPath, $sdk)
[IO.Directory]::Move((Join-Path $sdk 'Launcher/artifacts/portable-tools'), $toolchain)
# the helpers of the sdk, because those are what a player uses
. (Join-Path $sdk 'Launcher/NativeBuildFlags.ps1')

$info = Get-Content -Raw -LiteralPath (Join-Path $sdk 'sdk-info.json') | ConvertFrom-Json
if ($info.rid -ne 'win-x64') { throw 'sdk-info.json is for another platform' }

function New-TestDisc([string]$Folder, [string]$GameId) {
    $dol = [byte[]]::new(0x11C)
    foreach ($line in Get-Content -LiteralPath (Join-Path $PSScriptRoot 'test-game.txt')) {
        if ($line -notmatch '^([0-9A-F]{3}) ([0-9A-F]{8}) ') { continue }
        $offset = [Convert]::ToInt32($Matches[1], 16)
        foreach ($i in 0..3) { $dol[$offset + $i] = [Convert]::ToByte($Matches[2].Substring($i * 2, 2), 16) }
    }
    $boot = [byte[]]::new(96)
    [Text.Encoding]::ASCII.GetBytes($GameId).CopyTo($boot, 0)
    [Text.Encoding]::ASCII.GetBytes('SDK test').CopyTo($boot, 32)
    [IO.Directory]::CreateDirectory((Join-Path $Folder 'sys')) | Out-Null
    [IO.File]::WriteAllBytes((Join-Path $Folder 'sys/main.dol'), $dol)
    [IO.File]::WriteAllBytes((Join-Path $Folder 'sys/boot.bin'), $boot)
}

function Start-TestGame([string]$Executable) {
    Assert-File $Executable 'The built game'
    # a windows program without a console only writes to a pipe
    $output = (& $Executable --version | Out-String).Trim()
    if ($LASTEXITCODE -ne 0) { throw "$Executable does not start (exit code $LASTEXITCODE)" }
    if ($output -notmatch '^WiiCompiled') { throw "$Executable did not print its version: $output" }
    Write-Host $output
}

function Build-TestGame([string]$Root, [string]$GameId) {
    Write-Host "Building $GameId..."
    $sdk = Join-Path $Root 'sdk'
    $toolchain = Join-Path $Root 'toolchain'
    $workspace = Join-Path $Root $GameId
    $catalog = 'translator/src/Translator.Core/NewGame'
    [IO.Directory]::CreateDirectory((Join-Path $workspace $catalog)) | Out-Null
    foreach ($folder in 'runtime', 'aurora-main') {
        Copy-Item -LiteralPath (Join-Path $sdk $folder) -Destination $workspace -Recurse
    }
    Copy-Item -LiteralPath (Join-Path $sdk "$catalog/Signatures.jsonl") -Destination (Join-Path $workspace $catalog)
    Get-ChildItem -LiteralPath (Join-Path $workspace 'runtime/src/games') -Directory |
        Where-Object Name -ne $GameId.Substring(0, 3) | Remove-Item -Recurse -Force
    $disc = Join-Path $work "disc-$GameId"
    New-TestDisc $disc $GameId

    $translator = Join-Path $sdk 'translator/cli/Translator.Cli.exe'
    $cmake = Join-Path $toolchain 'CMake/bin/cmake.exe'
    $bin = Join-Path $toolchain 'llvm-mingw/bin'
    $dependencies = Join-Path $sdk 'Launcher/artifacts/dependencies'
    $native = Join-Path $workspace 'native'
    $oldPath = $env:PATH
    Push-Location -LiteralPath $workspace
    try {
        $env:PATH = Get-MkwToolchainPath $toolchain
        $prebuilt = Resolve-MkwNativePrebuiltDirectory $dependencies $bin (Join-Path $workspace 'aurora-main') `
            (Join-Path $workspace 'runtime/third_party')
        if (!$prebuilt) { throw 'The prebuilt runtime does not belong to the rest of the SDK.' }
        Invoke-Checked $translator @('new-game', $disc, '--name', 'local') 'Setting up the game'
        Invoke-Checked $translator @('translate', '--project', 'projects/local/recomp.yml') 'Translating the game'
        $configure = Get-MkwNativeConfigureArguments -SourceDirectory (Join-Path $workspace 'runtime') -BuildDirectory $native `
            -Ninja (Join-Path $toolchain 'Ninja/ninja.exe') `
            -CCompiler (Join-Path $bin 'x86_64-w64-mingw32-clang.exe') `
            -CxxCompiler (Join-Path $bin 'x86_64-w64-mingw32-clang++.exe') `
            -ResourceCompiler (Join-Path $bin 'x86_64-w64-mingw32-windres.exe') `
            -DependenciesDirectory $dependencies -NativePrebuiltDirectory $prebuilt `
            -AdditionalArguments @('-DMKW_BUILD_PLATFORM_TESTS=OFF', '-DMKW_PLAY_FOLDER=ON', '-DMKW_REQUIRE_PREBUILT_RUNTIME=ON')
        Invoke-Checked $cmake $configure 'Configuring the game' -WaitForProcessTree $false
        Invoke-Checked $cmake @('--build', $native, '--target', 'WiiCompiled', '--parallel') 'Building the game' `
            -WaitForProcessTree $false
    } finally {
        Pop-Location
        $env:PATH = $oldPath
    }
    Start-TestGame (Join-Path $native 'play/WiiCompiled.exe')
}

# TES has no folder in runtime/src/games, so this is a game like most
Build-TestGame $first 'TEST01'

Write-Host 'Moving everything...'
$second = Join-Path $work "other place $([char]0xE9)"
[IO.Directory]::Move($first, $second)
Start-TestGame (Join-Path $second 'TEST01/native/play/WiiCompiled.exe')
# this one also links the archive of its own game folder
Build-TestGame $second 'RMCT01'
Write-Host 'The win-x64 SDK works.'
