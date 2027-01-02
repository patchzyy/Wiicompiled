using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Translation;

namespace Translator.Tests;

internal static class FastgenCallCorpus
{
    private const uint Return = 0x4E800020;
    private const uint Guarded = 0x80080000;
    private const uint Continuation = 0x80080100;
    private const uint Switch = 0x80080200;
    private const uint Option = 0x80080300;
    private const uint NativeVoid = 0x8008E000;
    private const uint NativeResult = 0x8008E040;
    private const uint Typed = 0x8008E080;
    private const uint TypedFloat = 0x8008E0C0;
    private const uint ContextNative = 0x8008E100;
    private const uint Registry = 0x8008E140;
    private const uint NativeCopy = 0x8008E180;
    private const uint SaveGpr = 0x8008F000;
    private const uint RestoreGpr = 0x8008F040;
    private const uint SaveFpr = 0x8008F080;
    private const uint RestoreFpr = 0x8008F0C0;

    // one caller per variant so the function comparison can actually enter each clone.
    public static readonly (uint Address, string Symbol, uint[] Words)[] Variants =
    [
        (0x80083000, "store_word", [0x90830000, Return]),
        (0x80083040, "load_double", [0xC8230000, Return]),
        (0x80083080, "increment_three", [0x38630001, 0x38840001, 0x38A50001, Return]),
        (0x800830C0, "update_flags", [0x34630001, 0x7C8903A6, Return]),
        (0x80083100, "update_quantization", [0x7C70E3A6, 0x7C90FBA6, 0x38A50001, Return]),
        (0x80083140, "load_pair", [0xE0231000, Return]),
        (0x80083180, "store_pair", [0xF0231000, Return]),
        (0x800831C0, "increment_twice", [Branch(0x800831C0, 0x80083080), 0x38630001, Return]),
        (0x80083200, "store_and_advance", [Branch(0x80083200, 0x80083000), 0x38630004, Return]),
        (0x80083240, "read_status", [0x7C600026, 0x7C8102A6, 0x7CA902A6, 0x7CC80120, Return])
    ];

    public static FunctionMap Map() => FunctionMap.Parse(
    [
        $"{NativeVoid:X8} GXLoadPosMtxIndx", $"{NativeResult:X8} OSRestoreInterrupts",
        $"{Typed:X8} GXBegin", $"{TypedFloat:X8} GXInitTexObjLOD",
        $"{ContextNative:X8} nw4r::lyt::detail::DrawQuad", $"{Registry:X8} OSGetCurrentThread",
        // the runtime registers every copy but the static call catalog only names the first.
        $"{NativeCopy:X8} GXLoadPosMtxIndx",
        $"{Option:X8} EGG::ScnRenderer::CreatePath",
        $"{SaveGpr:X8} _savegpr_29", $"{SaveGpr + 8:X8} _savegpr_31",
        $"{RestoreGpr:X8} _restgpr_29", $"{RestoreGpr + 8:X8} _restgpr_31",
        $"{SaveFpr:X8} _savefpr_29", $"{SaveFpr + 8:X8} _savefpr_31",
        $"{RestoreFpr:X8} _restfpr_29", $"{RestoreFpr + 8:X8} _restfpr_31"
    ], "synthetic");

    public static (uint, uint)[] Table =>
        [(Switch + 0x1000, Switch + 32), (Switch + 0x1004, Switch + 40), (Switch + 0x1008, Switch + 48)];

    private static uint Branch(uint from, uint to, bool link = true) =>
        (link ? 0x48000001u : 0x48000000u) | (unchecked(to - from) & 0x03FFFFFC);

    // the guard byte controls whether the initializer calls through ctr.
    internal static uint[] GuardedWords =>
    [
        0x9421FFE0, 0x7C0802A6, 0x90010024, 0x93C10018, 0x880DFFD4,
        0x7C000775, 0x40820008, 0x4E800421, 0x83C10018, 0x3C608123,
        0x80010024, 0x3863FFF0, 0x7C0803A6, 0x38210020, Return
    ];

    public static IEnumerable<(uint Address, uint[] Words, TranslationOptions Options)> Programs(
        IReadOnlyDictionary<uint, string> leaves)
    {
        var options = new TranslationOptions(EnableLeafInlining: false);
        foreach (var (address, _, words) in Variants)
            yield return (address, words, options);
        foreach (var program in StatusCalls(options)) yield return program;
        yield return (Guarded, GuardedWords, options);
        yield return (Continuation, [0x38630002, Return], options);
        yield return (Option, [0x38640001, Return], options);
        yield return (Switch,
        [
            0x2C040001, 0x28030002, 0x5464103A, 0x3D808008, 0x398C1200, 0x7C0C202E, 0x7C0903A6, 0x4E800420,
            0x38600007, Return, 0x38600009, Return, 0x3860000B, Return
        ], options with { MaxBytes = 0x80 });

        const uint resume = 0x80080400;
        yield return (resume, [Branch(resume, Continuation), Branch(resume + 4, Continuation), 0x38630001, Return],
            options with { LrContinuationCallTargets = new HashSet<uint> { Continuation } });
        const uint tail = 0x80080500;
        yield return (tail, [Branch(tail, Option, link: false)], options);
        const uint noReturn = 0x80080600;
        yield return (noReturn, [Branch(noReturn, Continuation), Return],
            options with { NonReturningCallTargets = new HashSet<uint> { Continuation } });

        var kernel = options with { GqrEntryConstants = new Dictionary<string, uint> { ["gqr0"] = 0 } };
        yield return (0x80080700,
            [0x98A40000, 0xB0C40002, 0x90E40004, 0xD9040008, 0xD1240010, 0x81240014, Return], kernel);
        yield return (0x80080800, [0xE0230000, 0xE0430008, 0xF0230010, 0xF0430018, Return],
            kernel with { GqrConstantsRequireRuntimeGuard = true });
        yield return (0x80080900, [0xE0230000, 0xE0430008, 0xF0230010, 0xF0430018, Return], kernel);
        yield return (0x80080A00, [Branch(0x80080A00, 0x80080800), Return], options);
        // frsp followed by fadds with a double keeps the rounded input in ordinary FPR storage.
        yield return (0x80080B00, [0xFC400818, 0xEC62182A, Return], options);

        var pc = 0x80082000u;
        uint[] targets = [Guarded, FastgenModCorpus.GuardedInitializer, NativeVoid, NativeResult, Typed,
            TypedFloat, ContextNative, Registry, NativeCopy, Option];
        foreach (var callee in leaves.Keys.Concat(targets))
        {
            yield return (pc, [0x38630001, 0x38840001, Branch(pc + 8, callee), 0x38630001, Return], options);
            pc += 64;
        }
        foreach (var callee in new[] { SaveGpr, RestoreGpr, SaveFpr, RestoreFpr })
        {
            // r11 is either an arbitrary pointer or a proven copy of the stack pointer.
            yield return (pc, [Branch(pc, callee), Return], options);
            pc += 64;
            yield return (pc, [0x39610060, Branch(pc + 4, callee), Return], options);
            pc += 64;
        }
    }

    // conservative interfaces carry possibly written registers through a leaf, even when
    // this particular body leaves them alone. compare both a tail call and a linked call.
    private static IEnumerable<(uint, uint[], TranslationOptions)> StatusCalls(TranslationOptions standard)
    {
        const uint start = 0x800A0000;
        var image = TranslatorCppTestHarness.CreateImage((start, 0x38630001), (start + 4, Return));
        var function = new FunctionTranslator(image).Discover(start, standard).Ssa.Function;
        var add = CxxLinearCodeGenerator.WithLeafCallFacts(function, GuestAbiContractAnalyzer.Analyze(function));
        var status = add with { ReadsFpscrBeforeWrite = true, MayWriteFpscr = true };
        var linked = add with { ReadsLrBeforeWrite = true, MayWriteLr = true };
        GuestAbiContract[] layouts =
        [
            status,
            status with { GprReadBeforeWriteMask = 24, GprPossibleWriteMask = 24, CrReadBeforeWriteMask = 1, CrPossibleWriteMask = 1 },
            add with { FprReadBeforeWriteMask = 2, FprPossibleWriteMask = 2, GprReadBeforeWriteMask = 24, GprPossibleWriteMask = 24 },
            add with { ReadsXerBeforeWrite = true, MayWriteXer = true, ReadsCtrBeforeWrite = true, MayWriteCtr = true,
                ReadsLrBeforeWrite = true, MayWriteLr = true },
            add with { GqrReadBeforeWriteMask = 2, GqrPossibleWriteMask = 2 },
            add with { HidReadBeforeWriteMask = 4, HidPossibleWriteMask = 4 },
            linked
        ];
        var leaf = start;
        foreach (var layout in layouts)
        {
            var wrapper = leaf + 64;
            var caller = leaf + 128;
            var leafVariant = new GuestStateFreeCallVariant(leaf, $"func_{leaf:X8}_statefree", layout);
            var propagated = layout with { DirectCallTargets = new[] { leaf }, ReadsLrBeforeWrite = true };
            var wrapperVariant = new GuestStateFreeCallVariant(wrapper, $"func_{wrapper:X8}_statefree", propagated);
            Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(propagated));
            var contracts = new Dictionary<uint, GuestAbiContract> { [leaf] = layout, [wrapper] = propagated };
            var symbols = new Dictionary<uint, string>();
            var options = standard with { GuestAbiContracts = contracts, StateFreeAbiContracts = contracts };
            yield return (leaf, [0x38630001, Return], options with
            {
                EmitStateFreeLeafVariant = true, StateFreeEntryVariants = [leafVariant],
                StateFreeCallSymbols = new Dictionary<uint, string>()
            });
            symbols.Add(leaf, leafVariant.Symbol);
            // the linked wrapper passes its own return address to the nested clone.
            uint[] body = layout == linked
                ? [Branch(wrapper, leaf), Return]
                : [Branch(wrapper, leaf, link: false)];
            yield return (wrapper, body, options with
            {
                EmitStateFreeLeafVariant = true, StateFreeEntryVariants = [wrapperVariant],
                StateFreeCallSymbols = new Dictionary<uint, string>(symbols)
            });
            symbols.Add(wrapper, wrapperVariant.Symbol);
            yield return (caller, [Branch(caller, wrapper), Return], options with { StateFreeCallSymbols = symbols });
            yield return (caller + 64, [Branch(caller + 64, wrapper, link: false)], options with { StateFreeCallSymbols = symbols });
            if (leaf == start)
            {
                // when the descendant has no interface available the whole region must fall back.
                yield return (caller + 128, [Branch(caller + 128, wrapper), Return], options with
                {
                    StateFreeCallSymbols = symbols,
                    StateFreeAbiContracts = new Dictionary<uint, GuestAbiContract> { [wrapper] = propagated }
                });
            }
            leaf += 0x200;
        }
    }

    public static TranslationOptions WithContracts(FunctionTranslator translator, RuntimeNativeIndex natives,
        HashSet<uint> entries, IReadOnlyDictionary<uint, string> leaves)
    {
        entries.UnionWith(natives.Registrations.Select(entry => entry.Address));
        entries.UnionWith([NativeVoid, NativeResult, Typed, TypedFloat, SaveGpr, RestoreGpr, SaveFpr, RestoreFpr]);
        var options = new TranslationOptions(KnownFunctionEntryPoints: entries, EnableLeafInlining: false);
        var contracts = natives.Effects.ToDictionary(entry => entry.Address, entry => entry.Contract);
        foreach (var target in leaves.Keys.Append(Guarded).Append(FastgenModCorpus.GuardedInitializer))
        {
            var function = translator.Discover(target, options).Ssa.Function;
            var contract = GuestAbiContractAnalyzer.Analyze(function, contracts);
            contracts.Add(target, CxxLinearCodeGenerator.WithLeafCallFacts(function, contract));
        }
        Assert.NotNull(contracts[Guarded].GuardedReturn);
        Assert.NotNull(contracts[FastgenModCorpus.GuardedInitializer].GuardedReturn);
        Assert.True(contracts[NativeVoid].IsCallbackFreeLeaf);
        Assert.Equal(contracts[NativeVoid], contracts[NativeCopy]);
        Assert.True(contracts[NativeResult].IsCallbackFreeLeaf);
        return options with
        {
            GuestAbiContracts = contracts,
            StateFreeAbiContracts = leaves.Keys.ToDictionary(address => address, address => contracts[address]),
            StateFreeCallSymbols = leaves.ToDictionary(pair => pair.Key, pair => pair.Value + "_statefree")
        };
    }
}
