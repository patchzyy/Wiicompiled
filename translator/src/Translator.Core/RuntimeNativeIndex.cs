using Translator.Core.IO;
using System.Text.RegularExpressions;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;

namespace Translator.Core;

// todo: the entire reading of cpp/h files using regex is a bit fragile, but it works for now. 
// however this does eventually need to be replaced with another solution.
public sealed record RuntimeNativeRegistration(
    uint Address,
    string Symbol,
    string SourceFile,
    bool IsTranslatedOverride,
    bool ExcludesBaseTranslation,
    NativeModOverlay ModOverlay = NativeModOverlay.Unspecified);

/// <summary>What happens to a mod overlay at a native's address.</summary>
public enum NativeModOverlay
{
    /// <summary>Plain registration: the overlay is lost, and reported as such.</summary>
    Unspecified,
    /// <summary>The native calls through to the overlay (<c>MKW_GUEST_NEXT</c>).</summary>
    Wrapper,
    /// <summary>The native deliberately takes over the overlay's address.</summary>
    Replacement
}

public sealed record RuntimeNativeAbiEntry(
    uint Address,
    string[] ArgumentRegisters,
    string[] ScalarFloatArgumentRegisters);

public sealed record RuntimeNativeEffectEntry(
    uint Address,
    GuestAbiContract Contract,
    bool IsPrecise);

/// <summary>
/// One process-local view of the runtime's native registrations and their guest
/// ABI contracts. C++ remains the only source of truth: the translator builds
/// this index once and shares it across all consumers. Only emit-native-index
/// persists it (<see cref="RuntimeNativeIndexFile"/>).
/// </summary>
public sealed record RuntimeNativeIndex(
    RuntimeNativeRegistration[] Registrations,
    RuntimeNativeAbiEntry[] VoidStubAbis,
    RuntimeNativeEffectEntry[] Effects)
{
    public RuntimeNativeGuestEffectSet ToGuestEffectSet()
    {
        var contracts = Effects.ToDictionary(static entry => entry.Address, static entry => entry.Contract);
        var precise = Effects.Where(static entry => entry.IsPrecise)
            .Select(static entry => entry.Address).ToHashSet();
        var conservative = Effects.Where(static entry => !entry.IsPrecise)
            .Select(static entry => entry.Address).ToHashSet();
        return new RuntimeNativeGuestEffectSet(contracts, precise, conservative);
    }

    public static string NativeCallCatalogPath(string nativeSourceDirectory) =>
        Path.GetFullPath(Path.Combine(nativeSourceDirectory, "..", "include", "guest_abi", "native_cpu_calls.inc"));

    // The catalog binds PAL addresses before regional remapping. Only a pure, direct
    // register forwarding entry can replace the PPC body's effects in its callers.
    public RuntimeNativeIndex WithKnownPureTypedCalls(string nativeSourceDirectory)
    {
        var path = NativeCallCatalogPath(nativeSourceDirectory);
        if (!TrackedFs.FileExists(path)) return this;

        var catalog = NativeSourceParsing.StripCommentsAndLiterals(TrackedFs.ReadAllText(path));
        // Do not infer platform-dependent registrations from an unevaluated branch.
        if (Regex.IsMatch(catalog, @"^\s*#\s*(?:if(?!\s+defined\(MKW_TRANSLATED_GUEST_REGION\)\s*$)|elif|else)",
                RegexOptions.Multiline | RegexOptions.CultureInvariant))
            return this;
        var known = GeneratedMarkers.KnownNativeCallPattern().Matches(catalog)
            .ToLookup(match => GuestTargetParser.ParseHexAddress(match.Groups["address"].Value));
        var registrations = Registrations.ToLookup(static entry => entry.Address);
        return this with { Effects = Effects.Select(Refine).ToArray() };

        RuntimeNativeEffectEntry Refine(RuntimeNativeEffectEntry effect)
        {
            var contract = effect.Contract;
            if (!effect.IsPrecise || !contract.HasNativeGprSignature ||
                contract.BoundaryFlags != GuestCallBoundaryFlags.None ||
                known[effect.Address].Count() != 1 || registrations[effect.Address].Count() != 1)
                return effect;

            var entry = known[effect.Address].Single();
            var registration = registrations[effect.Address].Single();
            var kind = entry.Groups["kind"].Value;
            if (kind is not ("PURE_TYPED_NATIVE" or "PURE_TYPED_NATIVE_R3") ||
                !registration.ExcludesBaseTranslation || registration.IsTranslatedOverride ||
                registration.ModOverlay != NativeModOverlay.Unspecified ||
                registration.Symbol != entry.Groups["symbol"].Value ||
                contract.GprPossibleWriteMask != (kind == "PURE_TYPED_NATIVE_R3" ? 1u << 3 : 0u))
                return effect;

            uint reads = 0;
            if (entry.Groups["args"].Success)
            {
                var index = 3;
                foreach (var argument in NativeSourceParsing.SplitArguments(entry.Groups["args"].Value))
                {
                    var expected = $"cpu->gpr[{index}]";
                    var actual = argument.Trim();
                    if (index > 10 || (actual != expected && actual != $"static_cast<int32_t>({expected})"))
                        return effect;
                    reads |= 1u << index++;
                }
            }
            return reads == contract.GprReadBeforeWriteMask
                ? effect with { Contract = contract with { IsCallbackFreeLeaf = true } }
                : effect;
        }
    }

    /// <summary>
    /// The index is keyed by the PAL addresses the runtime sources name; this is the same index
    /// keyed by <paramref name="region"/>'s addresses. Every address must have a counterpart in that region.
    /// </summary>
    public RuntimeNativeIndex ForRegion(GuestAddressTable table, GuestRegion region) => new(
        Registrations.Select(entry => entry with { Address = table.Map(entry.Address, region) }).ToArray(),
        VoidStubAbis.Select(entry => entry with { Address = table.Map(entry.Address, region) }).ToArray(),
        Effects.Select(entry => entry with
        {
            Address = table.Map(entry.Address, region),
            Contract = entry.Contract with
            {
                DirectCallTargets = entry.Contract.DirectCallTargets.Select(target => table.Map(target, region)).ToArray()
            }
        }).ToArray());
}

public static class RuntimeNativeIndexBuilder
{
    /// <summary>Every source file <see cref="Build"/> and the index digest read under <paramref name="nativeSourceDirectory"/>.</summary>
    public static IEnumerable<string> EnumerateSourceFiles(string nativeSourceDirectory) =>
        NativeSourceParsing.EnumerateSourcePaths(Path.GetFullPath(nativeSourceDirectory));

    public static RuntimeNativeIndex Build(string nativeSourceDirectory)
    {
        var sourceRoot = Path.GetFullPath(nativeSourceDirectory);
        if (!TrackedFs.DirectoryExists(sourceRoot))
            return new RuntimeNativeIndex([], [], []);

        var sources = NativeSourceParsing.ReadDirectory(sourceRoot);
        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeSources(sources);
        var abis = RuntimeNativeFunctionAbiProvider.AnalyzeVoidStubAbis(sources);
        return new RuntimeNativeIndex(
            ScanRegistrations(sources).ToArray(),
            abis.OrderBy(static item => item.Key)
                .Select(static item => new RuntimeNativeAbiEntry(
                    item.Key,
                    item.Value.ArgumentRegisters.Order(StringComparer.OrdinalIgnoreCase).ToArray(),
                    item.Value.ScalarFloatArgumentRegisters.Order(StringComparer.OrdinalIgnoreCase).ToArray()))
                .ToArray(),
            effects.Contracts.OrderBy(static item => item.Key)
                .Select(item => new RuntimeNativeEffectEntry(
                    item.Key, item.Value, effects.PreciseContracts.Contains(item.Key)))
                .ToArray());
    }

    /// <summary>
    /// The index for <paramref name="nativeSourceDirectory"/>: the serialized index at
    /// <paramref name="indexPath"/> when it matches the sources (or the sources are absent),
    /// otherwise a fresh scan.
    /// </summary>
    public static RuntimeNativeIndex Resolve(
        string nativeSourceDirectory, string? indexPath, TextWriter? diagnostics = null)
    {
        var sourceRoot = Path.GetFullPath(nativeSourceDirectory);
        if (string.IsNullOrWhiteSpace(indexPath) || !TrackedFs.FileExists(indexPath))
            return Build(sourceRoot);

        var expectedDigest = TrackedFs.DirectoryExists(sourceRoot)
            ? RuntimeNativeIndexFile.ComputeSourceDigest(sourceRoot)
            : null;
        if (RuntimeNativeIndexFile.TryLoad(indexPath, expectedDigest, out var index, out var reason))
            return index;
        if (expectedDigest is null)
            throw new InvalidOperationException(
                $"The native index {indexPath} is unusable ({reason}) and the native sources it describes are missing: {sourceRoot}");

        diagnostics?.WriteLine($"[translator] ignoring native index {indexPath} ({reason}); scanning {sourceRoot}");
        return Build(sourceRoot);
    }

    private static IEnumerable<RuntimeNativeRegistration> ScanRegistrations(
        IReadOnlyList<NativeSourceFile> sources)
    {
        var registrations = new List<RuntimeNativeRegistration>();
        foreach (var sourceFile in sources)
        {
            var source = sourceFile.Content;
            foreach (Match match in GeneratedMarkers.NativeFunctionRegistrationPattern().Matches(source))
            {
                var modOverlay = match.Groups["modOverlay"];
                Add(match, match.Groups["symbol"].Value, false,
                    !match.Groups["as"].Success && !modOverlay.Success,
                    modOverlay.Value switch
                    {
                        "WRAPPER" => NativeModOverlay.Wrapper,
                        "REPLACEMENT" => NativeModOverlay.Replacement,
                        _ => NativeModOverlay.Unspecified
                    });
            }
            foreach (Match match in GeneratedMarkers.TranslatedFunctionRegistrationPattern().Matches(source))
                Add(match, match.Groups["symbol"].Value, true, true);
            foreach (Match match in GeneratedMarkers.NativeOverridePattern().Matches(source))
                Add(match, match.Groups["symbol"].Value, false, true);
            foreach (Match match in GeneratedMarkers.FatalStubPattern().Matches(source))
                Add(match, $"GX_FATAL_STUB_{match.Groups["address"].Value}", false, true);

            void Add(Match match, string symbol, bool translated, bool excludesBase,
                NativeModOverlay modOverlay = NativeModOverlay.Unspecified) =>
                registrations.Add(new RuntimeNativeRegistration(
                    ParseAddress(match.Groups["address"].Value), symbol, sourceFile.RelativePath,
                    translated, excludesBase, modOverlay));
        }

        return registrations
            .Distinct()
            .OrderBy(static registration => registration.Address)
            .ThenBy(static registration => registration.Symbol, StringComparer.Ordinal)
            .ThenBy(static registration => registration.SourceFile, StringComparer.Ordinal)
            .ThenBy(static registration => registration.IsTranslatedOverride)
            .ThenBy(static registration => registration.ExcludesBaseTranslation)
            .ThenBy(static registration => registration.ModOverlay);
    }

    private static uint ParseAddress(string value) => GuestTargetParser.ParseHexAddress(value);
}
