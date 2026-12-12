using Translator.Core.Mods;
using Translator.Core.Parsing.Kamek;

namespace Translator.Tests;

public sealed class KamekPatchPlannerTests
{
    [Fact]
    public void PreservesAbsolutePointerWritesInsideTheLoadedRel()
    {
        const uint relBase = 0x80500000;
        var manifest = new BaseManifest("test", 1, "RMCE01", "E", "", relBase,
            [new BaseSectionMetadata("text", "module.rel", relBase + 0x40, relBase + 0x80,
                true, false, "text.bin", 0)], [], "ranges.json");
        var chunk = new KamekChunk(1, 0, 0, 0x10, 0, 0, 0x30, new byte[0x10],
            [Write(0xFC), Write(0x100), Write(0xFE), Write(0x3E), Write(0x40),
             Write(0x80) with { Id = KamekCommandId.Branch }]);

        var plan = KamekPatchPlanner.Build(chunk, manifest, 0x81800000, relFileSize: 0x100);
        var patch = Assert.Single(plan.DataPatches);
        Assert.Equal(relBase + 0xFC, patch.CommandAddress);
        Assert.Equal(chunk.Commands[0].Arguments, patch.Arguments);
        Assert.Equal(5, plan.Unsupported.Count());
        Assert.Empty(KamekPatchPlanner.Build(chunk, manifest, 0x81800000).DataPatches);

        static KamekCommand Write(uint offset) =>
            new(0, 0, KamekCommandId.Addr32, true, relBase + offset, [4u]);
    }
}
