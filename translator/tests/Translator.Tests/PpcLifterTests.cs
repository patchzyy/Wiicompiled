using System.Globalization;
using System.Text.RegularExpressions;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Translation;

namespace Translator.Tests;

public sealed class PpcLifterTests
{
    private const uint Entry = 0x80001000;

    private static readonly Regex GuestRegister =
        new(@"^((r|f|cr|gqr)\d+|cr|xer|ctr|lr|msr|hid[0-2]|srr[01])$", RegexOptions.CultureInvariant);

    internal static IReadOnlyList<IrInstruction> Lift(uint word) =>
        Assert.Single(new PpcLifter().Lift([PpcDecoder.Decode(Entry, word)])).Ir;

    // one line of text per instruction. temporaries become t0, t1, ... so only the data flow counts.
    internal static string Text(IEnumerable<IrInstruction> ir)
    {
        var temps = new Dictionary<string, string>();
        return string.Join("; ", ir.Where(op => op is not IrComment).Select(Show));

        string Show(IrInstruction op) => op switch
        {
            IrAssign a => $"{Name(a.Destination)} = {Value(a.Value)}",
            IrBinary { Op: "and" or "or" or "xor", Right.Constant: { } mask } b =>
                $"{Name(b.Destination)} = {Value(b.Left)} {b.Op} 0x{(uint)mask:X}",
            IrBinary b => $"{Name(b.Destination)} = {Value(b.Left)} {b.Op} {Value(b.Right)}",
            IrLoad l => $"{Name(l.Destination)} = load{l.SizeBytes}[{Name(l.Address.Base)}, {l.Address.Offset}]",
            IrStore s => $"store{s.SizeBytes}[{Name(s.Address.Base)}, {s.Address.Offset}] = {Value(s.Source)}",
            IrSetCrField c => $"cr{c.FieldIndex} = {Value(c.Left)} {(c.IsUnsigned ? "cmpu" : "cmp")} {Value(c.Right)}",
            IrCall { Destination: "" } c => $"{c.Target}({Arguments(c.Arguments)})",
            IrCall c => $"{Name(c.Destination)} = {c.Target}({Arguments(c.Arguments)})",
            IrIndirectCall c => $"call {Value(c.Target)}({Arguments(c.Arguments)})",
            IrIndirectJump j => $"goto {Value(j.Target)}",
            IrBranch b => $"if {b.Condition} {b.ConditionRegister} goto {b.TrueLabel} else {b.FalseLabel}",
            IrReturn => "return",
            _ => op.ToString()
        };

        string Arguments(IReadOnlyList<IrValue> arguments) =>
            ReferenceEquals(arguments, PpcLifter.AbiCallArguments) ? "abi" : string.Join(", ", arguments.Select(Value));

        string Value(IrValue value) =>
            value.RegisterName is { } name ? Name(name) : $"{value.Constant}";

        string Name(string name)
        {
            if (GuestRegister.IsMatch(name)) return name;
            if (!temps.TryGetValue(name, out var temp)) temps[name] = temp = $"t{temps.Count}";
            return temp;
        }
    }

    [Theory]
    [InlineData(0x7C632014u, "t0 = r3; r3 = t0 add r4; xer = PPC_UpdateCarryAdd(t0, r4, 0)")] // addc r3,r3,r4
    [InlineData(0x7C641815u, "t0 = r3; r3 = r4 add t0; xer = PPC_UpdateCarryAdd(r4, t0, 0); cr0 = r3 cmp 0")] // addc. r3,r4,r3
    [InlineData(0x7C641810u, "t0 = r3; r3 = t0 sub r4; xer = PPC_UpdateCarrySub(t0, r4)")] // subfc r3,r4,r3
    [InlineData(0x7C632011u, "t0 = r3; r3 = r4 sub t0; xer = PPC_UpdateCarrySub(r4, t0); cr0 = r3 cmp 0")] // subfc. r3,r3,r4
    [InlineData(0x20630008u, "t0 = r3; r3 = 8 sub t0; xer = PPC_UpdateCarrySub(8, t0)")] // subfic r3,r3,8
    [InlineData(0x3063FFF0u, "t0 = r3; r3 = t0 add -16; xer = PPC_UpdateCarryAdd(t0, -16, 0)")] // addic r3,r3,-16
    [InlineData(0x3464FFFFu, "r3 = r4 add -1; xer = PPC_UpdateCarryAdd(r4, -1, 0); cr0 = r3 cmp 0")] // addic. r3,r4,-1
    [InlineData(0x7C631914u, "t0 = r3; t1 = r3; t2 = PPC_GetCarry(); r3 = t0 add t1; r3 = r3 add t2; xer = PPC_UpdateCarryAdd(t0, t1, t2)")] // adde r3,r3,r3
    [InlineData(0x7C642915u, "t0 = PPC_GetCarry(); r3 = r4 add r5; r3 = r3 add t0; xer = PPC_UpdateCarryAdd(r4, r5, t0); cr0 = r3 cmp 0")] // adde. r3,r4,r5
    [InlineData(0x7C630194u, "t0 = r3; t1 = PPC_GetCarry(); r3 = t0 add t1; xer = PPC_UpdateCarryAdd(t0, 0, t1)")] // addze r3,r3
    [InlineData(0x7C640195u, "t0 = PPC_GetCarry(); r3 = r4 add t0; xer = PPC_UpdateCarryAdd(r4, 0, t0); cr0 = r3 cmp 0")] // addze. r3,r4
    [InlineData(0x7C6301D5u, "t0 = r3; t1 = PPC_GetCarry(); r3 = t0 add -1; r3 = r3 add t1; xer = PPC_UpdateCarryAdd(t0, -1, t1); cr0 = r3 cmp 0")] // addme. r3,r3
    [InlineData(0x7C641910u, "t0 = r3; t1 = r4 not 0; t2 = PPC_GetCarry(); r3 = t1 add t0; r3 = r3 add t2; xer = PPC_UpdateCarryAdd(t1, t0, t2)")] // subfe r3,r4,r3
    [InlineData(0x7C632911u, "t0 = r3 not 0; t1 = PPC_GetCarry(); r3 = t0 add r5; r3 = r3 add t1; xer = PPC_UpdateCarryAdd(t0, r5, t1); cr0 = r3 cmp 0")] // subfe. r3,r3,r5
    [InlineData(0x7C630191u, "t0 = r3; t1 = t0 not 0; t2 = PPC_GetCarry(); r3 = t1 add t2; xer = PPC_UpdateCarryAdd(t1, t2, 0); cr0 = r3 cmp 0")] // subfze. r3,r3
    [InlineData(0x7C6301D1u, "t0 = r3; t1 = t0 not 0; t2 = PPC_GetCarry(); r3 = t1 add -1; r3 = r3 add t2; xer = PPC_UpdateCarryAdd(t1, -1, t2); cr0 = r3 cmp 0")] // subfme. r3,r3
    [InlineData(0x7C632E70u, "xer = PPC_UpdateCarryShiftRight(r3, 5); r3 = r3 sar 5")] // srawi r3,r3,5
    [InlineData(0x7C832E31u, "xer = PPC_UpdateCarryShiftRight(r4, r5); r3 = r4 ppc_sraw r5; cr0 = r3 cmp 0")] // sraw. r3,r4,r5
    public void CarryFormsReadTheirSourcesBeforeTheResultIsWritten(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x7C642E14u, "r3 = PPC_Addo(r4, r5)")] // addo r3,r4,r5
    [InlineData(0x7C642E15u, "r3 = PPC_Addo(r4, r5); cr0 = r3 cmp 0")] // addo. r3,r4,r5
    [InlineData(0x7C642C14u, "r3 = PPC_Addco(r4, r5)")] // addco r3,r4,r5
    [InlineData(0x7C642D15u, "r3 = PPC_Addeo(r4, r5); cr0 = r3 cmp 0")] // addeo. r3,r4,r5
    [InlineData(0x7C640595u, "r3 = PPC_Addzeo(r4); cr0 = r3 cmp 0")] // addzeo. r3,r4
    [InlineData(0x7C6405D4u, "r3 = PPC_Addmeo(r4)")] // addmeo r3,r4
    [InlineData(0x7C642C50u, "r3 = PPC_Subfo(r4, r5)")] // subfo r3,r4,r5
    [InlineData(0x7C642C11u, "r3 = PPC_Subfco(r4, r5); cr0 = r3 cmp 0")] // subfco. r3,r4,r5
    [InlineData(0x7C642D10u, "r3 = PPC_Subfeo(r4, r5)")] // subfeo r3,r4,r5
    [InlineData(0x7C640591u, "r3 = PPC_Subfzeo(r4); cr0 = r3 cmp 0")] // subfzeo. r3,r4
    [InlineData(0x7C6405D0u, "r3 = PPC_Subfmeo(r4)")] // subfmeo r3,r4
    [InlineData(0x7C6404D1u, "r3 = PPC_Nego(r4); cr0 = r3 cmp 0")] // nego. r3,r4
    [InlineData(0x7C642DD6u, "r3 = PPC_Mullwo(r4, r5)")] // mullwo r3,r4,r5
    [InlineData(0x7C642FD7u, "r3 = PPC_Divwo(r4, r5); cr0 = r3 cmp 0")] // divwo. r3,r4,r5
    [InlineData(0x7C642F96u, "r3 = PPC_Divwuo(r4, r5)")] // divwuo r3,r4,r5
    public void OverflowFormsUseTheirOwnHelper(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x7C642A14u, "r3 = r4 add r5")] // add r3,r4,r5
    [InlineData(0x7C642A15u, "r3 = r4 add r5; cr0 = r3 cmp 0")] // add. r3,r4,r5
    [InlineData(0x7C642850u, "r3 = r5 sub r4")] // subf r3,r4,r5
    [InlineData(0x7C6400D1u, "r3 = 0 sub r4; cr0 = r3 cmp 0")] // neg. r3,r4
    [InlineData(0x7C6429D6u, "r3 = r4 mul r5")] // mullw r3,r4,r5
    [InlineData(0x7C642897u, "r3 = r4 mulhw r5; cr0 = r3 cmp 0")] // mulhw. r3,r4,r5
    [InlineData(0x7C642816u, "r3 = r4 mulhwu r5")] // mulhwu r3,r4,r5
    [InlineData(0x7C642BD6u, "r3 = r4 div r5")] // divw r3,r4,r5
    [InlineData(0x7C642B97u, "r3 = r4 divu r5; cr0 = r3 cmp 0")] // divwu. r3,r4,r5
    [InlineData(0x7C830035u, "r3 = PPC_Cntlzw(r4); cr0 = r3 cmp 0")] // cntlzw. r3,r4
    [InlineData(0x7C830775u, "r3 = r4 sext 8; cr0 = r3 cmp 0")] // extsb. r3,r4
    [InlineData(0x7C830734u, "r3 = r4 sext 16")] // extsh r3,r4
    [InlineData(0x7C832838u, "r3 = r4 and r5")] // and r3,r4,r5
    [InlineData(0x7C832879u, "r3 = r4 andc r5; cr0 = r3 cmp 0")] // andc. r3,r4,r5
    [InlineData(0x7C832B79u, "r3 = r4 or r5; cr0 = r3 cmp 0")] // or. r3,r4,r5
    [InlineData(0x7C832379u, "r3 = r4 or r4; cr0 = r3 cmp 0")] // or. r3,r4,r4
    [InlineData(0x7C832378u, "r3 = r4")] // mr r3,r4
    [InlineData(0x7C832B38u, "r3 = r4 orc r5")] // orc r3,r4,r5
    [InlineData(0x7C832A79u, "r3 = r4 xor r5; cr0 = r3 cmp 0")] // xor. r3,r4,r5
    [InlineData(0x7C832BB8u, "r3 = r4 nand r5")] // nand r3,r4,r5
    [InlineData(0x7C832A39u, "r3 = r4 eqv r5; cr0 = r3 cmp 0")] // eqv. r3,r4,r5
    [InlineData(0x7C832830u, "r3 = r4 ppc_slw r5")] // slw r3,r4,r5
    [InlineData(0x7C832C31u, "r3 = r4 ppc_srw r5; cr0 = r3 cmp 0")] // srw. r3,r4,r5
    [InlineData(0x3860FFFFu, "r3 = -1")] // li r3,-1
    [InlineData(0x3C608000u, "r3 = -2147483648")] // lis r3,-32768
    [InlineData(0x3864FFFCu, "r3 = r4 add -4")] // addi r3,r4,-4
    [InlineData(0x6083FFFFu, "r3 = r4 or 0xFFFF")] // ori r3,r4,65535
    [InlineData(0x64838000u, "r3 = r4 or 0x80000000")] // oris r3,r4,32768
    [InlineData(0x6883FFFFu, "r3 = r4 xor 0xFFFF")] // xori r3,r4,65535
    [InlineData(0x6C838000u, "r3 = r4 xor 0x80000000")] // xoris r3,r4,32768
    [InlineData(0x7083FFFFu, "r3 = r4 and 0xFFFF; cr0 = r3 cmp 0")] // andi. r3,r4,65535
    [InlineData(0x74831234u, "r3 = r4 and 0x12340000; cr0 = r3 cmp 0")] // andis. r3,r4,4660
    [InlineData(0x548328CEu, "t0 = r4 rotl 5; r3 = t0 and 0x1F000000")] // rlwinm r3,r4,5,3,7
    [InlineData(0x5483063Eu, "r3 = r4 and 0xFF")] // clrlwi r3,r4,24
    [InlineData(0x54831783u, "t0 = r4 rotl 2; r3 = t0 and 0xC0000003; cr0 = r3 cmp 0")] // rlwinm. r3,r4,2,30,1
    [InlineData(0x50832218u, "t0 = r4 rotl 4; t1 = t0 and 0xF80000; t2 = r3 and 0xFF07FFFF; r3 = t2 or t1")] // rlwimi r3,r4,4,8,12
    [InlineData(0x50830707u, "t0 = r4 and 0xF000000F; t1 = r3 and 0xFFFFFF0; r3 = t1 or t0; cr0 = r3 cmp 0")] // rlwimi. r3,r4,0,28,3
    [InlineData(0x5C832913u, "t0 = r4 rotl r5; r3 = t0 and 0xFC00000; cr0 = r3 cmp 0")] // rlwnm. r3,r4,r5,4,9
    [InlineData(0x2C04FF80u, "cr0 = r4 cmp -128")] // cmpwi r4,-128
    [InlineData(0x2804FFFFu, "cr0 = r4 cmpu 65535")] // cmplwi r4,65535
    [InlineData(0x7F842800u, "cr7 = r4 cmp r5")] // cmpw cr7,r4,r5
    [InlineData(0x7C042840u, "cr0 = r4 cmpu r5")] // cmplw r4,r5
    public void IntegerLogicAndCompareForms(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x7C680120u, "t0 = r3 and 0xF0000000; t1 = cr and 0xFFFFFFF; cr = t1 or t0")] // mtcrf 128,r3
    [InlineData(0x7C621120u, "t0 = r3 and 0xF0000F; t1 = cr and 0xFF0FFFF0; cr = t1 or t0")] // mtcrf 33,r3
    [InlineData(0x7C600120u, "")] // mtcrf 0,r3
    [InlineData(0x7C600026u, "r3 = cr")] // mfcr r3
    [InlineData(0x4D840000u, "cr = PPC_Mcrf(3, 1)")] // mcrf cr3,cr1
    [InlineData(0x7F800400u, "cr = PPC_Mcrxr(7)")] // mcrxr cr7
    [InlineData(0xFD140080u, "cr = PPC_Mcrfs(2, 5)")] // mcrfs cr2,cr5
    [InlineData(0x4C221842u, "cr = PPC_CrLogical(0, 1, 2, 3)")] // crnor 1,2,3
    [InlineData(0x4C221902u, "cr = PPC_CrLogical(1, 1, 2, 3)")] // crandc 1,2,3
    [InlineData(0x4C221982u, "cr = PPC_CrLogical(2, 1, 2, 3)")] // crxor 1,2,3
    [InlineData(0x4C2219C2u, "cr = PPC_CrLogical(3, 1, 2, 3)")] // crnand 1,2,3
    [InlineData(0x4C221A02u, "cr = PPC_CrLogical(4, 1, 2, 3)")] // crand 1,2,3
    [InlineData(0x4C221A42u, "cr = PPC_CrLogical(5, 1, 2, 3)")] // creqv 1,2,3
    [InlineData(0x4C221B42u, "cr = PPC_CrLogical(6, 1, 2, 3)")] // crorc 1,2,3
    [InlineData(0x4C221B82u, "cr = PPC_CrLogical(7, 1, 2, 3)")] // cror 1,2,3
    [InlineData(0x7C6103A6u, "xer = r3 and 0xE000FF7F")] // mtxer r3
    [InlineData(0x7C6102A6u, "r3 = xer and 0xE000FF7F")] // mfxer r3
    [InlineData(0x7C6802A6u, "r3 = lr")] // mflr r3
    [InlineData(0x7C6803A6u, "lr = r3")] // mtlr r3
    [InlineData(0x7C6902A6u, "r3 = ctr")] // mfctr r3
    [InlineData(0x7C6903A6u, "ctr = r3")] // mtctr r3
    [InlineData(0x7C77E2A6u, "r3 = gqr7")] // mfspr r3,gqr7
    [InlineData(0x7C70E3A6u, "gqr0 = r3")] // mtspr gqr0,r3
    [InlineData(0x7C70FAA6u, "r3 = hid0")] // mfspr r3,hid0
    [InlineData(0x7C71FBA6u, "hid1 = r3")] // mtspr hid1,r3
    [InlineData(0x7C78E3A6u, "hid2 = r3")] // mtspr hid2,r3
    [InlineData(0x7C7A03A6u, "srr0 = r3")] // mtspr srr0,r3
    [InlineData(0x7C7B02A6u, "r3 = srr1")] // mfspr r3,srr1
    [InlineData(0x7C7042A6u, "r3 = PPC_ReadSpr(272)")] // mfspr r3,sprg0
    [InlineData(0x7C7043A6u, "PPC_WriteSpr(272, r3)")] // mtspr sprg0,r3
    [InlineData(0x7C6000A6u, "r3 = msr")] // mfmsr r3
    [InlineData(0x7C600124u, "msr = r3")] // mtmsr r3
    [InlineData(0x7C8301A4u, "PPC_WriteSegment(805306368, r4)")] // mtsr 3,r4
    [InlineData(0x7C6F04A6u, "r3 = PPC_ReadSegment(-268435456)")] // mfsr r3,15
    [InlineData(0x7C6021E4u, "PPC_WriteSegment(r4, r3)")] // mtsrin r3,r4
    [InlineData(0x7C602526u, "r3 = PPC_ReadSegment(r4)")] // mfsrin r3,r4
    [InlineData(0x7C002264u, "PPC_InvalidatePage(r4)")] // tlbie r4
    [InlineData(0x7C6C42E6u, "r3 = PPC_Mftb()")] // mftb r3
    [InlineData(0x7C6D42E6u, "r3 = PPC_Mftbu()")] // mftbu r3
    [InlineData(0x7FE42808u, "PPC_TrapWord(31, r4, r5)")] // tw 31,r4,r5
    [InlineData(0x0D86FFFEu, "PPC_TrapWord(12, r6, -2)")] // twi 12,r6,-2
    [InlineData(0x44000002u, "OSSystemCall()")] // sc
    [InlineData(0x4C000064u, "PPC_ReturnFromInterrupt(); return")] // rfi
    [InlineData(0x60000000u, "")] // nop
    [InlineData(0x7C0004ACu, "")] // sync
    [InlineData(0x7C0428ACu, "")] // dcbf r4,r5
    public void ConditionSpecialAndSystemRegisterForms(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x8064FFFCu, "r3 = load4[r4, -4]")] // lwz r3,-4(r4)
    [InlineData(0x80600008u, "t0 = 8; r3 = load4[t0, 0]")] // lwz r3,8(0)
    [InlineData(0x88640001u, "r3 = load1[r4, 1]")] // lbz r3,1(r4)
    [InlineData(0xA0640002u, "r3 = load2[r4, 2]")] // lhz r3,2(r4)
    [InlineData(0xA8640002u, "r3 = load2[r4, 2]; r3 = r3 shl 16; r3 = r3 sar 16")] // lha r3,2(r4)
    [InlineData(0x84640004u, "r4 = r4 add 4; r3 = load4[r4, 0]")] // lwzu r3,4(r4)
    [InlineData(0x8C640001u, "r4 = r4 add 1; r3 = load1[r4, 0]")] // lbzu r3,1(r4)
    [InlineData(0xA4640002u, "r4 = r4 add 2; r3 = load2[r4, 0]")] // lhzu r3,2(r4)
    [InlineData(0xAC64FFFEu, "r4 = r4 add -2; r3 = load2[r4, 0]; r3 = r3 shl 16; r3 = r3 sar 16")] // lhau r3,-2(r4)
    [InlineData(0x7C64282Eu, "t0 = r4 add r5; r3 = load4[t0, 0]")] // lwzx r3,r4,r5
    [InlineData(0x7C60282Eu, "t0 = r5; r3 = load4[t0, 0]")] // lwzx r3,0,r5
    [InlineData(0x7C6428AEu, "t0 = r4 add r5; r3 = load1[t0, 0]")] // lbzx r3,r4,r5
    [InlineData(0x7C642A2Eu, "t0 = r4 add r5; r3 = load2[t0, 0]")] // lhzx r3,r4,r5
    [InlineData(0x7C642AAEu, "t0 = r4 add r5; r3 = load2[t0, 0]; r3 = r3 shl 16; r3 = r3 sar 16")] // lhax r3,r4,r5
    [InlineData(0x7C64186Eu, "t0 = r4 add r3; r3 = load4[t0, 0]; r4 = t0")] // lwzux r3,r4,r3
    [InlineData(0x7C6428EEu, "t0 = r4 add r5; r3 = load1[t0, 0]; r4 = t0")] // lbzux r3,r4,r5
    [InlineData(0x7C642A6Eu, "t0 = r4 add r5; r3 = load2[t0, 0]; r4 = t0")] // lhzux r3,r4,r5
    [InlineData(0x7C642AEEu, "t0 = r4 add r5; r3 = load2[t0, 0]; r3 = r3 shl 16; r3 = r3 sar 16; r4 = t0")] // lhaux r3,r4,r5
    [InlineData(0x9064FFFCu, "store4[r4, -4] = r3")] // stw r3,-4(r4)
    [InlineData(0x9060000Cu, "t0 = 12; store4[t0, 0] = r3")] // stw r3,12(0)
    [InlineData(0x98640001u, "store1[r4, 1] = r3")] // stb r3,1(r4)
    [InlineData(0xB0640002u, "store2[r4, 2] = r3")] // sth r3,2(r4)
    [InlineData(0x9463FFFCu, "store4[r3, -4] = r3; r3 = r3 add -4")] // stwu r3,-4(r3)
    [InlineData(0x9C630001u, "t0 = r3 add 1; store1[t0, 0] = r3; r3 = t0")] // stbu r3,1(r3)
    [InlineData(0xB463FFF6u, "t0 = r3 add -10; store2[t0, 0] = r3; r3 = t0")] // sthu r3,-10(r3)
    [InlineData(0x7C64292Eu, "t0 = r4 add r5; store4[t0, 0] = r3")] // stwx r3,r4,r5
    [InlineData(0x7C6029AEu, "t0 = r5; store1[t0, 0] = r3")] // stbx r3,0,r5
    [InlineData(0x7C642B2Eu, "t0 = r4 add r5; store2[t0, 0] = r3")] // sthx r3,r4,r5
    [InlineData(0x7C63296Eu, "t0 = r3 add r5; store4[t0, 0] = r3; r3 = t0")] // stwux r3,r3,r5
    [InlineData(0x7C6329EEu, "t0 = r3 add r5; store1[t0, 0] = r3; r3 = t0")] // stbux r3,r3,r5
    [InlineData(0x7C632B6Eu, "t0 = r3 add r5; store2[t0, 0] = r3; r3 = t0")] // sthux r3,r3,r5
    [InlineData(0xBFC40008u, "store4[r4, 8] = r30; store4[r4, 12] = r31")] // stmw r30,8(r4)
    [InlineData(0xC0240008u, "f1 = load4[r4, 8]")] // lfs f1,8(r4)
    [InlineData(0xC8240008u, "f1 = load8[r4, 8]")] // lfd f1,8(r4)
    [InlineData(0xC4630004u, "r3 = r3 add 4; f3 = load4[r3, 0]")] // lfsu f3,4(r3)
    [InlineData(0xCC240008u, "t0 = r4 add 8; f1 = load8[t0, 0]; r4 = t0")] // lfdu f1,8(r4)
    [InlineData(0x7C242C2Eu, "t0 = r4 add r5; f1 = load4[t0, 0]")] // lfsx f1,r4,r5
    [InlineData(0x7C202CAEu, "t0 = r5; f1 = load8[t0, 0]")] // lfdx f1,0,r5
    [InlineData(0x7C242C6Eu, "t0 = r4 add r5; f1 = load4[t0, 0]; r4 = t0")] // lfsux f1,r4,r5
    [InlineData(0x7C242CEEu, "t0 = r4 add r5; f1 = load8[t0, 0]; r4 = t0")] // lfdux f1,r4,r5
    [InlineData(0xD0240008u, "store4[r4, 8] = f1")] // stfs f1,8(r4)
    [InlineData(0xD8200008u, "t0 = 8; store8[t0, 0] = f1")] // stfd f1,8(0)
    [InlineData(0xD4240004u, "r4 = r4 add 4; store4[r4, 0] = f1")] // stfsu f1,4(r4)
    [InlineData(0xDC240008u, "r4 = r4 add 8; store8[r4, 0] = f1")] // stfdu f1,8(r4)
    [InlineData(0x7C242D2Eu, "t0 = r4 add r5; store4[t0, 0] = f1")] // stfsx f1,r4,r5
    [InlineData(0x7C242DAEu, "t0 = r4 add r5; store8[t0, 0] = f1")] // stfdx f1,r4,r5
    [InlineData(0x7C242D6Eu, "r4 = r4 add r5; store4[r4, 0] = f1")] // stfsux f1,r4,r5
    [InlineData(0x7C242DEEu, "t0 = r4 add r5; store8[t0, 0] = f1; r4 = t0")] // stfdux f1,r4,r5
    [InlineData(0x7C242FAEu, "t0 = r4 add r5; PPC_Stfiwx(t0, f1)")] // stfiwx f1,r4,r5
    [InlineData(0x7C642C2Cu, "t0 = r4 add r5; r3 = PPC_LoadWordByteReverse(t0)")] // lwbrx r3,r4,r5
    [InlineData(0x7C642E2Cu, "t0 = r4 add r5; r3 = PPC_LoadHalfwordByteReverse(t0)")] // lhbrx r3,r4,r5
    [InlineData(0x7C642D2Cu, "t0 = r4 add r5; PPC_StoreWordByteReverse(t0, r3)")] // stwbrx r3,r4,r5
    [InlineData(0x7C642F2Cu, "t0 = r4 add r5; PPC_StoreHalfwordByteReverse(t0, r3)")] // sthbrx r3,r4,r5
    [InlineData(0x7C642828u, "t0 = r4 add r5; r3 = PPC_Lwarx(t0)")] // lwarx r3,r4,r5
    [InlineData(0x7C6444AAu, "t0 = r4; PPC_Lswi(3, t0, 8)")] // lswi r3,r4,8
    [InlineData(0x7C6045AAu, "t0 = 0; PPC_Stswi(3, t0, 8)")] // stswi r3,0,8
    [InlineData(0x7C642C2Au, "t0 = r4 add r5; PPC_Lswx(3, t0)")] // lswx r3,r4,r5
    [InlineData(0x7C642D2Au, "t0 = r4 add r5; PPC_Stswx(3, t0)")] // stswx r3,r4,r5
    [InlineData(0x7C642A6Cu, "t0 = r4 add r5; r3 = PPC_Eciwx(t0)")] // eciwx r3,r4,r5
    [InlineData(0x7C642B6Cu, "t0 = r4 add r5; PPC_Ecowx(t0, r3)")] // ecowx r3,r4,r5
    [InlineData(0x7C042FECu, "t0 = r4 add r5; t1 = t0 and 0xFFFFFFE0; memset_zero_32(t1)")] // dcbz r4,r5
    [InlineData(0x10002FECu, "t0 = r5; t1 = t0 and 0xFFFFFFE0; memset_zero_32(t1)")] // dcbz_l 0,r5
    public void MemoryForms(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x48000010u, "0x80001010(abi); return")] // b +16
    [InlineData(0x48000011u, "lr = -2147479548; 0x80001010(abi)")] // bl +16
    [InlineData(0x41820010u, "if beq cr0 goto 0x80001010 else 0x80001004")] // beq +16
    [InlineData(0x419B0010u, "if bso cr6 goto 0x80001010 else 0x80001004")] // bso cr6,+16
    [InlineData(0x40BB0010u, "if bns cr6 goto 0x80001010 else 0x80001004")] // bns+ cr6,+16
    [InlineData(0x42060010u, "ctr = ctr add -1; if bdnz ctr goto 0x80001010 else 0x80001004")] // bdnz +16
    [InlineData(0x425E0010u, "ctr = ctr add -1; if bdz ctr goto 0x80001010 else 0x80001004")] // bdz +16
    [InlineData(0x4E800020u, "return")] // blr
    [InlineData(0x4D860020u, "if beq cr1 goto return else 0x80001004")] // beqlr cr1
    [InlineData(0x4D860021u, "if beq cr1 goto call_lr_80001000_80001004 else link_branch_80001004_80001004")] // beqlrl cr1
    [InlineData(0x4E800021u, "t0 = lr; lr = -2147479548; call t0(abi)")] // blrl
    [InlineData(0x4E800421u, "lr = -2147479548; call ctr(abi)")] // bctrl
    [InlineData(0x4E800420u, "goto ctr")] // bctr
    public void BranchForms(uint word, string expected) =>
        Assert.Equal(expected, Text(Lift(word)));

    [Theory]
    [InlineData(0x41020010u, "ctr", "false", "0, 2) == true", "0x80001010", "0x80001004")] // bdnzt eq
    [InlineData(0x41060010u, "ctr", "false", "1, 2) == true", "0x80001010", "0x80001004")] // bdnzt cr1.eq
    [InlineData(0x40060010u, "ctr", "false", "1, 2) == false", "0x80001010", "0x80001004")] // bdnzf cr1.eq
    [InlineData(0x415E0010u, "ctr", "true", "7, 2) == true", "0x80001010", "0x80001004")] // bdzt cr7.eq
    [InlineData(0x405E0010u, "ctr", "true", "7, 2) == false", "0x80001010", "0x80001004")] // bdzf cr7.eq
    [InlineData(0x41820009u, "lr", null, "0, 2) == true", "link_branch_80001004_80001008", "0x80001004")] // beql
    [InlineData(0x40820009u, "lr", null, "0, 2) == false", "link_branch_80001004_80001008", "0x80001004")] // bnel
    [InlineData(0x42000009u, "ctr lr", "false", null, "link_branch_80001004_80001008", "0x80001004")] // bdnzl
    [InlineData(0x42400009u, "ctr lr", "true", null, "link_branch_80001004_80001008", "0x80001004")] // bdzl
    [InlineData(0x41060009u, "ctr lr", "false", "1, 2) == true", "link_branch_80001004_80001008", "0x80001004")] // bcl 8,6
    [InlineData(0x4E000020u, "ctr", "false", null, "return", "0x80001004")] // bdnzlr
    [InlineData(0x4D030020u, "ctr", "false", "0, 3) == true", "return", "0x80001004")] // bclr 8,3
    [InlineData(0x4D030021u, "ctr", "false", "0, 3) == true",
        "call_lr_80001000_80001004", "link_branch_80001004_80001004")] // bclrl 8,3
    [InlineData(0x4D820420u, "", null, "0, 2) == true", "indirect_ctr_80001000", "0x80001004")] // bcctr 12,2
    [InlineData(0x4D820421u, "", null, "0, 2) == true",
        "call_ctr_80001000_80001004", "link_branch_80001004_80001004")] // bcctrl 12,2
    public void RawConditionalBranchesTestCtrAndTheCrBit(
        uint word, string written, string? ctrIsZero, string? bit, string taken, string notTaken)
    {
        var ir = Lift(word);
        var before = new List<IrInstruction>();
        if (written.Contains("ctr", StringComparison.Ordinal))
            before.Add(new IrBinary("ctr", IrValue.Register("ctr"), IrValue.Imm(-1), "add"));
        if (written.Contains("lr", StringComparison.Ordinal))
            before.Add(new IrAssign("lr", IrValue.Imm(unchecked((int)(Entry + 4)))));
        Assert.Equal(before, ir.SkipLast(1));

        var branch = Assert.IsType<IrBranch>(ir[^1]);
        Assert.Equal(("raw", taken, notTaken), (branch.Condition, branch.TrueLabel, branch.FalseLabel));
        if (ctrIsZero is null)
            Assert.DoesNotContain("ctx->ctr", branch.ConditionRegister, StringComparison.Ordinal);
        else
            Assert.Contains($"(ctx->ctr != 0) ^ {ctrIsZero}", branch.ConditionRegister, StringComparison.Ordinal);
        if (bit is null)
            Assert.DoesNotContain("GetCRBit", branch.ConditionRegister, StringComparison.Ordinal);
        else
            Assert.Contains($"GetCRBit(ctx, {bit}", branch.ConditionRegister, StringComparison.Ordinal);
    }

    [Fact]
    public void RecognizedJumpTableListsEachTargetOnce()
    {
        var branch = new PpcInstruction(Entry, 0x4E800420, "bctr", [], [0x80002000, 0x80002010, 0x80002000],
            isReturn: false, isCall: false, isConditionalBranch: false, jumpTableBoundIsGuessed: true);
        var table = Assert.IsType<IrJumpTable>(Assert.Single(Assert.Single(new PpcLifter().Lift([branch])).Ir));
        Assert.Equal("ctr", table.Selector);
        Assert.True(table.BoundIsGuessed);
        Assert.Equal(new[] { 0x80002000u, 0x80002010u }, table.Cases.Select(item => item.TargetAddress));
    }

    [Theory]
    [InlineData(0x84600004u, "rA=0")] // lwzu
    [InlineData(0x8C600004u, "rA=0")] // lbzu
    [InlineData(0xA4600004u, "rA=0")] // lhzu
    [InlineData(0xAC600004u, "rA=0")] // lhau
    [InlineData(0x94600004u, "rA=0")] // stwu
    [InlineData(0x9C600004u, "rA=0")] // stbu
    [InlineData(0xB4600004u, "rA=0")] // sthu
    [InlineData(0xC4600004u, "rA=0")] // lfsu
    [InlineData(0xCC600004u, "rA=0")] // lfdu
    [InlineData(0xD4600004u, "rA=0")] // stfsu
    [InlineData(0xDC600004u, "rA=0")] // stfdu
    [InlineData(0x7C60286Eu, "rA=0")] // lwzux
    [InlineData(0x7C6028EEu, "rA=0")] // lbzux
    [InlineData(0x7C602A6Eu, "rA=0")] // lhzux
    [InlineData(0x7C602AEEu, "rA=0")] // lhaux
    [InlineData(0x7C60296Eu, "rA=0")] // stwux
    [InlineData(0x7C6029EEu, "rA=0")] // stbux
    [InlineData(0x7C602B6Eu, "rA=0")] // sthux
    [InlineData(0x7C602C6Eu, "rA=0")] // lfsux
    [InlineData(0x7C602CEEu, "rA=0")] // lfdux
    [InlineData(0x7C602D6Eu, "rA=0")] // stfsux
    [InlineData(0x7C602DEEu, "rA=0")] // stfdux
    [InlineData(0x84630004u, "rA=rD")] // lwzu r3,4(r3)
    [InlineData(0x8C630004u, "rA=rD")] // lbzu r3,4(r3)
    [InlineData(0xA4630004u, "rA=rD")] // lhzu r3,4(r3)
    [InlineData(0xAC630004u, "rA=rD")] // lhau r3,4(r3)
    [InlineData(0x7C63206Eu, "rA=rD")] // lwzux r3,r3,r4
    [InlineData(0x7C6320EEu, "rA=rD")] // lbzux r3,r3,r4
    [InlineData(0x7C63226Eu, "rA=rD")] // lhzux r3,r3,r4
    [InlineData(0x7C6322EEu, "rA=rD")] // lhaux r3,r3,r4
    [InlineData(0x4C000420u, "cannot decrement ctr")] // bcctr
    [InlineData(0x4E000421u, "cannot decrement ctr")] // bcctrl
    [InlineData(0x7C221A82u, "UNIMPLEMENTED")] // no such instruction
    public void InvalidFormsThrowOrBecomeATrap(uint word, string reason)
    {
        var lifter = new PpcLifter();
        var instruction = PpcDecoder.Decode(Entry, word);
        Assert.Throws<InvalidOperationException>(() => lifter.Lift([instruction]));
        var lifted = Assert.Single(lifter.Lift([instruction], allowUnsupported: true));
        var invalid = Assert.IsType<IrUndefined>(Assert.Single(lifted.Ir));
        Assert.Equal((Entry, word), (invalid.Address, invalid.RawInstruction));
        Assert.Contains(reason, invalid.Reason ?? string.Empty, StringComparison.Ordinal);
    }

    [Fact]
    public void SignedImmediatesAreIndependentOfTheHostMinusSign()
    {
        uint[] words =
        [
            0x1C648000, // mulli r3,r4,-32768
            0x2064FFFF, // subfic r3,r4,-1
            0x2C04FF80, // cmpwi r4,-128
            0x2F84FFFF, // cmpwi cr7,r4,-1
            0x3064FFF0, // addic r3,r4,-16
            0x3C648000  // addis r3,r4,-32768
        ];
        var culture = (CultureInfo)CultureInfo.InvariantCulture.Clone();
        culture.NumberFormat.NegativeSign = "\u2212";
        var saved = CultureInfo.CurrentCulture;
        IReadOnlyList<IrInstruction>[] lifted;
        try
        {
            CultureInfo.CurrentCulture = culture;
            lifted = words.Select(Lift).ToArray();
        }
        finally
        {
            CultureInfo.CurrentCulture = saved;
        }

        Assert.Equal(new[]
        {
            "r3 = r4 mul -32768",
            "r3 = -1 sub r4; xer = PPC_UpdateCarrySub(-1, r4)",
            "cr0 = r4 cmp -128",
            "cr7 = r4 cmp -1",
            "r3 = r4 add -16; xer = PPC_UpdateCarryAdd(r4, -16, 0)",
            "r3 = r4 add -2147483648"
        }, lifted.Select(Text));
    }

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

    [Theory]
    [InlineData(0x41830008u)] // bso
    [InlineData(0x41060008u)] // bdnzt cr1.eq
    [InlineData(0x42060008u)] // bdnz with a nonzero bi
    public void TranslatedConditionalBranchReachesItsLocalTarget(uint word)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, word),
            (Entry + 4, 0x38600001), // li r3,1
            (Entry + 8, 0x4E800020));
        var discovery = new FunctionTranslator(image).Discover(
            Entry, TranslationOptions.Default with { MaxBytes = 0xC });

        var blocks = discovery.Ssa.Function.Blocks;
        var branch = Assert.Single(blocks.SelectMany(block => block.Instructions).OfType<IrBranch>());
        Assert.Equal("0x80001008", branch.TrueLabel);
        var target = Assert.Single(blocks, block => block.Label == branch.TrueLabel);
        Assert.Contains(target.Instructions, instruction => instruction is IrReturn);
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ConditionalCallTargetIsLocalCodeUnlessItIsAnotherFunction(bool knownFunction)
    {
        var image = TranslatorCppTestHarness.CreateImage(
            (Entry, 0x4182000D),     // beql .+12
            (Entry + 4, 0x38600001), // li r3,1
            (Entry + 8, 0x4E800020),
            (Entry + 12, 0x38600002), // li r3,2
            (Entry + 16, 0x4E800020));
        var known = new HashSet<uint> { Entry };
        if (knownFunction) known.Add(Entry + 12);

        using var disassembler = new PpcDisassembler();
        var instructions = disassembler.DisassembleFunction(
            image, Entry, maxInstructions: 32, maxBytes: 0x80, knownFunctionEntryPoints: known);
        Assert.Equal(!knownFunction, instructions.Any(ins => ins.Address == Entry + 12));
    }

    [Theory]
    [InlineData(982u)] // icbi
    [InlineData(470u)] // dcbi
    [InlineData(86u)] // dcbf
    [InlineData(54u)] // dcbst
    public void CacheOperationsCheckTheirAddressOnlyWhenCodeIsGuarded(uint xo)
    {
        var based = PpcDecoder.Decode(Entry, 0x7C0D3800 | (xo << 1));
        var absolute = PpcDecoder.Decode(Entry + 4, 0x7C003800 | (xo << 1));
        Assert.All(new PpcLifter().Lift([based, absolute]), ins => Assert.Equal("", Text(ins.Ir)));
        var guarded = new PpcLifter { GuardCode = true }.Lift([based, absolute]);
        Assert.Equal("t0 = r13 add r7; PpcValidateCacheLine(t0)", Text(guarded[0].Ir));
        Assert.Equal("PpcValidateCacheLine(r7)", Text(guarded[1].Ir));
    }
}
