namespace Translator.Tests;

public sealed class PairedSingleLifterTests
{
    [Theory]
    [InlineData(0x1022202Au, "f1 = PPC_PsAdd(f2, f4)")] // ps_add f1,f2,f4
    [InlineData(0x10222029u, "f1 = PPC_PsSub(f2, f4); cr = PPC_RecordFpscr(cr)")] // ps_sub. f1,f2,f4
    [InlineData(0x10222024u, "f1 = PPC_PsDiv(f2, f4)")] // ps_div f1,f2,f4
    [InlineData(0x102200F3u, "f1 = PPC_PsMul(f2, f3); cr = PPC_RecordFpscr(cr)")] // ps_mul. f1,f2,f3
    [InlineData(0x102200D8u, "f1 = PPC_PsMuls0(f2, f3)")] // ps_muls0 f1,f2,f3
    [InlineData(0x102200DBu, "f1 = PPC_PsMuls1(f2, f3); cr = PPC_RecordFpscr(cr)")] // ps_muls1. f1,f2,f3
    [InlineData(0x102220F8u, "f1 = PPC_PsMsub(f2, f3, f4)")] // ps_msub f1,f2,f3,f4
    [InlineData(0x102220FBu, "f1 = PPC_PsMadd(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // ps_madd. f1,f2,f3,f4
    [InlineData(0x102220FCu, "f1 = PPC_PsNmsub(f2, f3, f4)")] // ps_nmsub f1,f2,f3,f4
    [InlineData(0x102220FFu, "f1 = PPC_PsNmadd(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // ps_nmadd. f1,f2,f3,f4
    [InlineData(0x102220DCu, "f1 = PPC_PsMadds0(f2, f3, f4)")] // ps_madds0 f1,f2,f3,f4
    [InlineData(0x102220DFu, "f1 = PPC_PsMadds1(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // ps_madds1. f1,f2,f3,f4
    [InlineData(0x102220D4u, "f1 = PPC_PsSum0(f2, f4, f3)")] // ps_sum0 f1,f2,f3,f4
    [InlineData(0x102220D7u, "f1 = PPC_PsSum1(f2, f4, f3); cr = PPC_RecordFpscr(cr)")] // ps_sum1. f1,f2,f3,f4
    [InlineData(0x102220EEu, "f1 = PPC_PsSel(f3, f2, f4)")] // ps_sel f1,f2,f3,f4
    [InlineData(0x102220EFu, "f1 = PPC_PsSel(f3, f2, f4); cr = PPC_RecordFpscr(cr)")] // ps_sel. f1,f2,f3,f4
    [InlineData(0x10202030u, "f1 = PPC_PsRes(f4)")] // ps_res f1,f4
    [InlineData(0x10202035u, "f1 = PPC_PsRsqrte(f4); cr = PPC_RecordFpscr(cr)")] // ps_rsqrte. f1,f4
    [InlineData(0x10202050u, "f1 = PPC_PsNeg(f4)")] // ps_neg f1,f4
    [InlineData(0x10202211u, "f1 = PPC_PsAbs(f4); cr = PPC_RecordFpscr(cr)")] // ps_abs. f1,f4
    [InlineData(0x10202110u, "f1 = PPC_PsNabs(f4)")] // ps_nabs f1,f4
    [InlineData(0x10202090u, "f1 = PPC_PsMr(f4)")] // ps_mr f1,f4
    [InlineData(0x10202091u, "f1 = PPC_PsMr(f4); cr = PPC_RecordFpscr(cr)")] // ps_mr. f1,f4
    [InlineData(0x10222421u, "f1 = PPC_PsMerge00(f2, f4); cr = PPC_RecordFpscr(cr)")] // ps_merge00. f1,f2,f4
    [InlineData(0x10222460u, "f1 = PPC_PsMerge01(f2, f4)")] // ps_merge01 f1,f2,f4
    [InlineData(0x102224A1u, "f1 = PPC_PsMerge10(f2, f4); cr = PPC_RecordFpscr(cr)")] // ps_merge10. f1,f2,f4
    [InlineData(0x102224E0u, "f1 = PPC_PsMerge11(f2, f4)")] // ps_merge11 f1,f2,f4
    [InlineData(0x13822000u, "PPC_PsCmpu0(7, f2, f4)")] // ps_cmpu0 cr7,f2,f4
    [InlineData(0x12822040u, "PPC_PsCmpo0(5, f2, f4)")] // ps_cmpo0 cr5,f2,f4
    [InlineData(0x10822080u, "PPC_PsCmpu1(1, f2, f4)")] // ps_cmpu1 cr1,f2,f4
    [InlineData(0x100220C0u, "PPC_PsCmpo1(0, f2, f4)")] // ps_cmpo1 cr0,f2,f4
    public void ArithmeticMovesAndComparesPassTheirOperandsInHelperOrder(uint word, string expected) =>
        Assert.Equal(expected, PpcLifterTests.Text(PpcLifterTests.Lift(word)));

    [Theory]
    [InlineData(0xE0446000u, "f2 = PPC_PsqL(r4, 0, 6)")] // psq_l f2,0(r4),0,6
    [InlineData(0xE044BFF8u, "t0 = r4 add -8; f2 = PPC_PsqL(t0, 1, 3)")] // psq_l f2,-8(r4),1,3
    [InlineData(0xE040B024u, "t0 = 36; f2 = PPC_PsqL(t0, 1, 3)")] // psq_l f2,36(0),1,3
    [InlineData(0xE444700Cu, "t0 = r4 add 12; f2 = PPC_PsqL(t0, 0, 7); r4 = t0")] // psq_lu f2,12(r4),0,7
    [InlineData(0xF0446000u, "PPC_PsqSt(r4, f2, 0, 6)")] // psq_st f2,0(r4),0,6
    [InlineData(0xF044BFF8u, "t0 = r4 add -8; PPC_PsqSt(t0, f2, 1, 3)")] // psq_st f2,-8(r4),1,3
    [InlineData(0xF040B030u, "t0 = 48; PPC_PsqSt(t0, f2, 1, 3)")] // psq_st f2,48(0),1,3
    [InlineData(0xF4447010u, "t0 = r4 add 16; PPC_PsqSt(t0, f2, 0, 7); r4 = t0")] // psq_stu f2,16(r4),0,7
    [InlineData(0x10442F0Cu, "t0 = r4 add r5; f2 = PPC_PsqL(t0, 1, 6)")] // psq_lx f2,r4,r5,1,6
    [InlineData(0x1040298Cu, "t0 = r5; f2 = PPC_PsqL(t0, 0, 3)")] // psq_lx f2,0,r5,0,3
    [InlineData(0x10442F4Cu, "t0 = r4 add r5; f2 = PPC_PsqL(t0, 1, 6); r4 = t0")] // psq_lux f2,r4,r5,1,6
    [InlineData(0x10442F0Eu, "t0 = r4 add r5; PPC_PsqSt(t0, f2, 1, 6)")] // psq_stx f2,r4,r5,1,6
    [InlineData(0x1040298Eu, "t0 = r5; PPC_PsqSt(t0, f2, 0, 3)")] // psq_stx f2,0,r5,0,3
    [InlineData(0x10442F4Eu, "t0 = r4 add r5; PPC_PsqSt(t0, f2, 1, 6); r4 = t0")] // psq_stux f2,r4,r5,1,6
    public void QuantizedMemoryFormsPassTheirFormatAndWriteTheBaseBack(uint word, string expected) =>
        Assert.Equal(expected, PpcLifterTests.Text(PpcLifterTests.Lift(word)));

    [Theory]
    [InlineData(0xE4400004u)] // psq_lu
    [InlineData(0xF4400004u)] // psq_stu
    [InlineData(0x1040284Cu)] // psq_lux
    [InlineData(0x1040284Eu)] // psq_stux
    public void UpdateFormsRejectAZeroBase(uint word) =>
        Assert.Throws<InvalidOperationException>(() => PpcLifterTests.Lift(word));

    [Fact]
    public void UnknownEncodingsAreRejected() =>
        Assert.Throws<NotImplementedException>(() => PpcLifterTests.Lift(0x10221822u));
}
