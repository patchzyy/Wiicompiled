using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;

namespace Translator.Tests;

public sealed class PpcShiftAliasLifterTests
{
    [Theory]
    [InlineData("srwi", 31, false)]
    [InlineData("srwi.", 0, true)]
    [InlineData("srwi.", 31, true)]
    public void ShiftRightImmediateRecordsTheResultOnlyForTheDottedAlias(string mnemonic, int shift, bool record)
    {
        var instruction = PpcInstruction.Synthetic(0x80001000, 0, mnemonic,
            [new PpcRegisterOperand("r3", 3), new PpcRegisterOperand("r4", 4), new PpcImmediateOperand(shift)]);

        var ir = Assert.Single(new PpcLifter().Lift([instruction])).Ir;

        Assert.Equal(record ? 2 : 1, ir.Count);
        Assert.Equal(new IrBinary("r3", IrValue.Register("r4"), IrValue.Imm(shift), "shr"), ir[0]);
        if (record)
            Assert.Equal(new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false), ir[1]);
    }
}
