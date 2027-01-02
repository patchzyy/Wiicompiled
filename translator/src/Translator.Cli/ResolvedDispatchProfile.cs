using System.Globalization;
using System.Text.RegularExpressions;
using Translator.Core;
using Translator.Core.Build;
using Translator.Core.IO;
using Translator.Core.Mods;

internal sealed record ResolvedDispatchEntry(
    uint Address,
    string Symbol,
    string Name,
    string Kind,
    uint Priority,
    bool DirectCallAvailable,
    uint GprReadMask,
    uint GprWriteMask,
    uint GprClobberMask,
    uint GprReturnMask,
    uint FprReadMask,
    uint FprWriteMask,
    uint FprReturnMask,
    byte CrReadMask,
    byte CrWriteMask,
    bool ReadsXer,
    bool WritesXer,
    bool IsFullSynchronizationFence,
    bool PreservesNonvolatileFprs,
    uint NonvolatileFprWriteMask,
    bool MustRemainDynamicallyDispatchable,
    string SourceFile);

/// <summary>Writes which code runs at every address once the game, the mod and the runtime are put together.</summary>
internal static class ResolvedDispatchProfile
{
    public static void Write(
        GameInputs game,
        BaseMetadataCache baseMetadata,
        string outDir,
        string baseFunctionsDir,
        string baseFunctionsManifest,
        string baseTranslationOutputMetadataPath,
        string modCppDir,
        string runtimeSourceDir,
        string publishedOutDir)
    {
        var candidates = new List<ResolvedDispatchEntry>();
        // The per-function sources carry their registration facts as a
        // RECOMP_REGISTRATION marker comment (see CxxLinearCodeGenerator); nothing
        // registers per function at compile time any more.
        var baseRegistration = GeneratedMarkers.BaseRegistrationPattern();
        var modRegistration = GeneratedMarkers.ModRegistrationPattern();
        var guestAbiMetadata = GeneratedMarkers.GuestAbiPattern();

        IEnumerable<string> BaseFiles()
        {
            if (TrackedFs.FileExists(baseFunctionsManifest))
            {
                return TrackedFs.ReadLines(baseFunctionsManifest)
                    .Where(line => !string.IsNullOrWhiteSpace(line))
                    .Select(line => Path.IsPathRooted(line) ? line : Path.Combine(baseFunctionsDir, Path.GetFileName(line)));
            }
            return TrackedFs.EnumerateFiles(baseFunctionsDir, "*.cpp", SearchOption.AllDirectories);
        }

        static IEnumerable<(string File, string Text)> ReadFiles(IEnumerable<string> files)
        {
            foreach (var file in files)
                if (TrackedFs.FileExists(file)) yield return (file, TrackedFs.ReadAllText(file));
        }

        IEnumerable<(string File, string Text)> BaseSources()
        {
            var metadataPath = baseTranslationOutputMetadataPath;
            if (TrackedFs.FileExists(metadataPath))
            {
                var metadata = baseMetadata.Read(metadataPath);
                if (!string.IsNullOrWhiteSpace(metadata.SourceBundlePath))
                {
                    var bundlePath = Path.IsPathRooted(metadata.SourceBundlePath)
                        ? metadata.SourceBundlePath
                        : Path.Combine(Path.GetDirectoryName(metadataPath)!, metadata.SourceBundlePath);
                    using var bundle = TranslationSourceReader.Open(bundlePath);
                    foreach (var source in bundle.Sources)
                        yield return (Path.Combine(baseFunctionsDir, source.VirtualPath), bundle.Read(source));
                    yield break;
                }
            }
            foreach (var file in ReadFiles(BaseFiles())) yield return file;
        }

        IEnumerable<(string File, string Text)> ModSources()
        {
            var bundlePath = Path.Combine(Path.GetDirectoryName(modCppDir)!, "translated_sources.bin");
            if (TrackedFs.FileExists(bundlePath))
            {
                using var bundle = TranslationSourceReader.Open(bundlePath);
                foreach (var source in bundle.Sources)
                    yield return (Path.Combine(modCppDir, source.VirtualPath), bundle.Read(source));
                yield break;
            }
            foreach (var file in ReadFiles(TrackedFs.EnumerateFiles(modCppDir, "*.cpp", SearchOption.AllDirectories)))
                yield return file;
        }

        void ReadTranslated(
            IEnumerable<(string File, string Text)> sources,
            Regex regex,
            string kind,
            uint defaultPriority,
            Func<string, string>? sourceFileMapper = null)
        {
            foreach (var (file, text) in sources)
            {
                var abi = guestAbiMetadata.Match(text);
                uint AbiHex(string group, uint fallback = uint.MaxValue) => abi.Success
                    ? uint.Parse(abi.Groups[group].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture)
                    : fallback;
                foreach (Match match in regex.Matches(text))
                {
                    var address = GuestTargetParser.ParseHexAddress(match.Groups["address"].Value);
                    var publicSymbol = match.Groups["symbol"].Value;
                    var symbol = publicSymbol;
                    var nameGroup = match.Groups["name"];
                    var priorityGroup = match.Groups["priority"];
                    var priority = priorityGroup.Success
                        ? uint.Parse(priorityGroup.Value, CultureInfo.InvariantCulture)
                        : defaultPriority;
                    var preserves = bool.Parse(match.Groups["preserves"].Value);
                    var fprMask = GuestTargetParser.ParseHexAddress(match.Groups["mask"].Value);
                    candidates.Add(new ResolvedDispatchEntry(
                        address, symbol, nameGroup.Success ? nameGroup.Value : publicSymbol, kind, priority,
                        true, AbiHex("gr"), AbiHex("gw"), AbiHex("gw"), AbiHex("gret", 0),
                        AbiHex("fr"), AbiHex("fw"), AbiHex("fret", 0),
                        (byte)AbiHex("crr", byte.MaxValue), (byte)AbiHex("crw", byte.MaxValue),
                        !abi.Success || abi.Groups["xr"].Value == "1",
                        !abi.Success || abi.Groups["xw"].Value == "1",
                        !abi.Success || abi.Groups["fence"].Value == "1",
                        preserves, fprMask, true, sourceFileMapper?.Invoke(file) ?? Path.GetFullPath(file)));
                }
            }
        }

        // Every fact the base half of this profile needs - entry point, registration
        // symbol, non-volatile FPR facts and the guest ABI marker - is already in the
        // translator-owned output metadata. Re-reading and regex-scanning ~200 MiB of
        // generated C++ to recover them was pure duplicated work. The bundle scan
        // stays as the fallback for metadata written before build facts existed.
        void ReadBaseTranslated()
        {
            BaseTranslationOutputMetadata? metadata = null;
            if (TrackedFs.FileExists(baseTranslationOutputMetadataPath))
            {
                metadata = baseMetadata.Read(baseTranslationOutputMetadataPath);
            }
            if (metadata is null || metadata.Functions.Any(static function => function.Build is null))
            {
                ReadTranslated(BaseSources(), baseRegistration, "base", 0);
                return;
            }

            foreach (var function in metadata.Functions)
            {
                var build = function.Build!;
                // The marker text is identical to the `// RECOMP_GUEST_ABI ...` line
                // the emitter writes into the source, so the same pattern and the
                // same missing-metadata fallbacks apply.
                var abi = guestAbiMetadata.Match(build.GuestAbiComment ?? string.Empty);
                uint AbiHex(string group, uint fallback = uint.MaxValue) => abi.Success
                    ? uint.Parse(abi.Groups[group].Value, NumberStyles.HexNumber, CultureInfo.InvariantCulture)
                    : fallback;
                candidates.Add(new ResolvedDispatchEntry(
                    function.EntryPoint, build.Symbol, build.Symbol, "base", 0,
                    true, AbiHex("gr"), AbiHex("gw"), AbiHex("gw"), AbiHex("gret", 0),
                    AbiHex("fr"), AbiHex("fw"), AbiHex("fret", 0),
                    (byte)AbiHex("crr", byte.MaxValue), (byte)AbiHex("crw", byte.MaxValue),
                    !abi.Success || abi.Groups["xr"].Value == "1",
                    !abi.Success || abi.Groups["xw"].Value == "1",
                    !abi.Success || abi.Groups["fence"].Value == "1",
                    build.PreservesNonvolatileFprs, build.NonvolatileFprWriteMask, true,
                    Path.GetFullPath(Path.Combine(baseFunctionsDir, function.RelativePath))));
            }
        }

        ReadBaseTranslated();
        ReadTranslated(
            ModSources(),
            modRegistration,
            "rr",
            100,
            file => Path.GetFullPath(Path.Combine(
                publishedOutDir,
                "cpp",
                Path.GetRelativePath(modCppDir, file))));

        void AddNative(uint address, string symbol, string sourceFile)
        {
            candidates.Add(new ResolvedDispatchEntry(
                address,
                symbol,
                symbol,
                "native", 10000, false,
                0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000018u,
                0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000002u,
                byte.MaxValue, byte.MaxValue, true, true, true,
                false, 0xFFFFC000u, true, Path.GetFullPath(sourceFile)));
        }

        foreach (var registration in game.NativeIndex.Value.Registrations
                     .Where(static registration => !registration.IsTranslatedOverride))
        {
            AddNative(
                registration.Address,
                registration.Symbol,
                Path.Combine(runtimeSourceDir, registration.SourceFile));
        }

        var indirectTargets = new FunctionStartProbe(game).CollectDataSectionFunctionPointerTargets();
        candidates = candidates
            .Select(entry => entry with
            {
                MustRemainDynamicallyDispatchable = entry.Kind == "native" ||
                                                    entry.Address >= 0x81700000u ||
                                                    indirectTargets.Contains(entry.Address)
            })
            .ToList();

        static int KindRank(string kind) => kind switch { "native" => 2, "rr" => 1, _ => 0 };
        var groups = candidates.GroupBy(entry => entry.Address).ToArray();
        var resolved = groups
            .Select(group => group
                .OrderByDescending(entry => entry.Priority)
                .ThenByDescending(entry => KindRank(entry.Kind))
                .First())
            .OrderBy(entry => entry.Address)
            .ToArray();

        // A native registration always outranks a mod overlay at the same address, deliberately for
        // functions the runtime must own (hardware, the strap scene). But when the mod's whole point
        // is replacing that function, e.g. Retro Rewind's DVDOpen override at 0x8015E2BC, the overlay
        // is silently dropped. Name every such address so the tradeoff is a choice, not an accident.
        // Wrapper natives still run the overlay, and replacement natives already made that choice.
        var nativesKeepingModOverlayDecision = game.NativeIndex.Value.Registrations
            .Where(static registration => registration.ModOverlay != NativeModOverlay.Unspecified)
            .Select(static registration => (registration.Address, registration.Symbol))
            .ToHashSet();
        var nativeOverriddenModPatches = groups
            .Where(group =>
            {
                var winner = group.OrderByDescending(entry => entry.Priority)
                    .ThenByDescending(entry => KindRank(entry.Kind))
                    .First();
                return group.Any(entry => entry.Kind == "rr") &&
                       winner.Kind == "native" &&
                       !nativesKeepingModOverlayDecision.Contains((winner.Address, winner.Symbol));
            })
            .Select(group => new
            {
                Address = group.Key,
                Native = group.First(entry => entry.Kind == "native").Symbol,
                NativeSource = group.First(entry => entry.Kind == "native").SourceFile,
                Mod = group.First(entry => entry.Kind == "rr").Name
            })
            .OrderBy(entry => entry.Address)
            .ToArray();

        foreach (var collision in nativeOverriddenModPatches)
        {
            Console.WriteLine(
                $"[translator] WARNING: mod overlay for 0x{collision.Address:X8} ({collision.Mod}) is " +
                $"overridden by native {collision.Native} ({collision.NativeSource}); the mod's patch " +
                "at that address will not run.");
        }
        if (nativeOverriddenModPatches.Length != 0)
        {
            Console.WriteLine(
                $"[translator] {nativeOverriddenModPatches.Length} mod overlay(s) lost to native registrations; " +
                "see resolved_dispatch_profile.json -> NativeOverriddenModPatches.");
        }

        JsonOutput.WriteIfChanged(
            Path.Combine(outDir, "resolved_dispatch_profile.json"),
            new
            {
                Format = "mkwii-resolved-dispatch-profile",
                FormatVersion = 1,
                NativeOverriddenModPatches = nativeOverriddenModPatches,
                Entries = resolved
            },
            JsonOutput.Indented);

        Console.WriteLine($"[translator] resolved dispatch profile: {resolved.Length:N0} winning address(es)");
    }
}
