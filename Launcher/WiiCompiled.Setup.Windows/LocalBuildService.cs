using System.Diagnostics;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Windows;

/// <summary>
/// <see cref="Both"/> runs one retro-aware translation and compiles the two products from a single
/// build graph, sharing every profile-neutral shard object. Building the legs separately re-emits
/// the shared base shards with retro-aware content in the second leg and recompiles all of them.
/// </summary>
internal enum BuildProfile { Base, RetroRewind, Both }

/// <summary>
/// The build failed after Windows refused to start a compiler or linker, which is almost always
/// security software holding the freshly scanned executable. A clean rebuild cannot help.
/// </summary>
internal sealed class BuildLaunchBlockedException(string message) : InvalidOperationException(message);

/// <summary>
/// The build failed because a Windows App Control policy, usually Smart App Control, does not allow the
/// toolkit's unsigned tools to run. That refusal is permanent, so no retry can help.
/// </summary>
internal sealed class AppControlBlockedException(string message) : InvalidOperationException(message);

internal sealed class LocalBuildService
{
    private readonly IInstallReporter _reporter;

    public LocalBuildService(IInstallReporter reporter) => _reporter = reporter;

    /// <summary>
    /// Runs the bundled translate-and-compile script against <paramref name="installStaging"/>, which
    /// holds a complete <c>Toolkit</c> and <c>BuildWorkspace</c> pair - either an installation being
    /// staged or an existing installation being repaired in place.
    /// </summary>
    public async Task BuildAsync(string installStaging, BuildProfile profile, string outputDirectory,
        RetroWfcPayloadMode retroWfcPayloadMode, string? retroWfcOfflinePayloadDirectory,
        string? retroWfcGameId, CancellationToken cancellationToken,
        ToolkitFingerprintComponents? toolkitComponents = null,
        bool forceCleanBuild = false, string? nativePrebuiltGateProvenanceSha256 = null,
        BuildProgressWindow? progress = null,
        string? retroRewindPackageDirectory = null, string? baseOutputDirectory = null)
    {
        var workspace = InstalledLayout.Workspace(installStaging);
        var toolkit = InstalledLayout.Toolkit(installStaging);
        var script = Path.Combine(workspace, "LocalBuild.ps1");
        if (!File.Exists(script)) throw new FileNotFoundException("The local build script is missing.", script);

        var buildsRetro = profile is BuildProfile.RetroRewind or BuildProfile.Both;
        if (!buildsRetro && retroWfcPayloadMode != RetroWfcPayloadMode.NotApplicable)
            throw new ArgumentException("The base build cannot select a Retro-WFC payload.");
        if (buildsRetro && retroWfcPayloadMode == RetroWfcPayloadMode.NotApplicable)
            throw new ArgumentException("The Retro Rewind build must select or explicitly skip the Retro-WFC payload.");
        if (retroRewindPackageDirectory is not null && !buildsRetro)
            throw new ArgumentException("Only Retro Rewind can select an explicit package snapshot.");
        if ((profile == BuildProfile.Both) != (baseOutputDirectory is not null))
            throw new ArgumentException("A combined build takes exactly one base output directory.");
        if (retroRewindPackageDirectory is not null)
            retroRewindPackageDirectory = RetroRewindSource.ResolveRetroRewind6(
                retroRewindPackageDirectory);
        if (retroWfcPayloadMode == RetroWfcPayloadMode.Online)
            retroWfcOfflinePayloadDirectory = InputValidation.ValidateStagedRetroWfcPayloadDirectory(
                retroWfcOfflinePayloadDirectory!,
                retroWfcGameId ?? throw new ArgumentException("The Retro-WFC payload needs its game id."));

        // Windows PowerShell expands wildcards in -File. Resolve the script relative to a literal
        // directory in that case, keeping all parameter values out of the command text.
        var literal = script.IndexOfAny(['[', ']', '`']) >= 0;
        var arguments = new List<string>
        {
            "-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass",
            literal ? "-Command" : "-File",
            literal ? @"$ErrorActionPreference = 'Stop'; Set-Location -LiteralPath $env:MKW_Workspace; & .\LocalBuild.ps1" : script
        };
        var values = new Dictionary<string, string>();
        void AddParameter(string name, string value)
        {
            arguments.Add(name);
            if (literal)
            {
                var key = "MKW_" + name[1..];
                values.Add(key, value);
                arguments.Add("$env:" + key);
            }
            else arguments.Add(value);
        }

        AddParameter("-Workspace", workspace);
        AddParameter("-Toolkit", toolkit);
        AddParameter("-Profile", profile switch
        {
            BuildProfile.Base => "base",
            BuildProfile.RetroRewind => "retro-rewind",
            _ => "both"
        });
        AddParameter("-OutputDirectory", outputDirectory);
        AddParameter("-X86CpuProfile", HostCpuRequirement.SelectBuildProfile() == X86CpuProfile.V2 ? "v2" : "v3");
        if (baseOutputDirectory is not null)
            AddParameter("-BaseOutputDirectory", baseOutputDirectory);
        // The script is the single owner of every cache-reuse decision; these identities are the
        // evidence it compares against the provenance it recorded with the caches themselves.
        // Without them (or with -ForceCleanBuild) it degrades to a full clean translate and build.
        if (toolkitComponents is not null)
        {
            AddParameter("-TranslationFingerprint", toolkitComponents.Translation);
            AddParameter("-NativeToolchainFingerprint", toolkitComponents.NativeToolchain);
            // The script picks the identity of the release it resolves from the extracted disc;
            // one it cannot find falls back to -TranslationFingerprint.
            var byRelease = FormatTranslationFingerprintsByRelease(toolkitComponents.TranslationByRelease);
            if (byRelease.Length > 0)
                AddParameter("-TranslationFingerprintsByRelease", byRelease);
            // The compile identity was proved for exactly this toolkit (hashed in full, or verified
            // while this operation installed it), which is what lets the script reuse a recorded,
            // or release-proved, precompiled-package gate result instead of re-proving it.
            AddParameter("-VerifiedCompileIdentity", toolkitComponents.Compile);
            if (!string.IsNullOrWhiteSpace(nativePrebuiltGateProvenanceSha256))
                AddParameter("-AcceptedNativePrebuiltProvenanceSha256", nativePrebuiltGateProvenanceSha256);
        }
        if (forceCleanBuild)
            arguments.Add("-ForceCleanBuild");
        if (retroRewindPackageDirectory is not null)
            AddParameter("-RetroRewindPackageDirectory", retroRewindPackageDirectory);
        if (retroWfcPayloadMode == RetroWfcPayloadMode.Online)
        {
            AddParameter("-RetroWfcOfflineDirectory", retroWfcOfflinePayloadDirectory!);
            AddParameter("-RetroWfcPayloadOrigin", "downloaded");
        }
        else if (retroWfcPayloadMode == RetroWfcPayloadMode.Skipped)
        {
            arguments.Add("-SkipRetroWfcPayload");
        }

        // Scrubs the ambient VS environment so the bundled clang-mingw toolchain is the only one visible.
        // The actual search path is set by LocalBuild.ps1's one canonical definition (Get-MkwToolchainPath,
        // shared with Prepare-NativePrebuilt.ps1), not duplicated here, to avoid drift.
        void ScrubEnvironment(ProcessStartInfo start)
        {
            start.WorkingDirectory = workspace;
            foreach (var (key, value) in values) start.Environment[key] = value;
            foreach (var inherited in new[]
                     { "INCLUDE", "LIB", "LIBPATH", "VSINSTALLDIR", "VCToolsInstallDir", "WindowsSdkDir" })
                start.Environment.Remove(inherited);
        }

        // One flag per stream: each stream is read in order on its own, so each flag sees exactly the
        // lines of the final compile attempt however the two streams interleave.
        var outputBlocked = false;
        var errorBlocked = false;
        void Forward(string line)
        {
            if (progress is not null) progress.Observe(line);
            else _reporter.Diagnostic(line);
        }
        void ObserveOutput(string line)
        {
            if (string.IsNullOrWhiteSpace(line)) return;
            outputBlocked = UpdateLaunchBlocked(outputBlocked, line);
            Forward(line);
        }
        void ObserveError(string line)
        {
            if (string.IsNullOrWhiteSpace(line)) return;
            errorBlocked = UpdateLaunchBlocked(errorBlocked, line);
            Forward(line);
        }

        var build = await ProcessRunner.RunAsync(
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System),
                "WindowsPowerShell", "v1.0", "powershell.exe"),
            arguments, ObserveOutput, cancellationToken, ScrubEnvironment, capture: false,
            ex => _reporter.Diagnostic(
                "The cancelled build process could not be terminated immediately: " + ex.Message),
            errorOutput: ObserveError);
        // PowerShell reports the refusal in the user's language without its error code, so start the
        // tools again here, where the code is visible.
        if (build.ExitCode != 0 && FindAppControlBlockedTool(toolkit) is { } blockedTool)
            throw new AppControlBlockedException(
                $"Local recompilation failed because a Windows App Control policy blocked {Path.GetFileName(blockedTool)}, " +
                "one of WiiCompiled's build tools. This is usually Smart App Control: turn it off in Windows Security > " +
                "App & browser control > Smart App Control settings, then try again. On a managed PC, ask its " +
                "administrator to allow the WiiCompiled folder.");
        if (build.ExitCode != 0 && (outputBlocked || errorBlocked))
            throw new BuildLaunchBlockedException(
                "Local recompilation failed because Windows blocked the compiler from starting, usually " +
                $"because antivirus software was scanning it. Add an antivirus exclusion for {Path.GetFullPath(installStaging)}, then try again.");
        if (build.ExitCode != 0)
            throw new InvalidOperationException($"Local recompilation failed with exit code {build.ExitCode}. See the setup log for the failed translator or compiler command.");

        var expectedOutputs = profile switch
        {
            BuildProfile.Base => [(outputDirectory, "WiiCompiled.exe")],
            BuildProfile.RetroRewind => [(outputDirectory, "RetroRewind.exe")],
            _ => new[] { (baseOutputDirectory!, "WiiCompiled.exe"), (outputDirectory, "RetroRewind.exe") }
        };
        foreach (var (directory, executableName) in expectedOutputs)
        {
            var executable = Path.Combine(directory, executableName);
            if (!File.Exists(executable) || new FileInfo(executable).Length < 64 * 1024)
                throw new InvalidDataException("The local build completed without producing a valid game executable.");
            if (!File.Exists(Path.Combine(directory, "local-build.json")))
                throw new InvalidDataException("The local build did not produce provenance information.");
        }
    }

    /// <summary>
    /// <c>project=identity;project=identity</c>, sorted; entries whose project name could not be
    /// passed through unambiguously are left out (the script then uses the whole-project identity).
    /// </summary>
    internal static string FormatTranslationFingerprintsByRelease(IReadOnlyDictionary<string, string> byRelease) =>
        string.Join(";", byRelease
            .Where(pair => pair.Key.Length > 0 && pair.Key.All(c => char.IsAsciiLetterOrDigit(c) || c is '-' or '_' or '.') &&
                           pair.Value.Length == 64 && pair.Value.All(char.IsAsciiHexDigit))
            .OrderBy(pair => pair.Key, StringComparer.Ordinal)
            .Select(pair => pair.Key + "=" + pair.Value));

    /// <summary>
    /// Records what this product was built from: <paramref name="toolkitFingerprint"/> ties it to the
    /// translator/workspace, <paramref name="codePulSha256"/> to Retro Rewind's embedded Code.pul, so a
    /// later launch or update can tell whether the binary is still correct.
    /// </summary>
    public static void WriteFingerprint(string outputDirectory, BuildProfile profile, string toolkitFingerprint,
        string dolSha256, string relSha256, string codePulSha256, RetroWfcPayloadMode retroWfcPayloadMode,
        string retroRewindCompileInputsSha256 = "", string retroWfcPayloadSha256 = "",
        long retroWfcPayloadLength = 0)
    {
        var executable = Path.Combine(outputDirectory,
            profile == BuildProfile.Base ? "WiiCompiled.exe" : "RetroRewind.exe");
        if (!File.Exists(executable))
            throw new FileNotFoundException("Cannot record build provenance because the compiled executable is missing.",
                executable);
        if (profile == BuildProfile.RetroRewind)
        {
            var local = JsonState.TryRead<LocalBuildProvenance>(
                Path.Combine(outputDirectory, LocalBuildProvenance.FileName));
            var expectedMode = retroWfcPayloadMode == RetroWfcPayloadMode.Online
                ? "downloaded"
                : "skipped";
            if (local is not { SchemaVersion: 1 } ||
                !string.Equals(local.DolSha256, dolSha256, StringComparison.OrdinalIgnoreCase) ||
                !string.Equals(local.RelSha256, relSha256, StringComparison.OrdinalIgnoreCase) ||
                !string.Equals(local.CodePulSha256, codePulSha256,
                    StringComparison.OrdinalIgnoreCase) ||
                !string.Equals(local.RetroWfcPayloadMode, expectedMode, StringComparison.Ordinal) ||
                !string.Equals(local.RetroWfcPayloadSha256,
                    retroWfcPayloadMode == RetroWfcPayloadMode.Online ? retroWfcPayloadSha256 : null,
                    StringComparison.OrdinalIgnoreCase) ||
                (local.RetroWfcPayloadLength ?? 0) !=
                (retroWfcPayloadMode == RetroWfcPayloadMode.Online ? retroWfcPayloadLength : 0))
            {
                throw new InvalidDataException(
                    "The local Retro Rewind build did not consume the selected Retro-WFC payload snapshot.");
            }
        }

        var fingerprint = new ProductFingerprint
        {
            Profile = profile == BuildProfile.Base ? "base" : "retro-rewind",
            ToolkitFingerprint = toolkitFingerprint,
            DolSha256 = dolSha256,
            RelSha256 = relSha256,
            ExecutableSha256 = InputValidation.Sha256File(executable),
            CodePulSha256 = codePulSha256,
            RetroRewindCompileInputsSha256 = retroRewindCompileInputsSha256,
            RetroWfcPayloadMode = retroWfcPayloadMode switch
            {
                RetroWfcPayloadMode.Online => "downloaded",
                RetroWfcPayloadMode.Skipped => "skipped",
                _ => ""
            },
            RetroWfcPayloadSha256 = retroWfcPayloadSha256,
            RetroWfcPayloadLength = retroWfcPayloadLength
        };
        JsonState.Write(Path.Combine(outputDirectory, ProductFingerprint.FileName), fingerprint);
    }

    /// <summary>The toolkit executables the build starts, relative to the toolkit.</summary>
    private static readonly string[] AppControlProbeTools =
    [
        Path.Combine("Translator", "Translator.Cli.exe"),
        Path.Combine("CMake", "bin", "cmake.exe"),
        Path.Combine("Ninja", "ninja.exe"),
        Path.Combine("llvm-mingw", "bin", "x86_64-w64-mingw32-clang.exe"),
        Path.Combine("llvm-mingw", "bin", "x86_64-w64-mingw32-clang++.exe"),
        Path.Combine("llvm-mingw", "bin", "x86_64-w64-mingw32-windres.exe"),
        Path.Combine("llvm-mingw", "bin", "ld.lld.exe"),
    ];

    /// <summary>
    /// The probed tools, plus the real compiler behind llvm-mingw's clang wrappers, whose name carries
    /// the LLVM major version (clang-22.exe). A blocked compiler only makes a wrapper exit with 1.
    /// </summary>
    internal static List<string> AppControlProbePaths(string toolkit)
    {
        var paths = AppControlProbeTools.Select(relative => Path.Combine(toolkit, relative)).ToList();
        var bin = Path.Combine(toolkit, "llvm-mingw", "bin");
        try
        {
            if (Directory.Exists(bin))
                paths.AddRange(Directory.EnumerateFiles(bin, "clang-*.exe")
                    .Where(path => Path.GetFileNameWithoutExtension(path)["clang-".Length..] is { Length: > 0 } major &&
                                   major.All(char.IsAsciiDigit))
                    .Order(StringComparer.OrdinalIgnoreCase));
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // The fixed list is still probed.
        }
        return paths;
    }

    /// <summary>
    /// Starts each build tool with <c>--version</c> and returns the first one Windows refuses to start
    /// because of an App Control policy, or null when they all start.
    /// </summary>
    internal static string? FindAppControlBlockedTool(string toolkit)
    {
        foreach (var tool in AppControlProbePaths(toolkit))
        {
            if (!File.Exists(tool)) continue;
            try
            {
                using var process = Process.Start(new ProcessStartInfo(tool, "--version")
                {
                    UseShellExecute = false,
                    CreateNoWindow = true,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                });
                if (process is null) continue;
                // Drained so a chatty tool cannot fill the pipe; the setup's own stdout carries progress JSON.
                _ = process.StandardOutput.ReadToEndAsync();
                _ = process.StandardError.ReadToEndAsync();
                if (!process.WaitForExit(10_000))
                {
                    // Kill throws AggregateException when part of the tree survives; the probe is best effort.
                    try { process.Kill(entireProcessTree: true); }
                    catch (Exception) { }
                }
            }
            catch (Exception ex) when (IsAppControlBlock(ex))
            {
                return tool;
            }
            catch (Exception)
            {
                // Any other failure is not an App Control refusal; the build error stands.
            }
        }
        return null;
    }

    /// <summary>
    /// ERROR_SYSTEM_INTEGRITY_POLICY_VIOLATION (4551, "An Application Control policy has blocked this
    /// file"), what Smart App Control and App Control policies return for an unsigned tool. The
    /// reputation codes are left out on purpose: a malicious or unwanted-software verdict must not lead
    /// to advice to turn protection off, and an unreachable reputation service is only temporary.
    /// </summary>
    internal static bool IsAppControlBlock(Exception ex) =>
        ex is System.ComponentModel.Win32Exception { NativeErrorCode: 4551 };

    /// <summary>
    /// Only the final compile attempt counts: LocalBuild.ps1 marks each attempt on both streams, so a
    /// launch blocked by an earlier attempt does not explain a later attempt's ordinary compile error.
    /// </summary>
    internal static bool UpdateLaunchBlocked(bool launchBlocked, string line) =>
        !line.StartsWith("MKWCBUILD:ATTEMPT", StringComparison.Ordinal) && (launchBlocked || IsBlockedLaunch(line));

    /// <summary>
    /// A refused process launch at any level of the build: PowerShell starting CMake, CMake starting
    /// Ninja (libuv's bare "operation not permitted"), Ninja starting a tool, or the llvm-mingw
    /// driver starting the real compiler (for example "...\bin\clang-22: Permission denied").
    /// </summary>
    internal static bool IsBlockedLaunch(string line) =>
        line.Contains("CreateProcess: Access is denied", StringComparison.Ordinal) ||
        line.Contains("cannot be run due to the error: Access is denied", StringComparison.Ordinal) ||
        line.Trim().Equals("operation not permitted", StringComparison.Ordinal) ||
        (line.TrimEnd().EndsWith(": Permission denied", StringComparison.Ordinal) &&
         line.Contains("llvm-mingw", StringComparison.OrdinalIgnoreCase));
}
