# Canonical native (CMake) configure flags, plus the shared helpers (file assertions, checked
# process spawn, file hashing) of the scripts that build the SDK.
# None of this ships to players.

Set-StrictMode -Version 3.0

function Assert-File([string]$Path, [string]$Description) {
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { throw "$Description is missing: $Path" }
}

function Assert-Directory([string]$Path, [string]$Description) {
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) { throw "$Description is missing: $Path" }
}

function Get-MkwFileSha256([string]$Path) {
    <#
    Lower-case SHA-256 of one file. -LiteralPath is required: Get-FileHash treats a positional
    path as a wildcard, so an install directory containing [, ] or * would hash the wrong file.
    #>
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-MkwToolchainPath([string]$ToolchainRoot) {
    <#
    The scrubbed PATH a bundled-toolchain build runs with. The bundled toolchain must be the only
    one visible, or an ambient Visual Studio/MSYS install on PATH could pull in its own headers,
    libraries, or linker. The root is what Prepare-PortableTools.ps1 makes.
    #>
    if ([string]::IsNullOrWhiteSpace($ToolchainRoot)) { throw 'A toolchain root is required.' }
    $root = [IO.Path]::GetFullPath($ToolchainRoot)
    return (@(
        (Join-Path $root 'llvm-mingw\bin'),
        (Join-Path $root 'CMake\bin'),
        (Join-Path $root 'Ninja'),
        (Join-Path $env:SystemRoot 'System32'),
        $env:SystemRoot
    ) -join ';')
}

function Get-TranslationProject([string]$Translator, [string]$ProjectFile) {
    Assert-File $ProjectFile 'Translation project file'
    $json = & $Translator project-info --project $ProjectFile
    if ($LASTEXITCODE -ne 0) { throw "Could not read translation project $ProjectFile." }
    $info = ($json -join "`n") | ConvertFrom-Json
    $info | Add-Member -NotePropertyName Project -NotePropertyValue $ProjectFile
    return $info
}

function Get-MkwReleases([string]$Translator, [string]$Workspace) {
    foreach ($name in @('mkwii', 'mkwii-ntsc-j', 'mkwii-ntsc-u')) {
        $info = Get-TranslationProject $Translator (Join-Path $Workspace "projects\$name\recomp.yml")
        if ($info.rels.Count -ne 1 -or [IO.Path]::GetFileName($info.rels[0].path) -ne 'StaticR.rel') {
            throw "$name must specify the clean StaticR.rel for disc extraction."
        }
        [pscustomobject]@{
            Project = $info.Project
            GameId = $info.gameId
            DolSha256 = $info.dol.sha256
            RelSha256 = $info.rels[0].sha256
            RetroWfcPayloadUri = $info.profiles.'retro-rewind'.wfcPayload
        }
    }
}

function Invoke-Checked([string]$FilePath, [string[]]$Arguments, [string]$Description,
    [string]$LogPrefix = 'MKWCBUILD', [bool]$WaitForProcessTree = $true,
    [int]$TimeoutSeconds = 0) {
    <#
    Runs a build tool and turns a non-zero exit code into a described failure. By default,
    Start-Process -Wait waits for the whole process tree, since a .NET single-file bundle host may
    hand off to an extracted child that PowerShell's call operator would not wait for. Callers that
    need to avoid waiting on unrelated descendants can opt into the call-operator path.
    Start-Process doesn't publish $LASTEXITCODE, so this sets it manually for callers that check it.
    -TimeoutSeconds waits on the process itself and kills its tree when time runs out.
    #>
    Write-Host "${LogPrefix}: $Description"
    $quotedArguments = @($Arguments | ForEach-Object {
        if ($_.Contains('"')) { throw "A native build argument contains an unsupported quote: $_" }
        # Backslashes directly before the closing quote would otherwise escape it.
        '"' + ($_ -replace '(\\+)$', '$1$1') + '"'
    })
    if ($TimeoutSeconds -gt 0) {
        $process = Start-Process -FilePath $FilePath -ArgumentList $quotedArguments -NoNewWindow -PassThru
        # Holding the handle keeps ExitCode readable once the process has exited.
        $null = $process.Handle
        if (-not $process.WaitForExit($TimeoutSeconds * 1000)) {
            # taskkill's stderr would end the script under 'Stop' before the message below.
            try { & taskkill.exe /T /F /PID $process.Id 2>&1 | Out-Null } catch {}
            throw "$Description did not finish within $TimeoutSeconds seconds and was stopped."
        }
        $exitCode = $process.ExitCode
    } elseif ($WaitForProcessTree) {
        $process = Start-Process -FilePath $FilePath -ArgumentList $quotedArguments `
            -NoNewWindow -Wait -PassThru
        $exitCode = $process.ExitCode
    } else {
        # Tools report progress on stderr (CMake message()); only the exit code decides failure.
        $previousPreference = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            & $FilePath @Arguments
            $exitCode = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $previousPreference
        }
    }
    $global:LASTEXITCODE = $exitCode
    if ($exitCode -ne 0) {
        $failure = [InvalidOperationException]::new("$Description failed with exit code $exitCode.")
        $failure.Data['BuildExitCode'] = $exitCode
        throw $failure
    }
}

function Get-MkwNativeFixedConfigureFlags {
    <#
    The path-independent half of the configure command line. Path-bearing arguments are added
    separately by Get-MkwNativeConfigureArguments.
    #>
    return @(
        '-DCMAKE_BUILD_TYPE=Release',
        '-DCMAKE_SYSTEM_PROCESSOR=x86_64',
        '-DAURORA_DAWN_PROVIDER=package', '-DAURORA_SDL3_PROVIDER=vendor',
        '-DCMAKE_POLICY_DEFAULT_CMP0168=NEW', '-DFETCHCONTENT_FULLY_DISCONNECTED=ON',
        '-DAWK:FILEPATH='
    )
}

function ConvertTo-MkwCMakePath([string]$Path) {
    return [IO.Path]::GetFullPath($Path).Replace('\', '/')
}

function Get-MkwNativeConfigureArguments {
    <# The complete `cmake` configure argument list for a local runtime build. #>
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)] [string]$SourceDirectory,
        [Parameter(Mandatory)] [string]$BuildDirectory,
        [Parameter(Mandatory)] [string]$Ninja,
        [Parameter(Mandatory)] [string]$CCompiler,
        [Parameter(Mandatory)] [string]$CxxCompiler,
        [Parameter(Mandatory)] [string]$ResourceCompiler,
        [string]$DependenciesDirectory,
        [string[]]$AdditionalArguments = @()
    )

    $arguments = @(
        '-S', (ConvertTo-MkwCMakePath $SourceDirectory),
        '-B', (ConvertTo-MkwCMakePath $BuildDirectory),
        '-G', 'Ninja',
        "-DCMAKE_MAKE_PROGRAM=$(ConvertTo-MkwCMakePath $Ninja)",
        "-DCMAKE_C_COMPILER=$(ConvertTo-MkwCMakePath $CCompiler)",
        "-DCMAKE_CXX_COMPILER=$(ConvertTo-MkwCMakePath $CxxCompiler)",
        "-DCMAKE_RC_COMPILER=$(ConvertTo-MkwCMakePath $ResourceCompiler)"
    )
    $arguments += Get-MkwNativeFixedConfigureFlags

    if (-not [string]::IsNullOrWhiteSpace($DependenciesDirectory) -and
        (Test-Path -LiteralPath $DependenciesDirectory -PathType Container)) {
        $cppWinRt = Join-Path $DependenciesDirectory 'cppwinrt'
        if (Test-Path -LiteralPath (Join-Path $cppWinRt 'winrt\base.h') -PathType Leaf) {
            $arguments += "-DMKW_CPPWINRT_INCLUDE_DIR=$(ConvertTo-MkwCMakePath $cppWinRt)"
        }
        foreach ($directory in Get-ChildItem -LiteralPath $DependenciesDirectory -Directory) {
            # FetchContent uppercases the declared name but preserves punctuation
            # (for example abseil-cpp -> FETCHCONTENT_SOURCE_DIR_ABSEIL-CPP).
            $name = $directory.Name.ToUpperInvariant()
            $arguments += "-DFETCHCONTENT_SOURCE_DIR_$name=$(ConvertTo-MkwCMakePath $directory.FullName)"
        }
    }

    $arguments += $AdditionalArguments
    return $arguments
}
