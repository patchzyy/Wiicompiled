using System.Globalization;
using System.Runtime.ExceptionServices;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;

namespace Translator.Core.Build;

public sealed record TranslatedBuildShardOptions(
    string BaseMetadataPath,
    string BaseFunctionsDirectory,
    string OutputDirectory,
    string NativeSourceDirectory,
    string? RetroResolvedProfilePath = null,
    string? RetroCppDirectory = null,
    int BaseShardCount = TranslatedBuildShardOptions.DefaultBaseShardCount,
    int ModShardCount = 48,
    int RegistrationShardCount = 16,
    RuntimeNativeIndex? NativeIndex = null,
    // null uses every core
    int? MaxDegreeOfParallelism = null)
{
    /// <summary>What translate uses without --shards.</summary>
    public const int DefaultBaseShardCount = 72;
}

/// <summary>
/// Per-shard compile-cost spread for one partition. Frozen membership does not
/// rebalance, so this is the drift signal that says when a repack is due.
/// </summary>
public sealed record TranslatedShardBalance(
    int ShardCount,
    long MinCompileCostWeight,
    long MaxCompileCostWeight,
    long TotalCompileCostWeight)
{
    public double MeanCompileCostWeight =>
        ShardCount == 0 ? 0d : (double)TotalCompileCostWeight / ShardCount;

    public double SpreadRatio =>
        MinCompileCostWeight <= 0 ? 0d : (double)MaxCompileCostWeight / MinCompileCostWeight;
}

public sealed record TranslatedBuildShardResult(
    int BaseFunctionCount,
    int SharedBaseFunctionCount,
    int ProfileSensitiveTargetCount,
    int ProfileSensitiveCallerCount,
    int ModFunctionCount,
    int BaseShardCount,
    int ModShardCount,
    string CMakeManifestPath,
    string? BaseCommonShardMapPath = null,
    bool BaseCommonBoundariesReused = false,
    TranslatedShardBalance? BaseCommonBalance = null);

/// <summary>
/// Emits the only generated-C++ membership consumed by CMake. The small
/// per-function files remain useful translator artifacts, but compiler and
/// linker topology is expressed as deterministic, content-addressed shards.
/// </summary>
public static partial class TranslatedBuildShardEmitter
{
    private const string ShardBoundaryFormat = "mkw-base-common-shard-boundaries";
    private const int ShardBoundaryVersion = 1;
    // Translator-owned state, not a build product: it lives beside the shards it describes so a
    // checkout carries its frozen membership with its sources. Not a prune candidate, same as
    // shards.cmake.
    private const string BaseCommonShardMapFileName = "base_common_shard_map.json";

    private sealed class FunctionRecord
    {
        public required uint Address { get; init; }
        public required string Symbol { get; init; }
        public required string Name { get; init; }
        public required string SourcePath { get; init; }
        public required string SourceFingerprint { get; init; }
        public required string RegistrationKind { get; init; }
        public required uint Priority { get; init; }
        public required ulong ModuleId { get; init; }
        public required bool PreservesNonvolatileFprs { get; init; }
        public required uint NonvolatileFprWriteMask { get; init; }
        public required IReadOnlyList<uint> DirectCalls { get; init; }
        public required long CompileCostWeight { get; init; }
        /// <summary>Reads the source again for every shard that holds the function, so none stays in memory.</summary>
        public required Func<string> ReadSource { get; init; }
        public bool ExcludedByNativeOverride { get; set; }
        /// <summary>
        /// The source defines its body under <c>MKW_TRANSLATED_BODY(Symbol)</c> beside a public
        /// <c>MKW_TRANSLATED_ENTRY</c>, so direct calls and the generated indirect table may
        /// target the body. Sources read only from build metadata come from this translator.
        /// </summary>
        public required bool HasTranslatedBody { get; init; }
    }

    private sealed record ProfileEntry(
        uint Address,
        string Symbol,
        string Name,
        string Kind,
        uint Priority,
        bool DirectCallAvailable,
        bool PreservesNonvolatileFprs,
        uint NonvolatileFprWriteMask,
        bool MustRemainDynamicallyDispatchable);

    private sealed record NativeOverrideSets(
        IReadOnlySet<uint> Winners,
        IReadOnlySet<uint> TranslationExclusions,
        IReadOnlyDictionary<uint, RawTranslatedOverride> RawTranslatedOverrides);

    private sealed record RawTranslatedOverride(
        string Symbol,
        bool PreservesNonvolatileFprs,
        uint NonvolatileFprWriteMask);

    private sealed record Trait(
        bool Available,
        bool PreservesNonvolatileFprs,
        uint NonvolatileFprWriteMask,
        bool MustRemainDynamicallyDispatchable,
        string? WinnerSymbol,
        string WinnerKind,
        uint WinnerPriority);

    private sealed record ShardInfo(
        string Partition,
        string Path,
        string Fingerprint,
        long CompileCostWeight,
        IReadOnlyList<ShardEntry> Entries);

    private readonly record struct ShardEntry(string Kind, string Symbol);
    private sealed record TableInfo(string Path, string Kind, int Count);


    /// <summary>
    /// Frozen cut points for a weight-packed partition. Slot k owns every
    /// address in [StartAddresses[k], StartAddresses[k + 1]); the last slot owns
    /// everything from its start upwards. Starts are strictly ascending.
    /// </summary>
    private sealed record ShardBoundaryTable(IReadOnlyList<uint> StartAddresses);

    private sealed record ShardBoundaryResolution(
        ShardBoundaryTable Table,
        string Path,
        bool Reused);

    public static TranslatedBuildShardResult Emit(TranslatedBuildShardOptions options)
    {
        ValidateOptions(options);
        var outputRoot = Path.GetFullPath(options.OutputDirectory);
        TrackedFs.CreateDirectory(outputRoot);

        var metadata = BaseTranslationOutputMetadataFile.Read(options.BaseMetadataPath);
        metadata.RequireReleaseEligible(options.BaseMetadataPath);
        // combining with a rooted path keeps only that path
        using var baseSources = string.IsNullOrWhiteSpace(metadata.SourceBundlePath)
            ? null
            : TranslationSourceReader.Open(Path.Combine(
                Path.GetDirectoryName(Path.GetFullPath(options.BaseMetadataPath))!, metadata.SourceBundlePath));
        return EmitLoaded(options, outputRoot, metadata, baseSourceBundle: null, baseSources);
    }

    /// <summary>
    /// Emits the same build graph as <see cref="Emit(TranslatedBuildShardOptions)"/> from a base
    /// translation still held in memory by the process that just wrote it, instead of re-reading
    /// and re-parsing <see cref="TranslatedBuildShardOptions.BaseMetadataPath"/> and its source bundle.
    /// <paramref name="metadata"/> must be what that file now holds and <paramref name="sources"/>
    /// what its bundle holds (see <see cref="TranslationSourceBundle.FromEncodedEntries"/>); with
    /// both, every emitted byte is identical to the file-based path.
    /// </summary>
    public static TranslatedBuildShardResult Emit(
        TranslatedBuildShardOptions options,
        BaseTranslationOutputMetadata metadata,
        TranslationSourceBundle sources)
    {
        ValidateOptions(options);
        var outputRoot = Path.GetFullPath(options.OutputDirectory);
        TrackedFs.CreateDirectory(outputRoot);
        metadata.RequireReleaseEligible(options.BaseMetadataPath);
        return EmitLoaded(options, outputRoot, metadata, sources);
    }

    /// <summary>
    /// As above, but each shard reads its own functions back while it is written, so no more than the
    /// shards in flight are in memory. Without <paramref name="sources"/> they come from the function
    /// files in <see cref="TranslatedBuildShardOptions.BaseFunctionsDirectory"/>.
    /// </summary>
    public static TranslatedBuildShardResult Emit(
        TranslatedBuildShardOptions options,
        BaseTranslationOutputMetadata metadata,
        TranslationSourceReader? sources)
    {
        ValidateOptions(options);
        var outputRoot = Path.GetFullPath(options.OutputDirectory);
        TrackedFs.CreateDirectory(outputRoot);
        metadata.RequireReleaseEligible(options.BaseMetadataPath);
        return EmitLoaded(options, outputRoot, metadata, baseSourceBundle: null, sources);
    }

    private static TranslatedBuildShardResult EmitLoaded(
        TranslatedBuildShardOptions options,
        string outputRoot,
        BaseTranslationOutputMetadata metadata,
        TranslationSourceBundle? baseSourceBundle,
        TranslationSourceReader? baseSourceReader = null)
    {
        var nativeOverrides = ReadNativeOverrides(options.NativeSourceDirectory, options.NativeIndex);
        var retroEntries = ReadResolvedProfile(options.RetroResolvedProfilePath);
        var baseRecords = ReadBaseFunctions(metadata, options.BaseFunctionsDirectory, baseSourceBundle, baseSourceReader);
        foreach (var record in baseRecords)
        {
            record.ExcludedByNativeOverride = nativeOverrides.TranslationExclusions.Contains(record.Address);
        }

        var activeBase = baseRecords.Where(static record => !record.ExcludedByNativeOverride).ToArray();
        var baseTraits = activeBase.ToDictionary(
            static record => record.Address,
            record =>
            {
                var nativeWinner = nativeOverrides.Winners.Contains(record.Address);
                return new Trait(
                Available: !nativeWinner,
                record.PreservesNonvolatileFprs,
                record.NonvolatileFprWriteMask,
                MustRemainDynamicallyDispatchable: nativeWinner,
                WinnerSymbol: nativeWinner ? null : record.Symbol,
                WinnerKind: nativeWinner ? "native" : "base",
                WinnerPriority: nativeWinner ? 10_000u : 0u);
            });
        foreach (var (address, rawOverride) in nativeOverrides.RawTranslatedOverrides)
        {
            baseTraits[address] = new Trait(
                Available: true,
                rawOverride.PreservesNonvolatileFprs,
                rawOverride.NonvolatileFprWriteMask,
                MustRemainDynamicallyDispatchable: false,
                rawOverride.Symbol,
                WinnerKind: "base",
                WinnerPriority: 0u);
        }
        var rrTraits = new Dictionary<uint, Trait>(BuildRetroTraits(activeBase, baseTraits, retroEntries));
        foreach (var address in nativeOverrides.RawTranslatedOverrides.Keys)
            rrTraits[address] = baseTraits[address];
        var sensitiveTargets = FindProfileSensitiveTargets(baseTraits, rrTraits);
        var sensitiveCallers = activeBase
            .Where(record => record.DirectCalls.Any(sensitiveTargets.Contains))
            .Select(static record => record.Address)
            .ToHashSet();

        var nonCoffSensitiveTargets = baseTraits.Keys
            .Where(address => !rrTraits.TryGetValue(address, out var rr) ||
                              baseTraits[address].Available != rr.Available ||
                              !string.Equals(baseTraits[address].WinnerSymbol, rr.WinnerSymbol, StringComparison.Ordinal))
            .ToHashSet();
        var nonCoffSensitiveCallers = activeBase
            .Where(record => record.DirectCalls.Any(nonCoffSensitiveTargets.Contains))
            .Select(static record => record.Address)
            .ToHashSet();
        nonCoffSensitiveCallers.UnionWith(sensitiveCallers);

        var commonBase = activeBase.Where(record => !sensitiveCallers.Contains(record.Address)).ToArray();
        var portableCommonBase = activeBase.Where(record => !nonCoffSensitiveCallers.Contains(record.Address)).ToArray();
        var portableSensitiveBase = activeBase.Where(record => nonCoffSensitiveCallers.Contains(record.Address)).ToArray();
        var retroSourceBundlePath = options.RetroCppDirectory is { } retroCppDir && !string.IsNullOrWhiteSpace(retroCppDir)
            ? Path.Combine(Path.GetDirectoryName(Path.GetFullPath(retroCppDir))!, "translated_sources.bin")
            : null;
        if (retroSourceBundlePath is not null && !TrackedFs.FileExists(retroSourceBundlePath)) retroSourceBundlePath = null;
        using var modSources = retroSourceBundlePath is null ? null : TranslationSourceReader.Open(retroSourceBundlePath);
        var modRecords = ReadModFunctions(options.RetroCppDirectory, modSources);
        // Winner symbols whose body is directly callable. A hand-written runtime override or
        // native winner has only its public Win64 symbol and keeps being called through it.
        var bodySymbols = activeBase.Concat(modRecords)
            .Where(static record => record.HasTranslatedBody)
            .Select(static record => record.Symbol)
            .ToHashSet(StringComparer.Ordinal);

        var shards = new List<ShardInfo>();
        // base_common is weighted-sequential, so one function's weight changing would shift every
        // downstream cut point and rename every shard after it. Freezing cut points in an emitted
        // table keeps shard identity independent of other functions' compile cost.
        var baseCommonBoundaries = ResolveBaseCommonBoundaries(
            outputRoot, portableCommonBase, options.BaseShardCount);
        var baseCommonShards = WriteFunctionShards(
            outputRoot, "base_common", portableCommonBase, options.BaseShardCount, baseTraits, bodySymbols,
            "profile-neutral shared base", weightedSequential: true, options.MaxDegreeOfParallelism,
            baseCommonBoundaries?.Table);
        shards.AddRange(baseCommonShards);
        shards.AddRange(WriteFunctionShards(
            outputRoot, "base_portable_sensitive", portableSensitiveBase,
            Math.Min(24, Math.Max(1, portableSensitiveBase.Length)), baseTraits, bodySymbols,
            "base profile", weightedSequential: false, options.MaxDegreeOfParallelism));
        shards.AddRange(WriteFunctionShards(
            outputRoot, "retro_portable_sensitive", portableSensitiveBase,
            Math.Min(24, Math.Max(1, portableSensitiveBase.Length)), rrTraits, bodySymbols,
            "Retro Rewind profile", weightedSequential: false, options.MaxDegreeOfParallelism));
        shards.AddRange(WriteFunctionShards(
            outputRoot, "retro_mod", modRecords, options.ModShardCount, rrTraits, bodySymbols,
            "Retro Rewind mod", weightedSequential: false, options.MaxDegreeOfParallelism));

        var baseRegistration = WriteRegistrationShards(
            outputRoot, "base", activeBase, baseTraits, options.RegistrationShardCount).ToList();
        baseRegistration.Add(WriteIndirectDispatchTable(outputRoot, "base", baseTraits, bodySymbols, metadata.SummaryOverflowClear));
        var rrRegistrationRecords = activeBase.Concat(modRecords).OrderBy(static record => record.Address).ThenBy(static record => record.RegistrationKind, StringComparer.Ordinal).ToArray();
        var rrRegistration = WriteRegistrationShards(
            outputRoot, "retro_rewind", rrRegistrationRecords, rrTraits, options.RegistrationShardCount).ToList();
        rrRegistration.Add(WriteIndirectDispatchTable(outputRoot, "retro_rewind", rrTraits, bodySymbols, metadata.SummaryOverflowClear));

        var baseTables = baseRegistration.Select(static table => table.Path).ToArray();
        var modTables = rrRegistration.Select(static table => table.Path).ToArray();
        CopyModData(options.RetroCppDirectory, outputRoot);
        var cmakeManifestPath = Path.Combine(outputRoot, "shards.cmake");
        WriteCMakeManifest(
            cmakeManifestPath,
            outputRoot,
            commonBase.Length,
            portableCommonBase.Length,
            activeBase.Length,
            modRecords.Count,
            sensitiveTargets.Count,
            sensitiveCallers.Count,
            shards,
            baseTables,
            modTables);
        PruneStaleShardSources(outputRoot, shards, baseTables, modTables);
        var dsp = Path.Combine(Path.GetDirectoryName(Path.GetFullPath(options.BaseMetadataPath))!, "dsp_programs.cpp");
        WriteFastgenManifest(outputRoot, shards, baseRegistration, rrRegistration, DspProgramGenerator.ReadProgramCount(dsp));

        return new TranslatedBuildShardResult(
            baseRecords.Count,
            commonBase.Length,
            sensitiveTargets.Count,
            sensitiveCallers.Count,
            modRecords.Count,
            shards.Count(shard => shard.Partition.StartsWith("base_", StringComparison.Ordinal)),
            shards.Count(shard => shard.Partition == "retro_mod"),
            cmakeManifestPath,
            baseCommonBoundaries?.Path,
            baseCommonBoundaries?.Reused ?? false,
            MeasureBalance(baseCommonShards));
    }

    private static TranslatedShardBalance? MeasureBalance(IReadOnlyList<ShardInfo> shards) =>
        shards.Count == 0
            ? null
            : new TranslatedShardBalance(
                shards.Count,
                shards.Min(static shard => shard.CompileCostWeight),
                shards.Max(static shard => shard.CompileCostWeight),
                shards.Sum(static shard => shard.CompileCostWeight));

    private static void ValidateOptions(TranslatedBuildShardOptions options)
    {
        if (!TrackedFs.FileExists(options.BaseMetadataPath))
        {
            throw new FileNotFoundException("Required shard input is missing.", options.BaseMetadataPath);
        }
        if (!TrackedFs.DirectoryExists(options.BaseFunctionsDirectory))
            throw new DirectoryNotFoundException(options.BaseFunctionsDirectory);
        if (options.NativeIndex is null && !TrackedFs.DirectoryExists(options.NativeSourceDirectory))
            throw new DirectoryNotFoundException(options.NativeSourceDirectory);
        if (options.BaseShardCount < 1 || options.ModShardCount < 1 || options.RegistrationShardCount < 1)
        {
            throw new ArgumentOutOfRangeException(nameof(options), "Shard counts must be positive.");
        }
    }

    private static IReadOnlyList<FunctionRecord> ReadBaseFunctions(
        BaseTranslationOutputMetadata metadata,
        string functionsDirectory,
        TranslationSourceBundle? sourceBundle,
        TranslationSourceReader? sourceReader)
    {
        var root = Path.GetFullPath(functionsDirectory);
        var records = new List<FunctionRecord>(metadata.Functions.Count);
        foreach (var item in metadata.Functions.OrderBy(static function => function.EntryPoint))
        {
            var path = Path.GetFullPath(Path.Combine(root, item.RelativePath.Replace('/', Path.DirectorySeparatorChar)));
            string? source = null;
            Func<string>? readSource = null;
            if (sourceReader is not null)
            {
                if (!sourceReader.TryGet(item.EntryPoint, out var location))
                    throw new InvalidDataException($"Source bundle is missing base function 0x{item.EntryPoint:X8}.");
                if (location.ByteLength != item.Size ||
                    !ChecksumUtilities.ToHex(location.Sha256).Equals(item.Sha256, StringComparison.OrdinalIgnoreCase))
                    throw new InvalidDataException($"Source bundle metadata mismatch for 0x{item.EntryPoint:X8}.");
                readSource = () => sourceReader.Read(location);
                // only the build metadata says everything a record needs without the source
                if (item.Build is null) source = readSource();
            }
            else if (sourceBundle is not null)
            {
                if (!sourceBundle.TryGet(item.EntryPoint, out var bundled))
                    throw new InvalidDataException($"Source bundle is missing base function 0x{item.EntryPoint:X8}.");
                source = bundled.Source;
                // Read already verified the digest, so compare it directly instead of re-hashing
                // tens of thousands of sources again.
                if (bundled.Sha256 is { } verifiedHash)
                {
                    if (bundled.SourceByteLength != item.Size ||
                        !verifiedHash.Equals(item.Sha256, StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException($"Source bundle metadata mismatch for 0x{item.EntryPoint:X8}.");
                }
                else
                {
                    var bytes = Encoding.UTF8.GetBytes(source);
                    var hash = ChecksumUtilities.Sha256Hex(bytes);
                    if (bytes.LongLength != item.Size || !hash.Equals(item.Sha256, StringComparison.OrdinalIgnoreCase))
                        throw new InvalidDataException($"Source bundle metadata mismatch for 0x{item.EntryPoint:X8}.");
                }
            }
            else if (item.Build is null)
            {
                source = TrackedFs.ReadAllText(path);
            }
            (uint Address, string Symbol, bool Preserves, uint FprMask) registration = item.Build is null
                ? ParseBaseRegistration(source!, path)
                : (item.EntryPoint, item.Build.Symbol, item.Build.PreservesNonvolatileFprs, item.Build.NonvolatileFprWriteMask);
            if (registration.Address != item.EntryPoint)
                throw new InvalidDataException($"Base registration address mismatch in '{path}'.");
            var record = CreateRecord(
                registration.Address,
                registration.Symbol,
                registration.Symbol,
                path,
                item.Sha256,
                item.Size,
                "base",
                0,
                0,
                registration.Preserves,
                registration.FprMask,
                source,
                item.Build?.DirectCallDependencies,
                item.Build?.EstimatedIrInstructions,
                // Without the source in hand, only the metadata can say the body exists.
                hasTranslatedBody: source is null ? item.Build?.HasTranslatedBody == true : null,
                readSource: readSource);
            records.Add(record);
        }
        return records;
    }

    private static IReadOnlyList<FunctionRecord> ReadModFunctions(string? cppDirectory, TranslationSourceReader? sourceReader)
    {
        if (string.IsNullOrWhiteSpace(cppDirectory) ||
            (sourceReader is null && !TrackedFs.DirectoryExists(cppDirectory)))
        {
            return Array.Empty<FunctionRecord>();
        }
        var records = new List<FunctionRecord>();
        IEnumerable<(string Path, Func<string> Read)> sources = sourceReader is not null
            ? sourceReader.Sources.Select(location => (
                Path.GetFullPath(Path.Combine(cppDirectory, location.VirtualPath)),
                (Func<string>)(() => sourceReader.Read(location))))
            : TrackedFs.EnumerateFiles(cppDirectory, "*.cpp", SearchOption.AllDirectories)
                .Order(StringComparer.OrdinalIgnoreCase)
                .Select(path => (path, (Func<string>)(() => TrackedFs.ReadAllText(path))));
        // mod sources have no build metadata, so each is read once for its facts and again for its shard
        foreach (var (path, readSource) in sources)
        {
            var source = readSource();
            var match = ModRegistrationRegex().Match(source);
            if (!match.Success) continue;
            var address = ParseHexUInt32(match.Groups["address"].Value);
            var symbol = match.Groups["symbol"].Value;
            var preserves = bool.Parse(match.Groups["preserves"].Value);
            var mask = ParseHexUInt32(match.Groups["mask"].Value);
            var priority = uint.Parse(match.Groups["priority"].Value, CultureInfo.InvariantCulture);
            var moduleId = ulong.Parse(match.Groups["moduleId"].Value, CultureInfo.InvariantCulture);
            var bytes = Encoding.UTF8.GetBytes(source);
            records.Add(CreateRecord(
                address,
                symbol,
                symbol,
                Path.GetFullPath(path),
                ChecksumUtilities.Sha256Hex(bytes),
                bytes.LongLength,
                "mod",
                priority,
                moduleId,
                preserves,
                mask,
                source,
                readSource: readSource));
        }
        return records.OrderBy(static record => record.Address).ThenBy(static record => record.Symbol, StringComparer.Ordinal).ToArray();
    }

    private static FunctionRecord CreateRecord(
        uint address,
        string symbol,
        string name,
        string path,
        string fingerprint,
        long bytes,
        string kind,
        uint priority,
        ulong moduleId,
        bool preserves,
        uint fprMask,
        string? source,
        IReadOnlyList<uint>? knownCalls = null,
        int? knownEstimatedIr = null,
        bool? hasTranslatedBody = null,
        Func<string>? readSource = null)
    {
        var calls = knownCalls?.Distinct().Order().ToArray() ?? DirectCallRegex().Matches(source!).Cast<Match>()
            .Select(match => ParseHexUInt32(match.Groups["address"].Value)).Distinct().Order().ToArray();
        var estimatedIr = Math.Max(1, knownEstimatedIr ?? source!.Count(static character => character == ';'));
        var locality = calls.Count(target => (target >> 16) == (address >> 16));
        var weight = checked(bytes + estimatedIr * 24L + calls.Length * 96L - locality * 16L);
        var fullPath = Path.GetFullPath(path);
        return new FunctionRecord
        {
            Address = address,
            Symbol = symbol,
            Name = name,
            SourcePath = fullPath,
            SourceFingerprint = fingerprint,
            RegistrationKind = kind,
            Priority = priority,
            ModuleId = moduleId,
            PreservesNonvolatileFprs = preserves,
            NonvolatileFprWriteMask = fprMask,
            DirectCalls = calls,
            CompileCostWeight = Math.Max(1, weight),
            ReadSource = readSource ?? (source is null ? () => TrackedFs.ReadAllText(fullPath) : () => source),
            HasTranslatedBody = hasTranslatedBody ?? DefinesTranslatedBody(source!, symbol)
        };
    }

    /// <summary>True when <paramref name="source"/> defines the translated body of <paramref name="symbol"/>.</summary>
    internal static bool DefinesTranslatedBody(string source, string symbol) =>
        source.Contains($"MKW_TRANSLATED_ENTRY({symbol})", StringComparison.Ordinal);

    private static (uint Address, string Symbol, bool Preserves, uint FprMask) ParseBaseRegistration(string source, string path)
    {
        var match = BaseRegistrationRegex().Match(source);
        if (!match.Success) throw new InvalidDataException($"Missing base registration metadata in '{path}'.");
        return (
            ParseHexUInt32(match.Groups["address"].Value),
            match.Groups["symbol"].Value,
            bool.Parse(match.Groups["preserves"].Value),
            ParseHexUInt32(match.Groups["mask"].Value));
    }

    private static NativeOverrideSets ReadNativeOverrides(
        string directory,
        RuntimeNativeIndex? index = null)
    {
        var registrations = (index ?? RuntimeNativeIndexBuilder.Build(directory)).Registrations;
        var winners = registrations.Select(static registration => registration.Address).ToHashSet();
        var exclusions = registrations
            .Where(static registration => registration.ExcludesBaseTranslation)
            .Select(static registration => registration.Address)
            .ToHashSet();
        // REGISTER_TRANSLATED_FUNCTION carries no FPR metadata, so a hand-written
        // runtime override stays fully conservative: assume it may write every
        // nonvolatile FPR.
        var rawTranslatedOverrides = registrations
            .Where(static registration => registration.IsTranslatedOverride)
            .GroupBy(static registration => registration.Address)
            .ToDictionary(
                static group => group.Key,
                static group => new RawTranslatedOverride(
                    group.First().Symbol,
                    PreservesNonvolatileFprs: false,
                    NonvolatileFprWriteMask: uint.MaxValue));
        return new NativeOverrideSets(winners, exclusions, rawTranslatedOverrides);
    }

    private static IReadOnlyDictionary<uint, ProfileEntry> ReadResolvedProfile(string? path)
    {
        if (string.IsNullOrWhiteSpace(path) || !TrackedFs.FileExists(path)) return new Dictionary<uint, ProfileEntry>();
        using var document = JsonDocument.Parse(TrackedFs.ReadAllText(path));
        return document.RootElement.GetProperty("Entries").EnumerateArray()
            .Select(element => new ProfileEntry(
                element.GetProperty("Address").GetUInt32(),
                element.GetProperty("Symbol").GetString() ?? "",
                element.GetProperty("Name").GetString() ?? "",
                element.GetProperty("Kind").GetString() ?? "",
                element.GetProperty("Priority").GetUInt32(),
                element.GetProperty("DirectCallAvailable").GetBoolean(),
                element.GetProperty("PreservesNonvolatileFprs").GetBoolean(),
                element.GetProperty("NonvolatileFprWriteMask").GetUInt32(),
                element.GetProperty("MustRemainDynamicallyDispatchable").GetBoolean()))
            .GroupBy(static entry => entry.Address)
            .ToDictionary(static group => group.Key, static group => group.First());
    }

    private static IReadOnlyDictionary<uint, Trait> BuildRetroTraits(
        IReadOnlyList<FunctionRecord> baseFunctions,
        IReadOnlyDictionary<uint, Trait> baseTraits,
        IReadOnlyDictionary<uint, ProfileEntry> retroEntries)
    {
        if (retroEntries.Count == 0) return new Dictionary<uint, Trait>(baseTraits);
        var traits = new Dictionary<uint, Trait>(baseTraits.Count + retroEntries.Count);
        foreach (var function in baseFunctions)
        {
            if (!retroEntries.TryGetValue(function.Address, out var resolved))
            {
                traits[function.Address] = baseTraits[function.Address];
                continue;
            }
            var translated = resolved.DirectCallAvailable &&
                             (resolved.Kind.Equals("base", StringComparison.OrdinalIgnoreCase) ||
                              resolved.Kind.Equals("mod", StringComparison.OrdinalIgnoreCase) ||
                              resolved.Kind.Equals("rr", StringComparison.OrdinalIgnoreCase));
            traits[function.Address] = new Trait(
                translated,
                resolved.PreservesNonvolatileFprs,
                resolved.NonvolatileFprWriteMask,
                resolved.MustRemainDynamicallyDispatchable,
                translated ? resolved.Symbol : null,
                resolved.Kind,
                resolved.Priority);
        }
        foreach (var resolved in retroEntries.Values)
        {
            if (traits.ContainsKey(resolved.Address)) continue;
            var translated = resolved.DirectCallAvailable &&
                             (resolved.Kind.Equals("base", StringComparison.OrdinalIgnoreCase) ||
                              resolved.Kind.Equals("mod", StringComparison.OrdinalIgnoreCase) ||
                              resolved.Kind.Equals("rr", StringComparison.OrdinalIgnoreCase));
            if (!translated) continue;
            traits[resolved.Address] = new Trait(
                true,
                resolved.PreservesNonvolatileFprs,
                resolved.NonvolatileFprWriteMask,
                resolved.MustRemainDynamicallyDispatchable,
                resolved.Symbol,
                resolved.Kind,
                resolved.Priority);
        }
        return traits;
    }

    private static HashSet<uint> FindProfileSensitiveTargets(
        IReadOnlyDictionary<uint, Trait> baseTraits,
        IReadOnlyDictionary<uint, Trait> rrTraits)
    {
        var result = new HashSet<uint>();
        foreach (var (address, baseTrait) in baseTraits)
        {
            if (!rrTraits.TryGetValue(address, out var rrTrait) ||
                baseTrait.Available != rrTrait.Available ||
                baseTrait.PreservesNonvolatileFprs != rrTrait.PreservesNonvolatileFprs ||
                baseTrait.NonvolatileFprWriteMask != rrTrait.NonvolatileFprWriteMask)
            {
                result.Add(address);
            }
        }
        return result;
    }

    private static string BuildTraitsHeader(
        IReadOnlyDictionary<uint, Trait> traits,
        IReadOnlySet<string> bodySymbols,
        string label)
    {
        var output = new StringBuilder();
        output.AppendLine("#pragma once");
        output.AppendLine($"// Translator-owned direct-call traits: {label}.");
        foreach (var (address, trait) in traits.OrderBy(static pair => pair.Key))
        {
            if (!trait.Available || string.IsNullOrWhiteSpace(trait.WinnerSymbol)) continue;
            // Dynamic-dispatch and preserves_nonvolatile_fprs are deliberately not arguments here:
            // direct calls are always non-overridable literal edges, and the macro guard is
            // selected by the mask alone. A translator-emitted winner binds its body directly.
            var macro = bodySymbols.Contains(trait.WinnerSymbol) ? "MKW_TRANSLATED_BODY_TRAIT" : "MKW_TRANSLATED_TRAIT";
            output.AppendLine(
                $"{macro}({address:X8}, {trait.WinnerSymbol}, 0x{trait.NonvolatileFprWriteMask:X8}u);");
        }
        return output.ToString();
    }

    private static IReadOnlyList<ShardInfo> WriteFunctionShards(
        string outputRoot,
        string partition,
        IReadOnlyList<FunctionRecord> functions,
        int requestedShardCount,
        IReadOnlyDictionary<uint, Trait> traits,
        IReadOnlySet<string> bodySymbols,
        string traitsLabel,
        bool weightedSequential,
        int? maxDegreeOfParallelism,
        ShardBoundaryTable? frozenBoundaries = null)
    {
        if (functions.Count == 0) return Array.Empty<ShardInfo>();
        var shardCount = Math.Min(requestedShardCount, functions.Count);
        // A frozen boundary table supersedes the packer that produced it: the
        // membership it encodes is identical to that packer run, and it stays
        // identical when a later run reweights the very same functions.
        var groups = (frozenBoundaries is not null
            ? PartitionFrozenBoundaries(functions, frozenBoundaries)
            : weightedSequential
                ? PartitionWeightedSequential(functions, shardCount)
                : PartitionStableHash(functions, shardCount))
            .Select(static group => group.ToList())
            .ToList();

        var directory = Path.Combine(outputRoot, partition);
        TrackedFs.CreateDirectory(directory);
        // Groups own disjoint records and distinct files, so they build concurrently; results are
        // collected positionally to keep the emitted list byte-for-byte deterministic. Never widen
        // this parallelism across WriteFunctionShards calls, base and Retro Rewind share records.
        var emitted = new ShardInfo?[groups.Count];
        var parallelOptions = new ParallelOptions { MaxDegreeOfParallelism = maxDegreeOfParallelism ?? Environment.ProcessorCount };
        void EmitShard(int index)
        {
            var group = groups[index];
            if (group.Count == 0) return;
            var dependencyTraits = group
                .SelectMany(static function => function.DirectCalls)
                .Distinct()
                .Where(traits.ContainsKey)
                .ToDictionary(address => address, address => traits[address]);
            var traitIdentity = string.Join("\n", dependencyTraits.OrderBy(static pair => pair.Key).Select(pair =>
                $"{pair.Key:X8}:{pair.Value.Available}:{pair.Value.PreservesNonvolatileFprs}:{pair.Value.NonvolatileFprWriteMask:X8}:{pair.Value.WinnerSymbol}" +
                (pair.Value.WinnerSymbol is { } winner && bodySymbols.Contains(winner) ? ":body" : string.Empty)));
            var identity = string.Join("\n", group.Select(function => $"{function.Address:X8}:{function.SourceFingerprint}")) + "\n" + traitIdentity;
            var hash = ChecksumUtilities.Sha256Hex(Encoding.UTF8.GetBytes($"{partition}\n{identity}"));
            // Membership, not the transient scheduling position, is the shard
            // identity.  This lets an unchanged shard retain its source/object
            // cache identity when another shard becomes heavier or lighter.
            var path = Path.Combine(directory, $"shard_{hash[..24]}.cpp");
            var traitsPath = Path.Combine(directory, $"shard_{hash[..24]}_traits.h");
            var source = new StringBuilder();
            source.AppendLine("// Translator-owned content-addressed aggregate shard; do not edit.");
            source.AppendLine("#include \"guest_abi/guest_abi.h\"");
            // Quoted include resolves the sibling traits header on every toolchain and keeps
            // the shard text free of the emitting machine's absolute paths.
            source.AppendLine($"#include \"{Path.GetFileName(traitsPath)}\"");
            source.AppendLine("#define MKW_STATIC_TRANSLATED_CALL(Target, Entry, Context) do { ApplyRuntimeCallOptions(Target, Context); Entry(Context); } while (false)");
            // DispatchKnownTranslatedCpuTargetStatic's same-context arm for a callee that writes
            // nonvolatile FPRs, inlined at the call site: the guard saves and restores the same mask.
            source.AppendLine("#define MKW_STATIC_TRANSLATED_GUARDED_CALL(Target, Entry, Context, Mask) do { ApplyRuntimeCallOptions(Target, Context); PpcFixedNonvolatileFprGuard<Mask> mkw_static_fpr_guard(Context); Entry(Context); } while (false)");
            var entries = new List<ShardEntry>(group.Count);
            foreach (var function in group
                         .OrderBy(static function => function.Address)
                         .ThenBy(static function => function.Symbol, StringComparer.Ordinal))
            {
                var functionSource = RegistrationMarkerRegex().Replace(function.ReadSource(), string.Empty);
                functionSource = LowerStableDirectCalls(functionSource, traits, bodySymbols);
                RecordEntries(entries, function, functionSource);
                // Diagnostics only; the named file no longer exists on disk (sources live in the
                // bundle), so only the bare file name is kept, not the emitting machine's path.
                source.Append($"#line 1 \"{Escape(Path.GetFileName(function.SourcePath))}\"{Environment.NewLine}");
                CxxSource.AppendBlock(source, functionSource);
            }
            source.AppendLine("#undef MKW_STATIC_TRANSLATED_CALL");
            source.AppendLine("#undef MKW_STATIC_TRANSLATED_GUARDED_CALL");
            WriteIfChanged(traitsPath, BuildTraitsHeader(dependencyTraits, bodySymbols, traitsLabel));
            WriteIfChanged(path, source.ToString());
            emitted[index] = new ShardInfo(
                partition, path, hash, group.Sum(static function => function.CompileCostWeight), entries);
        }

        try
        {
            Parallel.For(0, groups.Count, parallelOptions, EmitShard);
        }
        catch (AggregateException ex) when (ex.InnerExceptions is [var failure])
        {
            // sources are only read here, so name the damaged one instead of the loop
            ExceptionDispatchInfo.Throw(failure);
        }

        var shards = new List<ShardInfo>(groups.Count);
        foreach (var shard in emitted)
        {
            if (shard is not null) shards.Add(shard);
        }
        return shards;
    }

    private static void RecordEntries(List<ShardEntry> entries, FunctionRecord function, string source)
    {
        entries.Add(new ShardEntry("function", function.Symbol));
        var alias = $"func_{function.Address:X8}";
        if (!function.Symbol.Equals(alias, StringComparison.OrdinalIgnoreCase) &&
            source.Contains(CxxLinearCodeGenerator.PublicFunctionDefinitionSignature(alias), StringComparison.Ordinal))
            entries.Add(new ShardEntry("alias", alias));

        if (source.Contains(CxxLinearCodeGenerator.GqrTemplate, StringComparison.Ordinal))
        {
            entries.Add(new ShardEntry("variant", function.Symbol + "_gqr_impl_true"));
            entries.Add(new ShardEntry("variant", function.Symbol + "_gqr_impl_false"));
        }
        if (!source.Contains(GeneratedMarkers.StateFreePrefix, StringComparison.Ordinal)) return;
        foreach (var line in source.AsSpan().EnumerateLines())
        {
            if (!line.StartsWith(GeneratedMarkers.StateFreePrefix, StringComparison.Ordinal)) continue;
            var variant = GeneratedMarkers.StateFreePattern().Match(line.ToString());
            if (!variant.Success || ParseHexUInt32(variant.Groups["address"].Value) != function.Address)
                throw new InvalidDataException($"Invalid state-free variant for '{function.Symbol}' in '{function.SourcePath}'.");
            entries.Add(new ShardEntry("variant", variant.Groups["symbol"].Value));
        }
    }

    private static string LowerStableDirectCalls(
        string source,
        IReadOnlyDictionary<uint, Trait> traits,
        IReadOnlySet<string> bodySymbols)
    {
        return DirectCallRegex().Replace(source, match =>
        {
            var address = ParseHexUInt32(match.Groups["address"].Value);
            if (!traits.TryGetValue(address, out var trait) ||
                !trait.Available ||
                // Only a measured mask is bound statically; a hand-written override's
                // all-ones "may write anything" mask keeps the generic call.
                (trait.NonvolatileFprWriteMask & ~0xFFFFC000u) != 0 ||
                trait.MustRemainDynamicallyDispatchable ||
                trait.WinnerSymbol is null ||
                trait.WinnerKind.Equals("native", StringComparison.OrdinalIgnoreCase))
            {
                return match.Value;
            }

            // The traits header declares the winner's body for exactly these symbols.
            var entry = bodySymbols.Contains(trait.WinnerSymbol)
                ? $"MKW_TRANSLATED_BODY({trait.WinnerSymbol})"
                : trait.WinnerSymbol;
            // A callee that writes nonvolatile FPRs keeps the FPR guard the generic
            // InvokeDirectCpu path would apply, with the same mask.
            var guardMask = trait.NonvolatileFprWriteMask;
            return guardMask != 0
                ? $"MKW_STATIC_TRANSLATED_GUARDED_CALL(0x{address:X8}u, {entry}, ctx, 0x{guardMask:X8}u)"
                : $"MKW_STATIC_TRANSLATED_CALL(0x{address:X8}u, {entry}, ctx)";
        });
    }

    private static IReadOnlyList<List<FunctionRecord>> PartitionWeightedSequential(IReadOnlyList<FunctionRecord> functions, int count)
    {
        var ordered = functions.OrderBy(static function => function.Address).ToArray();
        return PartitionWeightedIndices(ordered.Select(static function => function.CompileCostWeight).ToArray(), count)
            .Select(indices => indices.Select(index => ordered[index]).ToList())
            .ToArray();
    }

    internal static IReadOnlyList<IReadOnlyList<int>> PartitionWeightedIndices(
        IReadOnlyList<long> weights,
        int count)
    {
        if (count < 1 || count > weights.Count || weights.Any(static weight => weight <= 0))
            throw new ArgumentOutOfRangeException(nameof(count));
        var result = Enumerable.Range(0, count).Select(_ => new List<int>()).ToArray();
        long remainingWeight = weights.Sum();
        var nextFunction = 0;
        for (var shard = 0; shard < count; shard++)
        {
            var remainingBins = count - shard;
            long accumulated = 0;
            while (nextFunction < weights.Count)
            {
                var remainingFunctions = weights.Count - nextFunction;
                if (result[shard].Count != 0 && remainingFunctions == remainingBins - 1)
                    break;

                var weight = weights[nextFunction];
                var target = (remainingWeight + remainingBins - 1) / remainingBins;
                var without = Math.Abs(accumulated - target);
                var with = Math.Abs(checked(accumulated + weight) - target);
                if (result[shard].Count != 0 && without <= with)
                    break;

                result[shard].Add(nextFunction);
                accumulated = checked(accumulated + weight);
                nextFunction++;
            }

            remainingWeight -= accumulated;
        }

        if (nextFunction != weights.Count || result.Any(static group => group.Count == 0))
            throw new InvalidOperationException("Weighted shard partitioning failed to produce non-empty deterministic bins.");
        return result;
    }

    /// <summary>
    /// Assigns each function to the frozen slot whose start address is the greatest one at or below it
    /// (gaps join the range in front, addresses below the table join slot 0), ignoring compile cost
    /// weight so one function's size changing can never move another function to a different shard.
    /// </summary>
    private static IReadOnlyList<List<FunctionRecord>> PartitionFrozenBoundaries(
        IReadOnlyList<FunctionRecord> functions,
        ShardBoundaryTable boundaries)
    {
        var starts = boundaries.StartAddresses;
        var result = Enumerable.Range(0, starts.Count).Select(_ => new List<FunctionRecord>()).ToArray();
        foreach (var function in functions.OrderBy(static function => function.Address))
        {
            // Slot counts are in the tens, so an ascending scan is both the
            // cheapest and the most obviously deterministic lookup.
            var slot = 0;
            for (var index = 1; index < starts.Count; index++)
            {
                if (starts[index] > function.Address) break;
                slot = index;
            }
            result[slot].Add(function);
        }
        return result;
    }

    /// <summary>
    /// Reuses the recorded base_common boundary table if present, otherwise packs once and
    /// records the cut points chosen. Rebalancing is never automatic: deleting the table is the
    /// only way to move a frozen boundary, which renames every base_common shard.
    /// </summary>
    private static ShardBoundaryResolution? ResolveBaseCommonBoundaries(
        string outputRoot,
        IReadOnlyList<FunctionRecord> functions,
        int requestedShardCount)
    {
        if (functions.Count == 0) return null;
        var path = Path.Combine(outputRoot, BaseCommonShardMapFileName);
        var shardCount = Math.Min(requestedShardCount, functions.Count);
        // A different requested shard count is a topology change rather than
        // drift, so the recorded table is replaced instead of silently
        // overriding what the caller asked for.
        var existing = ReadShardBoundaryTable(path, shardCount);
        if (existing is not null && FitsFunctions(existing, functions))
        {
            // Content-gated, so an unchanged table keeps its modification time.
            WriteShardBoundaryTable(path, "base_common", existing);
            return new ShardBoundaryResolution(existing, path, Reused: true);
        }

        var packed = PartitionWeightedSequential(functions, shardCount);
        for (var index = 1; index < packed.Count; index++)
        {
            // Containment lookup requires consecutive bins to not share an address; fail loudly
            // rather than freeze a table that silently reshuffles membership later.
            if (packed[index - 1][^1].Address >= packed[index][0].Address)
            {
                throw new InvalidOperationException(
                    "Weighted shard partitioning produced overlapping address ranges; " +
                    "base_common boundaries cannot be frozen.");
            }
        }

        var table = new ShardBoundaryTable(packed.Select(static group => group[0].Address).ToArray());
        WriteShardBoundaryTable(path, "base_common", table);
        return new ShardBoundaryResolution(table, path, Reused: false);
    }

    // a table left behind by another game would pile most functions into its last shard. one huge function
    // can't be split, so a small new neighbour of it is no reason to throw the table away.
    private static bool FitsFunctions(ShardBoundaryTable table, IReadOnlyList<FunctionRecord> functions)
    {
        var average = functions.Sum(static function => function.CompileCostWeight) / table.StartAddresses.Count;
        return PartitionFrozenBoundaries(functions, table)
            .All(shard => shard.Count < 2 || shard.Sum(static function => function.CompileCostWeight) -
                shard.Max(static function => function.CompileCostWeight) <= 4 * average);
    }

    private static ShardBoundaryTable? ReadShardBoundaryTable(string path, int expectedShardCount)
    {
        if (!TrackedFs.FileExists(path)) return null;
        try
        {
            using var document = JsonDocument.Parse(TrackedFs.ReadAllText(path));
            var root = document.RootElement;
            if (root.ValueKind != JsonValueKind.Object ||
                !root.TryGetProperty("format", out var format) ||
                !string.Equals(format.GetString(), ShardBoundaryFormat, StringComparison.Ordinal) ||
                !root.TryGetProperty("formatVersion", out var version) ||
                version.GetInt32() != ShardBoundaryVersion ||
                !root.TryGetProperty("shardStartAddresses", out var starts) ||
                starts.ValueKind != JsonValueKind.Array)
            {
                return null;
            }

            var parsed = new List<uint>(starts.GetArrayLength());
            foreach (var element in starts.EnumerateArray())
            {
                var text = element.GetString();
                if (string.IsNullOrWhiteSpace(text)) return null;
                parsed.Add(ParseHexUInt32(text));
            }
            if (parsed.Count != expectedShardCount) return null;
            for (var index = 1; index < parsed.Count; index++)
            {
                if (parsed[index] <= parsed[index - 1]) return null;
            }
            return new ShardBoundaryTable(parsed);
        }
        catch (Exception ex) when (ex is JsonException or IOException or FormatException
                                       or OverflowException or InvalidOperationException)
        {
            // An unreadable or malformed table is treated as absent: the packer
            // re-derives the cut points and the file is rewritten in canonical
            // form. That costs one full rebuild, never a wrong build.
            return null;
        }
    }

    private static void WriteShardBoundaryTable(string path, string partition, ShardBoundaryTable table)
    {
        var starts = table.StartAddresses;
        var output = new StringBuilder();
        output.AppendLine("{");
        output.AppendLine($"  \"format\": \"{ShardBoundaryFormat}\",");
        output.AppendLine($"  \"formatVersion\": {ShardBoundaryVersion.ToString(CultureInfo.InvariantCulture)},");
        output.AppendLine($"  \"partition\": \"{Escape(partition)}\",");
        output.AppendLine($"  \"shardCount\": {starts.Count.ToString(CultureInfo.InvariantCulture)},");
        // Ascending, fixed-width, invariant hexadecimal: the file is byte-stable
        // for a given set of cut points regardless of host culture.
        output.AppendLine("  \"shardStartAddresses\": [");
        for (var index = 0; index < starts.Count; index++)
        {
            output.AppendLine($"    \"0x{starts[index]:X8}\"{(index == starts.Count - 1 ? "" : ",")}");
        }
        output.AppendLine("  ]");
        output.AppendLine("}");
        WriteIfChanged(path, output.ToString());
    }

    private static IReadOnlyList<List<FunctionRecord>> PartitionStableHash(IReadOnlyList<FunctionRecord> functions, int count)
    {
        var result = Enumerable.Range(0, count).Select(_ => new List<FunctionRecord>()).ToArray();
        foreach (var function in functions)
        {
            var mixed = function.Address ^ (function.Address >> 11) ^ (function.Address >> 19);
            result[(int)(mixed % (uint)count)].Add(function);
        }
        return result;
    }

    private static IReadOnlyList<TableInfo> WriteRegistrationShards(
        string outputRoot,
        string profile,
        IReadOnlyList<FunctionRecord> records,
        IReadOnlyDictionary<uint, Trait> traits,
        int requestedCount)
    {
        if (records.Count == 0) return [];
        var count = Math.Min(requestedCount, records.Count);
        var groups = PartitionStableHash(records, count);
        var directory = Path.Combine(outputRoot, $"{profile}_registration");
        TrackedFs.CreateDirectory(directory);
        var paths = new List<TableInfo>();
        for (var index = 0; index < count; index++)
        {
            var group = groups[index];
            if (group.Count == 0) continue;
            var identity = string.Join("\n", group.Select(record => $"{record.Address:X8}:{record.Symbol}:{record.SourceFingerprint}"));
            var hash = ChecksumUtilities.Sha256Hex(Encoding.UTF8.GetBytes($"{profile}\n{identity}"));
            var source = new StringBuilder();
            source.AppendLine("// Translator-owned bulk registration; do not edit.");
            source.AppendLine("#include \"guest_abi/guest_abi.h\"");
            source.AppendLine("#include <cstddef>");
            var groupBodySymbols = group
                .Where(static record => record.HasTranslatedBody)
                .Select(static record => record.Symbol)
                .ToHashSet(StringComparer.Ordinal);
            foreach (var symbol in group.Select(static record => record.Symbol).Distinct(StringComparer.Ordinal).Order(StringComparer.Ordinal))
            {
                source.AppendLine($"extern \"C\" void {symbol}(CpuContext* ctx);");
                if (groupBodySymbols.Contains(symbol))
                    source.AppendLine($"MKW_DECLARE_TRANSLATED_BODY({symbol});");
            }
            source.AppendLine("namespace {");
            source.AppendLine("const BulkTranslatedFunctionRecord kRecords[] = {");
            foreach (var record in group.OrderBy(static record => record.Address).ThenBy(static record => record.RegistrationKind, StringComparer.Ordinal))
            {
                var dynamic = traits.TryGetValue(record.Address, out var trait) && trait.MustRemainDynamicallyDispatchable;
                var kind = record.RegistrationKind == "mod" ? "FunctionKind::ModTranslated" : "FunctionKind::BaseTranslated";
                // Calls keep the public symbol; the body only names the function's host address.
                var body = record.HasTranslatedBody ? $", MKW_TRANSLATED_BODY_POINTER({record.Symbol})" : string.Empty;
                source.AppendLine(
                    $"    {{0x{record.Address:X8}u, \"{Escape(record.Name)}\", &{record.Symbol}, {kind}, {Bool(record.PreservesNonvolatileFprs)}, 0x{record.NonvolatileFprWriteMask:X8}u, {record.Priority}u, {record.ModuleId}ull, {Bool(dynamic)}{body}}},");
            }
            source.AppendLine("};");
            source.AppendLine("const BulkTranslatedFunctionRegistrar kRegistrar(kRecords, std::size(kRecords));");
            source.AppendLine("} // namespace");
            // the name follows the function bodies, which these records don't hold. an equal file keeps its
            // name, so it isn't compiled again.
            var content = source.ToString();
            var bytes = Encoding.UTF8.GetBytes(content);
            var path = TrackedFs.EnumerateOutputFiles(directory, $"registration_{index:D2}_*.cpp")
                .Order(StringComparer.Ordinal).FirstOrDefault(existing => FileOutput.ContentEquals(existing, bytes))
                ?? Path.Combine(directory, $"registration_{index:D2}_{hash[..16]}.cpp");
            WriteIfChanged(path, content);
            paths.Add(new TableInfo(path, "registration", group.Count));
        }
        return paths;
    }

    private static TableInfo WriteIndirectDispatchTable(
        string outputRoot,
        string profile,
        IReadOnlyDictionary<uint, Trait> traits,
        IReadOnlySet<string> bodySymbols,
        bool summaryOverflowClear)
    {
        var entries = traits
            .Where(static pair => pair.Value.Available &&
                                  pair.Value.WinnerSymbol is not null &&
                                  !pair.Value.WinnerKind.Equals("native", StringComparison.OrdinalIgnoreCase))
            .OrderBy(static pair => pair.Key)
            .ToArray();
        if (entries.Length == 0)
            throw new InvalidDataException($"Profile '{profile}' has no verified translated indirect dispatch entries.");

        var identity = string.Join("\n", entries.Select(pair =>
            $"{pair.Key:X8}:{pair.Value.WinnerSymbol}:{pair.Value.WinnerKind}:" +
            $"{pair.Value.PreservesNonvolatileFprs}:{pair.Value.NonvolatileFprWriteMask:X8}" +
            (bodySymbols.Contains(pair.Value.WinnerSymbol!) ? ":body" : string.Empty)));
        var hash = ChecksumUtilities.Sha256Hex(Encoding.UTF8.GetBytes($"guarded-v1\n{profile}\n{identity}"));
        var directory = Path.Combine(outputRoot, $"{profile}_dispatch");
        var path = Path.Combine(directory, $"indirect_dispatch_{hash[..16]}.cpp");
        var source = new StringBuilder();
        source.AppendLine("// Translator-owned immutable indirect dispatch table; do not edit.");
        source.AppendLine("#include \"guest_abi/guest_abi.h\"");
        source.AppendLine("#include <iterator>");
        foreach (var symbol in entries.Select(static pair => pair.Value.WinnerSymbol!)
                     .Distinct(StringComparer.Ordinal).Order(StringComparer.Ordinal))
        {
            source.AppendLine($"extern \"C\" void {symbol}(CpuContext* ctx);");
            if (bodySymbols.Contains(symbol)) source.AppendLine($"MKW_DECLARE_TRANSLATED_BODY({symbol});");
        }
        source.AppendLine("namespace {");
        source.AppendLine("const RawDispatchRecord kEntries[] = {");
        foreach (var (address, trait) in entries)
        {
            var mask = trait.PreservesNonvolatileFprs
                ? 0u
                : trait.NonvolatileFprWriteMask & 0xFFFFC000u;
            var hasBody = bodySymbols.Contains(trait.WinnerSymbol!);
            if (mask != 0 && hasBody)
            {
                source.AppendLine(
                    $"    MKW_GUARDED_INDIRECT_RECORD(0x{address:X8}u, {trait.WinnerSymbol}, 0x{mask:X8}u),");
                continue;
            }

            var body = hasBody
                ? $", MKW_TRANSLATED_BODY_POINTER({trait.WinnerSymbol})"
                : string.Empty;
            source.AppendLine(
                $"    {{0x{address:X8}u, &{trait.WinnerSymbol}, 0x{mask:X8}u, false{body}}},");
        }
        source.AppendLine("};");

        var entryIndices = entries
            .Select(static (pair, index) => (pair.Key, Index: index))
            .ToDictionary(static pair => pair.Key, static pair => pair.Index);
        var segments = entries
            .GroupBy(static pair => (byte)(pair.Key >> 24))
            .ToDictionary(static group => group.Key, static group => group.ToArray());
        foreach (var (segmentNumber, segmentEntries) in segments.OrderBy(static pair => pair.Key))
        {
            var firstPage = segmentEntries.Min(static pair => (pair.Key >> 12) & 0x0FFFu);
            var lastPage = segmentEntries.Max(static pair => (pair.Key >> 12) & 0x0FFFu);
            // One pass per segment: each page's lowest address and entry count. Rescanning the
            // whole segment for each of its up to 4096 pages cost hundreds of milliseconds.
            var pages = new Dictionary<uint, (uint FirstAddress, int Count)>();
            foreach (var (address, _) in segmentEntries)
            {
                var page = (address >> 12) & 0x0FFFu;
                pages[page] = pages.TryGetValue(page, out var known)
                    ? (Math.Min(known.FirstAddress, address), known.Count + 1)
                    : (address, 1);
            }
            source.AppendLine($"const StaticIndirectDispatchPage kPages_{segmentNumber:X2}[] = {{");
            for (var page = firstPage; page <= lastPage; ++page)
            {
                if (!pages.TryGetValue(page, out var pageEntries))
                {
                    source.AppendLine("    {0u, 0u, 0u},");
                    continue;
                }
                var firstEntry = entryIndices[pageEntries.FirstAddress];
                source.AppendLine($"    {{{firstEntry}u, {pageEntries.Count}u, 0u}},");
            }
            source.AppendLine("};");
        }

        source.AppendLine("const StaticIndirectDispatchSegment kSegments[256] = {");
        for (var segmentNumber = 0; segmentNumber < 256; ++segmentNumber)
        {
            if (!segments.TryGetValue((byte)segmentNumber, out var segmentEntries))
            {
                source.AppendLine("    {nullptr, 0u, 0u},");
                continue;
            }
            var firstPage = segmentEntries.Min(static pair => (pair.Key >> 12) & 0x0FFFu);
            var lastPage = segmentEntries.Max(static pair => (pair.Key >> 12) & 0x0FFFu);
            source.AppendLine(
                $"    {{kPages_{segmentNumber:X2}, 0x{firstPage:X3}u, {lastPage - firstPage + 1}u}},");
        }
        source.AppendLine("};");
        source.AppendLine(
            $"const StaticIndirectDispatchTable kTable{{\"{Escape(profile)}\", kSegments, kEntries, std::size(kEntries), {Bool(summaryOverflowClear)}}};");
        source.AppendLine("const StaticIndirectDispatchTableRegistrar kRegistrar(&kTable);");
        source.AppendLine("} // namespace");
        WriteIfChanged(path, source.ToString());
        return new TableInfo(path, "dispatch", entries.Length);
    }

    // the build finds everything it compiles or embeds in one folder.
    private static void CopyModData(string? cppDirectory, string outputRoot)
    {
        var source = string.IsNullOrWhiteSpace(cppDirectory) ? null : Path.Combine(cppDirectory, ModData.FileName);
        var target = Path.Combine(outputRoot, ModData.FileName);
        if (TrackedFs.FileExists(source))
            FileOutput.WriteBytesIfChanged(target, TrackedFs.ReadAllBytes(source!));
        else if (TrackedFs.OutputFileExists(target))
            TrackedFs.Delete(target);
    }

    private static void WriteFastgenManifest(
        string outputRoot,
        IReadOnlyList<ShardInfo> shards,
        IReadOnlyList<TableInfo> baseTables,
        IReadOnlyList<TableInfo> modTables,
        int dspCount)
    {
        var output = new StringBuilder("fastgen\t1\n");
        string Relative(string path) => Path.GetRelativePath(outputRoot, path).Replace('\\', '/');

        foreach (var shard in shards)
        {
            var scope = shard.Partition switch
            {
                "base_common" => "shared",
                "base_portable_sensitive" => "base",
                "retro_portable_sensitive" or "retro_mod" => "mod",
                _ => throw new InvalidDataException($"Unknown shard partition '{shard.Partition}'.")
            };
            var path = Relative(shard.Path);
            foreach (var entry in shard.Entries)
            {
                if (entry.Symbol.Length == 0 || entry.Symbol.AsSpan().IndexOfAny('\t', '\r', '\n') >= 0)
                    throw new InvalidDataException($"Invalid translated symbol in '{path}'.");
                output.Append(scope).Append('\t').Append(entry.Kind).Append('\t')
                    .Append(path).Append('\t').Append(entry.Symbol).Append('\n');
            }
        }

        void Tables(string scope, IReadOnlyList<TableInfo> tables)
        {
            foreach (var table in tables)
                output.Append(CultureInfo.InvariantCulture, $"{scope}\t{table.Kind}\t{Relative(table.Path)}\t{table.Count}\n");
        }
        Tables("base", baseTables);
        Tables("mod", modTables);
        const string dsp = "shared\tdsp\tdsp_programs.cpp\t";
        if (dspCount == 0) output.Append(dsp).Append("-\n");
        for (var index = 0; index < dspCount; ++index)
            output.Append(dsp).Append(index.ToString(CultureInfo.InvariantCulture)).Append('\n');
        WriteIfChanged(Path.Combine(outputRoot, "fastgen.tsv"), output.ToString());
    }

    private static void WriteCMakeManifest(
        string path,
        string outputRoot,
        int sharedBaseCount,
        int portableSharedBaseCount,
        int activeBaseCount,
        int modCount,
        int sensitiveTargetCount,
        int sensitiveCallerCount,
        IReadOnlyList<ShardInfo> shards,
        IReadOnlyList<string> baseRegistration,
        IReadOnlyList<string> rrRegistration)
    {
        var output = new StringBuilder();
        output.AppendLine("# Translator-owned stable shard graph; do not edit.");
        output.AppendLine($"set(MKW_TRANSLATED_SHARD_ROOT \"{CMakePath(outputRoot)}\")");
        output.AppendLine($"set(MKW_BASE_FUNCTION_COUNT {activeBaseCount})");
        output.AppendLine($"set(MKW_SHARED_BASE_FUNCTION_COUNT {sharedBaseCount})");
        output.AppendLine($"set(MKW_PORTABLE_SHARED_BASE_FUNCTION_COUNT {portableSharedBaseCount})");
        output.AppendLine($"set(MKW_PROFILE_SENSITIVE_TARGET_COUNT {sensitiveTargetCount})");
        output.AppendLine($"set(MKW_PROFILE_SENSITIVE_CALLER_COUNT {sensitiveCallerCount})");
        output.AppendLine($"set(MKW_RETRO_REWIND_FUNCTION_COUNT {modCount})");
        // Ninja seeds ready edges in manifest order.  Put longest predicted jobs
        // first (LPT) so a large shard cannot become a serial tail.
        IEnumerable<string> Scheduled(string partition) => shards
            .Where(shard => shard.Partition == partition)
            .OrderByDescending(static shard => shard.CompileCostWeight)
            .ThenBy(static shard => shard.Fingerprint, StringComparer.Ordinal)
            .Select(static shard => shard.Path);
        AppendCMakeList(output, "MKW_BASE_COMMON_SHARDS", Scheduled("base_common"), preserveOrder: true);
        AppendCMakeList(output, "MKW_BASE_PORTABLE_SENSITIVE_SHARDS", Scheduled("base_portable_sensitive"), preserveOrder: true);
        AppendCMakeList(output, "MKW_RETRO_PORTABLE_SENSITIVE_SHARDS", Scheduled("retro_portable_sensitive"), preserveOrder: true);
        AppendCMakeList(output, "MKW_RETRO_MOD_SHARDS", Scheduled("retro_mod"), preserveOrder: true);
        AppendCMakeList(output, "MKW_BASE_REGISTRATION_SOURCES", baseRegistration);
        AppendCMakeList(output, "MKW_RETRO_REGISTRATION_SOURCES", rrRegistration);
        output.AppendLine($"set(MKW_HAVE_RETRO_REWIND_SHARDS {(modCount > 0 ? "ON" : "OFF")})");
        WriteIfChanged(path, output.ToString());
    }

    private static void AppendCMakeList(
        StringBuilder output,
        string name,
        IEnumerable<string> values,
        bool preserveOrder = false)
    {
        output.AppendLine($"set({name}");
        var ordered = preserveOrder ? values : values.Order(StringComparer.OrdinalIgnoreCase);
        foreach (var value in ordered) output.AppendLine($"  \"{CMakePath(value)}\"");
        output.AppendLine(")");
    }

    private static void PruneStaleShardSources(
        string outputRoot,
        IReadOnlyList<ShardInfo> shards,
        IReadOnlyList<string> baseRegistration,
        IReadOnlyList<string> rrRegistration)
    {
        var keep = shards.Select(static shard => Path.GetFullPath(shard.Path))
            .Concat(shards.Select(static shard => Path.Combine(
                Path.GetDirectoryName(shard.Path)!,
                Path.GetFileNameWithoutExtension(shard.Path) + "_traits.h")))
            .Concat(baseRegistration)
            .Concat(rrRegistration)
            .Select(Path.GetFullPath)
            .ToHashSet(StringComparer.OrdinalIgnoreCase);
        foreach (var directory in TrackedFs.EnumerateOutputDirectories(outputRoot))
        {
            foreach (var file in TrackedFs.EnumerateOutputFiles(directory, "*.*", SearchOption.AllDirectories)
                         .Where(static file => file.EndsWith(".cpp", StringComparison.OrdinalIgnoreCase) ||
                                               file.EndsWith(".h", StringComparison.OrdinalIgnoreCase)))
            {
                if (!keep.Contains(Path.GetFullPath(file))) TrackedFs.Delete(file);
            }
        }
    }

    // Aggregate shards total hundreds of megabytes; the unchanged-check streams the
    // live file instead of decoding all of it into a string just to throw it away.
    private static void WriteIfChanged(string path, string content) =>
        FileOutput.WriteTextIfChanged(path, content);

    private static string Bool(bool value) => value ? "true" : "false";
    private static string CMakePath(string value) => Path.GetFullPath(value).Replace('\\', '/').Replace("\"", "\\\"");
    private static string Escape(string value) => value.Replace("\\", "\\\\").Replace("\"", "\\\"");
    private static uint ParseHexUInt32(string value) => GuestTargetParser.ParseHexAddress(value);

    private static Regex BaseRegistrationRegex() => GeneratedMarkers.BaseRegistrationPattern();

    private static Regex ModRegistrationRegex() => GeneratedMarkers.ModRegistrationPattern();

    private static Regex RegistrationMarkerRegex() => GeneratedMarkers.RegistrationLinePattern();

    [GeneratedRegex(@"InvokeDirectCpu<0x(?<address>[0-9A-Fa-f]{8})u>\s*\(\s*ctx\s*\)")]
    private static partial Regex DirectCallRegex();

}
