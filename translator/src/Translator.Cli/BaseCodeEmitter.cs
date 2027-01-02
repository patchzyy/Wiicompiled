using System.Security.Cryptography;
using System.Text;
using Translator.Core.Build;
using Translator.Core.Ir;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods;

/// <summary>Writes the C++ of every function, and collects what describes the whole translation.</summary>
internal sealed class BaseCodeEmitter(BaseTranslationServices services, BaseTranslationSettings settings)
{
    private int _filesUpdated;
    private int _filesUnchanged;

    public int FilesUpdated => _filesUpdated;
    public int FilesUnchanged => _filesUnchanged;
    public HashSet<string>? EmittedPaths { get; } = settings.PruneStale ? new HashSet<string>(StringComparer.OrdinalIgnoreCase) : null;

    /// <summary>Null when nothing was translated or no metadata was asked for.</summary>
    public BaseTranslationOutputMetadata? CompletedOutputMetadata { get; private set; }

    public BaseTranslationModAwareness? CompletedModAwareness { get; private set; }
    public IReadOnlyList<TranslationSourceLocation>? BundledSources { get; private set; }

    public void Emit(
        BaseFunctionDiscovery discovery,
        HashSet<uint> interiorEntryPoints,
        BaseRegisterFacts facts,
        BaseGuestAbi abi,
        StateFreeAbiPlan stateFree,
        PhaseLog phases)
    {
        var outputMetadata = settings.OutputMetadataPath is null
            ? null
            : new BaseTranslationFunctionMetadata[abi.EmissionAddresses.Length];
        using var bundleWriter = settings.ProductionSourceBundlePath is null
            ? null
            : TranslationSourceBundle.CreateWriter(settings.ProductionSourceBundlePath, abi.EmissionAddresses.Length);
        // Emission is one barrier-free parallel pass. Workers take the functions in ascending
        // order and a single writer appends them in that same order, so the bundle is always the
        // same bytes and only the little that is emitted but not written yet stays in memory.
        var unsupportedByIndex = new int[abi.EmissionAddresses.Length];
        // Each source is UTF-8 encoded and hashed exactly once, on the emitting worker: the
        // metadata digest, the bundle record and the function file all share those bytes.
        (byte[] Source, byte[]? Hash) EmitFunction(int i)
        {
            var address = abi.EmissionAddresses[i];
            var work = discovery.BaseWork[address];
            var options = stateFree.BuildEmissionOptions(address);
            if (!services.CanonicalIrStore.TryGet(address, out var canonicalSsa))
                throw new InvalidOperationException($"Missing canonical SSA for final lowering at 0x{address:X8}.");
            unsupportedByIndex[i] = canonicalSsa.Blocks.Sum(block =>
                block.Instructions.Count(static instruction => instruction is IrUndefined));
            var emitted = services.Translator.Value.LowerCanonical(address, canonicalSsa, options);
            // callers use the prewarmed abi, so nothing reads this body again
            services.CanonicalIrStore.Remove(address);
            var path = work.Path;
            var sourceBytes = Encoding.UTF8.GetBytes(emitted.CxxCode);
            var sourceHash = outputMetadata is not null || bundleWriter is not null ? SHA256.HashData(sourceBytes) : null;
            if (outputMetadata is not null)
            {
                var metadata = BaseTranslationFunctionMetadata.FromTranslation(
                    settings.OutDir, path, emitted, sourceBytes.LongLength, ChecksumUtilities.ToHex(sourceHash!));
                if (interiorEntryPoints.Contains(address))
                {
                    metadata = metadata with { InteriorToOtherTranslation = true };
                }
                outputMetadata[i] = metadata;
            }
            if (settings.EmitFunctionFiles)
            {
                if (FileOutput.WriteBytesIfChanged(path, sourceBytes)) Interlocked.Increment(ref _filesUpdated);
                else Interlocked.Increment(ref _filesUnchanged);
                TrackEmittedPath(path);
            }
            return (sourceBytes, sourceHash);
        }

        if (bundleWriter is null)
        {
            IndexedParallel.For(abi.EmissionAddresses.Length, settings.ParallelOptions, i => EmitFunction(i));
        }
        else
        {
            // one huge function can take seconds, and the other workers should rarely wait for it
            const int SourcesPerWorker = 1024;
            IndexedParallel.ForOrdered(abi.EmissionAddresses.Length, settings.ParallelOptions, SourcesPerWorker, EmitFunction,
                (i, source) => bundleWriter.WriteEncoded(
                    abi.EmissionAddresses[i],
                    Path.GetRelativePath(settings.OutDir, discovery.BaseWork[abi.EmissionAddresses[i]].Path).Replace('\\', '/'),
                    source.Source,
                    source.Hash!));
            bundleWriter.Complete();
            BundledSources = bundleWriter.Sources;
        }
        phases.Log("emission wave + bundle write");
        if (outputMetadata is not null)
        {
            var bundleReference = settings.ProductionSourceBundlePath is null
                ? null
                : Path.GetRelativePath(
                    Path.GetDirectoryName(Path.GetFullPath(settings.OutputMetadataPath!))!,
                    Path.GetFullPath(settings.ProductionSourceBundlePath)).Replace('\\', '/');
            var metadataUnsupportedInstructionCount = unsupportedByIndex.Sum();
            CompletedOutputMetadata = BaseTranslationOutputMetadata.Create(
                outputMetadata,
                new TranslationQualityMetadata(
                    metadataUnsupportedInstructionCount,
                    InvalidSsaFunctionCount: 0),
                null,
                bundleReference,
                ModPatchSet.BuildModPatchAwareness(services.ModPatches.Profiles.Value),
                facts.GqrInvariants,
                facts.SummaryOverflowClear);
            // The digest stamp above answers "was this exact Code.pul present?". This record
            // answers the question that actually decides reuse - "would a different Code.pul
            // have changed anything here?" - by keeping the translated function ranges beside
            // the patched addresses that landed inside them.
            CompletedModAwareness = BaseTranslationModAwareness.Create(
                null,
                CompletedOutputMetadata.Functions.Count,
                ModPatchSet.BuildModPatchAwarenessDetail(services.ModPatches.Profiles.Value),
                discovery.TranslatedFunctionEnds);
        }
    }

    private void TrackEmittedPath(string path)
    {
        if (EmittedPaths is null)
        {
            return;
        }

        lock (EmittedPaths)
        {
            EmittedPaths.Add(Path.GetFullPath(path));
        }
    }
}
