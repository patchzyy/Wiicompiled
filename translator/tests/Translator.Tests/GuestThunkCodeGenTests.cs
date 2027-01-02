using System;
using System.Collections.Generic;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

public sealed class GuestThunkCodeGenTests
{
    [Fact]
    public void FprSaveAndRestoreUseEightByteInlineHelpers()
    {
        var save = Emit(0x800214F8u);
        var restore = Emit(0x80021544u);

        Assert.Contains("MemoryInline::FlatWriteFloat64D<-72>(r11, f23.d);", save, StringComparison.Ordinal);
        Assert.Contains("f23.d = MemoryInline::FlatReadFloat64D<-72>(r11);", restore, StringComparison.Ordinal);
    }

    [Theory]
    [InlineData(0x8002156Cu, "WriteResolved32")]
    [InlineData(0x800215B8u, "ReadResolved32")]
    [InlineData(0x800214F8u, "WriteResolvedFloat64")]
    [InlineData(0x80021544u, "ReadResolvedFloat64")]
    public void StackBasedThunkUsesResolvedAccessOfTheRegisterWidth(uint address, string helper)
    {
        var code = Emit(address, new IrBinary("r11", IrValue.Register("r1"), IrValue.Imm(96), "add"));
        Assert.Contains($"MemoryInline::{helper}(guest_thunk_stack, 0u,", code);
    }

    private static string Emit(uint thunkAddress, params IrInstruction[] before)
    {
        var function = new IrFunction("thunk_call", "entry",
        [
            new IrBasicBlock("entry",
            [
                .. before,
                new IrCall(string.Empty, $"func_{thunkAddress:X8}", []),
                new IrReturn(null)
            ])
        ]);
        return new CxxLinearCodeGenerator().Emit(
            0x80004000, new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void), new RepresentationEnvironment());
    }
}
