using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Xunit;

namespace Translator.Tests;

public sealed class DolBootStateTests
{
    private const uint Entry = 0x80004000;
    private const uint Blr = 0x4E800020;

    [Theory]
    [InlineData(0x802D8008u, 0x8003BD08u)]
    [InlineData(0x802D8094u, 0x8003BD94u)]
    [InlineData(0x802D0020u, 0x80043D20u)]
    public void ReadsTheAdjustedSdaStackBeforeStartupSwitchesStacks(uint load, uint slot)
    {
        var displacement = load & 0xFFFF;
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry,
                0x48000024, 0x5F617267, 0, 0, 0, 0, 0, 0, 0, 0x48000035, // skip arguments, bl setup
                0x3C408003, 0x60429900, 0x3DA08004, 0x61AD3D00,
                load, 0x3821FFF8, 0x48000019, // lwz r1,d(r13), addi r1,r1,-8, bl
                0x902D0000 | displacement, load - 4, 0x95C1FFF8, Blr),
            SyntheticDolFactory.Text(1, Entry + 0x58, Blr),
            SyntheticDolFactory.Data(0, slot - 4, 0x80, 0x06, 0x40, 0x20, 0x80, 0x06, 0x80, 0x20)
        ]);

        Assert.Equal(new BootRegisters(0x80068018, 0x80043D00, 0x80039900), BootRegisters.Read(dol));
    }

    [Fact]
    public void DoesNotAssumeAnUnrelatedCallPreservesTheStackSlot()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x48000021, 0x3C408003, 0x3DA08004, 0x802D8008, 0x3821FFF8, Blr),
            SyntheticDolFactory.Text(1, Entry + 0x20, 0x3C608004, 0x90838008, Blr), // stw r4,-32760(r3)
            SyntheticDolFactory.Data(0, 0x80038008, 0x80, 0x06, 0x80, 0x20)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Fact]
    public void DoesNotTreatALocalLinkAsTheFirstStackUse()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x3C408003, 0x3DA08004, 0x802D8008, 0x3821FFF8,
                0x48000005, 0x80230000, Blr), // bl .+4, lwz r1,0(r3)
            SyntheticDolFactory.Data(0, 0x80038008, 0x80, 0x06, 0x80, 0x20)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x902D8008u)] // stw r1,-32760(r13)
    [InlineData(0x7DAD1A14u)] // add r13,r13,r3
    [InlineData(0x48000021u)] // bl after setting up the bases
    [InlineData(0x41820010u)] // conditional branch over the load
    public void DoesNotTrustInitialDataAfterAnInterveningInstruction(uint instruction)
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x3C408003, 0x3DA08004, instruction, 0x802D8008, 0x3821FFF8, Blr),
            SyntheticDolFactory.Data(0, 0x80038008, 0x80, 0x06, 0x80, 0x20)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x802D8009u, 0x3821FFF8u)] // unaligned slot
    [InlineData(0x802D800Cu, 0x3821FFF8u)] // bss only
    [InlineData(0x802D8010u, 0x3821FFF8u)] // text
    [InlineData(0x802D8014u, 0x3821FFF8u)] // incomplete word
    [InlineData(0x802D8018u, 0x3821FFF8u)] // zero stack
    [InlineData(0x802D801Cu, 0x3821FFF8u)] // unaligned stack
    [InlineData(0x802D8020u, 0x3821FFF8u)] // outside mem1
    [InlineData(0x802D8008u, 0x3821FFF0u)] // different adjustment
    [InlineData(0x806D8008u, 0x3823FFF8u)] // load through a temporary
    public void RejectsUnprovenSdaStackLoads(uint load, uint adjust)
    {
        var dol = SyntheticDolFactory.Create(Entry, 0x8003800C, 4,
            SyntheticDolFactory.Text(0, Entry, 0x3C408003, 0x3DA08004, load, adjust, Blr),
            SyntheticDolFactory.Text(1, 0x80038010, 0x80068020),
            SyntheticDolFactory.Data(0, 0x80038008, 0x80, 0x06, 0x80, 0x20),
            SyntheticDolFactory.Data(1, 0x80038014, 0x80, 0x06, 0x80),
            SyntheticDolFactory.Data(2, 0x80038018, 0, 0, 0, 0, 0x80, 0x06, 0x80, 0x21, 0x81, 0x90, 0, 0));

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Fact]
    public void AddImmediateUsesZeroBaseWhileOrImmediateReadsR0()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry,
                0x3C008038, 0x38601234, 0x3C238040, // lis r0,0x8038, li r3,0x1234, addis r1,r3,0x8040
                0x6002F780,                         // ori r2,r0,0xf780
                0x38807890, 0x64848039, 0x7C8D2378, // li r4,0x7890, oris r4,r4,0x8039, mr r13,r4
                Blr)
        ]);

        Assert.Equal(new BootRegisters(0x80401234, 0x80397890, 0x8038F780), BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x48000010u)] // b
    [InlineData(0x42800010u)] // bc always
    public void SkipsUnreachableRegisterLoadsBeforeInitializerCall(uint jump)
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, jump, 0x3C208001, 0x3C408002, 0x3DA08003, 0x48000011, Blr),
            SyntheticDolFactory.Text(1, Entry + 0x20, 0x3C208040, 0x3C408038, 0x3DA08039, Blr)
        ]);

        Assert.Equal(new BootRegisters(0x80400000, 0x80390000, 0x80380000), BootRegisters.Read(dol));
    }

    [Fact]
    public void ReadOnlyOperandsDoNotInvalidateBootRegisters()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x3C208040, 0x3C408038, 0x3DA08039,
                0x7C011800, 0x7C021840, 0x7DA903A6, Blr) // cmpw r1,r3, cmplw r2,r3, mtctr r13
        ]);

        Assert.Equal(new BootRegisters(0x80400000, 0x80390000, 0x80380000), BootRegisters.Read(dol));
    }

    [Fact]
    public void KeepsStackTopBeforeTheFirstFrameAndPreservesTemporariesAcrossLocalLink()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry,
                0x3C608039, 0x48000005, 0x606D0010, // lis r3,0x8039, bl .+4, ori r13,r3,0x10
                0x3C208040, 0x3C408038, 0x9421FFF0, Blr)
        ]);

        Assert.Equal(new BootRegisters(0x80400000, 0x80390010, 0x80380000), BootRegisters.Read(dol));
    }

    [Fact]
    public void ReadsTheSameOverlappingBytesAsTheLoadedImage()
    {
        var dol = SyntheticDolFactory.Create(Entry, Entry, 16,
            SyntheticDolFactory.Text(0, Entry, 0x3C208040, 0x3C408038, 0x3DA08039, Blr),
            SyntheticDolFactory.Data(0, Entry + 7, 0x37));

        var image = new ProgramImageBuilder().Build(dol, ramBase: Entry, ramSize: 16);
        Assert.Equal(0x3C408037u, BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(4)));
        Assert.Equal(0x80370000u, BootRegisters.Read(dol).Sda2Base);
    }

    [Fact]
    public void ReadsCompleteInstructionsNearTheEndOfTheAddressSpace()
    {
        const uint start = 0xFFFFFFE0;
        var dol = SyntheticDolFactory.Create(start, sections:
        [
            SyntheticDolFactory.Text(0, start, 0x3C208040, 0x3C408038, 0x3DA08039, Blr)
        ]);

        Assert.Equal(new BootRegisters(0x80400000, 0x80390000, 0x80380000), BootRegisters.Read(dol));
    }

    [Fact]
    public void RejectsAnIncompleteFinalInstruction()
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            new SyntheticDolFactory.SectionSpec(true, 0, Entry, [0x3C, 0x20, 0x80])
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x4E800420u)] // bctr
    [InlineData(0x48000000u)] // branch to self
    [InlineData(0x602D0000u)] // ori r13,r1,0
    public void CannotRecoverRegistersFromUnreachableOrUnknownValues(uint instruction)
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x3DA08039, instruction, 0x3C208040, 0x3C408038, Blr)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x80640000u)] // lwz r3,0(r4)
    [InlineData(0x7C6802A6u)] // mflr r3
    [InlineData(0x48000041u)] // bl
    public void DoesNotBuildAddressesFromClobberedTemporaries(uint clobber)
    {
        var dol = SyntheticDolFactory.Create(Entry, sections:
        [
            SyntheticDolFactory.Text(0, Entry, 0x3C608039, clobber, 0x606D0010, 0x3C208040, 0x3C408038, Blr)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0xE3L)]
    [InlineData(0x100000000L)]
    public void RejectsLengthsOutsideTheDolHeaderAndOffsetLimits(long length)
    {
        using var stream = new SizedStream(new byte[0x100], length);
        Assert.Throws<InvalidDataException>(() => DolFile.Load(stream));
    }

    [Fact]
    public void RejectsWrappingVirtualRangesBeforeReadingTheirPayload()
    {
        var header = new byte[0x100];
        BinaryPrimitives.WriteUInt32BigEndian(header, 0x100);
        BinaryPrimitives.WriteUInt32BigEndian(header.AsSpan(0x48), 0xFFFFFFFE);
        BinaryPrimitives.WriteUInt32BigEndian(header.AsSpan(0x90), 4);
        using var stream = new SizedStream(header, 0x104);

        Assert.Throws<InvalidDataException>(() => DolFile.Load(stream));
        Assert.Equal(0xE4L, stream.Position);
    }

    [Fact]
    public void RejectsAnUnrepresentableSectionBeforeAllocating()
    {
        var header = new byte[0x100];
        BinaryPrimitives.WriteUInt32BigEndian(header.AsSpan(0x90), 0x80000000);
        using var stream = new SizedStream(header, uint.MaxValue);
        Assert.Throws<InvalidDataException>(() => DolFile.Load(stream));
    }

    private sealed class SizedStream(byte[] data, long length) : MemoryStream(data)
    {
        public override long Length => length;
    }
}
