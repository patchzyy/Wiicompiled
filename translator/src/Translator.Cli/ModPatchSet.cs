using Translator.Cli.Configuration;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;

/// <summary>The code mods patch in the game, which the base translation has to leave replaceable.</summary>
internal sealed class ModPatchSet
{
    public Lazy<IReadOnlyList<ProjectProfile>> Profiles { get; }
    public Lazy<IReadOnlySet<uint>> Addresses { get; }

    public ModPatchSet(CommandContext context, GameInputs game)
    {
        // the base translation is shared across products, so mod-safety decisions must cover every
        // profile's patch set, not just --profile. The launcher reuses one profile-less base for both vanilla
        // and Retro Rewind; keying on --profile alone let mod-patched callees get leaf-inlined into base
        // callers, baking vanilla code into the modded product (character-select corruption, LinkList panics).
        // A translation with --mod is for that one alone.
        Profiles = new Lazy<IReadOnlyList<ProjectProfile>>(
            () => game.Mod.Value is { } only ? (only.Profile is { } own ? [own] : []) : context.RequireProject().Profiles.Values
                .Where(p => TrackedFs.FileExists(p.CodePul))
                .OrderBy(p => p.Name, StringComparer.OrdinalIgnoreCase)
                .ToArray());
        Addresses = new Lazy<IReadOnlySet<uint>>(() =>
        {
            var patched = BuildModPatchedAddresses(Profiles.Value);
            // the commands only name the first word of a patch, and a payload has patches of its own
            return game.Mod.Value is { Profile: not null } only
                ? patched.Concat(only.Overlays(game.Image.Value).Words.Keys).ToHashSet() : patched;
        });
    }

    /// <summary>
    /// The mod-patch awareness stamp recorded into the base translation output
    /// metadata: one entry per profile whose patch set shaped this translation.
    /// translate-mod refuses a base tree whose stamp does not cover its Code.pul.
    /// </summary>
    public static IReadOnlyList<BaseTranslationModPatchAwareness> BuildModPatchAwareness(
        IReadOnlyList<ProjectProfile> patchProfiles) =>
        patchProfiles
            .Select(static patchProfile => new BaseTranslationModPatchAwareness(
                patchProfile.Name,
                ChecksumUtilities.Sha256HexOfFile(patchProfile.CodePul)))
            .ToArray();

    /// <summary>
    /// The same profiles, carrying the patch set itself rather than a digest of the file it came from.
    /// <see cref="BaseTranslationModAwareness"/> narrows that set down to the addresses this translation
    /// could actually see, which is what lets a later Code.pul reuse the completed base tree.
    /// </summary>
    public static IReadOnlyList<(string Profile, string Region, string CodePulSha256, IReadOnlySet<uint> PatchedAddresses)>
        BuildModPatchAwarenessDetail(IReadOnlyList<ProjectProfile> patchProfiles) =>
        patchProfiles
            .Select(static patchProfile => (
                Profile: patchProfile.Name,
                Region: patchProfile.Region,
                CodePulSha256: ChecksumUtilities.Sha256HexOfFile(patchProfile.CodePul),
                PatchedAddresses: BaseTranslationModAwareness.PatchedAddresses(
                    patchProfile.CodePul, patchProfile.Region)))
            .ToArray();

    /// <summary>
    /// Union of every absolute Kamek command address across the given profiles'
    /// Code.pul files: the addresses whose runtime winner can be a mod overlay.
    /// </summary>
    private static IReadOnlySet<uint> BuildModPatchedAddresses(
        IReadOnlyList<ProjectProfile> patchProfiles)
    {
        var patched = new HashSet<uint>();
        foreach (var patchProfile in patchProfiles)
        {
            patched.UnionWith(BaseTranslationModAwareness.PatchedAddresses(
                patchProfile.CodePul, patchProfile.Region));
        }

        return patched;
    }

    /// <summary>
    /// Base functions where a Kamek-patched overlay could win direct-call dispatch at runtime, so
    /// callers can't narrow residency to the unpatched contract. Empty if no profile has a Code.pul.
    /// </summary>
    public static IReadOnlySet<uint> BuildModOverridableCallTargets(
        IReadOnlySet<uint> modPatchedAddresses,
        IReadOnlyDictionary<uint, uint> translatedFunctionEnds)
    {
        var overridable = new HashSet<uint>();
        if (modPatchedAddresses.Count == 0)
        {
            return overridable;
        }

        var patched = modPatchedAddresses.ToArray();
        Array.Sort(patched);

        foreach (var (start, end) in translatedFunctionEnds)
        {
            // The recorded end is the last instruction's exclusive end, so a patch
            // exactly at `end` belongs to the next function.
            var index = Array.BinarySearch(patched, start);
            if (index < 0) index = ~index;
            if (index < patched.Length && patched[index] < end) overridable.Add(start);
        }

        return overridable;
    }
}
