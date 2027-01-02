using Translator.Core.Translation;

internal static class CodegenPolicy
{
    // Every emitting translation path (base, mod overlay, continuation, module, payload) must run
    // its options through here so codegen policy can't diverge; mod paths once built TranslationOptions
    // independently and silently shipped pre-residency codegen. Leaf inlining stays out of here since it
    // rewrites IR before SSA and belongs to discovery (BaseTranslationServices.WithProjectFrontEndPolicy); mod, overlay and
    // payload builds use a different image and stay un-inlined.
    public static TranslationOptions WithProjectCodegenPolicy(TranslationOptions options) =>
        options with
        {
            // Leaf ABI spill elision is structurally self-guarding: it requires a
            // matched save/restore pair inside the emitted body of a single-return
            // leaf, so a partial mod chunk that only carries one half of an ABI
            // prologue is rejected rather than mis-transformed.
            EnableLeafAbiSpillElision = true,
        };
}
