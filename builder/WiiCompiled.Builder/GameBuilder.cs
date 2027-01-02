using WiiCompiled.Builder.Objects;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder;

/// <summary>the parts of this computer a build uses. tests replace them.</summary>
/// <param name="Run">null runs the real tools.</param>
internal sealed record BuildHost(Func<X86CpuProfile> BestCpu, Func<GameObjectRequest, CancellationToken, IReadOnlyList<string>> WriteObjects,
    RunTool? Run = null, long MemoryBudget = long.MaxValue)
{
    public static BuildHost Default => new(HostCpuRequirement.SelectBuildProfile, GameObjects.Write,
        MemoryBudget: GC.GetGCMemoryInfo().TotalAvailableMemoryBytes);
}

/// <summary>makes a playable game from the player's own files. launchers and the command line all come through here.</summary>
public static class GameBuilder
{
    /// <summary>every build is made from scratch in new folders. an older build is never touched.</summary>
    /// <exception cref="BuildException">the build failed. nothing but the log is left behind.</exception>
    public static Task<BuildResult> BuildAsync(BuildRequest request, IProgress<BuildProgress>? progress = null, CancellationToken ct = default) =>
        BuildAsync(request, BuildHost.Default, progress, ct);

    // most of the work blocks, and a launcher calls this from its window
    internal static Task<BuildResult> BuildAsync(BuildRequest request, BuildHost host, IProgress<BuildProgress>? progress, CancellationToken ct) =>
        Task.Run(() => new BuildSession(request, host, progress).RunAsync(ct), ct);

    /// <summary>compare it with the one in <see cref="BuildRecord"/> to know whether a game needs a new build.</summary>
    public static Task<BuildFingerprint> FingerprintAsync(BuildInputs inputs, CancellationToken ct = default) =>
        FingerprintAsync(inputs, BuildHost.Default, ct);

    internal static Task<BuildFingerprint> FingerprintAsync(BuildInputs inputs, BuildHost host, CancellationToken ct) => Task.Run(() =>
    {
        try
        {
            if (File.Exists(inputs.Disc))
                throw new BuildException(BuildError.Usage, "A fingerprint needs the extracted game, not a disc image.");
            var sdk = Sdk.Open(inputs.Sdk);
            var sources = BuildSources.Read(sdk, sdk.SelectCpu(inputs.Cpu, host.BestCpu), inputs.Disc, inputs.Project, inputs.Mod, inputs.Payload, ct);
            return new BuildFingerprint(sources.Fingerprint(), sources.Disc.Id, sources.Cpu);
        }
        catch (Exception ex) when (ex is not (BuildException or OperationCanceledException))
        {
            throw BuildErrors.Explain(ex);
        }
    }, ct);

    /// <summary>makes sure that an sdk arrived whole and that its tools can run here.</summary>
    /// <returns>the opened sdk and the processor level a build would use.</returns>
    public static Task<(Sdk Sdk, X86CpuProfile Cpu)> CheckSdkAsync(string? folder, CancellationToken ct = default) =>
        CheckSdkAsync(folder, BuildHost.Default, ct);

    internal static Task<(Sdk Sdk, X86CpuProfile Cpu)> CheckSdkAsync(string? folder, BuildHost host, CancellationToken ct) => Task.Run(async () =>
    {
        try
        {
            var sdk = Sdk.Open(folder);
            var cpu = sdk.SelectCpu(null, host.BestCpu);
            using var tools = host.Run == null ? new ToolRunner(TextWriter.Null) : null;
            await sdk.CheckAsync(host.Run ?? tools!.RunAsync, ct).ConfigureAwait(false);
            return (sdk, cpu);
        }
        catch (Exception ex) when (ex is not (BuildException or OperationCanceledException))
        {
            throw BuildErrors.Explain(ex);
        }
    }, ct);
}
