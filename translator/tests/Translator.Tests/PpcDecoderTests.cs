using Translator.Core.Disassembly;

namespace Translator.Tests;

public sealed class PpcDecoderTests
{
    private const uint Entry = 0x80001000;

    [Theory]
    [InlineData(0x40050023u, "bcl", "0, 5, cr1, 0x00000020")]
    [InlineData(0x41820010u, "beq", "0x80001010")]
    [InlineData(0x41860010u, "beq", "cr1, 0x80001010")]
    [InlineData(0x4BFFFFFCu, "b", "0x80000FFC")]
    [InlineData(0x48000043u, "bl", "0x00000040")]
    [InlineData(0x4D840000u, "mcrf", "cr3, cr1")]
    [InlineData(0x4C221B82u, "cror", "crb1, crb2, crb3")]
    [InlineData(0x280755AAu, "cmplwi", "r7, 21930")]
    [InlineData(0x2B0755AAu, "cmplwi", "cr6, r7, 21930")]
    [InlineData(0x1C64FFFEu, "mulli", "r3, r4, -2")]
    [InlineData(0x756C1234u, "andis.", "r12, r11, 4660")]
    [InlineData(0xA16CFFF8u, "lhz", "r11, -0x8(r12)")]
    [InlineData(0xDD1E0030u, "stfdu", "f8, 0x30(r30)")]
    [InlineData(0xE53FB5ABu, "psq_lu", "f9, 0x5AB(r31), 1, 3")]
    [InlineData(0xF55EFFFFu, "psq_stu", "f10, -0x1(r30), 1, 7")]
    [InlineData(0x10221E0Cu, "psq_lx", "f1, r2, r3, 1, 4")]
    [InlineData(0x10221A4Eu, "psq_stux", "f1, r2, r3, 0, 4")]
    [InlineData(0x100C6FECu, "dcbz_l", "r12, r13")]
    [InlineData(0x7CA63839u, "and.", "r6, r5, r7")]
    [InlineData(0x7DCF3E71u, "srawi.", "r15, r14, 7")]
    [InlineData(0x7C642C15u, "addco.", "r3, r4, r5")]
    [InlineData(0x7CD0E2A6u, "mfspr", "r6, 912")]
    [InlineData(0x7D51E3A6u, "mtspr", "913, r10")]
    [InlineData(0x7DCD42E6u, "mftbu", "r14")]
    [InlineData(0x7C221C2Eu, "lfsx", "f1, r2, r3")]
    [InlineData(0x7C4327AEu, "stfiwx", "f2, r3, r4")]
    [InlineData(0x7C0D77ACu, "icbi", "r13, r14")]
    [InlineData(0x60000000u, "nop", "r0, r0, 0")]
    [InlineData(0x7C221A82u, "xo_321", "")]
    [InlineData(0x4C0003FEu, "unk19", "")]
    [InlineData(0x10221822u, "opc_4_17", "")]
    [InlineData(0xEC221936u, "opc_59", "")]
    [InlineData(0xFC221836u, "fp_27", "")]
    public void DecodesFieldsIntoOperandsInAssemblyOrder(uint word, string mnemonic, string operands)
    {
        var instruction = PpcDecoder.Decode(Entry, word);
        Assert.Equal(mnemonic, instruction.Mnemonic);
        Assert.Equal(operands, instruction.OperandText);
    }

    [Theory]
    [InlineData(0x4E800020u, true, false, false)] // blr
    [InlineData(0x4E800021u, false, true, false)] // blrl
    [InlineData(0x4D860020u, true, false, true)] // beqlr cr1
    [InlineData(0x4C870021u, false, true, true)] // bnslrl cr1
    [InlineData(0x4E800420u, true, false, false)] // bctr
    [InlineData(0x4E800421u, false, true, false)] // bctrl
    [InlineData(0x4C890420u, false, false, true)] // bcctr 4,9
    [InlineData(0x4C000064u, true, false, false)] // rfi
    [InlineData(0x4C00012Cu, false, false, false)] // isync
    [InlineData(0x48000010u, false, false, false)] // b
    [InlineData(0x48000011u, false, true, false)] // bl
    [InlineData(0x41820010u, false, false, true)] // beq
    [InlineData(0x41820011u, false, true, true)] // beql
    [InlineData(0x3109FFFCu, false, false, false)] // addic
    [InlineData(0x3509FFFCu, false, false, true)] // addic.
    [InlineData(0x712A0055u, false, false, true)] // andi.
    [InlineData(0x7C64292Du, false, false, true)] // stwcx.
    [InlineData(0xFC021800u, false, false, true)] // fcmpu
    [InlineData(0x11842800u, false, false, true)] // ps_cmpu0
    public void ControlFlowFlagsFollowTheEncoding(uint word, bool isReturn, bool isCall, bool isConditional)
    {
        var instruction = PpcDecoder.Decode(Entry, word);
        Assert.Equal(isReturn, instruction.IsReturn);
        Assert.Equal(isCall, instruction.IsCall);
        Assert.Equal(isConditional, instruction.IsConditionalBranch);
    }
}
