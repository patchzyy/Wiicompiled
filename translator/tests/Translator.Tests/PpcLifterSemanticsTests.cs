using System.Globalization;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Translation;
using Xunit;

namespace Translator.Tests;

public class PpcLifterSemanticsTests
{
    private const uint Entry = 0x80001000;

    [Fact]
    public void BranchToNextInstructionWritesLinkWithoutCallingTheFallthrough()
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x7C0802A6),      // mflr r0
            (Entry + 4, 0x48000005),  // bl .+4
            (Entry + 8, 0x38840001),  // addi r4,r4,1
            (Entry + 12, 0x7C6802A6), // mflr r3
            (Entry + 16, 0x7C0803A6), // mtlr r0
            (Entry + 20, 0x4E800020)); // blr
        var result = new FunctionTranslator(image).Discover(
            Entry, TranslationOptions.Default with { EnableLeafInlining = false });
        var ir = result.LinearIr.Blocks.SelectMany(block => block.Instructions).ToArray();

        Assert.DoesNotContain(ir, op => op is IrCall or IrIndirectCall);
        Assert.Contains(new IrAssign("lr", IrValue.Imm(unchecked((int)(Entry + 8)))), ir);
        Assert.Contains(new IrAssign("r3", IrValue.Register("lr")), ir);
        Assert.Single(ir, op => op is IrBinary { Destination: "r4", Op: "add" });
    }

    [Theory]
    [InlineData(true)]
    [InlineData(false)]
    public void BranchToNextAddressOutsideSliceTransfersControlOnce(bool knownEntry)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x48000005), // bl .+4
            (Entry + 4, 0x4E800020));
        var result = new FunctionTranslator(image).Discover(Entry, TranslationOptions.Default with
        {
            MaxBytes = 4,
            KnownFunctionEntryPoints = knownEntry ? new HashSet<uint> { Entry + 4 } : null,
            EnableLeafInlining = false
        });
        var ir = result.LinearIr.Blocks.SelectMany(block => block.Instructions).ToArray();

        var link = Assert.Single(ir.OfType<IrAssign>(), assign => assign.Destination == "lr");
        Assert.Equal(unchecked((int)(Entry + 4)), link.Value.Constant);
        Assert.Equal("0x80001004", Assert.Single(ir.OfType<IrCall>()).Target);
    }

    [Fact]
    public void SignedImmediatesAreIndependentOfTheHostMinusSign()
    {
        var saved = CultureInfo.CurrentCulture;
        var culture = (CultureInfo)CultureInfo.InvariantCulture.Clone();
        culture.NumberFormat.NegativeSign = "\u2212";
        try
        {
            CultureInfo.CurrentCulture = culture;
            var lifted = new PpcLifter().Lift([
                PpcDecoder.Decode(Entry, 0x1C648000),      // mulli r3,r4,-32768
                PpcDecoder.Decode(Entry + 4, 0x2064FFFF),  // subfic r3,r4,-1
                PpcDecoder.Decode(Entry + 8, 0x2C04FF80),  // cmpwi r4,-128
                PpcDecoder.Decode(Entry + 12, 0x2F84FFFF), // cmpwi cr7,r4,-1
                PpcDecoder.Decode(Entry + 16, 0x3064FFF0), // addic r3,r4,-16
                PpcDecoder.Decode(Entry + 20, 0x3464FFFF), // addic. r3,r4,-1
                PpcDecoder.Decode(Entry + 24, 0x3C648000)  // addis r3,r4,-32768
            ]);

            Assert.Equal(-32768, Assert.IsType<IrBinary>(lifted[0].Ir[0]).Right.Constant);
            Assert.Equal(-1, Assert.IsType<IrBinary>(lifted[1].Ir[0]).Left.Constant);
            Assert.Equal(-128, Assert.IsType<IrSetCrField>(lifted[2].Ir[0]).Right.Constant);
            Assert.Equal(-1, Assert.IsType<IrSetCrField>(lifted[3].Ir[0]).Right.Constant);
            Assert.Equal(-16, Assert.IsType<IrBinary>(lifted[4].Ir[0]).Right.Constant);
            Assert.Equal(-1, Assert.IsType<IrBinary>(lifted[5].Ir[0]).Right.Constant);
            Assert.Equal(int.MinValue, Assert.IsType<IrBinary>(lifted[6].Ir[0]).Right.Constant);
        }
        finally
        {
            CultureInfo.CurrentCulture = saved;
        }
    }

    [Theory]
    [InlineData(0x84630004u)] // lwzu
    [InlineData(0x8C630004u)] // lbzu
    [InlineData(0xA4630004u)] // lhzu
    [InlineData(0xAC630004u)] // lhau
    [InlineData(0x7C63206Eu)] // lwzux
    [InlineData(0x7C6320EEu)] // lbzux
    [InlineData(0x7C63226Eu)] // lhzux
    [InlineData(0x7C6322EEu)] // lhaux
    public void IntegerLoadWithUpdateRejectsDestinationAsBase(uint word)
    {
        AssertInvalid(PpcDecoder.Decode(Entry, word), "rA=rD");
    }

    [Theory]
    [InlineData(0x7C64186Eu)] // lwzux r3,r4,r3
    [InlineData(0x9463FFFCu)] // stwu r3,-4(r3)
    [InlineData(0xC4630004u)] // lfsu f3,4(r3)
    public void OtherRegisterOverlapsRemainValid(uint word)
    {
        var lifted = Assert.Single(new PpcLifter().Lift([PpcDecoder.Decode(Entry, word)]));
        Assert.Contains(lifted.Ir, op => op is IrLoad or IrStore);
    }

    [Theory]
    [InlineData(0x4C000420u)] // bcctr
    [InlineData(0x4E000421u)] // bcctrl
    public void BranchToCounterCannotAlsoDecrementIt(uint word)
    {
        AssertInvalid(PpcDecoder.Decode(Entry, word), "cannot decrement ctr");
    }

    [Fact]
    public void RawStoreHalfwordUpdateAlsoRejectsZeroBase()
    {
        AssertInvalid(PpcInstruction.Synthetic(Entry, 0xB4600004, "opc_45", []), "rA=0");
    }

    [Theory]
    [InlineData(0x7C642816u, "xo_11")]
    [InlineData(0x7C642817u, "xo_11")]
    [InlineData(0x7C642896u, "xo_75")]
    [InlineData(0x7C642897u, "xo_75")]
    public void RawMultiplyHighHonorsRecordBit(uint word, string mnemonic)
    {
        var lifter = new PpcLifter();
        var decoded = Assert.Single(lifter.Lift([PpcDecoder.Decode(Entry, word)]));
        var raw = Assert.Single(lifter.Lift([PpcInstruction.Synthetic(Entry, word, mnemonic, [])]));
        Assert.Equal(decoded.Ir, raw.Ir);
        Assert.Equal((word & 1) != 0, raw.Ir[^1] is IrSetCrField { FieldIndex: 0 });
    }

    private static void AssertInvalid(PpcInstruction instruction, string reason)
    {
        var lifter = new PpcLifter();
        Assert.Throws<InvalidOperationException>(() => lifter.Lift([instruction]));
        var lifted = Assert.Single(lifter.Lift([instruction], allowUnsupported: true));
        var invalid = Assert.IsType<IrUndefined>(Assert.Single(lifted.Ir));
        Assert.Equal(instruction.Word, invalid.RawInstruction);
        Assert.Contains(reason, invalid.Reason ?? string.Empty, StringComparison.Ordinal);
    }
}
