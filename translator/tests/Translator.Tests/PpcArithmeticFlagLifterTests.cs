using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;

namespace Translator.Tests;

public sealed class PpcArithmeticFlagLifterTests
{
    [Theory]
    [InlineData(0x7C642D14u, "PPC_Addeo", false)]
    [InlineData(0x7C642D15u, "PPC_Addeo", true)]
    [InlineData(0x7C640590u, "PPC_Subfzeo", false)]
    [InlineData(0x7C640591u, "PPC_Subfzeo", true)]
    public void ExtendedArithmeticUpdatesXerBeforeOptionalCr0Record(uint word, string helper, bool record)
    {
        var instruction = PpcDecoder.Decode(0x80001000, word);
        var ir = Assert.Single(new PpcLifter().Lift([instruction])).Ir;
        var call = Assert.IsType<IrCall>(ir[0]);
        Assert.Equal(helper, call.Target);
        Assert.Equal("r3", call.Destination);
        var operands = helper == "PPC_Addeo"
            ? new[] { IrValue.Register("r4"), IrValue.Register("r5") }
            : new[] { IrValue.Register("r4") };
        Assert.Equal(operands, call.Arguments);

        Assert.Equal(record ? 2 : 1, ir.Count);
        if (record)
            Assert.Equal(new IrSetCrField(0, IrValue.Register("r3"), IrValue.Imm(0), false), ir[1]);
    }
}
