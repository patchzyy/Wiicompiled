using System.Runtime.InteropServices;
using WiiCompiled.Builder;
using WiiCompiled.Builder.Cli;

if (args is [] or ["--help" or "-h" or "help", ..])
{
    Console.WriteLine(Options.Help);
    return args.Length == 0 ? BuildError.Usage.ExitCode() : 0;
}

// the reporter has its own stream. code shared with the translator writes here, which a launcher can't read.
Console.SetOut(TextWriter.Null);
var reporter = new Reporter(Console.OpenStandardOutput(), Options.WantsJson(args));
using var cancel = new CancellationTokenSource();
using var interrupt = PosixSignalRegistration.Create(PosixSignal.SIGINT, Cancel);
using var terminate = PosixSignalRegistration.Create(PosixSignal.SIGTERM, Cancel);
using var hangup = PosixSignalRegistration.Create(PosixSignal.SIGHUP, Cancel);
try
{
    var options = new Options(args);
    if (options.CancelOnStdinClose) new Thread(CancelWhenClosed) { IsBackground = true }.Start();
    switch (options.Command)
    {
        case Options.Game:
            reporter.Result(await GameBuilder.BuildAsync(options.Request(), reporter, cancel.Token));
            break;
        case Options.Fingerprint:
            reporter.Result(await GameBuilder.FingerprintAsync(options.Inputs(), cancel.Token));
            break;
        case Options.CheckSdk:
            var (sdk, cpu) = await GameBuilder.CheckSdkAsync(options.SdkFolder, cancel.Token);
            reporter.Result(sdk, Sdk.LongName(cpu));
            break;
    }
    return 0;
}
catch (OperationCanceledException)
{
    return reporter.Fail(BuildError.Cancelled, "The build was cancelled.");
}
catch (BuildException ex)
{
    return reporter.Fail(ex.Error, ex.Message, ex.Step, ex.LogPath);
}
catch (Exception ex)
{
    return reporter.Fail(BuildError.Unexpected, $"Something went wrong: {ex.Message}");
}

void Cancel(PosixSignalContext context)
{
    // the build still has to stop its tools and remove its files
    context.Cancel = true;
    Stop();
}

void CancelWhenClosed()
{
    var buffer = new byte[256];
    try
    {
        using var input = Console.OpenStandardInput();
        while (input.Read(buffer) > 0) { }
    }
    catch (IOException) { }
    Stop();
}

void Stop()
{
    try { cancel.Cancel(); }
    // the build was done already
    catch (ObjectDisposedException) { }
}
