using System.Security.Cryptography;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Linux;

internal static class Program
{
    private static async Task<int> Main(string[] args)
    {
        // Checked anywhere in argv, not just args[0]: AppRun (Launcher/build-appimage.sh) prepends
        // --workspace <cache> ahead of whatever the caller passed, so these can't assume position 0.
        if (args.Length == 0 || args.Contains("-h") || args.Contains("--help")) { PrintUsage(); return 0; }
        if (args.Contains("--version")) { Console.WriteLine(ProductInfo.Version); return 0; }

        using var cts = new CancellationTokenSource();
        // Replaces CancellationSignal.cs's named-EventWaitHandle IPC (Windows-only): SIGINT/SIGTERM
        // are the portable, standard way for a parent (Wheel Wizard or a shell) to cancel this
        // process and the build it spawned.
        using var sigint = System.Runtime.InteropServices.PosixSignalRegistration.Create(
            System.Runtime.InteropServices.PosixSignal.SIGINT, context => { context.Cancel = true; cts.Cancel(); });
        using var sigterm = System.Runtime.InteropServices.PosixSignalRegistration.Create(
            System.Runtime.InteropServices.PosixSignal.SIGTERM, context => { context.Cancel = true; cts.Cancel(); });
        return await RunAsync(args, cts);
    }

    private static async Task<int> RunAsync(string[] args, CancellationTokenSource cts)
    {
        // AppRun (Launcher/build-appimage.sh) invokes this as `wiicompiled-setup --workspace
        // <cache> <command> [options]` - a global flag ahead of the subcommand - so the command
        // word is whichever token isn't part of a --flag/value pair, not strictly args[0].
        var (command, flags) = ParseArgs(args);
        if (command is null) { PrintUsage(); return 1; }
        var progressJson = flags.ContainsKey("progress-json");
        IInstallReporter reporter = progressJson ? new NdjsonInstallReporter(ProductInfo.Version) : new ConsoleInstallReporter();

        try
        {
            switch (command)
            {
                case "install":
                    await InstallAsync(flags, reporter, cts.Token);
                    break;
                case "uninstall":
                    Uninstall();
                    break;
                case "launch-base":
                    return Launch("base", flags);
                case "launch-retro":
                    return Launch("retro-rewind", flags);
                case "check-products":
                    CheckProducts();
                    break;
                case "self-test":
                    // Not listed in the usage text: a maintainer check of the product-currency logic.
                    return ProductCurrencySelfTest.Run(flags.GetValueOrDefault("sync-state-workspace"));
                default:
                    Console.Error.WriteLine($"Unknown command: {command}");
                    PrintUsage();
                    return 1;
            }
            (reporter as NdjsonInstallReporter)?.Success(flags.GetValueOrDefault("install-dir") ?? "");
            return 0;
        }
        catch (OperationCanceledException)
        {
            Console.Error.WriteLine("Cancelled.");
            (reporter as NdjsonInstallReporter)?.Failure("cancelled");
            return 130;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"error: {ex.Message}");
            if (ex.InnerException is { } cause) Console.Error.WriteLine($"cause: {cause.Message}");
            (reporter as NdjsonInstallReporter)?.Failure(ex.Message, InstallFailureCodes.For(ex));
            return 1;
        }
    }

    private static async Task InstallAsync(Dictionary<string, string?> flags, IInstallReporter reporter, CancellationToken token)
    {
        // local-build.sh falls back to an x86-64-v2 build when this CPU lacks v3.
        HostCpuRequirement.EnsureSupported(X86CpuProfile.V2);
        var retroDir = flags.GetValueOrDefault("retro-dir");
        var installsRetro = !string.IsNullOrEmpty(retroDir);
        var downloadPayload = flags.ContainsKey("download-retro-wfc-payload");
        var skipPayload = flags.ContainsKey("skip-retro-wfc-payload");
        if (installsRetro)
        {
            if (downloadPayload == skipPayload)
                throw new ArgumentException(
                    "Choose exactly one Retro-WFC mode: --download-retro-wfc-payload or --skip-retro-wfc-payload.");
        }
        else if (downloadPayload || skipPayload)
        {
            throw new ArgumentException("A Retro-WFC payload option is valid only with --retro-dir.");
        }

        // Canonicalizes to the exact RetroRewind6 folder (accepting a parent folder or a symlink),
        // the same validation Windows applies via this same shared method - local-build.sh's own
        // check further down is a simpler backstop, not the primary validation anymore.
        if (installsRetro) retroDir = RetroRewindSource.ResolveRetroRewind6(retroDir!);

        var workspace = flags.GetValueOrDefault("workspace") ?? WorkspaceLocator.FindFrom(AppContext.BaseDirectory);
        var assetsDir = Path.Combine(workspace, "Assets");

        reporter.Progress(InstallStages.Validate, "Checking prerequisites", 1);
        var configPath = RuntimeConfiguration.ApplicationDataConfigPath;
        if (installsRetro && RuntimeConfiguration.GetParseError(configPath) is { } configError)
            throw new InvalidDataException(configError);

        using var assetsLease = await DiscTool.WaitForAssetsAsync(assetsDir, reporter, token);
        var releases = ProjectManifest.LoadAll(workspace, flags.GetValueOrDefault("translator-bin"));
        ProjectManifest release;
        if (flags.TryGetValue("game", out var isoPath) && !string.IsNullOrEmpty(isoPath))
        {
            release = await DiscTool.ValidateAndExtractAsync(isoPath, releases, assetsDir, workspace,
                flags.GetValueOrDefault("disc-tool-bin"), reporter, token);
        }
        else
        {
            release = DiscTool.SelectExtracted(releases, assetsDir);
        }

        var state = JsonState.TryRead<InstallState>(StatePath) ?? new InstallState { Workspace = workspace };
        state.Workspace = workspace;

        var profile = installsRetro ? "both" : "base";
        var profiles = installsRetro ? new[] { "base", "retro-rewind" } : new[] { "base" };
        var baseInstallDir = installsRetro ? DefaultInstallDir("base") : null;
        // Resolved once against the caller's directory: the build runs from the workspace, while the
        // currency check, install state and launch would otherwise each resolve a relative path apart.
        var installDir = Path.GetFullPath(flags.GetValueOrDefault("install-dir") ??
                                          DefaultInstallDir(installsRetro ? "retro-rewind" : "base"));

        string? retroWfcOfflineDir = null;
        if (downloadPayload)
        {
            // Outside the workspace's generated/ folder, which --force-clean-build deletes before
            // the build reads the payload.
            var cacheDir = RetroWfcPayloadCacheDir;
            reporter.Progress(InstallStages.Validate,
                "Downloading the current Retro-WFC payload", 1);
            try
            {
                // A valid signature authenticates a payload, but does not prove it is the latest
                // signed revision. Always ask the release's fixed endpoint for the current snapshot;
                // the downloader verifies it before atomically replacing the cache.
                await RetroWfcPayload.DownloadRetroWfcPayloadAsync(
                    RetroWfcPayload.PayloadUri(release.GameId), cacheDir, token);
            }
            catch (Exception downloadFailure) when (!token.IsCancellationRequested &&
                                                     downloadFailure is HttpRequestException or TimeoutException
                                                         or IOException)
            {
                // Offline installs may continue with a previously authenticated snapshot. Do not
                // use this path for a newly downloaded payload that failed signature validation:
                // that must remain a hard failure instead of hiding possible endpoint tampering.
                try
                {
                    RetroWfcPayload.ValidateStagedRetroWfcPayloadDirectory(cacheDir, gameId: release.GameId);
                }
                catch (Exception cacheFailure) when (cacheFailure is IOException or
                                                     UnauthorizedAccessException or InvalidDataException)
                {
                    if (!TryAdoptLegacyRetroWfcPayload(workspace, cacheDir, release.GameId))
                        throw new InvalidOperationException(
                            "The current Retro-WFC payload could not be downloaded and no valid cached " +
                            $"payload is available ({cacheFailure.Message.TrimEnd('.')}).", downloadFailure);
                }

                reporter.Diagnostic(
                    "The current Retro-WFC payload could not be downloaded; using the previously " +
                    $"verified cached payload instead ({downloadFailure.Message.TrimEnd('.')}).");
            }
            retroWfcOfflineDir = cacheDir;
        }

        var sysroot = flags.GetValueOrDefault("sysroot");
        // --sysroot explicitly provided (even as bare flag at end of argv, which ParseArgs
        // stores as null) must carry a path; omitting --sysroot entirely is fine (local-build.sh
        // adds -UCMAKE_SYSROOT to clear any stale cached value from a prior configure).
        if (flags.ContainsKey("sysroot") && string.IsNullOrWhiteSpace(sysroot))
        {
            throw new ArgumentException("--sysroot requires a non-empty directory path.");
        }

        var forceCleanBuild = flags.ContainsKey("force-clean-build");
        var products = profiles
            .Select(p => (Directory: p == "base" ? (baseInstallDir ?? installDir) : installDir,
                          Executable: p == "base" ? "WiiCompiled" : "RetroRewind"))
            .ToList();
        var currency = new ProductCurrencyOptions(
            workspace, assetsDir, profile, products, installDir, baseInstallDir,
            retroDir, retroWfcOfflineDir, skipPayload,
            flags.GetValueOrDefault("translator-bin"),
            flags.GetValueOrDefault("cc"),
            flags.GetValueOrDefault("cxx"),
            flags.GetValueOrDefault("fuse-ld"),
            flags.GetValueOrDefault("cmake"),
            flags.GetValueOrDefault("ninja"),
            flags.GetValueOrDefault("native-prebuilt-dir"),
            sysroot);

        // Linux AppImage fast path: skip the build only when the recorded inputs and outputs of the
        // last fully successful install match exactly. Anything missing or different builds as usual.
        // A forced clean build never skips, but still records what it built.
        Dictionary<string, string>? currentInputs = null;
        var productsCurrent = false;
        if (OperatingSystem.IsLinux())
        {
            currentInputs = ProductCurrencyProbe.TryCollectInputs(currency, out var notTrackedReason);
            if (currentInputs is null)
                reporter.Diagnostic($"Building: the installed products cannot be checked ({notTrackedReason}).");
            else if (!forceCleanBuild)
                productsCurrent = ProductCurrency.IsCurrent(JsonState.TryRead<ProductProvenanceRecord>(ProvenancePath),
                                      currentInputs, ProductCurrencyProbe.RequiredOutputs(currency), ProductCurrencyProbe.Observe) &&
                                  ProductCurrencyProbe.ExecutablesRunnable(currency);
        }

        if (productsCurrent)
        {
            reporter.Progress(InstallStages.Build, "The installed game is already up to date; skipping the build", 96);
        }
        else
        {
            // Checked before the record goes, so a refused build leaves current products recognised.
            if (OperatingSystem.IsLinux())
                EnsureLocalBuildSpace(workspace);
            ProductCurrencyProbe.DeleteRecord(ProvenancePath, reporter);
            await BuildRunner.RunAsync(
                workspace, profile, installDir, baseInstallDir,
                retroDir,
                retroWfcOfflineDir,
                skipPayload,
                forceCleanBuild,
                flags.GetValueOrDefault("translator-bin"),
                flags.GetValueOrDefault("cc"),
                flags.GetValueOrDefault("cxx"),
                flags.GetValueOrDefault("fuse-ld"),
                flags.GetValueOrDefault("cmake"),
                flags.GetValueOrDefault("ninja"),
                flags.GetValueOrDefault("native-prebuilt-dir"),
                sysroot,
                reporter, token);
        }

        reporter.Progress(InstallStages.Shortcuts, "Creating shortcuts", 98);
        var dolSha = Sha256Of(Path.Combine(assetsDir, "main.dol"));
        var relSha = Sha256Of(Path.Combine(assetsDir, "StaticR.rel"));

        foreach (var p in profiles)
        {
            var dir = p == "base" ? (baseInstallDir ?? installDir) : installDir;
            var product = p == "base" ? "WiiCompiled" : "RetroRewind";
            // macOS builds a .app bundle (publish-app.command); launch/check-products want the binary inside it.
            var exeName = OperatingSystem.IsMacOS() ? $"{product}.app/Contents/MacOS/{product}" : product;
            var displayName = p == "base" ? "WiiCompiled (base game)" : "WiiCompiled (Retro Rewind)";
            var previous = state.Products.FirstOrDefault(r => r.Profile == p);
            // A skipped build keeps the time the unchanged product was actually built.
            var keepBuiltUtc = productsCurrent && previous is not null && previous.InstallDirectory == dir &&
                               previous.ExecutableName == exeName && !string.IsNullOrEmpty(previous.BuiltUtc);
            state.Products.RemoveAll(r => r.Profile == p);
            state.Products.Add(new ProductInstallRecord
            {
                Profile = p,
                InstallDirectory = dir,
                ExecutableName = exeName,
                DolSha256 = dolSha,
                RelSha256 = relSha,
                BuiltUtc = keepBuiltUtc ? previous!.BuiltUtc : DateTime.UtcNow.ToString("O"),
            });
            DesktopEntry.Create(p, displayName, Path.Combine(dir, exeName),
                Path.Combine(workspace, "runtime", "resources", $"{product}.png"));
        }
        JsonState.Write(StatePath, state);

        // The runtime reads course/texture/audio data live from dvd_root at every launch, not just
        // at translation time - without this the game fatally errors the instant it needs any file
        // that isn't main.dol/StaticR.rel. Linux has no --portable flag, so this is always the
        // per-user Config.toml (RuntimeConfiguration.ResolveConfigPath's Windows-only portable-root
        // lookup has nothing to find here either way).
        var dataDir = Path.Combine(assetsDir, "DATA");
        if (Directory.Exists(dataDir))
        {
            RuntimeConfiguration.SetDvdRoot(configPath, dataDir);
        }
        if (installsRetro)
        {
            RuntimeConfiguration.SetRetroRewindRoot(configPath, retroDir!);
        }

        // Only now, with the build published and every install step done, may a record vouch for it.
        if (!productsCurrent && currentInputs is not null)
            ProductCurrencyProbe.TryRecord(ProvenancePath, currency, currentInputs, reporter);

        reporter.Progress(InstallStages.Shortcuts, "Install complete", 99);
    }

    private static void Uninstall()
    {
        // Matches Windows: UninstallService.cs removes the whole install directory unconditionally -
        // there is no partial-product uninstall on either platform.
        var state = JsonState.TryRead<InstallState>(StatePath) ?? new InstallState();
        foreach (var record in state.Products.ToList())
        {
            if (Directory.Exists(record.InstallDirectory))
            {
                Directory.Delete(record.InstallDirectory, recursive: true);
            }
            DesktopEntry.Remove(record.Profile);
            state.Products.Remove(record);
            Console.WriteLine($"Removed {record.Profile} from {record.InstallDirectory}");
        }
        JsonState.Write(StatePath, state);
        ProductCurrencyProbe.DeleteRecord(ProvenancePath, reporter: null);
    }

    private static int Launch(string profile, Dictionary<string, string?> flags)
    {
        var state = JsonState.TryRead<InstallState>(StatePath);
        var record = state?.Products.FirstOrDefault(r => r.Profile == profile);
        if (record is null)
        {
            var installHint = profile == "retro-rewind"
                ? "install --retro-dir <RetroRewind6> {--download-retro-wfc-payload | --skip-retro-wfc-payload}"
                : $"install --profile {profile}";
            Console.Error.WriteLine($"{profile} is not installed. Run '{installHint}' first.");
            return 1;
        }
        var exePath = Path.Combine(record.InstallDirectory, record.ExecutableName);
        if (!File.Exists(exePath))
        {
            Console.Error.WriteLine($"Installed executable is missing: {exePath}. Run 'install --profile {profile}' again.");
            return 1;
        }
        var assetsPath = Path.Combine(state!.Workspace, "Assets");
        using var assetsLease = Directory.Exists(assetsPath) ? DiscTool.OpenAssets(assetsPath) : null;
        var startInfo = new System.Diagnostics.ProcessStartInfo(exePath)
        {
            WorkingDirectory = record.InstallDirectory,
            UseShellExecute = false,
        };
        using var process = System.Diagnostics.Process.Start(startInfo);
        process?.WaitForExit();
        return process?.ExitCode ?? 1;
    }

    private static void CheckProducts()
    {
        var state = JsonState.TryRead<InstallState>(StatePath);
        if (state is null || state.Products.Count == 0)
        {
            Console.WriteLine("Nothing installed.");
            return;
        }
        var assetsDir = Path.Combine(state.Workspace, "Assets");
        using var lease = Directory.Exists(assetsDir) ? DiscTool.OpenAssets(assetsDir) : null;
        var currentDol = lease is null ? null : Sha256IfExists(Path.Combine(assetsDir, "main.dol"));
        var currentRel = lease is null ? null : Sha256IfExists(Path.Combine(assetsDir, "StaticR.rel"));
        foreach (var record in state.Products)
        {
            var exePath = Path.Combine(record.InstallDirectory, record.ExecutableName);
            var present = File.Exists(exePath);
            var stale = present && (currentDol != record.DolSha256 || currentRel != record.RelSha256);
            var status = !present ? "MISSING" : stale ? "STALE (game assets changed since last build)" : "current";
            Console.WriteLine($"{record.Profile,-14} {status,-45} {record.InstallDirectory}");
        }
    }

    private static string Sha256Of(string path)
    {
        using var stream = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(stream)).ToLowerInvariant();
    }

    private static string? Sha256IfExists(string path) => File.Exists(path) ? Sha256Of(path) : null;

    private static string StatePath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiiCompiled", "install-state.json");

    private static string ProvenancePath => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiiCompiled", "product-provenance.json");

    private static string RetroWfcPayloadCacheDir => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiiCompiled", "retro-wfc-payload");

    /// <summary>
    /// Running out of space halfway through the compile leaves a broken build, so refuse it up front with the
    /// same allowance and message as the Windows setup. A rebuild reuses (or first deletes) the space the
    /// previous build's generated/ and native-build/ folders already hold.
    /// </summary>
    private static void EnsureLocalBuildSpace(string workspace)
    {
        const long localBuildAllowance = 14L * 1024 * 1024 * 1024;
        const long safetyAllowance = 2L * 1024 * 1024 * 1024;
        var reusable = FileSystemUtilities.DirectorySize(Path.Combine(workspace, "generated")) +
                       FileSystemUtilities.DirectorySize(Path.Combine(workspace, "native-build"));
        var required = Math.Max(safetyAllowance, localBuildAllowance + safetyAllowance - reusable);
        FileSystemUtilities.EnsureFreeSpace(workspace, required, "Local recompilation");
    }

    /// <summary>
    /// Earlier setups cached the payload in the workspace's generated/ folder, so an offline
    /// upgrade may only have that copy. Copies it into the cache when it still verifies.
    /// </summary>
    private static bool TryAdoptLegacyRetroWfcPayload(string workspace, string cacheDir, string gameId)
    {
        var legacyDir = Path.Combine(workspace, "generated", "retro-wfc-payload");
        string? temporary = null;
        try
        {
            var legacy = RetroWfcPayload.ResolveRetroWfcPayloadFile(legacyDir, gameId);
            var destination = Path.Combine(cacheDir, Path.GetRelativePath(Path.GetFullPath(legacyDir), legacy));
            Directory.CreateDirectory(Path.GetDirectoryName(destination)!);
            temporary = destination + $".tmp-{Guid.NewGuid():N}";
            File.Copy(legacy, temporary);
            File.Move(temporary, destination, overwrite: true);
            temporary = null;
            RetroWfcPayload.ValidateStagedRetroWfcPayloadDirectory(cacheDir, gameId);
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException)
        {
            return false;
        }
        finally
        {
            if (temporary is not null) try { File.Delete(temporary); } catch (IOException) { }
        }
    }

    private static string DefaultInstallDir(string profile) => Path.Combine(
        Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WiiCompiled", "Install",
        profile == "base" ? "Base" : "RetroRewind");

    /// <summary>
    /// A single pass that finds both the command word and every --flag[=value] pair, regardless
    /// of order - a --flag may appear before or after the command (see the AppRun caller note in
    /// RunAsync). The first token that is neither a --flag nor a value already consumed by the
    /// preceding --flag is taken as the command.
    /// </summary>
    private static (string? Command, Dictionary<string, string?> Flags) ParseArgs(string[] args)
    {
        string? command = null;
        var flags = new Dictionary<string, string?>();
        for (var i = 0; i < args.Length; i++)
        {
            var arg = args[i];
            if (arg.StartsWith("--", StringComparison.Ordinal))
            {
                var name = arg[2..];
                if (i + 1 < args.Length && !args[i + 1].StartsWith("--", StringComparison.Ordinal))
                {
                    flags[name] = args[++i];
                }
                else
                {
                    flags[name] = null; // boolean flag
                }
            }
            else if (command is null)
            {
                command = arg;
            }
        }
        return (command, flags);
    }

    private static void PrintUsage()
    {
        Console.WriteLine("""
        Usage: wiicompiled-setup <command> [options]

          install [--game ISO_PATH] [--install-dir DIR] [--retro-dir DIR
                  {--download-retro-wfc-payload | --skip-retro-wfc-payload}]
                  [--force-clean-build] [--translator-bin PATH] [--disc-tool-bin PATH]
                  [--cc PATH] [--cxx PATH] [--fuse-ld NAME_OR_PATH] [--cmake PATH] [--ninja PATH]
                  [--native-prebuilt-dir DIR] [--sysroot PATH] [--progress-json] [--workspace DIR]
          uninstall
          launch-base
          launch-retro
          check-products
          --version
        """);
    }
}
