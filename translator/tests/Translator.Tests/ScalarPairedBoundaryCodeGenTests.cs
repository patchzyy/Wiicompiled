using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Analysis.Representation;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public class ScalarPairedBoundaryCodeGenTests
{
    [Theory]
    [InlineData(0x10020058u, "f1")]    // ps_muls0 f0, f2, f1
    [InlineData(0x1002185cu, "f1")]    // ps_madds0 f0, f2, f1, f3
    [InlineData(0x1002005au, "")]      // ps_muls1
    [InlineData(0x1002185eu, "")]      // ps_madds1
    [InlineData(0x10011420u, "f1,f2")] // ps_merge00 f0, f1, f2
    [InlineData(0x10011460u, "f1")]    // ps_merge01
    [InlineData(0x100114a0u, "f2")]    // ps_merge10
    [InlineData(0x100114e0u, "")]      // ps_merge11
    [InlineData(0x100110d4u, "f1")]    // ps_sum0 f0, f1, f3, f2
    [InlineData(0x100110d6u, "f1,f3")] // ps_sum1
    [InlineData(0x10011000u, "f1,f2")] // ps_cmpu0 cr0, f1, f2
    [InlineData(0x10011040u, "f1,f2")] // ps_cmpo0
    [InlineData(0x10011080u, "")]      // ps_cmpu1
    [InlineData(0x100110c0u, "")]      // ps_cmpo1
    [InlineData(0xf0238000u, "f1")]    // psq_st f1, 0(r3), 1, 0
    [InlineData(0xf0230000u, "")]      // psq_st f1, 0(r3), 0, 0
    public void PairedCallNormalizesOnlyLaneZeroInputs(uint instruction, string expected)
    {
        var memory = new byte[8];
        BinaryPrimitives.WriteUInt32BigEndian(memory, instruction);
        BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(4), 0x4e800020);
        var range = AddressRange.FromStartAndSize(MemoryLayout.RamBase, (uint)memory.Length);
        var image = new ProgramImage(memory, range, range, default, "paired-call");
        var provider = new InferredGuestFunctionAbiProvider(image);
        var target = $"func_{MemoryLayout.RamBase:X8}";
        Assert.True(provider.TryGetGuestFunctionAbi(target, out var abi));
        Assert.Equal(expected, string.Join(",", abi.ScalarFloatArgumentRegisters.Order()));

        var inputs = new[] { IrValue.Register("f4"), IrValue.Register("f5"), IrValue.Register("f6") };
        var code = EmitWithProvider(provider,
            new IrCall("f1", "PPC_PsSum0", inputs),
            new IrCall("f2", "PPC_PsSum0", inputs),
            new IrCall("f3", "PPC_PsSum0", inputs),
            new IrCall(string.Empty, target, [IrValue.Register("f1"), IrValue.Register("f2"), IrValue.Register("f3")]));
        var call = code.IndexOf($"InvokeDirectCpu<0x{MemoryLayout.RamBase:X8}u>", StringComparison.Ordinal);
        Assert.True(call >= 0, code);
        for (int i = 1; i <= 3; ++i)
        {
            var conversion = $"PPC_PsToScalarInline(ctx->fpr[{i}].d)";
            Assert.Equal(expected.Contains($"f{i}"), code[..call].Contains(conversion));
        }
    }

    [Theory]
    [InlineData("add", true)]
    [InlineData("sub", true)]
    [InlineData("mul", true)]
    [InlineData("fdiv", true)]
    [InlineData("fcmp", true)]
    [InlineData("fabs", false)]
    [InlineData("fneg", false)]
    [InlineData("frsp", false)]
    [InlineData("fsqrt", false)]
    [InlineData("fctiw", false)]
    [InlineData("fctiwz", false)]
    public void NormalizesPairedOperandsForEveryScalarFloatOperator(
        string operation,
        bool consumesRightOperand)
    {
        var code = Emit(
            new IrCall("f2", "PPC_PsSum0", new[]
            {
                IrValue.Register("f5"), IrValue.Register("f6"), IrValue.Register("f7")
            }),
            new IrCall("f3", "PPC_PsSum0", new[]
            {
                IrValue.Register("f8"), IrValue.Register("f9"), IrValue.Register("f10")
            }),
            new IrBinary(
                "f4",
                IrValue.Register("f2"),
                consumesRightOperand ? IrValue.Register("f3") : IrValue.Imm(0),
                operation));

        Assert.Contains("PPC_PsToScalarInline(f2.d)", code, StringComparison.Ordinal);
        if (consumesRightOperand)
            Assert.Contains("PPC_PsToScalarInline(f3.d)", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("PPC_PsFromScalar", 1)]
    [InlineData("PPC_Fadds", 2)]
    [InlineData("PPC_Fsubs", 2)]
    [InlineData("PPC_Fmuls", 2)]
    [InlineData("PPC_Fdivs", 2)]
    [InlineData("PPC_Fsqrt", 1)]
    [InlineData("PPC_Fres", 1)]
    [InlineData("PPC_Frsqrte", 1)]
    [InlineData("PPC_Fmadd", 3)]
    [InlineData("PPC_Fmsub", 3)]
    [InlineData("PPC_Fnmadd", 3)]
    [InlineData("PPC_Fnmsub", 3)]
    public void NormalizesEveryPairedScalarHelperOperand(string target, int argumentCount)
    {
        var arguments = Enumerable.Repeat(IrValue.Register("f1"), argumentCount).ToArray();
        var code = Emit(
            new IrCall("f1", "PPC_PsMul", new[]
            {
                IrValue.Register("f5"), IrValue.Register("f6")
            }),
            new IrCall("f2", target, arguments));

        var conversion = target is "PPC_Fadds" or "PPC_Fsubs" or "PPC_Fmuls" or "PPC_Fdivs"
            ? "PpcGetPs0Inline(fpr_pair_1)"
            : "PPC_PsToScalarInline(f1.d)";
        // f1 is unpacked once more on return
        code = code.Replace("f1.d = PPC_PsToScalarInline(f1.d);", "", StringComparison.Ordinal);
        Assert.Equal(
            argumentCount,
            code.Split(conversion, StringSplitOptions.None).Length - 1);
    }

    [Fact]
    public void PreservesScalarDoubleInputForFrsqrte()
    {
        var code = Emit(new IrCall("f2", "PPC_Frsqrte", new[] { IrValue.Register("f1") }));

        Assert.Contains("PPC_Frsqrte(f1.d)", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PPC_PsFromScalarInline(f1.d)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void UnpacksPairedArgumentsAtUnprovenIndirectCallBoundary()
    {
        var code = Emit(
            new IrCall("f1", "PPC_PsMul", new[]
            {
                IrValue.Register("f5"), IrValue.Register("f6")
            }),
            new IrIndirectCall(string.Empty, IrValue.Register("ctr"), new[]
            {
                IrValue.Register("r3"), IrValue.Register("f1")
            }),
            new IrCall("f2", "PPC_PsNeg", new[] { IrValue.Register("f1") }));
        var call = code.IndexOf("InvokeIndirectCpu(ctr & ~3u, ctx, &indirect_site);", StringComparison.Ordinal);

        Assert.True(call >= 0, code);
        Assert.Contains(
            "ctx->fpr[1].d = PPC_PsToScalarInline(ctx->fpr[1].d);",
            code[..call],
            StringComparison.Ordinal);
        Assert.Contains(
            "PPC_PsNegInline(PPC_PsFromScalarInline(f1.d))",
            code[call..],
            StringComparison.Ordinal);
    }

    [Fact]
    public void PreservesUntouchedPairedPayloadAcrossIndirectCall()
    {
        var code = Emit(
            new IrCall("f2", "PPC_PsMul", new[]
            {
                IrValue.Register("f5"), IrValue.Register("f6")
            }),
            new IrIndirectCall(string.Empty, IrValue.Register("ctr"), new[]
            {
                IrValue.Register("r3")
            }),
            new IrCall("f3", "PPC_PsNeg", new[] { IrValue.Register("f2") }));
        var call = code.IndexOf("InvokeIndirectCpu(ctr & ~3u, ctx, &indirect_site);", StringComparison.Ordinal);

        Assert.True(call >= 0, code);
        Assert.Contains(
            "PPC_PsNegInline(f2.d)",
            code[call..],
            StringComparison.Ordinal);
        Assert.DoesNotContain(
            "PPC_PsFromScalarInline(f2.d)",
            code[call..],
            StringComparison.Ordinal);
    }

    [Fact]
    public void UnprovenIndirectF1RemainsConventionalScalarForMixedConsumers()
    {
        var code = Emit(
            new IrIndirectCall(string.Empty, IrValue.Register("ctr"), new[]
            {
                IrValue.Register("r3")
            }),
            new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f14"), false),
            new IrCall("f2", "PPC_PsNeg", new[] { IrValue.Register("f1") }));
        var call = code.IndexOf("InvokeIndirectCpu(ctr & ~3u, ctx, &indirect_site);", StringComparison.Ordinal);

        Assert.True(call >= 0, code);
        Assert.Contains(
            "SetCRFloatResident(cr, 0, f1.d, f14.d);",
            code[call..],
            StringComparison.Ordinal);
        Assert.Contains(
            "PPC_PsNegInline(PPC_PsFromScalarInline(f1.d))",
            code[call..],
            StringComparison.Ordinal);
    }

    [Fact]
    public void UnprovenDirectF1RemainsConventionalScalarForMixedConsumers()
    {
        var code = Emit(
            new IrCall(string.Empty, "func_80002000", Array.Empty<IrValue>()),
            new IrSetCrField(0, IrValue.Register("f1"), IrValue.Register("f14"), false),
            new IrCall("f2", "PPC_PsNeg", new[] { IrValue.Register("f1") }));
        var call = code.IndexOf("InvokeDirectCpu<0x80002000u>(ctx);", StringComparison.Ordinal);

        Assert.True(call >= 0, code);
        Assert.Contains(
            "SetCRFloatResident(cr, 0, f1.d, f14.d);",
            code[call..],
            StringComparison.Ordinal);
        Assert.Contains(
            "PPC_PsNegInline(PPC_PsFromScalarInline(f1.d))",
            code[call..],
            StringComparison.Ordinal);
    }

    [Fact]
    public void PacksImmediateForPairedConsumer()
    {
        var code = Emit(new IrCall("f2", "PPC_PsNeg", new[] { IrValue.Imm(7) }));

        Assert.Contains(
            "PPC_PsNegInline(PPC_PsFromScalarInline(7))",
            code,
            StringComparison.Ordinal);
    }

    [Fact]
    public void PairedMoveReplicatesSingleLoad()
    {
        var code = Emit(
            new IrLoad("f1", new IrAddress("r3", 0), 4),
            new IrCall("f2", "PPC_PsMr", new[] { IrValue.Register("f1") }));

        Assert.Contains("PpcSetPairedFprInline(f2, PPC_PsFromScalarInline(f1.d));", code, StringComparison.Ordinal);
    }

    [Fact]
    public void PairedMoveCopiesBothArchitecturalLanes()
    {
        var code = Emit(new IrCall("f2", "PPC_PsMr", new[] { IrValue.Register("f7") }));

        Assert.Contains(
            "PpcSetPairedFprInline(f2, f7.d);",
            code,
            StringComparison.Ordinal);
        Assert.DoesNotContain("f2.d = f7.d", code, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData("f1")]
    [InlineData("f2")]
    [InlineData("f3")]
    public void DoubleArithmeticKeepsNanOperandPriorityWhenDestinationOverlaps(string destination)
    {
        var left = IrValue.Register("f1");
        var right = IrValue.Register("f2");
        var divide = Emit(new IrBinary(destination, left, right, "fdiv"));
        var multiply = Emit(new IrBinary(destination, left, right, "mul"));
        var add = Emit(new IrBinary(destination, left, right, "add"));
        var subtract = Emit(new IrBinary(destination, left, right, "sub"));

        Assert.Contains($"{destination}.d = PpcFaddInline(f1.d, f2.d);", add, StringComparison.Ordinal);
        Assert.Contains($"{destination}.d = PpcFsubInline(f1.d, f2.d);", subtract, StringComparison.Ordinal);
        Assert.Contains($"{destination}.d = PpcFdivInline(f1.d, f2.d);", divide, StringComparison.Ordinal);
        Assert.Contains($"{destination}.d = PpcFmulInline(f1.d, f2.d);", multiply, StringComparison.Ordinal);
    }

    [Fact]
    public void IntegerMultiplyStaysOnTheIntegerPath()
    {
        var code = Emit(new IrBinary("r3", IrValue.Register("r4"), IrValue.Register("r5"), "mul"));
        Assert.Contains("r4 * r5", code, StringComparison.Ordinal);
        Assert.DoesNotContain("PpcFmulInline", code, StringComparison.Ordinal);
    }

    [Fact]
    public void EmitsArchitecturallyAccurateScalarFloatHelpers()
    {
        var code = Emit(
            new IrCall("f2", "PPC_Fmuls", new[]
            {
                IrValue.Register("f3"), IrValue.Register("f4")
            }),
            new IrCall("f5", "PPC_Fmadd", new[]
            {
                IrValue.Register("f6"), IrValue.Register("f7"), IrValue.Register("f8")
            }),
            new IrCall("f9", "PPC_Fmsub", new[]
            {
                IrValue.Register("f10"), IrValue.Register("f11"), IrValue.Register("f12")
            }),
            new IrCall("f13", "PPC_Fnmadd", new[]
            {
                IrValue.Register("f14"), IrValue.Register("f15"), IrValue.Register("f16")
            }),
            new IrCall("f17", "PPC_Fnmsub", new[]
            {
                IrValue.Register("f18"), IrValue.Register("f19"), IrValue.Register("f20")
            }),
            new IrBinary(
                "f21",
                IrValue.Register("f22"),
                IrValue.Imm(0),
                "frsp"));

        Assert.Contains("PpcFmulsInline(", code, StringComparison.Ordinal);
        Assert.Contains("PpcFmaddInline(", code, StringComparison.Ordinal);
        Assert.Contains("PpcFmsubInline(", code, StringComparison.Ordinal);
        Assert.Contains("PpcFnmaddInline(", code, StringComparison.Ordinal);
        Assert.Contains("PpcFnmsubInline(", code, StringComparison.Ordinal);
        Assert.Contains("PpcForceSingleValueInline(", code, StringComparison.Ordinal);
    }

    private static string Emit(params IrInstruction[] instructions) => EmitWithProvider(null, instructions);

    private static string EmitWithProvider(IGuestFunctionAbiProvider? provider, params IrInstruction[] instructions)
    {
        var body = instructions.Concat(new[] { new IrReturn(null) }).ToArray();
        var function = new IrFunction(
            "scalar_paired_boundary",
            "entry",
            new[] { new IrBasicBlock("entry", body) });
        var types = Enumerable.Range(0, 32).ToDictionary(
            index => $"f{index}",
            _ => (ValueRepresentation)ValueRepresentation.Float64,
            StringComparer.OrdinalIgnoreCase);
        types["r3"] = ValueRepresentation.UInt32;
        types["ctr"] = ValueRepresentation.UInt32;
        return new CxxLinearCodeGenerator(provider).Emit(
            0x80006200,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(
                "scalar_paired_boundary",
                ValueRepresentation.Void),
            new RepresentationEnvironment(types));
    }
}
