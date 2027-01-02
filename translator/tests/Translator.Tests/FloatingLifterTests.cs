namespace Translator.Tests;

public sealed class FloatingLifterTests
{
    [Theory]
    [InlineData(0xFC22202Au, "f1 = f2 add f4")] // fadd f1,f2,f4
    [InlineData(0xFC22202Bu, "f1 = f2 add f4; cr = PPC_RecordFpscr(cr)")] // fadd. f1,f2,f4
    [InlineData(0xFC222029u, "f1 = f2 sub f4; cr = PPC_RecordFpscr(cr)")] // fsub. f1,f2,f4
    [InlineData(0xFC2200F2u, "f1 = f2 mul f3")] // fmul f1,f2,f3
    [InlineData(0xFC2200F3u, "f1 = f2 mul f3; cr = PPC_RecordFpscr(cr)")] // fmul. f1,f2,f3
    [InlineData(0xFC222025u, "f1 = f2 fdiv f4; cr = PPC_RecordFpscr(cr)")] // fdiv. f1,f2,f4
    [InlineData(0xEC22202Au, "f1 = PPC_Fadds(f2, f4)")] // fadds f1,f2,f4
    [InlineData(0xEC222029u, "f1 = PPC_Fsubs(f2, f4); cr = PPC_RecordFpscr(cr)")] // fsubs. f1,f2,f4
    [InlineData(0xEC2200F3u, "f1 = PPC_Fmuls(f2, f3); cr = PPC_RecordFpscr(cr)")] // fmuls. f1,f2,f3
    [InlineData(0xEC222024u, "f1 = PPC_Fdivs(f2, f4)")] // fdivs f1,f2,f4
    [InlineData(0xFC2220F8u, "f1 = PPC_Fmsub(f2, f3, f4)")] // fmsub f1,f2,f3,f4
    [InlineData(0xFC2220FBu, "f1 = PPC_Fmadd(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // fmadd. f1,f2,f3,f4
    [InlineData(0xFC2220FCu, "f1 = PPC_Fnmsub(f2, f3, f4)")] // fnmsub f1,f2,f3,f4
    [InlineData(0xFC2220FFu, "f1 = PPC_Fnmadd(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // fnmadd. f1,f2,f3,f4
    [InlineData(0xEC2220F9u, "f1 = PPC_Fmsubs(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // fmsubs. f1,f2,f3,f4
    [InlineData(0xEC2220FAu, "f1 = PPC_Fmadds(f2, f3, f4)")] // fmadds f1,f2,f3,f4
    [InlineData(0xEC2220FDu, "f1 = PPC_Fnmsubs(f2, f3, f4); cr = PPC_RecordFpscr(cr)")] // fnmsubs. f1,f2,f3,f4
    [InlineData(0xEC2220FEu, "f1 = PPC_Fnmadds(f2, f3, f4)")] // fnmadds f1,f2,f3,f4
    [InlineData(0xFC2220EEu, "f1 = PPC_Fsel(f2, f4, f3)")] // fsel f1,f2,f3,f4
    [InlineData(0xFC2220EFu, "f1 = PPC_Fsel(f2, f4, f3); cr = PPC_RecordFpscr(cr)")] // fsel. f1,f2,f3,f4
    [InlineData(0xEC202031u, "f1 = PPC_Fres(f4); cr = PPC_RecordFpscr(cr)")] // fres. f1,f4
    [InlineData(0xFC202034u, "f1 = PPC_Frsqrte(f4)")] // frsqrte f1,f4
    [InlineData(0xFC202019u, "f1 = f4 frsp 0; cr = PPC_RecordFpscr(cr)")] // frsp. f1,f4
    [InlineData(0xFC20201Du, "f1 = f4 fctiw 0; cr = PPC_RecordFpscr(cr)")] // fctiw. f1,f4
    [InlineData(0xFC20201Eu, "f1 = f4 fctiwz 0")] // fctiwz f1,f4
    [InlineData(0xFC202050u, "f1 = f4 fneg 0")] // fneg f1,f4
    [InlineData(0xFC202211u, "f1 = f4 fabs 0; cr = PPC_RecordFpscr(cr)")] // fabs. f1,f4
    [InlineData(0xFC202110u, "f1 = f4 fabs 0; f1 = f1 fneg 0")] // fnabs f1,f4
    [InlineData(0xFC202111u, "f1 = f4 fabs 0; f1 = f1 fneg 0; cr = PPC_RecordFpscr(cr)")] // fnabs. f1,f4
    [InlineData(0xFC202090u, "f1 = f4")] // fmr f1,f4
    [InlineData(0xFC202091u, "f1 = f4; cr = PPC_RecordFpscr(cr)")] // fmr. f1,f4
    public void ArithmeticRecordsAfterTheResultIsWritten(uint word, string expected) =>
        Assert.Equal(expected, PpcLifterTests.Text(PpcLifterTests.Lift(word)));

    [Theory]
    [InlineData(0xFCA0048Eu, "f5 = PPC_Mffs()")] // mffs f5
    [InlineData(0xFCA0048Fu, "f5 = PPC_Mffs(); cr = PPC_RecordFpscr(cr)")] // mffs. f5
    [InlineData(0xFD543D8Eu, "PPC_Mtfsf(170, f7)")] // mtfsf 0xAA,f7
    [InlineData(0xFD543D8Fu, "PPC_Mtfsf(170, f7); cr = PPC_RecordFpscr(cr)")] // mtfsf. 0xAA,f7
    [InlineData(0xFD80C10Du, "PPC_Mtfsfi(3, 12); cr = PPC_RecordFpscr(cr)")] // mtfsfi. 3,12
    [InlineData(0xFD40008Cu, "PPC_Mtfsb0(10)")] // mtfsb0 10
    [InlineData(0xFD20004Du, "PPC_Mtfsb1(9); cr = PPC_RecordFpscr(cr)")] // mtfsb1. 9
    [InlineData(0xFF022000u, "cr6 = f2 cmp f4")] // fcmpu cr6,f2,f4
    [InlineData(0xFC022040u, "cr0 = f2 cmp f4")] // fcmpo cr0,f2,f4
    public void StatusAndCompareForms(uint word, string expected) =>
        Assert.Equal(expected, PpcLifterTests.Text(PpcLifterTests.Lift(word)));

    [Theory]
    [InlineData(0xEC221836u)]
    [InlineData(0xFC221836u)]
    public void UnknownEncodingsAreRejected(uint word) =>
        Assert.Throws<NotImplementedException>(() => PpcLifterTests.Lift(word));
}
