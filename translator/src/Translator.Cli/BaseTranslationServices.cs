using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Translation;

/// <summary>What the stages of the base translation share, each made the first time it is needed.</summary>
internal sealed class BaseTranslationServices
{
    public CanonicalIrStore CanonicalIrStore { get; } = new();
    public Lazy<InferredGuestFunctionAbiProvider> InferredGuestAbi { get; }
    public Lazy<FunctionTranslator> Translator { get; }
    public Lazy<RuntimeNativeGuestEffectSet> NativeGuestEffects { get; }
    public Lazy<IReadOnlySet<uint>> BaseTranslationExclusions { get; }
    public ModPatchSet ModPatches { get; }
    public Lazy<IReadOnlySet<uint>> LeafInliningBlockedTargets { get; }

    public BaseTranslationServices(CommandContext context, GameInputs game)
    {
        // Hoisted out of the translator factory so the base pipeline can prewarm the
        // recursive ABI cache in one stable pass, exactly like translate-mod does.
        InferredGuestAbi = new Lazy<InferredGuestFunctionAbiProvider>(() =>
            new InferredGuestFunctionAbiProvider(game.Image.Value, CanonicalIrStore));
        Translator = new Lazy<FunctionTranslator>(() =>
        {
            var inferredAbi = InferredGuestAbi.Value;
            var providers = new List<IGuestFunctionAbiProvider>();
            if (game.DeclaredNativeAbi.Value is { } nativeAbi)
                providers.Add(nativeAbi);
            providers.Add(inferredAbi);
            var abiProvider = new CompositeGuestFunctionAbiProvider(providers.ToArray());
            return new FunctionTranslator(game.Image.Value, abiProvider,
                context.EnabledFlags.Contains("--guard-code") || context.OptionValues.ContainsKey("--mod"));
        });
        // The runtime source index is built lazily once and shared by every consumer,
        // so ABI/effect analysis never rescans the C++ within one translator run.
        NativeGuestEffects = new Lazy<RuntimeNativeGuestEffectSet>(() =>
            game.NativeIndex.Value.ToGuestEffectSet());
        BaseTranslationExclusions = new Lazy<IReadOnlySet<uint>>(() =>
            game.NativeIndex.Value.Registrations
                .Where(static registration => registration.ExcludesBaseTranslation)
                .Select(static registration => registration.Address)
                .ToHashSet());
        ModPatches = new ModPatchSet(context, game);
        LeafInliningBlockedTargets = new Lazy<IReadOnlySet<uint>>(() =>
            BuildLeafInliningBlockedTargets(
                ModPatches.Addresses.Value, NativeGuestEffects.Value, BaseTranslationExclusions.Value));
    }

    // Leaf inlining is a front-end decision: the splice happens before SSA, so the
    // canonical graph the emission wave lowers is already inlined and every
    // discovery entry point has to agree on it. The emission-time counterpart is
    // CodegenPolicy.WithProjectCodegenPolicy.
    public TranslationOptions WithProjectFrontEndPolicy(TranslationOptions options) =>
        options with
        {
            // Splicing a body whose runtime winner is a native registration, a
            // dropped translation or a Kamek overlay would silently keep executing
            // the original bytes.
            LeafInliningBlockedTargets = LeafInliningBlockedTargets.Value
        };

    /// <summary>
    /// Addresses a leaf splice must never cover: the decoded bytes aren't what the runtime
    /// executes there (native registration/fatal stub, exclusion, or a mod overlay rewrite).
    /// </summary>
    private static IReadOnlySet<uint> BuildLeafInliningBlockedTargets(
        IReadOnlySet<uint> modPatchedAddresses,
        RuntimeNativeGuestEffectSet nativeGuestEffects,
        IReadOnlySet<uint> translationExclusions)
    {
        var blocked = new HashSet<uint>(nativeGuestEffects.Contracts.Keys);
        blocked.UnionWith(translationExclusions);
        blocked.UnionWith(modPatchedAddresses);
        return blocked;
    }
}
