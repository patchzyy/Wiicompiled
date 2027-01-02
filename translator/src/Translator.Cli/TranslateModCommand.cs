using System.Security.Cryptography;
using System.Text.Json;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Kamek;

/// <summary>Translates the Kamek module of a mod and its patches, on top of a finished base translation.</summary>
internal sealed class TranslateModCommand(CommandContext context, GameInputs game)
{
    public int Run()
    {
        var outDir = context.OptionValues.GetValueOrDefault("--out") ?? context.Profile?.Output;
        if (string.IsNullOrWhiteSpace(outDir))
        {
            return Translate(null, null);
        }

        var publishedOutput = Path.GetFullPath(outDir);
        var result = TransactionalDirectoryOutput.GenerateAndPublish(
            publishedOutput,
            stagingDirectory => Translate(stagingDirectory, publishedOutput),
            (stagingDirectory, exitCode) => PreserveFailureDiagnostics(
                stagingDirectory,
                publishedOutput,
                exitCode));
        foreach (var warning in result.Warnings)
        {
            Console.Error.WriteLine($"[translator] Warning: {warning}");
        }
        if (result.Publication is { } publication)
        {
            Console.WriteLine(
                $"[translator] published mod output: {publication.AddedFiles:N0} added, " +
                $"{publication.UpdatedFiles:N0} updated, {publication.RemovedFiles:N0} removed, " +
                $"{publication.UnchangedFiles:N0} unchanged");
        }
        return result.ExitCode;
    }

    private static void PreserveFailureDiagnostics(string stagingDirectory, string publishedOutput, int exitCode)
    {
        var diagnosticsDirectory = publishedOutput + ".failed";
        if (TrackedFs.DirectoryExists(diagnosticsDirectory))
        {
            TrackedFs.DeleteDirectory(diagnosticsDirectory, recursive: true);
        }
        TrackedFs.CreateDirectory(diagnosticsDirectory);

        var copied = 0;
        foreach (var source in TrackedFs.EnumerateFiles(stagingDirectory, "*", SearchOption.TopDirectoryOnly)
                     .Where(path => path.EndsWith(".txt", StringComparison.OrdinalIgnoreCase) ||
                                    path.EndsWith(".json", StringComparison.OrdinalIgnoreCase)))
        {
            TrackedFs.Copy(source, Path.Combine(diagnosticsDirectory, Path.GetFileName(source)), overwrite: true);
            copied++;
        }
        TrackedFs.WriteAllText(
            Path.Combine(diagnosticsDirectory, "failure.txt"),
            $"translate-mod exited with code {exitCode}. Preserved {copied} top-level diagnostic file(s).{Environment.NewLine}");
        // the last line of the error output stays the reason
        Console.WriteLine($"[translator] Preserved failure diagnostics: {diagnosticsDirectory}");
    }

    private static int ReportModFailures(string outDir, IReadOnlyList<string> failures)
    {
        TrackedFs.WriteAllText(
            Path.Combine(outDir, "translation_failures.txt"),
            string.Concat(failures.Select(failure => failure + Environment.NewLine)));
        foreach (var failure in failures) Console.Error.WriteLine($"[translator]   {failure}");
        Console.Error.WriteLine(failures.Count == 1
            ? $"translate-mod failed: {failures[0]}"
            : $"translate-mod failed: {failures.Count:N0} problems, the first is {failures[0]}");
        return 3;
    }

    /// <param name="publishedOutput">The folder the output ends up in, when the override is a temporary one.</param>
    private int Translate(string? outputDirectoryOverride, string? publishedOutput)
    {
        // Wall-clock accounting mirroring the phases of the base translation.
        var phases = new PhaseLog("mod phase", DateTime.Now);
        var baseMetadata = new BaseMetadataCache();

        var codePul = context.OptionValues.GetValueOrDefault("--code-pul") ?? context.Profile?.CodePul;
        var baseManifestPath = context.OptionValues.GetValueOrDefault("--base-manifest");
        var outDir = outputDirectoryOverride ?? context.OptionValues.GetValueOrDefault("--out") ?? context.Profile?.Output;
        if (string.IsNullOrWhiteSpace(codePul) ||
            string.IsNullOrWhiteSpace(baseManifestPath) ||
            string.IsNullOrWhiteSpace(outDir))
        {
            CommandHelp.WriteUsage(Console.Error, new[] { "translate-mod" });
            return 1;
        }

        var modRoot = context.OptionValues.GetValueOrDefault("--mod-root") ?? context.Profile?.ModRoot;
        var baseTranslationOutputMetadataPath = context.OptionValues.GetValueOrDefault("--base-translation-output-metadata")
            ?? Path.Combine(context.Root, "generated", "base_translation_output.json");
        // The base code is specialized on its whole-program GQR invariants, so every mod write to an
        // invariant register is held to them too (a runtime check stops the program before a
        // breaking value lands). Without base metadata the base's choice is unknown; GQR0 == 0 is then
        // enforced anyway, since stopping is safe where a silent miscompute is not.
        IReadOnlyDictionary<string, uint> modGqrInvariants = TrackedFs.FileExists(baseTranslationOutputMetadataPath)
            ? baseMetadata.Read(baseTranslationOutputMetadataPath).GqrInvariants ??
              new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase)
            : new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase) { ["gqr0"] = 0u };
        var modSummaryOverflowClear = TrackedFs.FileExists(baseTranslationOutputMetadataPath) &&
                                      baseMetadata.Read(baseTranslationOutputMetadataPath).SummaryOverflowClear;
        if (modGqrInvariants.Count != 0)
        {
            Console.WriteLine(
                "[translator] Enforcing base GQR invariants on mod code: " +
                string.Join(", ", modGqrInvariants.Select(static pair => $"{pair.Key} == 0x{pair.Value:X8}")) + ".");
        }
        // The base translation bakes mod-safety decisions (leaf-inlining blocks, residency fences)
        // around the patch set it knew about; a base tree that never saw this Code.pul can splice
        // mod-patched callee bodies inline, silently running vanilla code where the mod's hooks must
        // win (this shipped once as a character-select LinkList.h:573 panic).
        if (TrackedFs.FileExists(baseTranslationOutputMetadataPath) && TrackedFs.FileExists(codePul))
        {
            var guardedBaseMetadata = baseMetadata.Read(baseTranslationOutputMetadataPath);
            var codePulSha256 = ChecksumUtilities.Sha256HexOfFile(codePul);
            var baseKnowsThisPul = guardedBaseMetadata.ModPatchAwareness is { } awareness &&
                awareness.Any(entry => string.Equals(entry.CodePulSha256, codePulSha256, StringComparison.OrdinalIgnoreCase));
            // A different Code.pul is not automatically a different base translation. The decisions the
            // stamp above protects are made from the patched addresses alone, so a pul that patches the
            // same translated functions produces the same base tree - and the awareness record beside
            // the metadata is what proves that, address by address.
            if (!baseKnowsThisPul && context.Profile is not null)
            {
                var awarenessDetail = BaseTranslationModAwarenessFile.TryRead(Path.Combine(
                    Path.GetDirectoryName(Path.GetFullPath(baseTranslationOutputMetadataPath))!,
                    BaseTranslationModAwareness.FileName));
                if (awarenessDetail is not null &&
                    awarenessDetail.TranslatedFunctionCount == guardedBaseMetadata.Functions.Count)
                {
                    if (awarenessDetail.CoversCodePul(context.Profile.Name, codePul, out var mismatch))
                    {
                        Console.WriteLine(
                            "[translator] The base translation predates this Code.pul but patches the same " +
                            "translated functions, so its mod-safety decisions still hold.");
                        baseKnowsThisPul = true;
                    }
                    else
                    {
                        Console.Error.WriteLine(
                            $"[translator] The base translation cannot be reused for this Code.pul: {mismatch}.");
                    }
                }
            }
            if (!baseKnowsThisPul)
            {
                Console.Error.WriteLine(
                    $"[translator] The base translation ({baseTranslationOutputMetadataPath}) was produced without " +
                    $"awareness of this mod's Code.pul (sha256 {codePulSha256}). Its leaf-inlining and residency " +
                    "decisions may bypass the mod's patches, which silently breaks the modded product. " +
                    "Retranslate the base with this mod's Code.pul present (it is picked up automatically from " +
                    "every project profile), then re-run translate-mod.");
                return 1;
            }
        }
        else if (!TrackedFs.FileExists(baseTranslationOutputMetadataPath))
        {
            Console.Error.WriteLine(
                $"[translator] Warning: no base translation output metadata at {baseTranslationOutputMetadataPath}; " +
                "cannot verify the base translation is aware of this mod's patch set.");
        }
        var skipRetroWfc = context.EnabledFlags.Contains("--skip-retro-wfc");
        var explicitRetroWfcPayloadSpec = context.OptionValues.GetValueOrDefault("--retro-wfc-payload");
        var retroWfcPayloadSpec = skipRetroWfc
            ? null
            : explicitRetroWfcPayloadSpec ?? context.Profile?.RetroWfcPayload;
        var requestedRetroWfc = !string.IsNullOrWhiteSpace(retroWfcPayloadSpec);
        if (requestedRetroWfc && context.Profile?.RetroWfcPayload is null)
        {
            Console.Error.WriteLine("[translator] Retro WFC lowering is project-specific and requires a profile with retro_wfc: true.");
            return 1;
        }
        var modName = context.OptionValues.GetValueOrDefault("--mod-name")
            ?? (!string.IsNullOrWhiteSpace(modRoot) ? Path.GetFileName(Path.GetFullPath(modRoot)) : "Pulsar Mod");
        var region = context.OptionValues.GetValueOrDefault("--region") ?? context.Project?.Identity.Region ?? "P";
        if (context.Project?.Identity.Region is { } projectRegion &&
            !string.Equals(region, projectRegion, StringComparison.OrdinalIgnoreCase))
        {
            Console.Error.WriteLine($"[translator] --region {region} does not match the project's region {projectRegion}.");
            return 1;
        }
        var moduleGuestBase = context.OptionValues.GetValueOrDefault("--module-guest-base") is { } moduleBaseText
            ? CommandLineOptions.ParseAddress(moduleBaseText)
            : MemoryLayout.RamBase + (uint)MemoryLayout.RamSize;
        var moduleLinkBaseText = context.OptionValues.GetValueOrDefault("--module-link-base");
        var moduleLinkBase = moduleLinkBaseText is not null
            ? CommandLineOptions.ParseAddress(moduleLinkBaseText)
            : context.Profile is null ? moduleGuestBase : RetroRewindRegionPatches.ModuleLinkBase(BootRegisters.Read(game.Dol.Value).StackTop);
        TrackedFs.CreateDirectory(outDir);

        var pul = KamekPulFile.Load(codePul);
        var selected = pul.SelectRegion(region);
        // The server validates the hash of the unmodified chunk.
        var sourceKamekCodeSha1 = SHA1.HashData(selected.CodeBlob);
        if (string.Equals(context.Profile?.Name, "retro-rewind", StringComparison.OrdinalIgnoreCase))
        {
            var esrb = RetroRewindRegionPatches.ApplyUsEsrbSkip(selected, context.Project?.Identity.GameId, game.Image.Value);
            if (!ReferenceEquals(esrb, selected))
                Console.WriteLine("[translator] Applied Retro Rewind's NTSC-U ESRB skip statically at 0x80604094.");
            selected = esrb;
        }
        if (requestedRetroWfc && context.Profile?.RetroWfcPayload is not null)
        {
            const string hook = RetroWfcBootstrapSuppressor.HookedFunction;
            if (context.FunctionMap?.AddressesOf(hook) is not [var legacyBootstrapHook])
                throw new InvalidDataException($"Retro WFC needs one address for {hook} in MAP.txt.");
            selected = RetroWfcBootstrapSuppressor.Suppress(selected, legacyBootstrapHook);
            Console.WriteLine(
                $"[translator] Suppressed legacy Retro WFC payload bootstrap hook at 0x{legacyBootstrapHook:X8}; " +
                "the shared payload is initialized statically.");
        }
        var baseManifest = JsonSerializer.Deserialize<BaseManifest>(TrackedFs.ReadAllText(baseManifestPath))
            ?? throw new InvalidDataException($"Failed to parse base manifest: {baseManifestPath}");
        RetroWfcContractLoweringPlan? retroWfcLoweringPlan = null;
        RetroWfcPayloadLoadResult? retroWfcPayload = null;

        if (!string.IsNullOrWhiteSpace(retroWfcPayloadSpec))
        {
            byte[] payloadImage;
            try
            {
                payloadImage = ModInputDownload.Load(context, retroWfcPayloadSpec, outDir, "retro_wfc_payload.bin", publishedOutput);
                TrackedFs.WriteAllBytes(Path.Combine(outDir, "retro_wfc_payload.bin"), payloadImage);
            }
            catch (Exception ex) when (ex is IOException or System.Net.Http.HttpRequestException or UnauthorizedAccessException)
            {
                Console.Error.WriteLine($"Failed to read Retro WFC payload '{retroWfcPayloadSpec}': {ex.Message}");
                return 1;
            }

            var helperModuleOffset = AlignUp(checked(selected.CodeSize + selected.BssSize), 0x20u);
            try
            {
                retroWfcPayload = RetroWfcPayload.Parse(
                    payloadImage,
                    baseManifest,
                    moduleGuestBase,
                    helperModuleOffset,
                    retroWfcPayloadSpec);
            }
            catch (InvalidDataException ex)
            {
                Console.Error.WriteLine($"Failed to parse Retro WFC payload '{retroWfcPayloadSpec}': {ex.Message}");
                return 2;
            }

            retroWfcLoweringPlan = retroWfcPayload.LoweringPlan;
            Console.WriteLine($"[translator] Retro WFC shared payload validated: {retroWfcLoweringPlan.StaticBytePatches.Count:N0} static byte patch(es), {retroWfcLoweringPlan.ExecutableHooks.Count:N0} executable hook(s), {retroWfcLoweringPlan.StaticPointers.Count:N0} static pointer(s).");
        }

        var relFileSize = context.Project is not null && game.Rels.Value is [var rel] ? rel.Module.FileSize : 0u;
        var patchPlan = KamekPatchPlanner.Build(selected, baseManifest, moduleGuestBase, relFileSize);
        var continuationPlan = ContinuationPlanner.Build(selected, baseManifest, moduleGuestBase);

        if (patchPlan.Unsupported.Any())
        {
            Console.Error.WriteLine("[translator] translate-mod failed: Code.pul has unsupported commands.");
            Console.Error.WriteLine(patchPlan.BuildTextReport("Code.pul patch classification"));
            return 2;
        }

        var droppedReservedWrites = patchPlan.DroppedReservedRegionWrites.Count();
        if (droppedReservedWrites > 0)
        {
            Console.WriteLine(
                $"[translator] Dropped {droppedReservedWrites} Code.pul write(s) to the WFC codehandler probe word " +
                "(0x80001920); the recomp keeps it clean so the WFC anticheat probe reads an untouched console.");
        }

        var baseManifestDirectory = Path.GetDirectoryName(Path.GetFullPath(baseManifestPath))!;

        var retroWfcOverlayStaticBytePatches = retroWfcLoweringPlan?.StaticBytePatches
            .Where(p => string.Equals(p.LoweringKind, "overlayBytePatch", StringComparison.Ordinal))
            .ToList();
        var retroWfcResolvedExecutableHooks = retroWfcLoweringPlan?.ExecutableHooks
            .Where(h => h.TargetAddress.HasValue)
            .ToList();
        var additionalModuleImage = retroWfcPayload?.RelocatedImage;
        uint? additionalModuleImageOffset = retroWfcPayload?.Summary.HelperModuleOffset;
        var overlayBuild = OverlayFunctionBuilder.BuildAndWrite(
            selected,
            baseManifest,
            patchPlan,
            baseManifestDirectory,
            outDir,
            additionalModuleImage: additionalModuleImage,
            additionalModuleImageOffset: additionalModuleImageOffset,
            retroWfcStaticBytePatches: retroWfcOverlayStaticBytePatches,
            retroWfcExecutableHooks: retroWfcResolvedExecutableHooks);

        if (retroWfcLoweringPlan is not null)
        {
            var overlayStaticBytePatchCount = retroWfcOverlayStaticBytePatches?.Count ?? 0;
            var staticBytePatchesNeedingAnotherLowering = retroWfcLoweringPlan.StaticBytePatches.Count - overlayStaticBytePatchCount;
            var failedRetroWfcOverlayPatches = overlayBuild.Diagnostics.Count(d => d.Target.StartsWith("RetroWFC#", StringComparison.Ordinal));
            var unresolvedExecutableHooks = retroWfcLoweringPlan.ExecutableHooks.Count(h => !h.TargetAddress.HasValue);
            var unresolvedStaticPointers = retroWfcLoweringPlan.StaticPointers.Count(p => !p.TargetAddress.HasValue);
            var resolvedExecutablePointerWrites = retroWfcLoweringPlan.StaticPointers.Count(p => p.SectionExecutable && p.TargetAddress.HasValue);
            if (staticBytePatchesNeedingAnotherLowering != 0 ||
                failedRetroWfcOverlayPatches != 0 ||
                unresolvedExecutableHooks != 0 ||
                unresolvedStaticPointers != 0 ||
                resolvedExecutablePointerWrites != 0)
            {
                Console.Error.WriteLine("[translator] translate-mod stopped: Retro WFC supported static overlay patches were emitted, but unresolved payload lowering remains.");
                Console.Error.WriteLine($"[translator] Static byte overlays emitted: {overlayStaticBytePatchCount:N0}/{retroWfcLoweringPlan.StaticBytePatches.Count:N0}; semantic hooks resolved: {(retroWfcResolvedExecutableHooks?.Count ?? 0):N0}/{retroWfcLoweringPlan.ExecutableHooks.Count:N0}; failed overlay patches: {failedRetroWfcOverlayPatches:N0}; unresolved hooks: {unresolvedExecutableHooks:N0}; unresolved pointer writes: {unresolvedStaticPointers:N0}; executable pointer writes pending overlay support: {resolvedExecutablePointerWrites:N0}.");
                Console.Error.WriteLine("[translator] This is fail-closed; no final translated mod build is emitted that ignores unresolved payload lowering.");
                Console.Error.WriteLine(retroWfcLoweringPlan.BuildTextReport());
                return 2;
            }
        }

        var relocatedModuleImagePath = Path.Combine(outDir, "overlay_images", overlayBuild.ModuleImageFile);
        var relocatedModuleImage = TrackedFs.ReadAllBytes(relocatedModuleImagePath);

        continuationPlan = ContinuationPlanner.AddModuleTailJumpContinuations(
            continuationPlan,
            baseManifest,
            moduleGuestBase,
            relocatedModuleImage);
        if (retroWfcResolvedExecutableHooks is { Count: > 0 })
        {
            continuationPlan = ContinuationPlanner.AddRetroWfcExecutableHookContinuations(
                continuationPlan,
                baseManifest,
                retroWfcResolvedExecutableHooks);
        }

        var discoveredKamekFunctionStarts = ModFunctionDiscovery.DiscoverKamekFunctions(
            selected,
            moduleGuestBase,
            relocatedModuleImage);
        var retroWfcSemanticFunctionStarts = retroWfcLoweringPlan is null
            ? Enumerable.Empty<ModFunctionStart>()
            : retroWfcLoweringPlan.ExecutableHooks
                .Where(h => h.TargetAddress.HasValue && string.Equals(h.TargetKind, "moduleFunction", StringComparison.Ordinal))
                .Select(h => new ModFunctionStart(h.TargetAddress!.Value, $"Retro WFC semantic action {h.TargetActionId ?? string.Join(",", h.SemanticActionIds)}"))
                .Concat(retroWfcLoweringPlan.StaticPointers
                    .Where(p => p.TargetAddress.HasValue && string.Equals(p.TargetKind, "moduleFunction", StringComparison.Ordinal))
                    .Select(p => new ModFunctionStart(p.TargetAddress!.Value, $"Retro WFC semantic action {p.TargetActionId ?? string.Join(",", p.SemanticActionIds)}")));
        var retroWfcInitializerTarget = retroWfcPayload?.Summary.InitializationTargetAddress;
        var retroWfcInitializerFunctionStarts = retroWfcInitializerTarget is { } initializerTarget
            ? new[] { new ModFunctionStart(initializerTarget, "Retro WFC payload initialization") }
            : Enumerable.Empty<ModFunctionStart>();
        var retroWfcInitializationCallbacks = retroWfcPayload?.Summary.InitializationCallbacks;
        var retroWfcInitializationCallbackStarts = (retroWfcInitializationCallbacks ?? Array.Empty<RetroWfcHelperInitCallback>())
            .Select(c => new ModFunctionStart(
                c.TargetAddress,
                string.IsNullOrWhiteSpace(c.Symbol)
                    ? $"Retro WFC payload initialization callback {c.Kind}"
                    : $"Retro WFC payload initialization callback {c.Kind} {c.Symbol}"));
        var kamekFunctionStarts = discoveredKamekFunctionStarts
            .Concat(retroWfcSemanticFunctionStarts)
            .Concat(retroWfcInitializerFunctionStarts)
            .Concat(retroWfcInitializationCallbackStarts)
            .GroupBy(s => s.Address)
            .Select(g => new ModFunctionStart(g.Key, string.Join("; ", g.Select(s => s.Reason).Distinct(StringComparer.Ordinal))))
            .OrderBy(s => s.Address)
            .ToList();
        var failures = overlayBuild.Diagnostics
            .Select(patch => $"0x{patch.Address:X8} {patch.CommandId} {patch.Target}: {patch.Detail}")
            .ToList();
        var translatedInstructions = new HashSet<uint>();
        var emitCpp = context.EnabledFlags.Contains("--emit-cpp");
        var maxThreads = context.OptionValues.GetValueOrDefault("--threads") is { } threadsText
            ? Math.Max(1, CommandLineOptions.ParseInt(threadsText))
            : Math.Max(1, Environment.ProcessorCount);
        phases.Log("setup + patch planning");
        if (emitCpp)
        {
            var nonReturningModuleCallTargets = ModCodeEmitter.FindNonReturningModuleCallTargets(
                continuationPlan,
                kamekFunctionStarts,
                moduleGuestBase,
                checked(overlayBuild.ModuleGuestBase + (uint)relocatedModuleImage.Length));
            failures.AddRange(new ModCodeEmitter(game).EmitModCpp(
                outDir,
                baseManifest,
                overlayBuild,
                continuationPlan,
                retroWfcResolvedExecutableHooks,
                patchPlan,
                kamekFunctionStarts,
                moduleLinkBase,
                selected.CodeSize,
                nonReturningModuleCallTargets,
                maxThreads,
                modGqrInvariants,
                modSummaryOverflowClear,
                translatedInstructions));
        }

        phases.Log("mod C++ emission");
        if (failures.Count != 0) return ReportModFailures(outDir, failures);
        var moduleEnd = checked(moduleGuestBase + (uint)relocatedModuleImage.Length);
        var isRetroRewind = string.Equals(context.Profile?.Name, "retro-rewind", StringComparison.OrdinalIgnoreCase);
        var modData = new ModData
        {
            Name = isRetroRewind ? ModProduct.RetroRewind.DisplayName : modName,
            Product = isRetroRewind ? ModProduct.RetroRewind : null,
            AfterModules = true
        };
        var initCall = retroWfcPayload is null || retroWfcInitializerTarget is null
            ? null
            : new ModInitCall(
                retroWfcInitializerTarget.Value,
                retroWfcPayload.Summary.HelperModuleBase,
                retroWfcPayload.Summary.InitializationSuccessReturnValue,
                "Retro WFC helper initialization");
        KamekModData.Add(
            modData,
            new KamekModule(
                moduleLinkBase,
                relocatedModuleImage,
                sourceKamekCodeSha1,
                selected.CodeSize,
                selected.BssSize,
                new AddressRange(checked(moduleGuestBase + selected.CtorStart), checked(moduleGuestBase + selected.CtorEnd)),
                KamekModData.Join(translatedInstructions.Where(address => address >= moduleGuestBase && address < moduleEnd))),
            patchPlan,
            baseManifest,
            context.Project is null ? [] : game.Rels.Value,
            retroWfcLoweringPlan?.StaticPointers ?? [],
            initCall,
            emitCpp);
        modData.Write(Path.Combine(outDir, "cpp", ModData.FileName));

        if (emitCpp)
        {
            ResolvedDispatchProfile.Write(
                game,
                baseMetadata,
                outDir,
                context.RequireProject().Output.Functions,
                Path.Combine(context.Root, "generated", "functions_manifest.txt"),
                baseTranslationOutputMetadataPath,
                Path.Combine(outDir, "cpp"),
                context.RequireProject().Runtime.NativeRegistrationRoot,
                publishedOutput ?? outDir);
        }

        phases.Log("data patches + dispatch profile");
        Console.WriteLine("[translator] translate-mod complete");
        Console.WriteLine($"  mod: {modName}");
        Console.WriteLine($"  region: {region}");
        Console.WriteLine($"  module base: 0x{moduleGuestBase:X8}");
        Console.WriteLine($"  module link base: 0x{moduleLinkBase:X8}");
        Console.WriteLine($"  module image: overlay_images/{overlayBuild.ModuleImageFile}");
        Console.WriteLine($"  module patches applied: {overlayBuild.ModulePatchCount:N0}");
        Console.WriteLine($"  overlay functions: {overlayBuild.OverlayFunctions.Count:N0}");
        Console.WriteLine($"  continuations: {continuationPlan.Entries.Count:N0}");
        Console.WriteLine($"  discovered module functions: {kamekFunctionStarts.Count:N0}");
        Console.WriteLine($"  data patches: {patchPlan.DataPatches.Count():N0}");
        return 0;
    }

    private static uint AlignUp(uint value, uint alignment)
    {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0)
        {
            throw new ArgumentException("Alignment must be a non-zero power of two.", nameof(alignment));
        }
        return checked((value + alignment - 1u) & ~(alignment - 1u));
    }
}
