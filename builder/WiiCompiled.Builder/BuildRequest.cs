using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder;

/// <summary>everything that decides what a build becomes.</summary>
/// <param name="Disc">the extracted data partition of the game, or a disc image.</param>
public record BuildInputs(string Disc)
{
    /// <summary>the sdk to build with. null is the one this program belongs to.</summary>
    public string? Sdk { get; init; }

    /// <summary>a pack.json, the description of a mod with its chosen options.</summary>
    public string? Mod { get; init; }

    /// <summary>the downloaded Retro WFC payload, for mods that use it.</summary>
    public string? Payload { get; init; }

    /// <summary>a developer's own recomp.yml instead of the automatic project.</summary>
    public string? Project { get; init; }

    /// <summary>null picks the best one this computer can run.</summary>
    public X86CpuProfile? Cpu { get; init; }
}

/// <param name="Output">a folder that doesn't exist yet or is empty. it only appears when the build is complete.</param>
public sealed record BuildRequest(string Disc, string Output) : BuildInputs(Disc)
{
    public int? Threads { get; init; }

    /// <summary>where the build works. it is removed afterwards unless <see cref="KeepWork"/> is set.</summary>
    public string? Work { get; init; }

    public bool KeepWork { get; init; }
    public string? Log { get; init; }
}

public enum BuildStep { Prepare, Extract, Identify, Translate, Compile, Link, Finish }

/// <param name="Fraction">how far the whole build is. it never goes back.</param>
public readonly record struct BuildProgress(BuildStep Step, double Fraction, string Message);

/// <param name="Seconds">how long every step took.</param>
public sealed record BuildResult(string Folder, string Executable, BuildRecord Record, IReadOnlyDictionary<BuildStep, double> Seconds);

/// <param name="Value">a game with the same value in its build.json is up to date.</param>
public sealed record BuildFingerprint(string Value, string GameId, X86CpuProfile Cpu);
