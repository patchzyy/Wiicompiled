using Translator.Core.Mods.Mkwii;
using Translator.Core.Loading;
using Translator.Core.Parsing.Kamek;
using Translator.Core.Parsing.Rel;

namespace Translator.Core.Mods;

/// <summary>A Kamek module as the loader on a console leaves it in memory.</summary>
/// <param name="LinkBase">What the game's code sees as the module's address. Data uses the plan's base.</param>
/// <param name="Image">The relocated module, followed by any code the translator added to it.</param>
/// <param name="SourceSha1">Of the unmodified code chunk, or null when nothing asks for it.</param>
/// <param name="Code">The parts of the module that were translated.</param>
public sealed record KamekModule(
    uint LinkBase,
    byte[] Image,
    byte[]? SourceSha1,
    uint BssOffset,
    uint BssSize,
    AddressRange Constructors,
    IReadOnlyCollection<AddressRange> Code);

/// <summary>Turns a Kamek module and the patches it makes to the game into startup data.</summary>
public static class KamekModData
{
    // the wfc code sends the hash of the module it finds here to the server
    private const uint Sha1Address = 0x800017B0;

    private const uint BranchMask = 0x03FFFFFC;

    /// <summary>
    /// Adds the module and its patches to <paramref name="data"/>. The constructors only run when
    /// <paramref name="runCode"/> says that the module was translated completely.
    /// </summary>
    public static void Add(
        ModData data,
        KamekModule module,
        KamekPatchPlan plan,
        BaseManifest baseManifest,
        IReadOnlyList<RelImage> modules,
        IEnumerable<RetroWfcStaticPointerPlan> staticPointers,
        ModInitCall? initCall,
        bool runCode)
    {
        var home = plan.ModuleGuestBase;
        var bssEnd = checked(module.BssOffset + module.BssSize);
        var size = Math.Max((uint)module.Image.Length, bssEnd);
        data.Writes.Add(new ModWrite("Kamek module", home, module.Image));
        if (module.BssSize != 0) data.Zeros.Add(new ModZero(checked(home + module.BssOffset), module.BssSize));
        if (module.SourceSha1 is { } hash) data.Writes.Add(new ModWrite("Kamek module hash", Sha1Address, hash));
        data.Reservations.Add(new ModRange(home, checked(home + size), "Kamek module"));

        data.Patches.AddRange(plan.ExecutablePatches.Select(patch => CodePatch(patch, module.LinkBase)));
        data.Patches.AddRange(plan.DataPatches.Select(patch => ValuePatch(patch, home)));
        data.Patches.AddRange(staticPointers
            .Where(pointer => !pointer.SectionExecutable && pointer.TargetAddress.HasValue)
            .OrderBy(pointer => pointer.Address)
            .ThenBy(pointer => pointer.RecordIndex)
            .Select(pointer => new ModPatch(pointer.Address, 4, pointer.TargetAddress!.Value)));

        data.ExecutableRanges.AddRange(GameCode(baseManifest));
        data.AddModules(modules);
        data.ExecutableRanges.AddRange(module.Code.Select(range => new ModRange(range.Start, range.End, "Kamek module")));

        if (!runCode) return;
        if (module.Constructors.End > module.Constructors.Start)
            data.Constructors.Add(new ModZero(
                module.Constructors.Start, module.Constructors.End - module.Constructors.Start));
        if (initCall is not null) data.InitCalls.Add(initCall);
    }

    /// <summary>
    /// The translated code of the game outside its modules. The runtime follows modules itself, since
    /// the game decides when they are loaded.
    /// </summary>
    private static IEnumerable<ModRange> GameCode(BaseManifest manifest)
    {
        // a section can start with data, like the exception vectors, so only guard it from its first function
        var firstFunctions = manifest.Functions
            .Where(function => function.End > function.Start && function.Flags.Contains("HasKnownTranslation"))
            .GroupBy(function => function.SourceSection)
            .ToDictionary(group => group.Key, group => group.Min(function => function.Start));
        foreach (var section in manifest.Sections
                     .Where(section => section.Executable && !IsModuleSection(section))
                     .OrderBy(section => section.GuestStart))
        {
            var start = firstFunctions.GetValueOrDefault(section.Name, section.GuestStart);
            if (start < section.GuestEnd) yield return new ModRange(start, section.GuestEnd, $"{section.Source}:{section.Name}");
        }
    }

    private static bool IsModuleSection(BaseSectionMetadata section) =>
        section.Name.StartsWith($"{section.Source}:", StringComparison.Ordinal);

    /// <summary>Joins the addresses of translated instructions into ranges.</summary>
    public static IReadOnlyList<AddressRange> Join(IEnumerable<uint> instructions)
    {
        var ranges = new List<AddressRange>();
        foreach (var address in instructions.Distinct().Order())
        {
            if (ranges.Count != 0 && ranges[^1].End == address)
                ranges[^1] = new AddressRange(ranges[^1].Start, checked(address + 4));
            else
                ranges.Add(new AddressRange(address, checked(address + 4)));
        }
        return ranges;
    }

    private static ModPatch CodePatch(KamekPatchClassification patch, uint moduleBase)
    {
        var address = patch.CommandAddress;
        switch (patch.CommandId)
        {
            case KamekCommandId.Rel24:
                return new ModPatch(address, 4, BranchOffset(patch, moduleBase), BranchMask);
            case KamekCommandId.Branch:
                return new ModPatch(address, 4, 0x48000000 | BranchOffset(patch, moduleBase));
            case KamekCommandId.BranchLink:
                return new ModPatch(address, 4, 0x48000001 | BranchOffset(patch, moduleBase));
            default:
                return ValuePatch(patch, moduleBase);
        }
    }

    private static uint BranchOffset(KamekPatchClassification patch, uint moduleBase)
    {
        var target = KamekAddress.Resolve(patch.Arguments[0], moduleBase);
        var delta = unchecked((int)(target - patch.CommandAddress));
        if ((delta & 3) != 0 || delta is < -0x02000000 or > 0x01FFFFFC)
            throw new InvalidDataException(
                $"The branch at 0x{patch.CommandAddress:X8} can't reach 0x{target:X8}.");
        return (uint)delta & BranchMask;
    }

    private static ModPatch ValuePatch(KamekPatchClassification patch, uint moduleBase)
    {
        var address = patch.CommandAddress;
        uint Target() => KamekAddress.Resolve(patch.Arguments[0], moduleBase);
        return patch.CommandId switch
        {
            KamekCommandId.Addr32 => new ModPatch(address, 4, Target()),
            KamekCommandId.Addr16Lo => new ModPatch(address, 2, Target() & 0xFFFF),
            KamekCommandId.Addr16Hi => new ModPatch(address, 2, Target() >> 16),
            KamekCommandId.Addr16Ha => new ModPatch(address, 2, unchecked(Target() + 0x8000) >> 16),
            KamekCommandId.Write32 => new ModPatch(address, 4, patch.Arguments[0]),
            KamekCommandId.Write16 => new ModPatch(address, 2, patch.Arguments[0]),
            KamekCommandId.Write8 => new ModPatch(address, 1, patch.Arguments[0]),
            KamekCommandId.CondWritePointer => new ModPatch(address, 4, Target(), Expected: patch.Arguments[1]),
            KamekCommandId.CondWrite32 => new ModPatch(address, 4, patch.Arguments[0], Expected: patch.Arguments[1]),
            KamekCommandId.CondWrite16 => new ModPatch(address, 2, patch.Arguments[0], Expected: patch.Arguments[1]),
            KamekCommandId.CondWrite8 => new ModPatch(address, 1, patch.Arguments[0], Expected: patch.Arguments[1]),
            _ => throw new InvalidDataException($"Cannot apply {patch.CommandId} at 0x{address:X8} before the game starts.")
        };
    }
}
