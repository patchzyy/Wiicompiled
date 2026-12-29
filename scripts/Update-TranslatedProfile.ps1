# Re-record runtime/pgo/<game id>.profdata.tar.xz, the clang profile every build of Mario Kart Wii's
# translated shards uses (see runtime/cmake/TranslatedPgo.cmake). Other games don't get a profile.
#
# Run it after translating the current game with the current translator, so the profile describes
# the code users will compile. It reconfigures an existing runtime build with
# MKW_TRANSLATED_PGO=GENERATE, builds the instrumented WiiCompiled, runs a few headless CPU races
# with it, merges the counters, stores the result and switches the build back to AUTO.
#
#   pwsh scripts/Update-TranslatedProfile.ps1 -BuildDirectory native-build -RunDirectory <dir>
#
# -RunDirectory is any directory the game runs from headless: the runtime DLLs, a portable.txt,
# UserData\Config.toml and the NAND it points at. The instrumented exe is copied into it under its
# own name, so an existing WiiCompiled.exe there is left alone.
[CmdletBinding()]
param(
    [string]$BuildDirectory = 'native-build',
    [Parameter(Mandatory)] [string]$RunDirectory,
    # Course ids for --race. Deliberately a spread of courses: the profile generalises across them.
    [string[]]$Courses = @('0x00', '0x05', '0x13', '0x1C'),
    [ValidateRange(20, 600)] [int]$Seconds = 50,
    # Empty: runtime/pgo/<game id>.profdata.tar.xz, where every build looks for it.
    [string]$Output,
    # Drop never-executed functions: about a quarter of the size, but those functions are then
    # compiled as unprofiled instead of cold.
    [switch]$Sparse,
    [switch]$KeepGenerateBuild
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
function Full([string]$Path) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path $repoRoot $Path))
}
$build = Full $BuildDirectory
$run = Full $RunDirectory
$Courses = @($Courses | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })

$cachePath = Join-Path $build 'CMakeCache.txt'
if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) { throw "$build is not a configured CMake build directory." }
function Get-CacheValue([string]$Name) {
    $line = Select-String -LiteralPath $cachePath -Pattern "^$([regex]::Escape($Name)):[A-Z]+=(.*)$" | Select-Object -First 1
    if (-not $line) { throw "$Name is not set in $cachePath." }
    return $line.Matches[0].Groups[1].Value
}
$cmake = Get-CacheValue 'CMAKE_COMMAND'
$source = Get-CacheValue 'CMAKE_HOME_DIRECTORY'
$config = Join-Path (Split-Path -Parent $source) 'generated/RuntimeConfig.h'
$gameId = (Select-String -LiteralPath $config -Pattern ' GAME_ID\[\] = "(\w+)"').Matches[0].Groups[1].Value
if (-not $gameId.StartsWith('RMC')) { throw "Only Mario Kart Wii uses a profile, not $gameId." }
$out = Full $(if ($Output) { $Output } else { "runtime/pgo/$gameId.profdata.tar.xz" })
$compilerDir = Split-Path -Parent (Get-CacheValue 'CMAKE_CXX_COMPILER')
$profdata = @('llvm-profdata.exe', 'llvm-profdata') | ForEach-Object { Join-Path $compilerDir $_ } |
    Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (-not $profdata) { throw "llvm-profdata was not found next to the compiler in $compilerDir." }
foreach ($required in @('portable.txt', 'UserData\Config.toml')) {
    if (-not (Test-Path -LiteralPath (Join-Path $run $required))) { throw "$run has no $required; it cannot run the game." }
}

function Invoke-Native([string]$File, [string[]]$Arguments, [string]$What) {
    & $File @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$What failed with exit code $LASTEXITCODE." }
}

function Write-TranslatedSymbolOrder([string]$Profile, [string]$File) {
    try {
        $report = & $profdata show --all-functions --counts --value-cutoff=1 $Profile 2>$null
        if ($LASTEXITCODE -ne 0) { throw "llvm-profdata exited with $LASTEXITCODE" }
    } catch {
        Write-Warning "Skipping optional function ordering. $_"
        return
    }

    # Cluster frequently executed code. Discount short wrappers with very few counters.
    $name = $null
    $ranked = foreach ($line in $report) {
        if ($line -cmatch '^  (func_[0-9A-F]{8}(?:_sysv)?):$') {
            $name = $Matches[1]
        } elseif ($line -match '^  \S') {
            $name = $null
        } elseif ($name -and $line -match '^    Block counts: \[([0-9, ]+)\]$') {
            $counts = $Matches[1].Split(',')
            $total = 0L
            foreach ($count in $counts) { $total += [long]$count }
            [PSCustomObject]@{ Symbol = $name; Weight = $total / ($counts.Count + 5) }
            $name = $null
        }
    }
    if ($ranked) {
        $symbols = $ranked | Sort-Object @{ Expression = 'Weight'; Descending = $true }, Symbol |
            Select-Object -ExpandProperty Symbol
        Set-Content -LiteralPath $File -Value $symbols -Encoding Ascii
    }
}

$work = Join-Path ([IO.Path]::GetTempPath()) ("mkw-pgo-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $work | Out-Null
$exeName = if ([Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT) { 'WiiCompiled.exe' } else { 'WiiCompiled' }
$trainExe = Join-Path $run ('WiiCompiled-pgo-train' + [IO.Path]::GetExtension($exeName))
# Start-Process rejects -WindowStyle outside Windows.
$hidden = if ([Environment]::OSVersion.Platform -eq [PlatformID]::Win32NT) { @{ WindowStyle = 'Hidden' } } else { @{} }
try {
    Write-Host '[1/4] Building the instrumented WiiCompiled'
    Invoke-Native $cmake @('-S', $source, '-B', $build, '-DMKW_TRANSLATED_PGO=GENERATE') 'Configuring the instrumented build'
    Invoke-Native $cmake @('--build', $build, '--target', 'WiiCompiled') 'Building the instrumented WiiCompiled'
    Copy-Item -LiteralPath (Join-Path $build $exeName) -Destination $trainExe -Force

    Write-Host "[2/4] Training on courses $($Courses -join ', ') ($Seconds s each, headless)"
    $raws = @()
    foreach ($course in $Courses) {
        $base = Join-Path $work "course_$($course -replace '[^0-9A-Za-z]', '_')"
        $env:MKW_PGO_OUT = $base
        $env:MKW_PGO_DUMP_MS = '5000'
        try {
            $process = Start-Process -FilePath $trainExe -ArgumentList "--race=$course", '--race-cpu', '--headless' `
                -WorkingDirectory $run -PassThru @hidden
            if ($process.WaitForExit($Seconds * 1000)) {
                throw "The instrumented game exited early on course $course (exit code $($process.ExitCode)); see the log under $run\UserData\Logs."
            }
            Stop-Process -Id $process.Id -Force
            [void]$process.WaitForExit(10000)
        } finally {
            Remove-Item Env:MKW_PGO_OUT, Env:MKW_PGO_DUMP_MS -ErrorAction SilentlyContinue
        }
        $done = Get-ChildItem -Path "$base.*.profraw.done" -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
        if (-not $done) { throw "Course $course left no complete profile." }
        $raws += $done.FullName.Substring(0, $done.FullName.Length - '.done'.Length)
        Write-Host "  course ${course}: $((Get-Item -LiteralPath $raws[-1]).Length) bytes"
    }

    Write-Host '[3/4] Merging'
    $merged = Join-Path $work 'translated.profdata'
    $mergeArguments = @('merge', '-o', $merged)
    # The registration initializers are named after absolute build paths.
    if (& $profdata merge --help | Select-String -SimpleMatch '--no-function=') {
        $mergeArguments += '--no-function=/'
    }
    if ($Sparse) { $mergeArguments += '--sparse' }
    Invoke-Native $profdata ($mergeArguments + $raws) 'Merging the training profiles'
    New-Item -ItemType Directory -Force (Split-Path -Parent $out) | Out-Null
    Push-Location $work
    try {
        $files = @('translated.profdata')
        Write-TranslatedSymbolOrder $merged 'translated.order'
        if (Test-Path -LiteralPath 'translated.order') { $files += 'translated.order' }
        Invoke-Native $cmake (@('-E', 'tar', 'cJf', $out) + $files) 'Compressing the profile'
    }
    finally { Pop-Location }
    Write-Host "  $out ($((Get-Item -LiteralPath $out).Length) bytes, $((Get-Item -LiteralPath $merged).Length) uncompressed)"
} finally {
    Remove-Item -LiteralPath $trainExe -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
    if (-not $KeepGenerateBuild) {
        Write-Host '[4/4] Switching the build back to MKW_TRANSLATED_PGO=AUTO'
        & $cmake -S $source -B $build -DMKW_TRANSLATED_PGO=AUTO | Out-Null
        # A warning, so a training error being thrown is not replaced.
        if ($LASTEXITCODE -ne 0) { Write-Warning "Switching $build back to AUTO failed with exit code $LASTEXITCODE." }
    }
}
