using System.Runtime.InteropServices;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Linux;

internal static class Program
{
    private const int CancelledExitCode = 130;

    private static async Task<int> Main(string[] args)
    {
        if (args.Length == 0 || args.Contains("-h") || args.Contains("--help")) { PrintUsage(Console.Out); return 0; }
        if (args.Contains("--version")) { Console.WriteLine(ProductInfo.Version); return 0; }

        // SIGINT/SIGTERM are how Wheel Wizard or a shell cancels this process and the build or game it runs.
        using var cts = new CancellationTokenSource();
        void Cancel(PosixSignalContext context) { context.Cancel = true; cts.Cancel(); }
        using var sigint = PosixSignalRegistration.Create(PosixSignal.SIGINT, Cancel);
        using var sigterm = PosixSignalRegistration.Create(PosixSignal.SIGTERM, Cancel);
        return await RunAsync(args, cts.Token);
    }

    private static async Task<int> RunAsync(string[] args, CancellationToken token)
    {
        var (command, flags) = ParseArgs(args);
        if (command is null) { PrintUsage(Console.Error); return 1; }
        var ndjson = flags.ContainsKey("progress-json") ? new NdjsonInstallReporter(ProductInfo.Version) : null;
        IInstallReporter reporter = ndjson ?? (IInstallReporter)new ConsoleInstallReporter();

        try
        {
            // the AppImage has the setup in usr/bin and what it needs next to that
            var root = Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, ".."));
            var sdk = Path.GetFullPath(flags.GetValueOrDefault("sdk") ?? Path.Combine(root, "sdk"));
            var releases = Path.GetFullPath(flags.GetValueOrDefault("releases") ??
                                            Path.Combine(root, "share", "wiicompiled", "releases.json"));
            var installation = new Installation(Installation.DefaultData, sdk, new SdkTools());
            switch (command)
            {
                case "install":
                    // CPUs without x86-64-v3 get an x86-64-v2 build.
                    HostCpuRequirement.EnsureSupported(X86CpuProfile.V2);
                    await new Installer(installation, ProjectManifest.LoadAll(releases), reporter)
                        .InstallAsync(ReadInstallOptions(flags), token);
                    ndjson?.Success(installation.Data);
                    return 0;
                case "uninstall":
                    installation.Uninstall();
                    ndjson?.Success(installation.Data);
                    return 0;
                case "rollback":
                    await installation.RollBackAsync(PathOption(flags, "retro-dir"), token);
                    ndjson?.Success(installation.Data);
                    return 0;
                case "launch-base":
                    return await GameLauncher.LaunchAsync(installation, ProductKind.Base, token);
                case "launch-retro":
                    return await GameLauncher.LaunchAsync(installation, ProductKind.RetroRewind, token);
                case "check-products":
                    // exit code 2 means that work is required, not that the check failed
                    var report = await installation.InspectAsync(PathOption(flags, "retro-dir"), token);
                    foreach (var line in ndjson is null ? report.ToLines() : [report.ToJson(ProductInfo.Version)])
                        Console.WriteLine(line);
                    ndjson?.Success(installation.Data);
                    return report.ExitCode;
                case "verify-payload":
                    // Not listed in the usage text: build-appimage.sh checks the finished AppDir with it.
                    Console.WriteLine($"Supported: {ProjectManifest.Describe(ProjectManifest.LoadAll(releases))}");
                    await installation.Tools.CheckAsync(sdk, token);
                    return 0;
                default:
                    PrintUsage(Console.Error);
                    throw new ArgumentException($"Unknown command: {command}");
            }
        }
        catch (OperationCanceledException)
        {
            Console.Error.WriteLine("Cancelled.");
            ndjson?.Failure("cancelled");
            return CancelledExitCode;
        }
        catch (Exception ex)
        {
            Console.Error.WriteLine($"error: {ex.Message}");
            if (ex.InnerException is { } cause) Console.Error.WriteLine($"cause: {cause.Message}");
            ndjson?.Failure(ex.Message, InstallFailureCodes.For(ex));
            return 1;
        }
    }

    internal static InstallOptions ReadInstallOptions(IReadOnlyDictionary<string, string?> flags)
    {
        var retroDir = PathOption(flags, "retro-dir");
        var (download, skip) = (flags.ContainsKey("download-retro-wfc-payload"), flags.ContainsKey("skip-retro-wfc-payload"));
        if (retroDir is not null && download == skip)
            throw new ArgumentException(
                "Choose exactly one Retro-WFC mode: --download-retro-wfc-payload or --skip-retro-wfc-payload.");
        if (retroDir is null && (download || skip))
            throw new ArgumentException("A Retro-WFC payload option is valid only with --retro-dir.");
        return new InstallOptions(PathOption(flags, "game"), PathOption(flags, "install-dir"), retroDir, download);
    }

    private static string? PathOption(IReadOnlyDictionary<string, string?> flags, string name)
    {
        if (!flags.TryGetValue(name, out var value)) return null;
        return !string.IsNullOrWhiteSpace(value) ? value : throw new ArgumentException($"--{name} requires a path.");
    }

    /// <summary>
    /// A single pass that finds both the command word and every --flag [value] pair, regardless of order.
    /// The first token that is neither a --flag nor a value already consumed by the preceding --flag is
    /// taken as the command.
    /// </summary>
    internal static (string? Command, Dictionary<string, string?> Flags) ParseArgs(string[] args)
    {
        string? command = null;
        var flags = new Dictionary<string, string?>();
        for (var i = 0; i < args.Length; i++)
        {
            var arg = args[i];
            if (arg.StartsWith("--", StringComparison.Ordinal))
            {
                var hasValue = i + 1 < args.Length && !args[i + 1].StartsWith("--", StringComparison.Ordinal);
                flags[arg[2..]] = hasValue ? args[++i] : null;
            }
            else command ??= arg;
        }
        return (command, flags);
    }

    private static void PrintUsage(TextWriter output) => output.WriteLine("""
        Usage: wiicompiled-setup <command> [options]

          install [--game ISO_PATH] [--install-dir DIR] [--retro-dir DIR
                  {--download-retro-wfc-payload | --skip-retro-wfc-payload}] [--progress-json]
          rollback [--retro-dir DIR] [--progress-json]
          uninstall
          launch-base
          launch-retro
          check-products [--retro-dir DIR] [--progress-json]
          --version
        """);
}
