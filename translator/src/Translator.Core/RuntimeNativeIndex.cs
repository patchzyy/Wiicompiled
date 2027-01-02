using Translator.Core.IO;
using System.Text.RegularExpressions;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Loading;

namespace Translator.Core;

// todo: the entire reading of cpp/h files using regex is a bit fragile, but it works for now. 
// however this does eventually need to be replaced with another solution.
public sealed record RuntimeNativeRegistration(
    string GuestName,
    string Symbol,
    string SourceFile,
    bool IsTranslatedOverride,
    bool ExcludesBaseTranslation,
    NativeModOverlay ModOverlay = NativeModOverlay.Unspecified,
    uint Address = 0);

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
    string GuestName,
    string[] ArgumentRegisters,
    string[] ScalarFloatArgumentRegisters,
    uint Address = 0);

public sealed record RuntimeNativeEffectEntry(
    string GuestName,
    GuestAbiContract Contract,
    bool IsPrecise,
    uint Address = 0);

/// <summary>
/// One process-local view of the runtime's native registrations and their guest
/// ABI contracts. C++ remains the only source of truth: the translator builds
/// this index once and shares it across all consumers. Only emit-native-index
/// persists it (<see cref="RuntimeNativeIndexFile"/>). The runtime names guest functions and data by
/// symbol; addresses exist only after <see cref="Bind"/> looked them up in one game's map.
/// <paramref name="GameFolder"/> is the one folder under games/ it covers.
/// </summary>
public sealed record RuntimeNativeIndex(
    RuntimeNativeRegistration[] Registrations,
    RuntimeNativeAbiEntry[] VoidStubAbis,
    RuntimeNativeEffectEntry[] Effects,
    string[] GuestNames,
    string? GameFolder = null)
{
    /// <summary>The guest names the headers of translated code use. Known once <see cref="WithNativeCallCatalog"/> read them.</summary>
    public string[] TranslatedGuestNames { get; init; } = [];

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

    // the one other guest abi header that names guest functions
    public static string DispatchHeaderPath(string nativeSourceDirectory) =>
        Path.Combine(Path.GetDirectoryName(NativeCallCatalogPath(nativeSourceDirectory))!, "dispatch.h");

    /// <summary>
    /// Adds what the header of directly called natives says. Only a pure, direct register
    /// forwarding entry can replace the PPC body's effects in its callers.
    /// </summary>
    public RuntimeNativeIndex WithNativeCallCatalog(string nativeSourceDirectory)
    {
        var path = NativeCallCatalogPath(nativeSourceDirectory);
        if (!TrackedFs.FileExists(path)) return this;

        var catalog = NativeSourceParsing.StripCommentsAndLiterals(TrackedFs.ReadAllText(path));
        var dispatchPath = DispatchHeaderPath(nativeSourceDirectory);
        var dispatch = TrackedFs.FileExists(dispatchPath)
            ? NativeSourceParsing.StripCommentsAndLiterals(TrackedFs.ReadAllText(dispatchPath))
            : string.Empty;
        var translated = RuntimeNativeIndexBuilder.GuestNamesIn(catalog + dispatch).Distinct()
            .Order(StringComparer.Ordinal).ToArray();
        var named = this with
        {
            GuestNames = GuestNames.Union(translated).Order(StringComparer.Ordinal).ToArray(),
            TranslatedGuestNames = translated
        };
        // Do not infer platform-dependent registrations from an unevaluated branch.
        if (Regex.IsMatch(catalog, @"^\s*#\s*(?:if(?!\s+defined\(MKW_TRANSLATED_CODE\)\s*$)|elif|else)",
                RegexOptions.Multiline | RegexOptions.CultureInvariant))
            return named;
        var known = GeneratedMarkers.KnownNativeCallPattern().Matches(catalog)
            .ToLookup(static match => match.Groups["guest"].Value);
        var registrations = Registrations.ToLookup(static entry => entry.GuestName);
        return named with { Effects = Effects.Select(Refine).ToArray() };

        RuntimeNativeEffectEntry Refine(RuntimeNativeEffectEntry effect)
        {
            var contract = effect.Contract;
            if (!effect.IsPrecise || !contract.HasNativeGprSignature ||
                contract.BoundaryFlags != GuestCallBoundaryFlags.None ||
                known[effect.GuestName].Count() != 1 || registrations[effect.GuestName].Count() != 1)
                return effect;

            var entry = known[effect.GuestName].Single();
            var registration = registrations[effect.GuestName].Single();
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
    /// This index with the addresses one game's map gives the guest names. A native whose symbol the
    /// map does not have drops out, so that game keeps its own translated function.
    /// </summary>
    public RuntimeNativeIndex Bind(FunctionMap? map)
    {
        return this with
        {
            Registrations = Bound(Registrations, static entry => entry.GuestName, static (entry, address) => entry with { Address = address }),
            VoidStubAbis = Bound(VoidStubAbis, static entry => entry.GuestName, static (entry, address) => entry with { Address = address }),
            Effects = Bound(Effects, static entry => entry.GuestName, static (entry, address) => entry with { Address = address })
        };

        T[] Bound<T>(T[] entries, Func<T, string> name, Func<T, uint, T> at) => map is null
            ? []
            : entries.SelectMany(entry => BindingAddresses(map, name(entry)).Select(address => at(entry, address))).ToArray();
    }

    /// <summary>This bound index without the natives that leave their address to the game.</summary>
    public RuntimeNativeIndex Without(IReadOnlySet<uint> addresses) => addresses.Count == 0 ? this : this with
    {
        Registrations = Registrations.Where(entry => !addresses.Contains(entry.Address)).ToArray(),
        VoidStubAbis = VoidStubAbis.Where(entry => !addresses.Contains(entry.Address)).ToArray(),
        Effects = Effects.Where(entry => !addresses.Contains(entry.Address)).ToArray()
    };

    internal static IReadOnlyList<uint> BindingAddresses(FunctionMap map, string name)
    {
        // a guest safe open leaves a temporary file only the guest close knows how to publish.
        if (name is "NANDSafeClose" or "NANDSafeCloseAsync" &&
            map.AddressesOf("NANDPrivateSafeOpenAsync").Count == 0 &&
            (map.AddressesOf("NANDSafeOpen").Count == 0 ||
             name == "NANDSafeCloseAsync" && map.AddressesOf("nandSafeOpenAsync").Count != 0))
            return [];
        return map.AddressesOf(name);
    }
}

public static class RuntimeNativeIndexBuilder
{
    private static string? SdkIndexPath(string root, string? gameFolder)
    {
        var shared = Path.Combine(root, RuntimeNativeIndexFile.SdkFileName);
        if (!TrackedFs.FileExists(shared)) return null;
        var game = gameFolder is null ? null : Path.Combine(root, "games", gameFolder, RuntimeNativeIndexFile.SdkFileName);
        return game is not null && TrackedFs.FileExists(game) ? game : shared;
    }

    // the sdk already scanned the native sources and the call catalog before packaging
    internal static RuntimeNativeIndex? ReadSdkIndex(string root, string? gameFolder = null)
    {
        var path = SdkIndexPath(root, gameFolder);
        if (path is null) return null;
        var expected = path == Path.Combine(root, RuntimeNativeIndexFile.SdkFileName) ? null : gameFolder;
        if (!RuntimeNativeIndexFile.TryLoad(path, null, expected, out var index, out var reason))
            throw new InvalidDataException($"Invalid SDK native index {path}: {reason}.");
        return index with { GameFolder = gameFolder };
    }

    /// <summary>Every source file <see cref="Build"/> and the index digest read under <paramref name="nativeSourceDirectory"/>.</summary>
    public static IEnumerable<string> EnumerateSourceFiles(string nativeSourceDirectory, string? gameId = null)
    {
        var root = Path.GetFullPath(nativeSourceDirectory);
        var game = gameId?[..3];
        return SdkIndexPath(root, game) is { } index ? [index] : NativeSourceParsing.EnumerateSourcePaths(root, game);
    }

    /// <summary>Scans the shared sources and, when a game id is given, that game's own folder.</summary>
    public static RuntimeNativeIndex Build(string nativeSourceDirectory, string? gameId = null)
    {
        var gameFolder = gameId?[..3];
        var sourceRoot = Path.GetFullPath(nativeSourceDirectory);
        if (ReadSdkIndex(sourceRoot, gameFolder) is { } packaged) return packaged;
        if (!TrackedFs.DirectoryExists(sourceRoot))
            return new RuntimeNativeIndex([], [], [], [], gameFolder);

        var sources = NativeSourceParsing.ReadDirectory(sourceRoot, gameFolder);
        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeSources(sources);
        var abis = RuntimeNativeFunctionAbiProvider.AnalyzeVoidStubAbis(sources);
        return new RuntimeNativeIndex(
            ScanRegistrations(sources).ToArray(),
            abis.OrderBy(static item => item.Key, StringComparer.Ordinal)
                .Select(static item => new RuntimeNativeAbiEntry(
                    item.Key,
                    item.Value.ArgumentRegisters.Order(StringComparer.OrdinalIgnoreCase).ToArray(),
                    item.Value.ScalarFloatArgumentRegisters.Order(StringComparer.OrdinalIgnoreCase).ToArray()))
                .ToArray(),
            effects.OrderBy(static item => item.Key, StringComparer.Ordinal)
                .Select(static item => new RuntimeNativeEffectEntry(item.Key, item.Value.Contract, item.Value.IsPrecise))
                .ToArray(),
            sources.SelectMany(static source => GuestNamesIn(source.Content)).Distinct().Order(StringComparer.Ordinal).ToArray(),
            gameFolder);
    }

    /// <summary>
    /// The index for <paramref name="nativeSourceDirectory"/>: the serialized index at
    /// <paramref name="indexPath"/> when it matches the game and the sources (or the sources are absent),
    /// otherwise a fresh scan.
    /// </summary>
    public static RuntimeNativeIndex Resolve(
        string nativeSourceDirectory, string? indexPath, TextWriter? diagnostics = null, string? gameId = null)
    {
        var sourceRoot = Path.GetFullPath(nativeSourceDirectory);
        if (string.IsNullOrWhiteSpace(indexPath) || !TrackedFs.FileExists(indexPath))
            return Build(sourceRoot, gameId);

        var expectedDigest = TrackedFs.DirectoryExists(sourceRoot)
            ? RuntimeNativeIndexFile.ComputeSourceDigest(sourceRoot, gameId)
            : null;
        if (RuntimeNativeIndexFile.TryLoad(indexPath, expectedDigest, gameId?[..3], out var index, out var reason))
            return index;
        if (expectedDigest is null)
            throw new InvalidOperationException(
                $"The native index {indexPath} is unusable ({reason}) and the native sources it describes are missing: {sourceRoot}");

        diagnostics?.WriteLine($"[translator] ignoring native index {indexPath} ({reason}); scanning {sourceRoot}");
        return Build(sourceRoot, gameId);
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

            void Add(Match match, string symbol, bool translated, bool excludesBase,
                NativeModOverlay modOverlay = NativeModOverlay.Unspecified) =>
                registrations.Add(new RuntimeNativeRegistration(
                    match.Groups["guest"].Value, symbol, sourceFile.RelativePath,
                    translated, excludesBase, modOverlay));
        }

        return registrations
            .Distinct()
            .OrderBy(static registration => registration.GuestName, StringComparer.Ordinal)
            .ThenBy(static registration => registration.Symbol, StringComparer.Ordinal)
            .ThenBy(static registration => registration.SourceFile, StringComparer.Ordinal)
            .ThenBy(static registration => registration.IsTranslatedOverride)
            .ThenBy(static registration => registration.ExcludesBaseTranslation)
            .ThenBy(static registration => registration.ModOverlay);
    }

    /// <summary>Every guest symbol a runtime source mentions, whether it hooks, calls or reads it.</summary>
    public static IEnumerable<string> GuestNamesIn(string source) => new[]
        {
            GeneratedMarkers.NativeOverridePattern(), GeneratedMarkers.NativeFunctionRegistrationPattern(),
            GeneratedMarkers.TranslatedFunctionRegistrationPattern(), GeneratedMarkers.KnownNativeCallPattern(),
            GeneratedMarkers.GuestSymbolReferencePattern()
        }
        .SelectMany(pattern => pattern.Matches(source))
        .Select(static match => match.Groups["guest"].Value);
}
