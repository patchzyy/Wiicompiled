using System.Diagnostics;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

internal static class ConsoleCommands
{
    public static int Help()
    {
        Console.Out.WriteLine($"{ProductInfo.Name} command-line setup {ProductInfo.Version}");
        Console.Out.WriteLine("Wheel Wizard is the graphical interface for installing and launching WiiCompiled.");
        Console.Out.WriteLine();
        Console.Out.WriteLine("Commands:");
        Console.Out.WriteLine("  --silent --game <image> --install-dir <dir> [--retro-dir <folder>] [--portable]");
        Console.Out.WriteLine("  --verify-inputs --game <image> [--retro-dir <folder>]");
        Console.Out.WriteLine("  --check-products [--install-dir <dir>] [--retro-dir <folder>] [--progress-json]");
        Console.Out.WriteLine("  --repair-products --install-dir <dir> --retro-dir <folder> " +
                             "(--download-retro-wfc-payload | --skip-retro-wfc-payload) [--progress-json]");
        Console.Out.WriteLine("  --rollback --install-dir <dir> [--retro-dir <folder>] [--progress-json]");
        Console.Out.WriteLine("  --launch-retro | --launch-base");
        Console.Out.WriteLine("  --uninstall --install-dir <dir>");
        Console.Out.WriteLine("  --version");
        return 0;
    }

    public static int Version()
    {
        Console.Out.WriteLine(ProductInfo.Version);
        return 0;
    }

    /// <summary>Release-build check of this setup executable: the SDK inside it must be complete.</summary>
    public static int VerifyPayload()
    {
        using var payload = PayloadArchive.OpenCurrent();
        payload.ReadManifest();
        Console.Out.WriteLine($"The payload matches its SDK description ({payload.VerifySdk()} files).");
        return 0;
    }

    public static int VerifyInputs(CommandLine command)
    {
        var reporter = command.ProgressJson ? new NdjsonInstallReporter(ProductInfo.Version) : null;
        var temp = Path.Combine(Path.GetTempPath(), "mkwc-verify-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(temp);
        try
        {
            using var payload = PayloadArchive.OpenCurrent();
            var manifest = payload.ReadManifest();
            var tool = payload.ExtractDiscTool(temp);
            reporter?.Progress(InstallStages.Validate, "Checking the Wii disc image...", 10);
            var header = InputValidation.ReadDiscHeaderAsync(tool, command.GamePath!).GetAwaiter().GetResult();
            InputValidation.EnsureCompatibleDisc(header, manifest);

            if (command.RetroDirectoryPath is not null)
            {
                reporter?.Progress(InstallStages.Validate, "Checking the Retro Rewind folder...", 80);
                _ = RetroRewindSource.ResolveRetroRewind6(command.RetroDirectoryPath);
            }
            reporter?.Success(command.InstallDirectory is null
                ? ProductInfo.DefaultInstallDirectory
                : Path.GetFullPath(command.InstallDirectory));
            return 0;
        }
        catch (Exception ex) when (reporter is not null)
        {
            ReportFailure(reporter, ex);
            return 1;
        }
        finally
        {
            reporter?.EnsureFinished("Input verification stopped before it reached a result.");
            if (Directory.Exists(temp)) Directory.Delete(temp, recursive: true);
        }
    }

    public static Task<int> Install(CommandLine command, CancellationToken cancellationToken = default)
    {
        var installDirectory = Path.GetFullPath(command.InstallDirectory!);
        return RunAsync(command, "WiiCompiled-setup.log", installDirectory, reporter =>
            new InstallerEngine(reporter).InstallAsync(new InstallOptions
            {
                GamePath = command.GamePath!,
                RetroDirectoryPath = command.RetroDirectoryPath,
                RetroWfcPayloadMode = command.RetroWfcPayloadMode,
                InstallDirectory = installDirectory,
                Portable = command.Portable
            }, cancellationToken));
    }

    /// <summary>
    /// Brings the installed products up to date with the given Retro Rewind folder. Success means that
    /// every product was checked against it and is in place.
    /// </summary>
    public static Task<int> RepairProducts(CommandLine command, CancellationToken cancellationToken = default) =>
        ChangeInstalledAsync(command, "WiiCompiled-repair.log", (installation, reporter, scratch) =>
            new ProductRepairService(installation, reporter).RepairAsync(command.RetroDirectoryPath!,
                command.RetroWfcPayloadMode, scratch, cancellationToken));

    /// <summary>Goes back to the games from before the last new build. Doing it twice changes nothing.</summary>
    public static Task<int> Rollback(CommandLine command, CancellationToken cancellationToken = default)
    {
        // the installed setup is replaced too, and .NET may still have to read more of itself from there
        if (Environment.ProcessPath is { } program && FileSystemUtilities.PathContains(command.InstallDirectory!, program))
            return RollbackFromCopyAsync(program, command);
        return ChangeInstalledAsync(command, "WiiCompiled-rollback.log", (installation, reporter, scratch) =>
            new PreviousBuildRestorer(installation, reporter).RestoreAsync(command.RetroDirectoryPath, scratch, cancellationToken));
    }

    /// <summary>Hands the operation with its output to a temporary copy, which also gets the caller's cancel event.</summary>
    private static async Task<int> RollbackFromCopyAsync(string program, CommandLine command)
    {
        var folder = Directory.CreateTempSubdirectory("wiicompiled-rollback-").FullName;
        try
        {
            var copy = Path.Combine(folder, Path.GetFileName(program));
            File.Copy(program, copy);
            var info = new ProcessStartInfo(copy) { UseShellExecute = false };
            foreach (var argument in (string[])["--rollback", "--install-dir", Path.GetFullPath(command.InstallDirectory!)])
                info.ArgumentList.Add(argument);
            if (command.RetroDirectoryPath is not null)
            {
                info.ArgumentList.Add("--retro-dir");
                info.ArgumentList.Add(Path.GetFullPath(command.RetroDirectoryPath));
            }
            if (command.ProgressJson) info.ArgumentList.Add("--progress-json");
            using var process = Process.Start(info) ?? throw new InvalidOperationException("Could not start the setup.");
            await process.WaitForExitAsync(CancellationToken.None);
            return process.ExitCode;
        }
        finally
        {
            // the copy already reported the result, so a file that is still in use must not add a failure to it
            try { FileSystemUtilities.DeleteDirectoryIfExists(folder); }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
        }
    }

    private static Task<int> ChangeInstalledAsync(CommandLine command, string logName,
        Func<Installation, IInstallReporter, string, Task> change)
    {
        var installDirectory = Path.GetFullPath(command.InstallDirectory!);
        return RunAsync(command, logName, installDirectory, async reporter =>
        {
            var installation = new Installation(installDirectory);
            if (!installation.IsPresent)
                throw new InvalidOperationException($"WiiCompiled is not installed at {installDirectory}.");
            using var operationLock = InstallOperationLock.Acquire(installDirectory, reporter);
            PortableInstallHealing.HealMovedInstall(installation, reporter);
            using var scratch = InstallScratchSpace.CreateInsideInstall(installDirectory, reporter);
            await change(installation, reporter, scratch.Root);
        });
    }

    /// <summary>Runs an operation that changes an installation, with its log file and its one result line.</summary>
    private static async Task<int> RunAsync(CommandLine command, string logName, string installDirectory,
        Func<IInstallReporter, Task> operation)
    {
        var logPath = Path.Combine(Path.GetTempPath(), logName);
        var logLock = new object();
        void Log(string message)
        {
            lock (logLock) File.AppendAllText(logPath, $"[{DateTime.Now:O}] {message}{Environment.NewLine}");
        }
        File.WriteAllText(logPath, $"{ProductInfo.Name} setup {ProductInfo.Version}{Environment.NewLine}");

        var ndjson = command.ProgressJson ? new NdjsonInstallReporter(ProductInfo.Version, Log) : null;
        try
        {
            await operation(ndjson ?? (IInstallReporter)new ConsoleInstallReporter(Log));
            ndjson?.Success(installDirectory);
            return 0;
        }
        catch (Exception ex) when (ndjson is not null)
        {
            // The caller reads stdout as a protocol, so the failure has to arrive as the terminal
            // result line; the exception detail belongs on stderr and in the setup log.
            ReportFailure(ndjson, ex);
            return 1;
        }
        finally
        {
            // Nothing - not a cancellation, not a process-level abort path - may leave the caller
            // without the one line it waits for.
            ndjson?.EnsureFinished("The installer stopped before it reached a result.");
        }
    }

    private static void ReportFailure(NdjsonInstallReporter reporter, Exception error)
    {
        reporter.Failure(error is OperationCanceledException ? "Operation canceled." : error.Message, InstallFailureCodes.For(error));
        Console.Error.WriteLine(error);
    }

    /// <summary>Reports whether the installed products are current, without building or networking.
    /// Exit code 2 means work is required, not a protocol failure.</summary>
    public static async Task<int> CheckProducts(CommandLine command, CancellationToken cancellationToken = default)
    {
        var reporter = command.ProgressJson ? new NdjsonInstallReporter(ProductInfo.Version) : null;
        var installation = new Installation(string.IsNullOrWhiteSpace(command.InstallDirectory)
            ? AppContext.BaseDirectory
            : Path.GetFullPath(command.InstallDirectory));
        try
        {
            // The lock also performs exact journal/scratch recovery. Acquire it for absent and
            // partial roots too: a killed first install can have recoverable state even when the
            // product executable/state file has not reached the live directory yet.
            using var operationLock = InstallOperationLock.Acquire(installation.Root, reporter);
            PortableInstallHealing.HealMovedInstall(installation, reporter);
            var report = await installation.InspectAsync(new SdkTools(), command.RetroDirectoryPath, cancellationToken);
            foreach (var line in command.ProgressJson ? [report.ToJson(ProductInfo.Version)] : report.ToLines())
                Console.Out.WriteLine(line);
            Console.Out.Flush();
            reporter?.Success(installation.Root);
            return report.ExitCode;
        }
        catch (Exception ex) when (reporter is not null)
        {
            ReportFailure(reporter, ex);
            return 1;
        }
        finally
        {
            reporter?.EnsureFinished("The product check stopped before it reached a result.");
        }
    }
}
