using System.Buffers.Binary;
using System.Text.Json;
using Translator.Core.Analysis;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public sealed class CanonicalIrDictionaryTests
{
    [Fact]
    public void ReplacedBodiesAreReadAndMissingSnapshotBodiesViolateTheInvariant()
    {
        var store = new CanonicalIrStore();
        store.Put(10, Function("original", new IrReturn(null)));
        var view = new CanonicalIrDictionary(store, new uint[] { 10 });
        Assert.Equal("original", view[10].Name);
        store.Put(10, Function("replacement", new IrReturn(null)));
        Assert.Equal("replacement", view[10].Name);
        store.Remove(10);

        Assert.True(view.ContainsKey(10));
        var error = Assert.Throws<InvalidOperationException>(() => view.TryGetValue(10, out _));
        Assert.Contains("0x0000000A", error.Message, StringComparison.Ordinal);
        Assert.Throws<InvalidOperationException>(() => view.ToArray());
    }

    [Fact]
    public void LazyCanonicalBodyPreservesSerializedIrAndLoweredSource()
    {
        var memory = new byte[8];
        BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(0, 4), 0x38630001u); // addi r3,r3,1
        BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(4, 4), 0x4E800020u); // blr
        var image = new ProgramImage(memory,
            AddressRange.FromStartAndSize(MemoryLayout.RamBase, (uint)memory.Length),
            AddressRange.FromStartAndSize(MemoryLayout.RamBase, (uint)memory.Length), default, "bounded-ir-test");
        var translator = new FunctionTranslator(image);
        var options = TranslationOptions.Default with { PreferredName = "bounded_ir_test" };
        var canonical = translator.Discover(MemoryLayout.RamBase, options).Ssa.Function;
        var store = new CanonicalIrStore();
        store.Put(MemoryLayout.RamBase, canonical);
        var view = new CanonicalIrDictionary(store, new[] { MemoryLayout.RamBase });
        var direct = translator.Translate(MemoryLayout.RamBase, options);
        var lazy = translator.LowerCanonical(MemoryLayout.RamBase, view[MemoryLayout.RamBase], options);

        Assert.Equal(direct.CxxCode, lazy.CxxCode);
        Assert.Equal(JsonSerializer.Serialize(canonical), JsonSerializer.Serialize(view[MemoryLayout.RamBase]));
    }

    [Theory]
    [InlineData(1)]
    [InlineData(-1)]
    public void LazyAnalysisMatchesBufferedContractsAndComponents(int parallelism)
    {
        var functions = new Dictionary<uint, IrFunction>
        {
            [0x80003000] = Function("leaf",
                new IrAssign("r7", IrValue.Register("r6")),
                new IrCall("lr", "0x80004000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80001000] = Function("first",
                new IrAssign("r5", IrValue.Register("r3")),
                new IrCall("lr", "0x80002000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80002000] = Function("second",
                new IrAssign("r6", IrValue.Register("r4")),
                new IrCall("lr", "0x80001000", Array.Empty<IrValue>()),
                new IrCall("lr", "0x80003000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80005000] = Function("self",
                new IrCall("lr", "0x80005000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80006000] = Function("unknown",
                new IrCall("lr", "0x80007000", Array.Empty<IrValue>()),
                new IrIndirectCall("lr", IrValue.Register("ctr"), Array.Empty<IrValue>()), new IrReturn(null))
        };
        var external = new Dictionary<uint, GuestAbiContract>
        {
            [0x80004000] = GuestAbiContractAnalyzer.Analyze(Function("external",
                new IrAssign("r8", IrValue.Register("r9")), new IrReturn(null)))
        };
        var store = new CanonicalIrStore();
        foreach (var pair in functions) store.Put(pair.Key, pair.Value);
        var view = new CanonicalIrDictionary(store, functions.Keys.Reverse());
        var buffered = GuestAbiInterproceduralAnalyzer.Analyze(functions, external);
        var lazy = GuestAbiInterproceduralAnalyzer.Analyze(view, external,
            retainBodies: false, maxDegreeOfParallelism: parallelism);

        Assert.Equal(JsonSerializer.Serialize(buffered), JsonSerializer.Serialize(lazy));
        Assert.Equal(functions.Keys.OrderBy(static address => address), lazy.Contracts.Keys);
        Assert.Contains(lazy.StronglyConnectedComponents,
            component => component.SequenceEqual(new uint[] { 0x80001000, 0x80002000 }));
        Assert.Contains(lazy.StronglyConnectedComponents,
            component => component.SequenceEqual(new uint[] { 0x80005000 }));
        Assert.True(lazy.Contracts[0x80006000].HasFullSynchronizationFence);
        Assert.NotEqual(0u, lazy.Contracts[0x80003000].GprReadBeforeWriteMask & (1u << 9));
    }

    [Fact]
    public void LazyAnalysisRevisitsCallersOfInlineThunksAfterTheirCalleesChange()
    {
        var range = GuestSaveRestoreThunks.Current.SaveGpr;
        Assert.NotNull(range);
        var thunk = range!.BaseAddress;
        var functions = new Dictionary<uint, IrFunction>
        {
            [0x80001000] = Function("caller",
                new IrCall("lr", $"0x{thunk:X8}", Array.Empty<IrValue>()), new IrReturn(null)),
            [thunk] = Function("thunk",
                new IrCall("lr", "0x80002000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80002000] = Function("middle",
                new IrCall("lr", "0x80003000", Array.Empty<IrValue>()), new IrReturn(null)),
            [0x80003000] = Function("leaf",
                new IrAssign("r8", IrValue.Register("r9")), new IrReturn(null))
        };
        var store = new CanonicalIrStore();
        foreach (var pair in functions) store.Put(pair.Key, pair.Value);
        var buffered = GuestAbiInterproceduralAnalyzer.Analyze(functions);
        var lazy = GuestAbiInterproceduralAnalyzer.Analyze(new CanonicalIrDictionary(store, functions.Keys),
            retainBodies: false, maxDegreeOfParallelism: 2,
            localContracts: functions.ToDictionary(static pair => pair.Key,
                static pair => GuestAbiContractAnalyzer.Analyze(pair.Value)));

        Assert.Equal(JsonSerializer.Serialize(buffered), JsonSerializer.Serialize(lazy));
        Assert.DoesNotContain(thunk, lazy.Contracts[0x80001000].DirectCallTargets);
        Assert.Equal(1u << 9, lazy.Contracts[0x80001000].GprReadBeforeWriteMask);
        Assert.NotEqual(0u, lazy.Contracts[0x80001000].GprPossibleWriteMask & (1u << 8));
    }

    private static IrFunction Function(string name, params IrInstruction[] instructions) =>
        new(name, "entry", new[] { new IrBasicBlock("entry", instructions) });
}
