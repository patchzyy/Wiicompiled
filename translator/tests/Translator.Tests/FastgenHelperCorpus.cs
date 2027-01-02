using Translator.Core.Analysis;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

/// <summary>
/// Programs for the runtime helpers and template arguments the opcode sweep does not reach.
/// verify_fastgen_helpers.py reads the exported text and reports every form that is still missing.
/// </summary>
internal static class FastgenHelperCorpus
{
    private const uint First = 0x80100000;
    private const uint Extra = 0x801F0000;
    private const uint Stride = 0x100;
    private const uint UndefinedWithoutReason = Extra + 3 * Stride;
    private const uint Return = 0x4E800020;
    private const uint Mffs4 = 0xFC80048E;

    private static readonly TranslationOptions Standard = new(EnableLeafInlining: false);
    private static readonly TranslationOptions FloatPairs = Standard with { GqrInvariants = Gqrs(("gqr0", 0)) };

    // f32 and the four integer formats, the last one with a scale in both halves.
    private static readonly (uint Gqr, uint Value)[] Formats =
        [(0, 0), (2, 0x00040004), (3, 0x00050005), (4, 0x00060006), (5, 0x00070007), (6, 0x3D043D04)];

    private static readonly TranslationOptions KnownFormats = Standard with
    {
        GqrInvariants = Formats.ToDictionary(format => $"gqr{format.Gqr}", format => format.Value)
    };

    /// <summary>Rows of expected_ends.tsv for the functions that stop the program in every run.</summary>
    public static IEnumerable<string> ExpectedEnds()
    {
        yield return $"func_{Extra + Stride:X8}\tfatal\tundecodable word";
        yield return $"func_{UndefinedWithoutReason:X8}\tfatal\tcanonical undefined instruction without a diagnostic";
    }

    public static IEnumerable<(uint Address, uint[] Words, TranslationOptions Options)> Programs()
    {
        var address = First;
        foreach (var (options, words) in Bodies())
        {
            yield return (address, words, options);
            address += Stride;
        }
        foreach (var program in Resumable(address)) yield return program;
        address += 5 * Stride;
        foreach (var program in StateFree(address)) yield return program;

        // each word fits on its own. the full stack span crosses the end of guest memory.
        address = Extra + 7 * Stride;
        foreach (var first in new uint[] { 3, 24 })
        foreach (var opcode in new uint[] { 36, 32 })
        {
            yield return (address, [D(14, 1, 0, -36),
                .. Enumerable.Range(0, 8).Select(i => D(opcode, first + (uint)i, 1, 16 + i * 4)), Return], Standard);
            address += Stride;
        }
        yield return (address, [D(14, 1, 0, -136), .. SaveStackFprs(9)], FloatPairs);

        // exercise the successful side of the same stack checks and the slow path of a full stmw.
        yield return (address + Stride,
            [.. Enumerable.Range(0, 8).Select(i => D(36, 3 + (uint)i, 1, 16 + i * 4)), Return], Standard);
        yield return (address + 2 * Stride, [D(14, 1, 0, 0x1000), .. SaveStackFprs(9)], FloatPairs);
        yield return (address + 3 * Stride, [D(14, 1, 0, -64), D(47, 4, 1, 16), Return], Standard);
        // the whole signed displacement window must fit, including the bytes below r1.
        yield return (address + 4 * Stride, [Lis(1, 0x8050), .. SaveStackFprs(9)], FloatPairs);
    }

    /// <summary>Forms that only exist after discovery, or for data that was decoded as code.</summary>
    public static IEnumerable<(uint Address, string Code)> ExtraFunctions()
    {
        // lwz r0,0(0x80400000) until it stops being 0x1234
        uint[] poll = [0x3C808040, 0x80040000, 0x2C001234, 0x4182FFF8, Return];
        var translator = TranslatorFor((Extra, poll), (Extra + Stride, [0xEC000036, Return]), (Extra + 2 * Stride, [0xFC20102C, Return]));
        var bodies = new Dictionary<uint, IrFunction> { [Extra] = translator.Discover(Extra, Standard).Ssa.Function };
        var serviced = new PollLoops(bodies, static _ => false, static _ => []).AddServiceCalls(Extra, out var loops);
        Assert.Equal(1, loops);
        yield return (Extra, translator.LowerCanonical(Extra, serviced!, Standard).CxxCode);
        yield return (Extra + Stride, translator.Translate(Extra + Stride, Standard).CxxCode);
        yield return (Extra + 2 * Stride, translator.Translate(Extra + 2 * Stride, Standard).CxxCode);
        var undefined = new IrFunction($"func_{UndefinedWithoutReason:X8}", "entry",
            [new IrBasicBlock("entry", [new IrUndefined(UndefinedWithoutReason, 0xEC000036, "opc_59")])]);
        var result = translator.LowerCanonical(UndefinedWithoutReason, undefined, Standard);
        Assert.Equal(1, result.Metrics.UnsupportedInstructionCount);
        Assert.Contains($"UNDEFINED(0x{UndefinedWithoutReason:X8}u, 0xEC000036u, \"opc_59\");", result.CxxCode);
        yield return (UndefinedWithoutReason, result.CxxCode);
    }

    private static IEnumerable<(TranslationOptions Options, uint[] Words)> Bodies()
    {
        foreach (var words in Memory().Concat(Hardware()).Concat(Ranges()).Concat(Stack())
                     .Concat(Singles()).Concat(ResultFlags()).Concat(SquareRoots()))
            yield return (Standard, words);
        foreach (var words in StackFprs().Concat(Pairs()).Concat(ExtendedMoves()).Concat(SeparateLanes()))
            yield return (FloatPairs, words);
        foreach (var program in Quantized()) yield return program;
        // a write that keeps a proven gqr, and a compare that no longer reads the summary overflow bit.
        yield return (FloatPairs, [0x7CA42A78, 0x7C90E3A6, Psq(56, 1, 3, 0, 0, 0), Psq(60, 1, 4, 0, 0, 0), Return]);
        yield return (Standard with { SummaryOverflowClear = true }, [0x5484007E, 0x7C8103A6, 0x7C053000, 0x7C600026, Return]);
        yield return (Standard, [0x7C8D42E6, Return]);
        yield return (Standard, [0x7C0320AC, Return]);
        // the address of segment 8 is the one that does not fit a positive int.
        yield return (Standard, [X(31, 595, 24, 8, 0), Return]);
        yield return (Standard, [X(31, 210, 24, 8, 0), Return]);
    }

    private static IEnumerable<uint[]> Memory()
    {
        // a load proves its address for the store behind it, and a constant one is known to be ram.
        (uint Load, uint Store)[] integers = [(34, 38), (40, 44), (32, 36)];
        foreach (var offset in new[] { 0, 8, -8 })
        {
            foreach (var (load, store) in integers)
            {
                yield return [D(load, 5, 3, offset), 0x38A50001, D(store, 5, 3, offset), Return];
                yield return [Lis(3, 0x8040), D(store, 5, 3, offset), Return];
            }
            foreach (uint store in new uint[] { 52, 54 })
            {
                yield return [D(32, 5, 3, offset), D(store, 1, 3, offset), Return];
                yield return [Lis(3, 0x8040), D(store, 1, 3, offset), Return];
            }
            uint[] single = [D(48, 2, 4, 0), Single(21, 2, 2, 2)];
            yield return [.. single, D(32, 5, 3, offset), D(52, 2, 3, offset), Return];
            yield return [.. single, Lis(3, 0x8040), D(52, 2, 3, offset), Return];
            yield return [.. single, D(52, 2, 1, offset + 8), Return];
        }
    }

    private static IEnumerable<uint[]> Hardware()
    {
        // one value of every width for the graphics fifo, then one whole command.
        var fifo = Lis(3, 0xCC01);
        foreach (uint store in new uint[] { 38, 44, 36 })
            yield return [fifo, D(store, 4, 3, -0x8000), Return];
        yield return [fifo, D(52, 1, 3, -0x8000), Return];
        yield return [D(48, 2, 4, 0), Single(21, 2, 2, 2), fifo, D(52, 2, 3, -0x8000), Return];
        yield return [fifo, 0x38000061, D(38, 0, 3, -0x8000), D(36, 4, 3, -0x8000), D(36, 5, 3, -0x8000), Return];

        yield return [Lis(3, 0xCC00), D(40, 4, 3, 0x206E), Return];
        yield return [Lis(3, 0xCC00), D(40, 4, 3, 0x500A), D(44, 4, 3, 0x500A), Return];
        yield return [Lis(3, 0xCD00), D(32, 4, 3, 0xC0), D(36, 4, 3, 0xC0), Return];
        // no register is there. the runtime stops, the exam's own memory answers.
        foreach (uint load in new uint[] { 34, 40, 32 })
            yield return [Lis(3, 0xCC00), D(load, 4, 3, 0x6000), Return];
    }

    private static IEnumerable<uint[]> Ranges()
    {
        // eight accesses share one resolved pointer. neighbours also combine, in either direction.
        (uint Load, uint Store, int Size, uint First)[] widths =
            [(34, 38, 1, 5), (40, 44, 2, 5), (32, 36, 4, 5), (48, 52, 4, 1), (50, 54, 8, 1)];
        foreach (var (load, store, size, first) in widths)
        foreach (var offsets in Layouts(size))
        {
            yield return [.. offsets.Select((offset, i) => D(load, first + (uint)i, 3, offset)), Return];
            yield return [.. offsets.Select((offset, i) => D(store, first + (uint)i, 3, offset)), Return];
        }
        // loaded singles can be stored again without leaving the host's float registers.
        foreach (var offsets in Layouts(4))
            yield return
            [
                .. Enumerable.Range(0, 8).Select(i => D(48, 1 + (uint)i, 3, i * 4)),
                .. Enumerable.Range(0, 8).Select(i => Single(21, 1 + (uint)i, 1 + (uint)i, 1 + (uint)i)),
                .. offsets.Select((offset, i) => D(52, 1 + (uint)i, 4, offset)), Return
            ];
    }

    private static int[][] Layouts(int size) =>
    [
        Enumerable.Range(0, 8).Select(i => i * size).ToArray(),
        Enumerable.Range(0, 8).Select(i => i * size * 2).ToArray(),
        Enumerable.Range(0, 8).Select(i => (7 - i) * size).ToArray()
    ];

    private static IEnumerable<uint[]> Stack()
    {
        // twelve words are saved as a block of eight and one of four.
        foreach (var count in new[] { 4, 8, 12 })
        {
            var registers = Enumerable.Range(0, count).Select(i => (Register: (uint)(32 - count + i), Offset: 16 + i * 4)).ToArray();
            yield return [.. registers.Select(slot => D(36, slot.Register, 1, slot.Offset)), Return];
            yield return [.. registers.Select(slot => D(32, slot.Register, 1, slot.Offset)), Return];
        }
        // two words written one by one and read back as a double.
        yield return [D(36, 3, 1, -8), D(36, 4, 1, -4), D(50, 1, 1, -8), Return];
    }

    private static IEnumerable<uint[]> StackFprs()
    {
        // callee-saved registers as mwcc writes them, the double and then both lanes.
        foreach (var count in new[] { 2, 9 })
        {
            yield return SaveStackFprs(count);
            yield return [.. StackSlots(count).SelectMany(slot => new[]
                { Psq(56, slot.Register, 1, slot.Offset + 8, 0, 0), D(50, slot.Register, 1, slot.Offset) }), Return];
        }
    }

    private static IEnumerable<(uint Register, int Offset)> StackSlots(int count) =>
        Enumerable.Range(0, count).Select(i => (31 - (uint)i, count * 8 + (count - 1 - i) * 16));

    private static uint[] SaveStackFprs(int count) =>
        [.. StackSlots(count).SelectMany(slot => new[]
            { D(54, slot.Register, 1, slot.Offset), Psq(60, slot.Register, 1, slot.Offset + 8, 0, 0) }), Return];

    private static IEnumerable<uint[]> Singles()
    {
        uint[] loads = [D(48, 1, 3, 0), D(48, 2, 3, 4), D(48, 3, 3, 8)];
        foreach (var offset in new[] { 0, 4 })
        {
            foreach (uint xo in new uint[] { 18, 20, 21 })
                yield return [.. loads, Single(xo, 4, 1, 2), D(52, 4, 4, offset), Return];
            yield return [.. loads, Single(25, 4, 1, 0, 2), D(52, 4, 4, offset), Return];
            foreach (uint xo in new uint[] { 28, 29, 30, 31 })
                yield return [.. loads, Single(xo, 4, 1, 3, 2), D(52, 4, 4, offset), Return];
        }

        // a rounded result is used again next to a loaded single, and next to another rounded one.
        yield return [.. loads, Single(21, 4, 1, 2), Single(25, 5, 4, 0, 2), Single(18, 6, 5, 4), D(52, 6, 4, 0), Return];

        // live-in operands still hold doubles. the multiplier decides whether its low bits are dropped.
        foreach (uint xo in new uint[] { 28, 29, 30, 31 })
        foreach (uint multiplier in new uint[] { 2, 13 })
        {
            yield return [D(48, 2, 3, 0), Single(xo, 4, 11, 12, multiplier), D(52, 4, 4, 0), Return];
            yield return [D(48, 2, 3, 0), Single(xo, 4, 11, 12, multiplier), D(54, 4, 4, 0), Return];
        }
        foreach (uint multiplier in new uint[] { 2, 13 })
        foreach (uint store in new uint[] { 52, 54 })
            yield return [D(48, 2, 3, 0), Single(25, 4, 11, 0, multiplier), D(store, 4, 4, 0), Return];
        foreach (uint xo in new uint[] { 18, 20, 21 })
        foreach (uint store in new uint[] { 52, 54 })
            yield return [Single(xo, 4, 11, 12), D(store, 4, 4, 0), Return];

        foreach (uint xo in new uint[] { 40, 72, 136, 264 })
            yield return [D(48, 1, 3, 0), X(63, xo, 4, 0, 1), D(52, 4, 4, 0), Return];
        yield return [Single(21, 4, 11, 12), X(63, 12, 5, 0, 4), D(52, 5, 4, 0), Return];
        yield return [X(63, 12, 5, 0, 11), D(52, 5, 4, 0), Return];
        // the same value as a single and as a double.
        yield return [D(48, 1, 3, 0), D(52, 1, 4, 0), X(63, 21, 4, 1, 11), D(54, 4, 4, 8), Return];
        yield return [D(48, 1, 3, 0), Single(21, 4, 1, 1), D(52, 4, 4, 0), D(54, 4, 4, 8), Return];
        // a comparison of loaded singles.
        yield return [D(48, 1, 3, 0), D(48, 2, 3, 4), X(63, 0, 0, 1, 2), 0x7C600026, Return];
    }

    private static IEnumerable<uint[]> Pairs()
    {
        uint[] loads = [Psq(56, 1, 3, 0, 0, 0), Psq(56, 2, 3, 8, 0, 0), Psq(56, 3, 3, 16, 0, 0)];
        foreach (var word in PairedWords(4))
        {
            yield return [.. loads, word, Psq(60, 4, 4, 0, 0, 0), Psq(60, 4, 4, 24, 0, 0), Psq(60, 4, 4, -8, 0, 0), Return];
            // without a native result the operands go through the ordinary pair again.
            yield return [.. loads, word, Mffs4 + (1u << 21), Psq(60, 4, 4, 0, 1, 0), Return];
        }
        // rounded singles fill both lanes of a pair, and a pair's first lane is a known single.
        foreach (uint xo in new uint[] { 18, 20, 21 })
        {
            yield return [D(48, 1, 3, 0), Single(21, 1, 1, 1), Psq(56, 2, 3, 8, 0, 0), X(4, xo, 4, 2, 1), Psq(60, 4, 4, 0, 0, 0), Return];
            yield return [Psq(56, 1, 3, 0, 0, 0), Psq(56, 2, 3, 8, 0, 0), Single(xo, 4, 1, 2), D(52, 4, 4, 0), Return];
        }
        // the first lane of a calculated pair is already rounded.
        yield return [.. loads, X(4, 21, 4, 1, 2), Single(21, 5, 4, 1), D(52, 5, 4, 0), Return];
        yield return [X(4, 21, 4, 11, 12), Psq(60, 4, 4, 0, 0, 0), Return];
    }

    private static IEnumerable<uint> PairedWords(uint destination)
    {
        foreach (uint xo in new uint[] { 18, 20, 21, 528, 560, 592, 624 }) yield return X(4, xo, destination, 1, 2);
        foreach (uint xo in new uint[] { 12, 13, 25 }) yield return X(4, xo, destination, 1, 0, 3);
        foreach (uint xo in new uint[] { 10, 11, 14, 15, 28, 29, 30, 31 }) yield return X(4, xo, destination, 1, 2, 3);
        foreach (uint xo in new uint[] { 40, 264 }) yield return X(4, xo, destination, 0, 2);
    }

    private static IEnumerable<uint[]> ExtendedMoves()
    {
        // paired moves of doubles keep the extended exponent in both lanes.
        foreach (var second in new[] { D(50, 3, 3, 8), Psq(56, 3, 3, 8, 0, 0) })
        {
            uint[] loads = [D(50, 2, 3, 0), second, D(50, 5, 3, 16)];
            foreach (uint xo in new uint[] { 40, 72, 136, 264, 24, 26 })
                yield return [.. loads, X(4, xo, 1, 0, 2), Psq(60, 1, 4, 0, 0, 0), Return];
            foreach (uint xo in new uint[] { 528, 560, 592, 624 })
                yield return [.. loads, X(4, xo, 1, 2, 3), Psq(60, 1, 4, 0, 0, 0), Return];
            foreach (uint xo in new uint[] { 10, 11, 23 })
                yield return [.. loads, X(4, xo, 1, 2, 3, 5), Psq(60, 1, 4, 0, 0, 0), Return];
        }
    }

    private static IEnumerable<uint[]> SeparateLanes()
    {
        // a scalar write keeps the second lane, which then lives apart from the first.
        uint[] use = [X(4, 21, 4, 1, 2), Psq(60, 4, 4, 0, 0, 0), Psq(60, 1, 4, 8, 0, 0), Return];
        yield return [Psq(56, 1, 3, 0, 0, 0), D(50, 1, 3, 8), .. use];
        yield return [Psq(56, 2, 3, 0, 0, 0), Psq(56, 1, 3, 8, 0, 0), X(63, 72, 1, 0, 2), .. use];
        // only one way in replaces the first lane.
        yield return [Psq(56, 1, 3, 0, 0, 0), 0x2C050000, 0x41820008, D(50, 1, 3, 8), .. use];
        foreach (uint xo in new uint[] { 0, 32, 64, 96 })
            yield return [Psq(56, 1, 3, 0, 0, 0), D(50, 1, 3, 8), Psq(56, 2, 3, 16, 0, 0), X(4, xo, 0, 1, 2), 0x7C600026, Return];
    }

    private static IEnumerable<uint[]> ResultFlags()
    {
        // mffs reads the class of the last result, so every kind of result has to publish it.
        yield return [X(63, 21, 1, 2, 3), Mffs4, Return];
        yield return [Single(21, 1, 2, 3), Mffs4, Return];
        yield return [X(63, 0, 0, 2, 3), Mffs4, Return];
        yield return [X(4, 21, 1, 2, 3), Mffs4, Return];
        yield return [X(4, 11, 1, 2, 3, 5), Mffs4, Return];
        yield return [X(4, 32, 0, 2, 3), Mffs4, Return];
        // the second lane is separate because f2 is a double.
        yield return [D(50, 2, 3, 0), X(4, 24, 1, 0, 2), Mffs4, Psq(60, 1, 4, 0, 0, 0), Return];
        yield return [D(50, 2, 3, 0), X(4, 11, 1, 2, 3, 5), Mffs4, Psq(60, 1, 4, 0, 0, 0), Return];
    }

    private static IEnumerable<(TranslationOptions Options, uint[] Words)> Quantized()
    {
        // every format, as one value or two, through pointers and the stack.
        foreach (var (gqr, _) in Formats)
        foreach (uint w in new uint[] { 0, 1 })
        foreach (var (register, offset) in new (uint, int)[] { (3, 0), (3, -8), (3, 16), (1, 0), (1, 8), (1, 24) })
        {
            yield return (KnownFormats, [Psq(56, 1, register, offset, w, gqr), Psq(60, 1, register, offset + 32, w, gqr), Return]);
            // a scalar from the caller, a loaded single and a double.
            yield return (KnownFormats, [Psq(60, 3, register, offset, w, gqr), Return]);
            yield return (KnownFormats, [D(48, 3, 4, 0), Psq(60, 3, register, offset, w, gqr), Return]);
            yield return (KnownFormats, [D(50, 3, 4, 0), Psq(60, 3, register, offset, w, gqr), Return]);
        }
        // a format known on entry lets two accesses share a pointer, with or without a check.
        foreach (var (gqr, value) in Formats)
        {
            var known = Standard with { GqrEntryConstants = Gqrs(($"gqr{gqr}", value)) };
            foreach (uint w in new uint[] { 0, 1 })
            {
                yield return (KnownFormats, SharedPointer(w, gqr));
                yield return (known, SharedPointer(w, gqr));
                yield return (known with { GqrConstantsRequireRuntimeGuard = true }, SharedPointer(w, gqr));
            }
        }

        // unknown formats. two accesses on one base share its pointer.
        var guess = Standard with { GqrEntryConstants = Gqrs(("gqr2", 0x00040004)) };
        var guarded = guess with { GqrConstantsRequireRuntimeGuard = true };
        var guardedFloats = guarded with { GqrEntryConstants = Gqrs(("gqr2", 0)) };
        foreach (uint w in new uint[] { 0, 1 })
        {
            yield return (guardedFloats, [Psq(56, 1, 1, 8, w, 2), Psq(60, 3, 1, 24, w, 2), Return]);
            yield return (guardedFloats, [Psq(56, 1, 3, 8, w, 2), Psq(60, 3, 4, 24, w, 2), Return]);
            foreach (uint gqr in new uint[] { 2, 3 })
            {
                uint[] pointer = [Psq(56, 1, 3, 0, w, gqr), Psq(60, 1, 4, 0, w, gqr), Return];
                uint[] stack = [Psq(56, 1, 1, 8, w, gqr), Psq(60, 1, 1, 24, w, gqr), Return];
                foreach (var options in new[] { Standard, guess, guarded })
                {
                    yield return (options, pointer);
                    yield return (options, SharedPointer(w, gqr));
                    yield return (options, stack);
                }
            }
        }
    }

    private static uint[] SharedPointer(uint w, uint gqr) =>
    [
        Psq(56, 1, 3, 0, w, gqr), Psq(56, 2, 3, 8, w, gqr), Psq(60, 1, 4, 0, w, gqr), Psq(60, 2, 4, 8, w, gqr), Return
    ];

    private static IEnumerable<uint[]> SquareRoots()
    {
        // __ieee754_sqrt from the last doubling before its loops to the end of the second one.
        yield return
        [
            0x54050FFE, 0x7C863214, 0x7CC52214, 0x7C000214, 0x39200000, 0x39600000, 0x39400000, 0x39800000,
            0x3CE00020, 0x48000030, 0x7C8B3A14, 0x7C043000, 0x41810010, 0x7D643A14, 0x7CC43050, 0x7D8C3A14,
            0x54050FFE, 0x7C863214, 0x7CC52214, 0x7C000214, 0x54E7F87E, 0x2C070000, 0x4082FFD0, 0x3CE08000,
            0x4800006C, 0x7C0B3000, 0x7D655B78, 0x7D093A14, 0x41800010, 0x40820044, 0x7C080040, 0x4181003C,
            0x55040000, 0x7D283A14, 0x3C848000, 0x28040000, 0x40820010, 0x55240001, 0x40820008, 0x396B0001,
            0x7C004040, 0x7CC53050, 0x40800008, 0x38C6FFFF, 0x7C080050, 0x7D4A3A14, 0x54050FFE, 0x7C863214,
            0x7CC52214, 0x7C000214, 0x54E7F87E, 0x2C070000, 0x4082FF94, Return
        ];
    }

    private static IEnumerable<(uint, uint[], TranslationOptions)> Resumable(uint address)
    {
        // the continuation dispatcher keeps these functions from holding a gqr in a local.
        var callee = address;
        yield return (callee, [0x38630002, Return], Standard);
        var options = Standard with { LrContinuationCallTargets = new HashSet<uint> { callee } };
        // a resume before the load needs scalar f31 even though the call site has the pair.
        const uint pairedResume = Extra + 4 * Stride;
        yield return (pairedResume,
        [
            0x7CA802A6, Psq(56, 31, 3, 0, 0, 3), Call(pairedResume + 8, callee),
            Psq(60, 31, 3, 8, 0, 3), 0x7CA803A6, Return
        ], options);
        foreach (uint w in new uint[] { 0, 1 })
        foreach (uint gqr in new uint[] { 3, 5 })
        {
            address += Stride;
            yield return (address,
            [
                0x7CA802A6, Call(address + 4, callee), Psq(56, 1, 3, 0, w, gqr), Psq(60, 1, 3, 8, w, gqr),
                0x7CA803A6, Return
            ], options);
        }
    }

    private static IEnumerable<(uint, uint[], TranslationOptions)> StateFree(uint address)
    {
        // leaves whose callers pass registers directly, so the body cannot use the cpu context.
        var guess = Standard with { GqrEntryConstants = Gqrs(("gqr2", 0x00040004)) };
        var guarded = guess with { GqrConstantsRequireRuntimeGuard = true };
        var leaves = new List<(uint Address, uint[] Words, TranslationOptions Options)>();
        void Leaf(TranslationOptions options, params uint[] words) =>
            leaves.Add((address + (uint)leaves.Count * 2 * Stride, words, options));
        foreach (uint w in new uint[] { 0, 1 })
        {
            foreach (uint gqr in new uint[] { 3, 5 })
            foreach (uint register in new uint[] { 3, 1 })
            {
                Leaf(Standard, Psq(56, 1, register, 8, w, gqr), Return);
                Leaf(Standard, Psq(60, 1, register, 8, w, gqr), Return);
            }
            foreach (uint gqr in new uint[] { 2, 3, 5 })
            {
                Leaf(guess, Psq(56, 1, 3, 0, w, gqr), Psq(56, 2, 3, 8, w, gqr), Return);
                Leaf(guess, Psq(60, 1, 3, 0, w, gqr), Psq(60, 2, 3, 8, w, gqr), Return);
            }
            foreach (uint register in new uint[] { 3, 1 })
            {
                Leaf(FloatPairs, Psq(56, 1, register, 8, w, 0), Return);
                Leaf(FloatPairs, Psq(60, 1, register, 8, w, 0), Return);
                // the unexpected format goes through the plain helper here.
                Leaf(guarded, Psq(56, 1, register, 8, w, 2), Return);
                Leaf(guarded, Psq(60, 1, register, 8, w, 2), Return);
            }
        }

        var variantAddress = address + (uint)leaves.Count * 2 * Stride;
        leaves.Add((Extra + 5 * Stride, [0xFC011000, Return], Standard));
        var translator = TranslatorFor(leaves.Select(leaf => (leaf.Address, leaf.Words)).ToArray());
        foreach (var (entry, words, options) in leaves)
        {
            var (body, call) = StateFreeLeaf(translator, entry, options);
            yield return (entry, words, body);
            var caller = entry + Stride;
            yield return (caller, [0x38840001, Call(caller + 4, entry), 0x38840001, Return], call);
        }
        foreach (var program in CallSiteVariant(variantAddress)) yield return program;
    }

    private static IEnumerable<(uint, uint[], TranslationOptions)> CallSiteVariant(uint leaf)
    {
        // one caller drops two of the three results, so it gets a copy that only returns r3.
        uint[] words = [0x38630001, 0x38840001, 0x38A50001, Return];
        var all = leaf + Stride;
        var one = all + Stride;
        uint[] oneWords = [Call(one, leaf), 0x38800000, 0x38A00000, Return];
        var translator = TranslatorFor((leaf, words), (one, oneWords));
        var (body, options) = StateFreeLeaf(translator, leaf, Standard);
        var site = Assert.Single(GuestStateLivenessAnalyzer.Analyze(
            translator.Discover(one, Standard).Ssa.Function, options.GuestAbiContracts!, GuestStateMask.Full).DirectCalls);
        Assert.Equal(1u << 3, site.Outputs.Gpr);
        var variant = new GuestStateFreeCallVariant(leaf, $"func_{leaf:X8}_statefree_v0",
            options.StateFreeAbiContracts![leaf] with { GprReadBeforeWriteMask = 1u << 3, GprPossibleWriteMask = 1u << 3 });
        yield return (leaf, words, body with { StateFreeEntryVariants = [variant] });
        yield return (all, [Call(all, leaf), Return], options);
        yield return (one, oneWords, options with
        {
            StateFreeCallSiteVariants = new Dictionary<GuestStateFreeCallSiteKey, GuestStateFreeCallVariant>
            {
                [new(site.BlockLabel, leaf, site.CallOrdinal)] = variant
            }
        });
    }

    private static (TranslationOptions Body, TranslationOptions Call) StateFreeLeaf(
        FunctionTranslator translator, uint leaf, TranslationOptions options)
    {
        var function = translator.Discover(leaf, options).Ssa.Function;
        var planned = CxxLinearCodeGenerator.WithLeafCallFacts(function, GuestAbiContractAnalyzer.Analyze(function));
        Assert.True(CxxLinearCodeGenerator.StateFreeFitsRegisterBudget(planned));
        var contract = planned;
        for (var pass = 0; pass < 8; pass++)
        {
            var call = Standard with
            {
                GuestAbiContracts = new Dictionary<uint, GuestAbiContract> { [leaf] = planned },
                StateFreeAbiContracts = new Dictionary<uint, GuestAbiContract> { [leaf] = contract },
                StateFreeCallSymbols = new Dictionary<uint, string> { [leaf] = $"func_{leaf:X8}_statefree" }
            };
            var body = call with
            {
                EmitStateFreeLeafVariant = true,
                GqrEntryConstants = options.GqrEntryConstants,
                GqrConstantsRequireRuntimeGuard = options.GqrConstantsRequireRuntimeGuard,
                GqrInvariants = options.GqrInvariants
            };
            // callers declare the signature of the lowered body, as the cli's own prepass does.
            var emitted = translator.Translate(leaf, body).Emission!.StateFree!;
            var refined = planned with
            {
                GprReadBeforeWriteMask = emitted.GprInputMask,
                GprPossibleWriteMask = emitted.Contract.GprPossibleWriteMask & planned.GprPossibleWriteMask,
                FprReadBeforeWriteMask = emitted.Contract.FprReadBeforeWriteMask,
                FprPossibleWriteMask = emitted.Contract.FprPossibleWriteMask & planned.FprPossibleWriteMask,
                CrReadBeforeWriteMask = emitted.Contract.CrReadBeforeWriteMask,
                GqrReadBeforeWriteMask = emitted.Contract.GqrReadBeforeWriteMask,
                HidReadBeforeWriteMask = emitted.Contract.HidReadBeforeWriteMask,
                HidPossibleWriteMask = (byte)(emitted.Contract.HidPossibleWriteMask & planned.HidPossibleWriteMask),
                ReadsXerBeforeWrite = emitted.Contract.ReadsXerBeforeWrite,
                ReadsCtrBeforeWrite = emitted.Contract.ReadsCtrBeforeWrite,
                ReadsLrBeforeWrite = emitted.Contract.ReadsLrBeforeWrite
            };
            if (refined == contract) return (body, call);
            contract = refined;
        }
        throw new InvalidOperationException($"the state-free signature of 0x{leaf:X8} did not settle");
    }

    private static FunctionTranslator TranslatorFor(params (uint Address, uint[] Words)[] programs) =>
        new(TranslatorCppTestHarness.CreateImage(programs.SelectMany(program =>
            program.Words.Select((word, index) => (program.Address + (uint)index * 4, word))).ToArray()), guardCode: true);

    private static Dictionary<string, uint> Gqrs(params (string Name, uint Value)[] values) =>
        values.ToDictionary(pair => pair.Name, pair => pair.Value);

    private static uint D(uint opcode, uint register, uint address, int offset) =>
        (opcode << 26) | (register << 21) | (address << 16) | unchecked((ushort)offset);

    private static uint Lis(uint register, uint value) => D(15, register, 0, unchecked((short)value));

    private static uint X(uint opcode, uint extended, uint d, uint a, uint b, uint c = 0) =>
        (opcode << 26) | (d << 21) | (a << 16) | (b << 11) | (c << 6) | (extended << 1);

    private static uint Single(uint extended, uint d, uint a, uint b, uint c = 0) => X(59, extended, d, a, b, c);

    private static uint Psq(uint opcode, uint register, uint address, int offset, uint w, uint gqr) =>
        (opcode << 26) | (register << 21) | (address << 16) | (w << 15) | (gqr << 12) | (unchecked((uint)offset) & 0xFFF);

    private static uint Call(uint from, uint to) => 0x48000001 | (unchecked(to - from) & 0x03FFFFFC);
}
