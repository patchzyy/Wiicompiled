[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$BuildDirectory = (Join-Path $PSScriptRoot 'artifacts/sdk-build/win-x64'),
    [string]$PortableToolsDirectory = (Join-Path $PSScriptRoot 'artifacts/portable-tools'),
    [string]$DependencySourceDirectory = (Join-Path $PSScriptRoot 'artifacts/dependencies'),
    [string]$StageDirectory = (Join-Path $PSScriptRoot 'artifacts/sdk/win-x64'),
    [string]$OutputPath = (Join-Path $PSScriptRoot 'dist/WiiCompiled-SDK-win-x64.zip'),
    [string]$VcRuntimeDirectory,
    [string]$KindsDirectory,
    [string]$Version,
    [int]$Parallel = [Environment]::ProcessorCount,
    [switch]$NativeOnly
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

$tools = (Get-Item -LiteralPath $PortableToolsDirectory).FullName
$dependencies = (Get-Item -LiteralPath $DependencySourceDirectory).FullName
$build = [IO.Path]::GetFullPath($BuildDirectory)
$llvm = Join-Path $tools 'llvm-mingw/bin'
$cc = Join-Path $llvm 'x86_64-w64-mingw32-clang.exe'
$cmake = Join-Path $tools 'CMake/bin/cmake.exe'
$python = (Get-Command python -CommandType Application | Select-Object -First 1).Source
Assert-File (Join-Path $dependencies 'cppwinrt/winrt/base.h') 'Prepared C++/WinRT headers'
$oldPath = $env:PATH
$oldEpoch = $env:SOURCE_DATE_EPOCH
try {
    # keep __DATE__ and __TIME__ stable across SDK releases
    $env:SOURCE_DATE_EPOCH = '946684800'
    $env:PATH = "$(Get-MkwToolchainPath $tools);$oldPath"
    foreach ($cpu in 'v2', 'v3') {
        $profileBuild = Join-Path $build $cpu
        $configure = Get-MkwNativeConfigureArguments -SourceDirectory (Join-Path $PSScriptRoot '../runtime') `
            -BuildDirectory $profileBuild -Ninja (Join-Path $tools 'Ninja/ninja.exe') -CCompiler $cc `
            -CxxCompiler (Join-Path $llvm 'x86_64-w64-mingw32-clang++.exe') `
            -ResourceCompiler (Join-Path $llvm 'x86_64-w64-mingw32-windres.exe') `
            -DependenciesDirectory $dependencies -AdditionalArguments @(
                '-DMKW_BUILD_PRODUCTS=OFF', '-DMKW_BUILD_PLATFORM_TESTS=OFF', '-DMKW_BUILD_SDK=ON',
                "-DMKW_X86_CPU_PROFILE=$cpu", "-DCMAKE_ASM_COMPILER=$(ConvertTo-MkwCMakePath $cc)",
                "-DPython3_EXECUTABLE=$(ConvertTo-MkwCMakePath $python)")
        & $cmake @configure
        if ($LASTEXITCODE) { throw "SDK configure failed ($cpu)" }
        & $cmake --build $profileBuild --target mkw_sdk --parallel $Parallel
        if ($LASTEXITCODE) { throw "SDK build failed ($cpu)" }
    }
} finally {
    $env:PATH = $oldPath
    $env:SOURCE_DATE_EPOCH = $oldEpoch
}
if ($NativeOnly) { return }

if (!$VcRuntimeDirectory) { $VcRuntimeDirectory = Join-Path $tools 'Redist' }
Assert-File (Join-Path $VcRuntimeDirectory 'vcruntime140.dll') 'Visual C++ runtime'
Assert-File (Join-Path $VcRuntimeDirectory 'msvcp140.dll') 'Visual C++ standard library runtime'
$package = @('--build', $build, '--stage', $StageDirectory, '--output', $OutputPath,
    '--cmake', $cmake, '--llvm', $llvm, '--redist', $VcRuntimeDirectory, '--dependencies', $dependencies)
if ($Version) { $package += @('--version', $Version) }
if ($KindsDirectory) { $package += @('--kinds-dir', $KindsDirectory) }
& $python (Join-Path $PSScriptRoot 'package_sdk.py') @package
if ($LASTEXITCODE) { throw 'SDK packaging failed' }
