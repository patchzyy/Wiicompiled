[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Workspace,
    [Parameter(Mandatory)] [string]$Toolkit,
    # 'both' translates once (retro-aware) and compiles the two products from one build
    # graph, which shares every profile-neutral shard object between them. Building the
    # legs separately recompiles all of mkw_base_shared in the second leg, because the
    # retro-aware shard emission changes the content identity of every base_common shard.
    [Parameter(Mandatory)] [ValidateSet('base', 'retro-rewind', 'both')] [string]$Profile,
    [Parameter(Mandatory)] [string]$OutputDirectory,
    [string]$BaseOutputDirectory,
    [string]$RetroRewindPackageDirectory,
    [string]$RetroWfcOfflineDirectory,
    [ValidateSet('offline', 'downloaded')] [string]$RetroWfcPayloadOrigin = 'offline',
    [switch]$SkipRetroWfcPayload,
    # The caller's recomputed cache-reuse identities (see ToolkitFingerprint.ComputeComponents).
    # They are compared against the provenance recorded beside the caches themselves; a missing or
    # mismatched identity degrades that cache to a clean rebuild, never the other way around.
    [string]$TranslationFingerprint = '',
    [string]$NativeToolchainFingerprint = '',
    # 'project=identity;...': the translation identity narrowed to the files each translation
    # project reads. The entry of the project selected for the extracted disc replaces
    # -TranslationFingerprint; without one, -TranslationFingerprint applies unchanged.
    [string]$TranslationFingerprintsByRelease = '',
    # The compile identity the caller proved for exactly this toolkit (hashed in full, or verified
    # while installing it). Only with it may a recorded or release-proved precompiled-package gate
    # verdict stand in for re-running the gate; a development workspace always runs it.
    [string]$VerifiedCompileIdentity = '',
    [string]$AcceptedNativePrebuiltProvenanceSha256 = '',
    # Discards every cache first. Used when a product was reported broken/blocked, so a possibly
    # corrupted translation or build directory can never contribute to the repaired product.
    [switch]$ForceCleanBuild,
    [int]$Parallel = 0,
    [ValidateSet('v2', 'v3')] [string]$X86CpuProfile = 'v3',
    # Experimental opt-in: build the translated shards (not the runtime) for x86-64-v4. Only honored
    # on a host that reports AVX-512; the product's startup guard checks the full v4 feature set.
    [ValidateSet('inherit', 'v4')] [string]$TranslatedX86CpuProfile = 'inherit'
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 3.0

# Canonical configure flags (plus Assert-File / Invoke-Checked / Get-MkwFileSha256),
# shared with launcher/Prepare-NativePrebuilt.ps1 so the precompiled aurora/third-party
# archives and the objects compiled here can never be produced with different settings.
# See NativeBuildFlags.ps1; Build-Installer.ps1 stages it beside this script.
$originalLocation = $PWD.Path
Set-Location -LiteralPath $PSScriptRoot
try { . .\NativeBuildFlags.ps1 } finally { Set-Location -LiteralPath $originalLocation }

function Write-MkwBuildStep([string]$StepId, [string]$Message) {
    <#
    Announces a build step. The identifier is the contract (BuildStepIds in
    WiiCompiled.Setup/InstallProgress.cs); the trailing sentence is only for the log.
    #>
    Write-Host "MKWCBUILD:STEP:${StepId} $Message"
}

function Test-MkwHostAvx512 {
    <#
    Windows reports AVX-512F only once the OS saves the opmask and ZMM state. The product's startup
    guard still checks the rest of x86-64-v4 (DQ, CD, BW, VL) and refuses to start without it.
    #>
    if (-not ('WiiCompiled.ProcessorFeatures' -as [type])) {
        Add-Type -Namespace 'WiiCompiled' -Name 'ProcessorFeatures' -MemberDefinition `
            '[DllImport("kernel32.dll")] public static extern bool IsProcessorFeaturePresent(uint feature);'
    }
    # PF_AVX512F_INSTRUCTIONS_AVAILABLE
    return [WiiCompiled.ProcessorFeatures]::IsProcessorFeaturePresent(41)
}

function Get-MkwPhysicalMemoryGiB {
    <#
    Installed RAM in whole GiB. ComputerInfo asks the kernel directly (GlobalMemoryStatusEx);
    WMI is only the fallback because its service can be disabled or broken. Without either,
    4 GiB keeps the job counts safe on a small machine.
    #>
    try {
        Add-Type -AssemblyName Microsoft.VisualBasic
        $bytes = (New-Object Microsoft.VisualBasic.Devices.ComputerInfo).TotalPhysicalMemory
    } catch {
        try {
            $bytes = (Get-CimInstance Win32_ComputerSystem -ErrorAction Stop).TotalPhysicalMemory
        } catch {
            Write-Host "MKWCBUILD: Installed memory could not be read; assuming 4 GiB."
            return 4
        }
    }
    return [math]::Max(1, [math]::Floor($bytes / 1GB))
}

function Remove-LocalBuildDirectory([string]$Path) {
    <#
    Deletes a build directory that the tools of a just-cancelled build may still hold for a moment.
    If it stays locked it is renamed aside so this build can go on, and a later run deletes it.
    The workspace integrity checks skip such <cache>.old-* folders.
    #>
    $full = [IO.Path]::GetFullPath($Path).TrimEnd('\')
    $parent = Split-Path -Parent $full
    $leaf = Split-Path -Leaf $full
    $stalePattern = '^' + [regex]::Escape($leaf) + '\.old-\d{17}$'
    foreach ($stale in @(Get-ChildItem -LiteralPath $parent -Directory -Filter "$leaf.old-*" -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match $stalePattern })) {
        Remove-Item -LiteralPath $stale.FullName -Recurse -Force -ErrorAction SilentlyContinue
    }
    if (-not (Test-Path -LiteralPath $full)) { return }
    for ($attempt = 1; ; $attempt++) {
        try {
            Remove-Item -LiteralPath $full -Recurse -Force -ErrorAction Stop
            return
        } catch {
            if ($attempt -ge 10) { break }
            Start-Sleep -Milliseconds 500
        }
    }
    $aside = "$full.old-$([DateTime]::UtcNow.ToString('yyyyMMddHHmmssfff'))"
    try {
        [IO.Directory]::Move($full, $aside)
    } catch {
        throw "Cannot remove $full because another process is still using it. Close any running build tools or restart the PC, then try again. ($($_.Exception.Message))"
    }
    Write-Host "MKWCBUILD: $leaf was still in use; moved it aside to delete later"
}

function Reset-LocalDirectory([string]$Path) {
    $full = [IO.Path]::GetFullPath($Path)
    $root = [IO.Path]::GetFullPath($Workspace).TrimEnd('\') + '\'
    $installRoot = [IO.Path]::GetFullPath((Split-Path -Parent $realWorkspace)).TrimEnd('\') + '\'
    # The caller-supplied output destinations are legitimate reset targets by
    # definition, wherever the caller placed them: a fresh install's operation
    # scratch lives beside the installation directory rather than inside it.
    $allowedDestinations = @($OutputDirectory, $BaseOutputDirectory) |
        Where-Object { -not [string]::IsNullOrWhiteSpace($_) } |
        ForEach-Object { [IO.Path]::GetFullPath($_).TrimEnd('\') }
    $isAllowedDestination = $allowedDestinations |
        Where-Object { $full.TrimEnd('\').Equals($_, [StringComparison]::OrdinalIgnoreCase) }
    if (-not $isAllowedDestination -and
        -not $full.StartsWith($root, [StringComparison]::OrdinalIgnoreCase) -and
        -not $full.StartsWith($installRoot, [StringComparison]::OrdinalIgnoreCase)) {
        throw "Refusing to reset a directory outside the local build workspace: $full"
    }
    Remove-LocalBuildDirectory $full
    [IO.Directory]::CreateDirectory($full) | Out-Null
}

$Workspace = [IO.Path]::GetFullPath($Workspace)
$Toolkit = [IO.Path]::GetFullPath($Toolkit)
$OutputDirectory = [IO.Path]::GetFullPath($OutputDirectory)
if (-not [string]::IsNullOrWhiteSpace($BaseOutputDirectory)) {
    $BaseOutputDirectory = [IO.Path]::GetFullPath($BaseOutputDirectory)
}
if (-not [string]::IsNullOrWhiteSpace($RetroRewindPackageDirectory)) {
    $RetroRewindPackageDirectory = [IO.Path]::GetFullPath($RetroRewindPackageDirectory)
}
if (-not [string]::IsNullOrWhiteSpace($RetroWfcOfflineDirectory)) {
    $RetroWfcOfflineDirectory = [IO.Path]::GetFullPath($RetroWfcOfflineDirectory)
}
$hasOfflineRetroWfc = -not [string]::IsNullOrWhiteSpace($RetroWfcOfflineDirectory)
$buildsRetro = $Profile -in @('retro-rewind', 'both')
if (-not $buildsRetro -and ($hasOfflineRetroWfc -or $SkipRetroWfcPayload)) {
    throw 'Retro-WFC payload options are valid only for a Retro Rewind build.'
}
if ($buildsRetro -and ($hasOfflineRetroWfc -eq [bool]$SkipRetroWfcPayload)) {
    throw 'Choose exactly one Retro-WFC mode: -RetroWfcOfflineDirectory or -SkipRetroWfcPayload.'
}
if (-not $buildsRetro -and -not [string]::IsNullOrWhiteSpace($RetroRewindPackageDirectory)) {
    throw '-RetroRewindPackageDirectory is valid only for a Retro Rewind build.'
}
if ($Profile -eq 'both' -and [string]::IsNullOrWhiteSpace($BaseOutputDirectory)) {
    throw "-BaseOutputDirectory is required with -Profile both; -OutputDirectory receives the Retro Rewind product."
}
if ($Profile -ne 'both' -and -not [string]::IsNullOrWhiteSpace($BaseOutputDirectory)) {
    throw '-BaseOutputDirectory is valid only with -Profile both.'
}
$realWorkspace = $Workspace.TrimEnd('\')
$Workspace = Get-MkwBuildSafePath $realWorkspace 'workspace' 'runtime\CMakeLists.txt'
# A selected package inside the install may also name the same Code.pul through the real path.
# Give it the workspace spelling before comparing it with the staged copy.
if (-not [string]::IsNullOrWhiteSpace($RetroRewindPackageDirectory) -and
    $RetroRewindPackageDirectory.StartsWith($realWorkspace + '\', [StringComparison]::OrdinalIgnoreCase)) {
    $RetroRewindPackageDirectory = $Workspace + $RetroRewindPackageDirectory.Substring($realWorkspace.Length)
}
$toolchain = Get-MkwBuildSafePath $Toolkit 'toolchain' 'CMake\bin\cmake.exe'
$translator = Join-Path $toolchain 'Translator\Translator.Cli.exe'
# A translator step takes 3-19 s on 16 threads; past this it has hung, and failing lets the clean retry run.
$translatorTimeoutSeconds = 1800
$cmake = Join-Path $toolchain 'CMake\bin\cmake.exe'
$ninja = Join-Path $toolchain 'Ninja\ninja.exe'
$toolchainBin = Join-Path $toolchain 'llvm-mingw\bin'
$cc = Join-Path $toolchainBin 'x86_64-w64-mingw32-clang.exe'
$cxx = Join-Path $toolchainBin 'x86_64-w64-mingw32-clang++.exe'
$windres = Join-Path $toolchainBin 'x86_64-w64-mingw32-windres.exe'
$assets = Join-Path $Workspace 'Assets'
$generated = Join-Path $Workspace 'generated'
$functions = Join-Path $generated 'functions'
$baseMetadata = Join-Path $generated 'base_translation_output.json'
$baseManifestDir = Join-Path $Workspace 'build\base'
$baseManifest = Join-Path $baseManifestDir 'mkwii_base_manifest.json'
$shards = Join-Path $generated 'build_shards'
$build = Join-Path $Workspace 'native-build'
$retroRoot = if ([string]::IsNullOrWhiteSpace($RetroRewindPackageDirectory)) {
    Join-Path $Workspace 'PulsarPacks\completed\RetroRewind\RetroRewind6'
} else {
    $RetroRewindPackageDirectory
}

foreach ($required in @(
    @($translator, 'Bundled translator'), @($cmake, 'Bundled CMake'), @($ninja, 'Bundled Ninja'),
    @($cc, 'Bundled C compiler'), @($cxx, 'Bundled C++ compiler'), @($windres, 'Bundled resource compiler'),
    @((Join-Path $assets 'main.dol'), 'Extracted main.dol'), @((Join-Path $assets 'StaticR.rel'), 'Extracted StaticR.rel')
)) { Assert-File $required[0] $required[1] }

# Everything Mario-Kart-specific this script needs is read from the project file rather than
# restated here: the translation entry point below, and (through the retro-rewind profile the
# translator loads itself) the module guest/link bases the mod translation uses. The project is
# the one pinned to the extracted main.dol, which decides the region.
$selectedProject = Resolve-MkwProjectForAssets $Workspace $assets
$project = $selectedProject.Path
$pins = $selectedProject.Pins
$retroWfcPayloadFile = "binary\payload.$(($pins.RetroWfcPayloadUri -split 'g=')[-1]).bin"
# The caller derives one translation identity per translation project; the one for the project
# this disc selects decides base-translation reuse. A malformed list simply falls back.
$projectName = Split-Path -Leaf (Split-Path -Parent $project)
foreach ($pair in @($TranslationFingerprintsByRelease -split ';')) {
    if ($pair -cmatch '^([A-Za-z0-9._-]+)=([0-9a-f]{64})$' -and $Matches[1] -ceq $projectName) {
        $TranslationFingerprint = $Matches[2]
        break
    }
}

# Three independent knobs: $translatorThreads (the translator's own worker threads; peak memory is
# one heap that barely moves with thread count, so clamping it only slows translation), $translatedJobs
# (the real RAM guard, capping concurrent clang compiles of memory-hungry translated TUs via the Ninja
# MKW_TRANSLATED_COMPILE_JOBS pool), and $globalJobs (Ninja's overall parallelism for everything else).
# An explicit -Parallel pins all three.
$memoryGiB = Get-MkwPhysicalMemoryGiB
if ($Parallel -gt 0) {
    $translatorThreads = $Parallel
    $translatedJobs = $Parallel
    $globalJobs = $Parallel
} else {
    $translatorThreads = [math]::Max(1, [math]::Min([Environment]::ProcessorCount, 16))
    # A translated TU peaks around 0.26 GB in clang; 0.5 GiB each after a 2 GiB reserve.
    $translatedJobs = [math]::Max(1, [math]::Min([Environment]::ProcessorCount,
        [math]::Floor(($memoryGiB - 2) / 0.5)))
    $globalJobs = [math]::Max($translatedJobs, [Environment]::ProcessorCount)
}

$oldPath = $env:PATH
$oldDotnet = $env:DOTNET_ROOT
try {
    $env:PATH = Get-MkwToolchainPath $toolchain
    Remove-Item Env:DOTNET_ROOT -ErrorAction SilentlyContinue
    Set-Location -LiteralPath $Workspace
    try {
        # This script is the single owner of every cache-reuse decision: it is what would misbuild.
        # The caller only supplies the identities to compare recorded provenance against.
        $translationProvenance = Join-Path $generated 'translation-provenance.json'
        $toolchainProvenance = Join-Path $build 'toolchain-provenance.json'
        # Per-step records the translator itself writes and checks (--provenance-file): a step is
        # skipped only when every input, scanned directory, probed path, output and the translator
        # binary still match. Kept under generated/, so a forced clean build discards them too.
        $stepProvenance = Join-Path $generated 'step-provenance'

        function Get-RecordedFingerprint([string]$Path, [string]$Property) {
            if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return '' }
            try {
                $record = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
                $value = $record.PSObject.Properties[$Property]
                if ($null -eq $value -or [string]::IsNullOrWhiteSpace($value.Value)) { return '' }
                return [string]$value.Value
            } catch { return '' }
        }

        if ($ForceCleanBuild) {
            Write-Host 'MKWCBUILD: A clean build was requested; discarding every translation and build cache'
            Reset-LocalDirectory $generated
            if (Test-Path -LiteralPath $baseManifestDir) { Remove-Item -LiteralPath $baseManifestDir -Recurse -Force }
            Remove-LocalBuildDirectory $build
        }

        # Reused only when its exact inputs match, its artifacts survived, and (for a modded build) it
        # already knows this Code.pul. Otherwise it retranslates incrementally: content-addressed
        # outputs plus --prune-stale mean Ninja only recompiles shards whose bytes actually moved.
        $reuseBase = $false
        if (-not $ForceCleanBuild -and -not [string]::IsNullOrWhiteSpace($TranslationFingerprint) -and
            (Get-RecordedFingerprint $translationProvenance 'TranslationFingerprint') -eq $TranslationFingerprint -and
            (Get-RecordedFingerprint $translationProvenance 'DolSha256') -eq $pins.DolSha256) {
            $artifacts = @($baseMetadata, $baseManifest, (Join-Path $generated 'base_translation_sources.bin'),
                (Join-Path $generated 'base_translation_mod_awareness.json'))
            $reuseBase = -not ($artifacts | Where-Object { -not (Test-Path -LiteralPath $_ -PathType Leaf) })
        }
        if ($buildsRetro) {
            # The translator discovers mods through the project file's workspace-relative profile
            # paths, and both the base and the mod leg block leaf inlining at every address those
            # profiles patch. A staged install workspace ships without any mod payload, so the
            # selected Retro Rewind Code.pul must sit at the profile's mod_root before either leg
            # runs - and it must be this build's pul, not the one a previous build left behind.
            $awarenessBinaries = Join-Path $Workspace 'PulsarPacks\completed\RetroRewind\RetroRewind6\Binaries'
            $sourcePul = Join-Path $retroRoot 'Binaries\Code.pul'
            Assert-File $sourcePul 'Retro Rewind Code.pul'
            [IO.Directory]::CreateDirectory($awarenessBinaries) | Out-Null
            $stagedPul = Join-Path $awarenessBinaries 'Code.pul'
            if (-not $stagedPul.Equals($sourcePul, [StringComparison]::OrdinalIgnoreCase)) {
                Copy-Item -LiteralPath $sourcePul -Destination $stagedPul -Force
            }
        }

        if ($reuseBase -and $buildsRetro) {
            # The base translation bakes leaf-inlining and residency decisions around the mod patch
            # sets it knew about when it ran, and it records that knowledge as a modPatchAwareness
            # stamp. A base tree that never saw this Code.pul would silently bake vanilla code into
            # the modded product, so it may only be reused once that has been ruled out.
            $retroCodePul = Join-Path $retroRoot 'Binaries\Code.pul'
            Assert-File $retroCodePul 'Retro Rewind Code.pul'
            $pulSha = Get-MkwFileSha256 $retroCodePul
            # The metadata file is tens of megabytes of machine-written JSON; a raw substring probe
            # for the uniquely named stamp field avoids a multi-minute ConvertFrom-Json parse.
            $rawMetadata = [IO.File]::ReadAllText($baseMetadata)
            if (-not $rawMetadata.Contains('"codePulSha256":"' + $pulSha + '"')) {
                # A different Code.pul is not automatically a different base translation: the base
                # reads a pul for one thing, the addresses it patches, so a pul that patches the
                # same translated functions produces the same base tree. Only the translator can
                # decide that - it takes parsing the Kamek patch set against the recorded translated
                # function ranges - and it fails closed, so anything but exit 0 retranslates.
                $modAware = $true
                try {
                    Invoke-Checked $translator @(
                        'check-base-mod-awareness', '--project', $project, '--profile', 'retro-rewind',
                        '--translation-output-metadata', $baseMetadata, '--code-pul', $retroCodePul
                    ) 'Checking whether the base translation covers the new Code.pul' `
                        -TimeoutSeconds $translatorTimeoutSeconds
                } catch {
                    Write-Host "MKWCBUILD: $($_.Exception.Message)"
                    $modAware = $false
                }
                if (-not $modAware) {
                    Write-MkwBuildStep 'retranslate-base' 'The base translation is stale; retranslating the base game for the new Code.pul'
                    $reuseBase = $false
                }
            }
        }

        # A fresh base-only translation writes the build shards in the same process, from the
        # sources it just emitted. Reused bases and Retro Rewind builds (whose shards also need
        # translate-mod's output) keep the separate emit-build-shards step below.
        $fuseBuildShards = (-not $reuseBase) -and (-not $buildsRetro)

        if ($reuseBase) {
            Write-MkwBuildStep 'reuse-base-translation' 'Reusing the completed base translation'
        } else {
            # A failed translation must never leave provenance claiming the old outputs are current.
            if (Test-Path -LiteralPath $translationProvenance) { Remove-Item -LiteralPath $translationProvenance -Force }
            $shardProvenance = Join-Path $stepProvenance 'emit-build-shards.json'
            if (Test-Path -LiteralPath $shardProvenance) { Remove-Item -LiteralPath $shardProvenance -Force }
            [IO.Directory]::CreateDirectory($generated) | Out-Null
            [IO.Directory]::CreateDirectory($baseManifestDir) | Out-Null

            # No --clean-outdir: shard names are content-addressed and unchanged files keep their
            # bytes and mtimes, which is exactly what lets Ninja skip them. --prune-stale (active
            # only without --clean-outdir) removes everything the new translation no longer emits.
            $translateArguments = @(
                'translate-recursive', $pins.EntryPoint, '--project', $project,
                '--outdir', $functions, '--output-metadata', $baseMetadata,
                '--production-source-bundle', (Join-Path $generated 'base_translation_sources.bin'),
                '--no-function-files', '--prune-stale', '--threads', $translatorThreads
            )
            if ($fuseBuildShards) {
                $translateArguments += @('--emit-build-shards', $shards,
                    '--native-source-dir', (Join-Path $Workspace 'runtime\src'))
            }
            try {
                Invoke-Checked $translator $translateArguments 'Translating the user-owned base game' -StepId 'translate-base' `
                    -TimeoutSeconds $translatorTimeoutSeconds
            } catch {
                $code = $_.Exception.Data['BuildExitCode']
                # The fused translator also returns 1 for deterministic shard write failures.
                if ($code -ne 14 -and ($code -ne 1 -or $fuseBuildShards)) { throw }
                Write-Host 'MKWCBUILD: Retrying translation with reduced memory usage'
                Invoke-Checked $translator ($translateArguments + '--bounded-ir') 'Retrying base game translation' `
                    -StepId 'translate-base' -TimeoutSeconds $translatorTimeoutSeconds
            }

            Invoke-Checked $translator @(
                'emit-base-manifest', '--project', $project, '--out', $baseManifestDir,
                '--functions-dir', $functions, '--translation-output-metadata', $baseMetadata, '--region', $pins.Region
            ) 'Creating the local base translation manifest' -StepId 'emit-base-manifest' `
                -TimeoutSeconds $translatorTimeoutSeconds

            if (-not [string]::IsNullOrWhiteSpace($TranslationFingerprint)) {
                [ordered]@{ SchemaVersion = 1; TranslationFingerprint = $TranslationFingerprint; DolSha256 = $pins.DolSha256 } |
                    ConvertTo-Json | Set-Content -LiteralPath $translationProvenance -Encoding UTF8
            }
        }

        if ($buildsRetro) {
            $codePul = Join-Path $retroRoot 'Binaries\Code.pul'
            Assert-File $codePul 'Retro Rewind Code.pul'
            $retroOut = Join-Path $Workspace 'build\mods\retro_rewind_full_cpp'
            $translateModArguments = @(
                'translate-mod', '--project', $project, '--profile', 'retro-rewind',
                '--base-manifest', $baseManifest, '--base-translation-output-metadata', $baseMetadata,
                '--code-pul', $codePul, '--mod-root', $retroRoot, '--mod-name', 'Retro Rewind',
                '--region', $pins.Region, '--out', $retroOut, '--prefer-cached-inputs', '--emit-cpp',
                '--threads', $translatorThreads
            )
            if ($SkipRetroWfcPayload) {
                $translateModArguments += '--skip-retro-wfc'
            } elseif (-not [string]::IsNullOrWhiteSpace($RetroWfcOfflineDirectory)) {
                $offlineRoot = [IO.Path]::GetFullPath($RetroWfcOfflineDirectory)
                $offlinePayload = Join-Path $offlineRoot $retroWfcPayloadFile
                Assert-File $offlinePayload 'Offline Retro-WFC shared payload'
                $translateModArguments += @('--retro-wfc-payload', $offlinePayload)
            } else {
                throw 'Retro Rewind requires either -RetroWfcOfflineDirectory or -SkipRetroWfcPayload.'
            }
            [IO.Directory]::CreateDirectory($stepProvenance) | Out-Null
            $translateModArguments += @('--provenance-file', (Join-Path $stepProvenance 'translate-mod.json'))
            Invoke-Checked $translator $translateModArguments 'Translating the selected Retro Rewind Code.pul' `
                -StepId 'translate-mod' -TimeoutSeconds $translatorTimeoutSeconds
        }

        [IO.Directory]::CreateDirectory($stepProvenance) | Out-Null
        Invoke-Checked $translator @('generate-data-init', '--project', $project,
            '--provenance-file', (Join-Path $stepProvenance 'generate-data-init.json')) `
            'Generating local game data initialization' -StepId 'generate-data-init' `
            -TimeoutSeconds $translatorTimeoutSeconds

        if ($fuseBuildShards) {
            Write-MkwBuildStep 'emit-build-shards' 'Local native build shards were prepared during translation'
        } else {
            $shardArgs = @(
                'emit-build-shards', '--project', $project, '--base-metadata', $baseMetadata,
                '--base-functions-dir', $functions,
                '--native-source-dir', (Join-Path $Workspace 'runtime\src'), '--out', $shards
            )
            if ($buildsRetro) {
                $retroOut = Join-Path $Workspace 'build\mods\retro_rewind_full_cpp'
                $shardArgs += @('--resolved-profile', (Join-Path $retroOut 'resolved_dispatch_profile.json'),
                    '--retro-cpp-dir', (Join-Path $retroOut 'cpp'))
            }
            $shardArgs += @('--provenance-file', (Join-Path $stepProvenance 'emit-build-shards.json'))
            Invoke-Checked $translator $shardArgs 'Preparing local native build shards' -StepId 'emit-build-shards' `
                -TimeoutSeconds $translatorTimeoutSeconds
        }

        $dependencies = Join-Path $Workspace 'Dependencies'
        # The precompiled-package gate re-hashes aurora-main and runtime/third_party under Windows
        # PowerShell, which takes long. Its verdict depends only on bytes the compile identity
        # covers (compiler, configure flags, Dawn, aurora-main, runtime/third_party) plus the
        # package's provenance.json, so for a compile identity the caller verified it is taken from
        # the release build (which ran this exact gate on this exact toolkit) or from this
        # workspace's record of a previous run, keyed on both. Anything else runs the full gate.
        $nativePrebuiltPackage = Join-Path $dependencies 'native_prebuilt'
        $nativePrebuiltProvenance = Join-Path $nativePrebuiltPackage 'provenance.json'
        $prebuiltGateRecord = Join-Path $stepProvenance 'native-prebuilt-gate.json'
        $nativePrebuiltProvenanceSha = if (Test-Path -LiteralPath $nativePrebuiltProvenance -PathType Leaf) {
            Get-MkwFileSha256 $nativePrebuiltProvenance
        } else { '' }
        $nativePrebuilt = $null
        if ($VerifiedCompileIdentity -cmatch '^[0-9a-f]{64}$' -and $nativePrebuiltProvenanceSha) {
            $releaseProved = $AcceptedNativePrebuiltProvenanceSha256 -ceq $nativePrebuiltProvenanceSha
            $recorded = (Get-RecordedFingerprint $prebuiltGateRecord 'CompileIdentity') -ceq $VerifiedCompileIdentity -and
                (Get-RecordedFingerprint $prebuiltGateRecord 'ProvenanceSha256') -ceq $nativePrebuiltProvenanceSha
            if ($releaseProved -or $recorded) {
                Write-Host 'MKWCBUILD: Using the precompiled aurora and third-party libraries (verified for this toolkit)'
                $nativePrebuilt = $nativePrebuiltPackage
            }
        }
        if ($null -eq $nativePrebuilt) {
            if (Test-Path -LiteralPath $prebuiltGateRecord) { Remove-Item -LiteralPath $prebuiltGateRecord -Force }
            $nativePrebuilt = Resolve-MkwNativePrebuiltDirectory $dependencies $toolchainBin `
                (Join-Path $Workspace 'aurora-main') (Join-Path $Workspace 'runtime\third_party')
            if ($nativePrebuilt -and $VerifiedCompileIdentity -cmatch '^[0-9a-f]{64}$' -and $nativePrebuiltProvenanceSha) {
                [IO.Directory]::CreateDirectory($stepProvenance) | Out-Null
                $gateTemp = "$prebuiltGateRecord.tmp-$PID"
                [ordered]@{ SchemaVersion = 1; CompileIdentity = $VerifiedCompileIdentity
                    ProvenanceSha256 = $nativePrebuiltProvenanceSha } |
                    ConvertTo-Json | Set-Content -LiteralPath $gateTemp -Encoding UTF8
                Move-Item -LiteralPath $gateTemp -Destination $prebuiltGateRecord -Force
            }
        }
        if ($X86CpuProfile -eq 'v2') {
            Write-Host 'MKWCBUILD: This CPU does not support x86-64-v3; building for x86-64-v2'
        }
        $translatedV4 = $false
        if ($TranslatedX86CpuProfile -eq 'v4') {
            if ($X86CpuProfile -eq 'v3' -and (Test-MkwHostAvx512)) {
                $translatedV4 = $true
                Write-Host 'MKWCBUILD: Building the translated code for x86-64-v4 (experimental)'
            } else {
                Write-Host 'MKWCBUILD: This CPU does not support x86-64-v4; the translated code keeps the runtime profile'
            }
        }
        $nativeOptions = @("-DMKW_TRANSLATED_COMPILE_JOBS=$translatedJobs", "-DMKW_X86_CPU_PROFILE=$X86CpuProfile",
            '-DMKW_BUILD_PLATFORM_TESTS=OFF')
        # Passed only when raised, so the default configure options (and the kept build cache) stay as before.
        if ($translatedV4) {
            $nativeOptions += '-DMKW_TRANSLATED_X86_CPU_PROFILE=v4'
        }
        $translatedProfileRecord = if ($translatedV4) { 'v4' } else { '' }
        $configure = Get-MkwNativeConfigureArguments `
            -SourceDirectory (Join-Path $Workspace 'runtime') -BuildDirectory $build `
            -Ninja $ninja -CCompiler $cc -CxxCompiler $cxx -ResourceCompiler $windres `
            -DependenciesDirectory $dependencies -NativePrebuiltDirectory $nativePrebuilt `
            -AdditionalArguments $nativeOptions

        # The native-toolchain identity covers the compiler, CMake and its modules, Ninja, and the
        # shipped fixed configure flags. What it cannot see is recorded here beside the cache: the
        # names of every -D option this run passes (values are paths or per-machine settings that
        # CMake already tracks; a vanished or new option would leave a stale cache entry) and the
        # CPU profile. MKW_TRANSLATED_COMPILE_JOBS is a per-machine job count and is left out, and
        # so is MKW_BUILD_PLATFORM_TESTS: it only registers test targets this script never builds.
        $optionNames = [Collections.Generic.SortedSet[string]]::new([StringComparer]::Ordinal)
        foreach ($argument in $configure) {
            if ("$argument" -cmatch '^-D([^:=]+)' -and $Matches[1] -cne 'MKW_TRANSLATED_COMPILE_JOBS' -and
                $Matches[1] -cne 'MKW_BUILD_PLATFORM_TESTS') {
                [void]$optionNames.Add($Matches[1])
            }
        }
        $configureOptionNames = @($optionNames) -join ','

        $configureFlagsFile = Join-Path $Workspace 'native-configure-flags.txt'
        $shippedFlagsCurrent = (Test-Path -LiteralPath $configureFlagsFile -PathType Leaf) -and
            ([IO.File]::ReadAllText($configureFlagsFile) -ceq ((Get-MkwNativeFixedConfigureFlags) -join "`n"))
        if (-not $shippedFlagsCurrent -and -not [string]::IsNullOrWhiteSpace($NativeToolchainFingerprint)) {
            Write-Host 'MKWCBUILD: The shipped configure flags do not match the build script; the native build cache cannot be trusted'
        }

        # The build directory is kept whenever the exact toolchain that filled it is the one
        # installed now and its CMake cache still belongs to this workspace path. Object files are
        # only ever unsafe to reuse when the compiler/flags changed - source changes are what
        # CMake/Ninja exist to track, so a kept directory turns a small runtime or dependency
        # change into a recompile of just the affected objects instead of every shard.
        if (Test-Path -LiteralPath $build) {
            $keepNativeBuild = $shippedFlagsCurrent -and
                -not [string]::IsNullOrWhiteSpace($NativeToolchainFingerprint) -and
                (Get-RecordedFingerprint $toolchainProvenance 'NativeToolchainFingerprint') -eq $NativeToolchainFingerprint -and
                (Get-RecordedFingerprint $toolchainProvenance 'ConfigureOptionNames') -ceq $configureOptionNames -and
                (Get-RecordedFingerprint $toolchainProvenance 'X86CpuProfile') -ceq $X86CpuProfile -and
                (Get-RecordedFingerprint $toolchainProvenance 'TranslatedX86CpuProfile') -ceq $translatedProfileRecord -and
                (Test-Path -LiteralPath (Join-Path $build 'CMakeCache.txt') -PathType Leaf)
            if ($keepNativeBuild) {
                # A moved workspace invalidates every absolute path in the cache; CMake would hard
                # error rather than reconfigure. Move healing already deletes the directory for
                # portable installs, so this only fires for hand-moved trees.
                $expectedHome = (Join-Path $Workspace 'runtime')
                $cacheHome = Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') `
                    -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$' | Select-Object -First 1
                if ($null -eq $cacheHome -or
                    -not [string]::Equals([IO.Path]::GetFullPath($cacheHome.Matches[0].Groups[1].Value),
                        [IO.Path]::GetFullPath($expectedHome), [StringComparison]::OrdinalIgnoreCase)) {
                    $keepNativeBuild = $false
                }
            }
            if ($keepNativeBuild) {
                Write-Host 'MKWCBUILD: Reusing the incremental native build directory'
            } else {
                Write-Host 'MKWCBUILD: The native build cache does not belong to this toolchain; rebuilding from scratch'
                Remove-LocalBuildDirectory $build
            }
        }
        Invoke-Checked $cmake $configure 'Configuring the bundled native toolchain' -StepId 'configure-native'
        if ($shippedFlagsCurrent -and -not [string]::IsNullOrWhiteSpace($NativeToolchainFingerprint)) {
            [ordered]@{
                SchemaVersion = 2
                NativeToolchainFingerprint = $NativeToolchainFingerprint
                ConfigureOptionNames = $configureOptionNames
                X86CpuProfile = $X86CpuProfile
                TranslatedX86CpuProfile = $translatedProfileRecord
            } | ConvertTo-Json | Set-Content -LiteralPath $toolchainProvenance -Encoding UTF8
        }
        # Hashed once here; every published product records the same digests.
        $dolSha = Get-MkwFileSha256 (Join-Path $assets 'main.dol')
        $relSha = Get-MkwFileSha256 (Join-Path $assets 'StaticR.rel')
        $compilerSha = Get-MkwFileSha256 (Join-Path $toolchainBin 'clang-22.exe')

        $targets = switch ($Profile) {
            'base' { @('WiiCompiled') }
            'retro-rewind' { @('RetroRewind') }
            'both' { @('WiiCompiled', 'RetroRewind') }
        }
        $buildArguments = @('--build', $build)
        foreach ($target in $targets) { $buildArguments += @('--target', $target) }
        $buildArguments += @('--parallel', $globalJobs)
        # Security software can briefly block a compiler or linker from starting. Ninja resumes where it
        # stopped, so rerunning the same build redoes only the steps that failed.
        $compileAttempts = 3
        for ($attempt = 1; ; $attempt++) {
            # Marks where this attempt's output starts on both streams. The setup reads stdout and
            # stderr independently, so this is how it judges a failure by the final attempt alone.
            Write-Host "MKWCBUILD:ATTEMPT $attempt of $compileAttempts"
            [Console]::Error.WriteLine("MKWCBUILD:ATTEMPT $attempt of $compileAttempts")
            try {
                Invoke-Checked $cmake $buildArguments "Compiling $($targets -join ' and ') locally" -StepId 'compile'
                foreach ($target in $targets) {
                    $destination = if ($Profile -eq 'both' -and $target -eq 'WiiCompiled') { $BaseOutputDirectory } else { $OutputDirectory }
                    Reset-LocalDirectory $destination
                    $exe = Join-Path $build "$target.exe"
                    try {
                        Copy-Item -LiteralPath $exe -Destination (Join-Path $destination "$target.exe")
                    } catch {
                        if (Test-Path -LiteralPath $exe -PathType Leaf) { throw }
                        if ($attempt -eq $compileAttempts) { [Console]::Error.WriteLine("MKWCBUILD:MISSING-EXE $target.exe") }
                        throw "$target.exe is missing after linking."
                    }
                }
                break
            } catch {
                if ($attempt -ge $compileAttempts) { throw }
                Write-Host "MKWCBUILD: $($_.Exception.Message) Retrying the steps that did not finish ($attempt of $($compileAttempts - 1))."
            }
        }

        function Publish-BuiltProduct([string]$Target, [string]$Destination, [string]$ProvenanceProfile) {
            # Symbols for the crash log's host stack trace; dbghelp finds them next to the executable.
            $pdb = Join-Path $build "$Target.pdb"
            if (Test-Path -LiteralPath $pdb -PathType Leaf) { Copy-Item -LiteralPath $pdb -Destination $Destination }
            foreach ($name in @('dxcompiler.dll','dxil.dll','libc++.dll','libpng16.dll','libunwind.dll','libz.dll','libzlib1.dll','SDL3.dll','sqlite3.dll','webgpu_dawn.dll','z.dll','noshaders.zip','dsp_coef.bin','initial_pipeline_cache.db')) {
                $file = Join-Path $build $name
                if (Test-Path -LiteralPath $file -PathType Leaf) { Copy-Item -LiteralPath $file -Destination $Destination }
            }
            $redist = Join-Path $Toolkit 'Redist'
            if (Test-Path -LiteralPath $redist -PathType Container) {
                Get-ChildItem -LiteralPath $redist -Filter '*.dll' -File |
                    Copy-Item -Destination $Destination -Force
            }
            foreach ($name in @('config','wii_bootstrap')) {
                $directory = Join-Path $build $name
                if (Test-Path -LiteralPath $directory -PathType Container) {
                    Copy-Item -LiteralPath $directory -Destination (Join-Path $Destination $name) -Recurse
                }
            }
            $isRetro = $ProvenanceProfile -eq 'retro-rewind'
            $provenance = [ordered]@{
                SchemaVersion = 1
                Profile = $ProvenanceProfile
                BuiltUtc = [DateTime]::UtcNow.ToString('O')
                DolSha256 = $dolSha
                RelSha256 = $relSha
                CodePulSha256 = if ($isRetro) { Get-MkwFileSha256 (Join-Path $retroRoot 'Binaries\Code.pul') } else { $null }
                RetroWfcPayloadMode = if (-not $isRetro) { $null } elseif ($SkipRetroWfcPayload) { 'skipped' } else { $RetroWfcPayloadOrigin }
                RetroWfcPayloadSha256 = if ($isRetro -and -not $SkipRetroWfcPayload) { Get-MkwFileSha256 (Join-Path $RetroWfcOfflineDirectory $retroWfcPayloadFile) } else { $null }
                RetroWfcPayloadLength = if ($isRetro -and -not $SkipRetroWfcPayload) { (Get-Item -LiteralPath (Join-Path $RetroWfcOfflineDirectory $retroWfcPayloadFile)).Length } else { $null }
                Compiler = "llvm-mingw clang-22 sha256:$compilerSha"
            }
            $provenance | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $Destination 'local-build.json') -Encoding UTF8
        }

        if ($Profile -eq 'both') {
            Publish-BuiltProduct 'WiiCompiled' $BaseOutputDirectory 'base'
            Publish-BuiltProduct 'RetroRewind' $OutputDirectory 'retro-rewind'
        } elseif ($Profile -eq 'retro-rewind') {
            Publish-BuiltProduct 'RetroRewind' $OutputDirectory 'retro-rewind'
        } else {
            Publish-BuiltProduct 'WiiCompiled' $OutputDirectory 'base'
        }
        Write-Host "MKWCBUILD:OUTPUT=$OutputDirectory"
    } finally { Set-Location -LiteralPath $originalLocation }
} finally {
    $env:PATH = $oldPath
    if ($null -ne $oldDotnet) { $env:DOTNET_ROOT = $oldDotnet }
}
