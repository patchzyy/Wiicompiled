using System.Text;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Builder;

/// <summary>everything a build is made from, and the hashes that tell builds apart.</summary>
internal sealed record BuildSources(Sdk Sdk, X86CpuProfile Cpu, GameDisc Disc, GameProject? Project, ModPack? Mod, string? Payload)
{
    private SdkGame? Game => Sdk.Game(Disc.Id);

    /// <summary>hash of the game's own runtime code.</summary>
    public string? Code => Game?.Code;

    /// <summary>hash of the sdk's files for this exact game. they never touch a developer's project.</summary>
    public string? Data => FindData(Disc.Dol);

    /// <summary>the same for any program of the game.</summary>
    /// <param name="dol">hash of the game's own version, never the one of a mod.</param>
    public string? FindData(string dol) =>
        Project != null ? null : Game?.Versions.Values.FirstOrDefault(version => version.Dol == dol)?.Data;

    public static BuildSources Read(Sdk sdk, X86CpuProfile cpu, string disc, string? project, string? mod, string? payload, CancellationToken ct)
    {
        var game = GameDisc.Read(disc, ct);
        var pack = mod == null ? null : ModPack.Read(mod);
        pack?.CheckGame(game);
        if (payload != null && pack is not { IsRetroRewind: true })
            throw new BuildException(BuildError.Usage, "A Retro WFC payload only belongs to Retro Rewind.");
        return new BuildSources(sdk, cpu, game, project == null ? null : GameProject.Read(project, game, pack), pack,
            payload == null ? null : Disk.Hash(payload));
    }

    /// <summary>a build with the same value is up to date on this computer.</summary>
    public string Fingerprint() => Hash(
    [
        .. Sdk.Info.Shared.OrderBy(entry => entry.Key, StringComparer.Ordinal).Select(entry => ($"shared.{entry.Key}", (string?)entry.Value)),
        ("code", Code), ("data", Data), ("rid", Sdk.Info.Rid), ("cpu", Sdk.LongName(Cpu)),
        ("game", Disc.Id), ("dol", Disc.Dol), ("disc", Disc.Code),
        ("project", Project?.Hash), ("mod", Mod?.Code), ("payload", Payload),
        // the disc's hash has the other programs themselves, these are what the sdk or a developer adds to them
        .. Disc.Programs.Select(program => ($"data.{program.Path}", FindData(program.Hash))).Where(entry => entry.Item2 != null),
        .. ProjectHashes()
    ]);

    /// <summary>what players in one room need to have in common, whatever their computers are.</summary>
    /// <param name="appliedData">hash of the sdk's files for this game when the translator used them.</param>
    /// <param name="programs">the other programs of the game.</param>
    public string Identity(string modules, string? appliedData, IEnumerable<BuildProgram> programs) => Hash(
    [
        ("netplay", Sdk.Info.Netplay), ("code", Code), ("data", appliedData),
        ("game", Disc.Id), ("dol", Disc.Dol), ("modules", modules),
        ("project", Project?.Hash), ("mod", Mod?.Code), ("payload", Payload),
        .. programs.OrderBy(program => program.Name, StringComparer.Ordinal).SelectMany(program => new (string, string?)[]
        {
            // files that did not apply change nothing in the game
            ($"program.{program.Name}", program.Modules), ($"data.{program.Name}", program.VersionFolder == null ? null : program.Data)
        }),
        .. ProjectHashes()
    ]);

    private IEnumerable<(string, string?)> ProjectHashes() =>
        Project?.Programs.Select(program => ($"project.{program.Key}", (string?)program.Value.Hash)) ?? [];

    private static string Hash(IEnumerable<(string Name, string? Value)> parts)
    {
        var text = new StringBuilder();
        foreach (var (name, value) in parts) text.Append(name).Append(' ').Append(value ?? "-").Append('\n');
        return Disk.HashText(text.ToString());
    }
}
