using System.Buffers.Binary;
using Translator.Core.Loading;
using Translator.Core.Mods.Mkwii;
using Translator.Core.Parsing.Kamek;

namespace Translator.Tests;

public sealed class RetroRewindRegionPatchesTests
{
    private static readonly uint[] EsrbHook =
        [0x3C608000, 0x88030003, 0x2C000045, 0x4C820020, 0x3C804800, 0x3C608060, 0x3804001C, 0x90034094, 0x4E800020];

    [Fact]
    public void AppliesTheUsEsrbSkipStaticallyAndDropsTheStore()
    {
        var chunk = EsrbChunk(0x40);
        var patched = RetroRewindRegionPatches.ApplyUsEsrbSkip(chunk, "RMCE01", EsrbImage(0x3C608038));

        var write = Assert.Single(patched.Commands);
        Assert.Equal(KamekCommandId.Write32, write.Id);
        Assert.True(write.AddressIsAbsolute);
        Assert.Equal(0x80604094u, write.Address);
        Assert.Equal([0x4800001Cu], write.Arguments);
        Assert.Equal(0x60000000u, BinaryPrimitives.ReadUInt32BigEndian(patched.CodeBlob.AsSpan(0x40 + 7 * 4, 4)));
        Assert.Equal(0x90034094u, BinaryPrimitives.ReadUInt32BigEndian(chunk.CodeBlob.AsSpan(0x40 + 7 * 4, 4)));
    }

    [Theory]
    [InlineData("RMCP01")]
    [InlineData("RMCJ01")]
    public void LeavesTheEsrbHookAloneOutsideNtscU(string gameId)
    {
        var chunk = EsrbChunk(0x40);
        Assert.Same(chunk, RetroRewindRegionPatches.ApplyUsEsrbSkip(chunk, gameId, EsrbImage(0x3C608038)));
    }

    [Fact]
    public void LeavesAPackWithoutTheEsrbHookAlone()
    {
        var chunk = Chunk();
        Assert.Same(chunk, RetroRewindRegionPatches.ApplyUsEsrbSkip(chunk, "RMCE01", EsrbImage(0x3C608038)));
    }

    [Fact]
    public void RejectsAnUnexpectedEsrbTargetOrDuplicateHook()
    {
        Assert.Throws<InvalidDataException>(() =>
            RetroRewindRegionPatches.ApplyUsEsrbSkip(EsrbChunk(0x40), "RMCE01", EsrbImage(0x4800001C)));
        var twice = EsrbChunk(0x40);
        for (var i = 0; i < EsrbHook.Length; i++)
            BinaryPrimitives.WriteUInt32BigEndian(twice.CodeBlob.AsSpan(0x100 + i * 4, 4), EsrbHook[i]);
        Assert.Throws<InvalidDataException>(() =>
            RetroRewindRegionPatches.ApplyUsEsrbSkip(twice, "RMCE01", EsrbImage(0x3C608038)));
    }

    private static KamekChunk EsrbChunk(int offset)
    {
        var chunk = Chunk();
        for (var i = 0; i < EsrbHook.Length; i++)
            BinaryPrimitives.WriteUInt32BigEndian(chunk.CodeBlob.AsSpan(offset + i * 4, 4), EsrbHook[i]);
        return chunk;
    }

    private static ProgramImage EsrbImage(uint instruction)
    {
        var memory = new byte[4];
        BinaryPrimitives.WriteUInt32BigEndian(memory, instruction);
        var range = AddressRange.FromStartAndSize(0x80604094, 4);
        return new ProgramImage(memory, range, default, range, "fixture", range.Start);
    }

    private static KamekChunk Chunk(params KamekCommand[] commands) =>
        new(1, 0, 0x20, 0x200, 0, 0, 0x220, new byte[0x200], commands);
}
