using Translator.Cli.Configuration;
using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Mods.Packs;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Kamek;
using Translator.Core.Parsing.Rel;

/// <summary>A mod and the project it is translated with.</summary>
internal sealed class PackTranslation
{
    // translate-mod puts a module behind the game's memory
    private const uint ModuleBase = MemoryLayout.RamBase + MemoryLayout.RamSize;

    private readonly KamekChunk? _module;
    private readonly byte[]? _payload;
    // what the mod's own files changed, when the project is made of those
    private readonly ReplacedCode? _replaced;

    public PackDescription Pack { get; }

    /// <summary>The game's program as it is on the mod's disc, before the patches in memory.</summary>
    public DolFile Program { get; }

    public PatchedProgram Patched { get; }

    /// <summary>For a mod with a Kamek module, which has a translation of its own.</summary>
    public ProjectProfile? Profile { get; }

    /// <param name="program">The name of a program next to the main one, when the project is for that.</param>
    /// <exception cref="PackException">The mod can't be used with this project.</exception>
    public PackTranslation(string path, string? program, string? payload, TranslationProjectConfig project, FunctionMap? map)
    {
        Pack = PackDescription.Read(path);
        if (Pack.GameId != project.Identity.GameId)
            throw new PackException($"{Pack.Name} is for {Pack.GameId} and this game is {project.Identity.GameId}.");
        Pack.CheckCode();
        if (project.ModCode != Pack.ProjectCode())
            throw new PackException($"{Pack.Name} replaces parts of the game's program that this project doesn't have.");
        var own = Path.GetFileNameWithoutExtension(project.Program);
        if (!string.Equals(own, program, StringComparison.OrdinalIgnoreCase))
            throw new PackException(program is null ? $"This project is for the game's {own} program." : $"This project isn't for the game's {program} program.");
        if (payload is not null && (program is not null || Pack.Product != PackDescription.RetroRewind))
            throw new PackException($"{Pack.Name} can't use the online code of Retro Rewind.");

        Program = DolFile.Load(project.Inputs.Dol.Path);
        _replaced = project.ReadReplacedCode();
        // a disc starts its main program, so that's the one the patches in memory and the module are for
        Patched = StartupPatches.Apply(Program, program is null ? Pack.Memory : []);
        if (program is not null || Pack.Kamek is not { } kamek) return;

        if (project.Inputs.Rels is not [{ LoadAddress: not null }] || map?.AddressesOf("RelProlog") is not [_])
            throw new PackException($"{Pack.Name} brings its own code in {kamek}, which WiiCompiled can't start in this game yet.");
        var name = Pack.Product ?? "mod";
        Profile = new ProjectProfile(name,
            Path.Combine(project.WorkspaceRoot, "build", "mods", name),
            project.Identity.Region,
            Path.Combine(project.WorkspaceRoot, "build", "mods", $"{name}_cpp"),
            payload is null ? null : Path.GetFullPath(payload));
        FileOutput.WriteBytesIfChanged(Profile.CodePul, Pack.ReadAllBytes(
            Pack.Find(kamek) ?? throw new PackException("The mod's description is damaged. Add the mod again.")));
        try { _module = KamekPulFile.Load(Profile.CodePul).SelectRegion(Profile.Region); }
        catch (InvalidDataException ex)
        {
            throw new PackException($"The code of {Pack.Name} can't be used with this version of the game.", ex);
        }
        if (Profile.RetroWfcPayload is { } file) _payload = TrackedFs.ReadAllBytes(file);
    }

    /// <summary>The words the module and its payload patch, which the translated game doesn't have in it.</summary>
    public CodeChanges Overlays(ProgramImage image)
    {
        var changes = new CodeChanges();
        AddOverlays(changes, image);
        return changes;
    }

    /// <summary>Every word the mod changes, and the natives that have to step back for it.</summary>
    public (CodeChanges Changes, NativePrecedenceResult Natives) Resolve(RuntimeNativeIndex natives, FunctionMap? map,
        ProgramImage image, IReadOnlyList<AddressRange> executable)
    {
        var changes = new CodeChanges();
        // the map has the functions of the game's own files, so a native can sit on a changed one
        if (_replaced is not null) changes.AddReplaced(_replaced, image);
        changes.AddProgram(Program, Patched.Dol);
        AddOverlays(changes, image);
        return (changes, new NativePrecedence(natives, image, map, Program.EntryPoint, executable,
                [.. Patched.AddedCode, .. _replaced?.Added ?? []], changes)
            .Resolve(official: Pack.Product == PackDescription.RetroRewind));
    }

    /// <summary>What the runtime needs for a mod without a module: its name, and the code to guard.</summary>
    /// <param name="translated">The instructions of each translated function, as pairs of start and end.</param>
    public ModData CreateData(IReadOnlyList<RelImage> modules, IReadOnlyDictionary<uint, uint[]> translated)
    {
        var data = new ModData { Name = Pack.Name };
        data.AddGame(Program, modules, translated.Keys.ToArray());
        data.ExecutableRanges.AddRange(KamekModData.Join(translated.Values.SelectMany(Instructions)
                .Where(address => Patched.AddedCode.Any(range => range.Contains(address))))
            .Select(static range => new ModRange(range.Start, range.End, "mod code")));
        return data;

        static IEnumerable<uint> Instructions(uint[] ranges)
        {
            for (var i = 0; i < ranges.Length; i += 2)
                for (var address = ranges[i]; address < ranges[i + 1]; address += 4) yield return address;
        }
    }

    private void AddOverlays(CodeChanges changes, ProgramImage image)
    {
        if (_module is null) return;
        changes.AddKamek(_module, ModuleBase, image);
        if (_payload is null) return;
        var end = checked(_module.CodeSize + _module.BssSize);
        changes.AddPayload(_payload, ModuleBase + (end + 0x1F & ~0x1Fu), image);
    }
}
