# Build the real Windows runtime with translated, entirely synthetic PowerPC code.
# No game dump, game symbol map, REL, mod download, or existing generated/ output is used.
[CmdletBinding()]
param(
    [string]$PortableToolsDirectory = 'Launcher/artifacts/portable-tools',
    [string]$DependencySourceDirectory = 'Launcher/artifacts/dependencies',
    [string]$StageDirectory = 'build/recomp-test',
    [ValidateRange(1, 64)] [int]$Parallel = 3,
    [ValidateSet('v2', 'v3')] [string]$X86CpuProfile = 'v3'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0
. (Join-Path $PSScriptRoot 'NativeBuildFlags.ps1')

$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
function Full([string]$Path) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path $repoRoot $Path))
}
$portableTools = Full $PortableToolsDirectory
$dependencies = Full $DependencySourceDirectory
$stage = Full $StageDirectory
$dotnet = (Get-Command dotnet -CommandType Application).Source
$cmake = Join-Path $portableTools 'CMake/bin/cmake.exe'
$ninja = Join-Path $portableTools 'Ninja/ninja.exe'
$compilerBin = Join-Path $portableTools 'llvm-mingw/bin'
Assert-File $cmake 'Pinned CMake (run Prepare-PortableTools.ps1 first)'
Assert-File $ninja 'Pinned Ninja'
Assert-File (Join-Path $dependencies 'cppwinrt/winrt/base.h') 'Pinned dependencies (run Prepare-Dependencies.ps1 first)'

# Refuse reuse so a developer's game translation or an earlier build cannot make
# the test pass. Keep the staging tree after the run for diagnostics.
if (Test-Path -LiteralPath $stage) { throw "Test stage already exists; choose a fresh -StageDirectory: $stage" }
[IO.Directory]::CreateDirectory($stage) | Out-Null
Write-Host "Synthetic recompilation workspace: $stage"

# Copy current sources, including uncommitted edits, but no ignored build output.
# An isolated workspace preserves the developer's real generated/ directory.
$auroraRoot = Join-Path $repoRoot 'aurora-main'
if (-not (Test-Path -LiteralPath (Join-Path $auroraRoot '.git'))) {
    throw 'Aurora submodule is not initialized. Run git submodule update --init --recursive first.'
}
# The parent tracks Aurora as one gitlink; enumerate its repository separately.
# Retain untracked source files so local development edits are still tested.
$sourceFiles = @(& git -C $repoRoot -c core.quotepath=false ls-files --cached --others --exclude-standard -- runtime)
if ($LASTEXITCODE -ne 0) { throw 'Could not enumerate runtime sources.' }
$auroraFiles = @(& git -C $auroraRoot -c core.quotepath=false ls-files --cached --others --exclude-standard)
if ($LASTEXITCODE -ne 0) { throw 'Could not enumerate Aurora sources.' }
$sourceFiles += @($auroraFiles | ForEach-Object { "aurora-main/$_" })
# the platform tests name guest symbols from this map
$sourceFiles += 'projects/mkwii/MAP.txt'
foreach ($relative in $sourceFiles | Sort-Object -Unique) {
    $destination = Join-Path $stage $relative
    [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination)) | Out-Null
    Copy-Item -LiteralPath (Join-Path $repoRoot $relative) -Destination $destination
}

# load the boot registers, return 42.
# Guest functions the runtime calls directly resolve through the registry at run time, so the
# product links without any game code.
[uint32]$entry = 0x80001000L
$textSize = 0x18
$dataOffset = 0x100 + $textSize
$dol = [byte[]]::new($dataOffset + 4)
function Write-BigEndian32([int]$Offset, [uint32]$Value) {
    $dol[$Offset] = [byte](($Value -shr 24) -band 255)
    $dol[$Offset + 1] = [byte](($Value -shr 16) -band 255)
    $dol[$Offset + 2] = [byte](($Value -shr 8) -band 255)
    $dol[$Offset + 3] = [byte]($Value -band 255)
}
Write-BigEndian32 0x00 0x100       # text[0] file offset
Write-BigEndian32 0x48 $entry      # text[0] guest address
Write-BigEndian32 0x90 $textSize   # text[0] length
Write-BigEndian32 0x1C $dataOffset # data[0] file offset
Write-BigEndian32 0x64 0x80600000L # data[0] guest address
Write-BigEndian32 0xAC 4           # data[0] length
Write-BigEndian32 0xD8 0x80601000L # BSS address
Write-BigEndian32 0xDC 32          # BSS length
Write-BigEndian32 0xE0 $entry      # entry point
Write-BigEndian32 0x100 0x3C208070 # lis r1,0x8070
Write-BigEndian32 0x104 0x3C408060 # lis r2,0x8060
Write-BigEndian32 0x108 0x3DA08060 # lis r13,0x8060
Write-BigEndian32 0x10C 0x38600028 # li r3,40
Write-BigEndian32 0x110 0x38630002 # addi r3,r3,2
Write-BigEndian32 0x114 0x4E800020 # blr
Write-BigEndian32 $dataOffset 0x12345678
$assets = Join-Path $stage 'Assets'
$project = Join-Path $stage 'projects/ci-synthetic-dol'
[IO.Directory]::CreateDirectory($assets) | Out-Null
[IO.Directory]::CreateDirectory($project) | Out-Null
$dolPath = Join-Path $assets 'main.dol'
[IO.File]::WriteAllBytes($dolPath, $dol)
[IO.File]::WriteAllText((Join-Path $project 'MAP.txt'), ('{0:X8} start' -f $entry))
$manifest = Join-Path $project 'recomp.yml'
[IO.File]::WriteAllText($manifest, @"
game_id: TEST01
dol_sha256: $(Get-MkwFileSha256 $dolPath)
"@)

$translatorProject = Join-Path $repoRoot 'translator/src/Translator.Cli/Translator.Cli.csproj'
Invoke-Checked $dotnet @('build', $translatorProject, '-c', 'Release', '--disable-build-servers') 'Building the translator'
$translator = Join-Path $repoRoot 'translator/src/Translator.Cli/bin/Release/net8.0/Translator.Cli.dll'
$info = Resolve-ProjectForAssets ([IO.Path]::ChangeExtension($translator, '.exe')) $stage $assets
if ($info.id -ne 'ci-synthetic-dol' -or $info.entryPoint -ne ('0x{0:X8}' -f $entry) -or $info.rels.Count -ne 0) {
    throw 'The DOL-only project was not resolved correctly.'
}
$metadata = Join-Path $stage 'generated/base_translation_output.json'
Invoke-Checked $dotnet @($translator, 'translate-recursive', '--project', $manifest,
    '--output-metadata', $metadata, '--threads', "$Parallel") `
    'Translating the synthetic DOL'
# Function-map seeds can be skipped by discovery; do not accept a partial fixture.
$translated = Get-Content -LiteralPath $metadata -Raw | ConvertFrom-Json
foreach ($address in @($entry)) {
    if ($address -notin $translated.functions.entryPoint) {
        throw ('Synthetic function 0x{0:X8} was not translated.' -f $address)
    }
}
Invoke-Checked $dotnet @($translator, 'generate-data-init', '--project', $manifest) 'Generating synthetic data and runtime configuration'
Assert-File (Join-Path $stage 'generated/guest_symbols.inc') 'Generated guest symbol bindings'
Assert-File (Join-Path $stage 'generated/guest_symbols_translated.inc') 'Guest symbols of translated code'
Invoke-Checked $dotnet @($translator, 'emit-build-shards', '--project', $manifest) 'Emitting the production build graph'

$nativeBuild = Join-Path $stage 'native-build'
$oldPath = $env:PATH
try {
    $env:PATH = Get-MkwToolchainPath $portableTools
    $configure = Get-MkwNativeConfigureArguments -SourceDirectory (Join-Path $stage 'runtime') -BuildDirectory $nativeBuild `
        -Ninja $ninja -CCompiler (Join-Path $compilerBin 'x86_64-w64-mingw32-clang.exe') `
        -CxxCompiler (Join-Path $compilerBin 'x86_64-w64-mingw32-clang++.exe') `
        -ResourceCompiler (Join-Path $compilerBin 'x86_64-w64-mingw32-windres.exe') `
        -DependenciesDirectory $dependencies -AdditionalArguments @('-DMKW_BUILD_PRODUCTS=ON', "-DMKW_X86_CPU_PROFILE=$X86CpuProfile")
    Invoke-Checked $cmake $configure 'Configuring the production Windows runtime' `
        -WaitForProcessTree $false
    Invoke-Checked $cmake @('--build', $nativeBuild, '--target', 'WiiCompiled', '--parallel', "$Parallel") `
        'Compiling and linking the synthetic product with the full runtime' `
        -WaitForProcessTree $false
    Assert-File (Join-Path $nativeBuild 'WiiCompiled.exe') 'Linked synthetic product'
} finally {
    $env:PATH = $oldPath
}
Write-Host 'Synthetic recompilation passed (translation, data generation, runtime compilation, and product link).'
