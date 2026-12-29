using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Xunit;

namespace Translator.Tests;

public sealed class DolBootStateTests
{
    private const uint Entry = 0x80004000;
    private const uint Blr = 0x4E800020;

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
