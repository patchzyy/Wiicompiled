using System.Text;
using Translator.Core.NewGame;
using static System.Buffers.Binary.BinaryPrimitives;

namespace Translator.Tests;

public sealed class CpkModulesTests
{
    [Theory]
    [InlineData("module.rso")]
    [InlineData("exports.SEL")]
    public void ReadsUnpackedModulesByBasename(string name)
    {
        var archive = Archive(name, "script/data", "payload"u8.ToArray(), 7);
        var module = Assert.Single(Read(archive));
        Assert.Equal(name, module.Name);
        Assert.Equal("payload"u8.ToArray(), module.Data);
    }

    [Fact]
    public void ReadsModulesFromSeekableImageStream()
    {
        using var stream = new MemoryStream(Archive("part.rso", "", "code"u8.ToArray(), 4));
        var module = Assert.Single(CpkModules.Read(stream));
        Assert.Equal("part.rso", module.Name);
        Assert.Equal("code"u8.ToArray(), module.Data);
        Assert.True(stream.CanRead);
    }

    [Theory]
    [InlineData("other.bin", "")]
    [InlineData("../module.rso", "")]
    [InlineData(@"dir\module.rso", "")]
    [InlineData("module.rso", "../folder")]
    [InlineData("module.rso", "/root")]
    [InlineData("bad:drive.sel", "")]
    public void IgnoresUnrelatedFilesAndUnsafePaths(string name, string folder) =>
        Assert.Empty(Read(Archive(name, folder, [1], 1)));

    [Theory]
    [InlineData(0x30, 0x5b)] // toc offset as a data blob
    [InlineData(0x130, 0x54)] // file name as an integer
    [InlineData(0x135, 0x58)] // file size as a float
    [InlineData(0x13f, 0x59)] // file offset as a double
    [InlineData(0x144, 0x34)] // constant directory as an integer
    public void RejectsIncompatibleColumnsEvenWhenTheirWidthsMatch(int offset, int flags)
    {
        var archive = Archive("module.rso", "", [1], 1);
        archive[offset] = (byte)flags;
        Assert.Empty(Read(archive));
    }

    [Fact]
    public void AbsentFileNameDoesNotUseTheFirstStringInTheTable()
    {
        var archive = Archive("module.rso", "", [1], 1);
        var table = archive.AsSpan(0x110);
        table[32] = 0x1a;
        // the name no longer occupies four bytes at the start of the row
        WriteInt32BigEndian(table[8..], ReadInt32BigEndian(table[8..]) + 4);
        WriteInt16BigEndian(table[26..], (short)(ReadInt16BigEndian(table[26..]) - 4));
        Assert.Empty(Read(archive));
    }

    private static byte[] CompressedModule()
    {
        var payload = new byte[16 + 6 + 256];
        "CRILAYLA"u8.CopyTo(payload);
        WriteInt32LittleEndian(payload.AsSpan(8), 6);
        WriteInt32LittleEndian(payload.AsSpan(12), 6);
        // three literals (c,b,a), then distance three and length three
        new byte[] { 0, 0, 0x30, 0x88, 0x90, 0x21 }.CopyTo(payload, 16);
        payload[22] = 0x42;
        return payload;
    }

    [Fact]
    public void DecodesBackwardsLiteralsAndReferencesAfterTheVerbatimPrefix()
    {
        var payload = CompressedModule();
        var entry = Assert.Single(Read(Archive("lib.rso", "", payload, 262)));
        Assert.Equal(0x42, entry.Data[0]);
        Assert.Equal("ABCABC"u8.ToArray(), entry.Data[256..]);

        payload[21] = 0x80; // reference before the first literal
        Assert.Empty(Read(Archive("lib.rso", "", payload, 262)));
    }

    [Fact]
    public void DamagedCompressedMemberDoesNotHideOtherModules()
    {
        var broken = CompressedModule();
        broken[16] = 0x20; // length four with only three bytes left
        var archive = Archive("", ("first.rso", new byte[] { 1 }, 1),
            ("broken.rso", broken, 262), ("last.sel", new byte[] { 2 }, 1));
        var modules = Read(archive);
        Assert.Equal(new[] { "first.rso", "last.sel" }, modules.Select(m => m.Name));
        Assert.Equal(new byte[] { 1, 2 }, modules.SelectMany(m => m.Data));
    }

    [Theory]
    [InlineData(0)]
    [InlineData(16)]
    [InlineData(0x100)]
    [InlineData(0x110)]
    [InlineData(0x120)]
    public void SkipsUnknownAndDamagedTables(int offset)
    {
        var archive = Archive("module.rso", "", [1], 1);
        archive[offset] = 0xff;
        Assert.Empty(Read(archive));
        Assert.Empty(Read(archive[..offset]));
    }

    private static (string Name, byte[] Data)[] Read(byte[] archive)
    {
        var path = Path.GetTempFileName();
        try
        {
            File.WriteAllBytes(path, archive);
            return CpkModules.Read(() => File.OpenRead(path)).ToArray();
        }
        finally { File.Delete(path); }
    }

    private static byte[] Archive(string name, string folder, byte[] payload, int extracted) =>
        Archive(folder, (name, payload, extracted));

    private static byte[] Archive(string folder, params (string Name, byte[] Payload, int Extracted)[] files)
    {
        var archive = new byte[0x200 + files.Sum(f => f.Payload.Length)];
        var fileNames = "";
        var nameOffsets = new int[files.Length];
        var fileOffsets = new int[files.Length];
        var position = 0x200;
        for (var i = 0; i < files.Length; i++)
        {
            nameOffsets[i] = fileNames.Length;
            fileNames += files[i].Name + "\0";
            fileOffsets[i] = position - 0x100;
            files[i].Payload.CopyTo(archive, position);
            position += files[i].Payload.Length;
        }
        Table(0, "CPK ", "", ("TocOffset", 0x56, [0x100]), ("ContentOffset", 0x56, [0x200]));
        Table(0x100, "TOC ", $"{fileNames}{folder}\0", ("FileName", 0x5a, nameOffsets),
            ("FileSize", 0x54, files.Select(f => f.Payload.Length).ToArray()),
            ("ExtractSize", 0x54, files.Select(f => f.Extracted).ToArray()),
            ("FileOffset", 0x56, fileOffsets), ("DirName", 0x3a, [fileNames.Length]));
        return archive;

        void Table(int at, string tag, string names, params (string Name, byte Flags, int[] Values)[] columns)
        {
            var table = archive.AsSpan(at + 16);
            Encoding.ASCII.GetBytes(tag, archive.AsSpan(at));
            "@UTF"u8.CopyTo(table);
            var schema = 32;
            var row = schema + 5 * columns.Length + 4 * columns.Count(c => c.Flags == 0x3a);
            var count = columns[0].Values.Length;
            var stride = columns.Sum(c => c.Flags == 0x3a ? 0 : c.Flags == 0x56 ? 8 : 4);
            var end = row + count * stride;
            var field = row;
            foreach (var column in columns)
            {
                table[schema++] = column.Flags;
                WriteInt32BigEndian(table[schema..], names.Length);
                names += column.Name + "\0";
                schema += 4;
                if (column.Flags == 0x3a)
                {
                    WriteInt32BigEndian(table[schema..], column.Values[0]);
                    schema += 4;
                    continue;
                }
                if (column.Flags == 0x56) field += 4;
                for (var i = 0; i < count; i++)
                    WriteInt32BigEndian(table[(field + i * stride)..], column.Values[i]);
                field += 4;
            }
            var length = end + Encoding.ASCII.GetBytes(names, table[end..]);
            WriteInt64LittleEndian(archive.AsSpan(at + 8), length);
            WriteInt32BigEndian(table[4..], length - 8);
            WriteInt32BigEndian(table[8..], row - 8);
            WriteInt32BigEndian(table[12..], end - 8);
            WriteInt32BigEndian(table[16..], length - 8);
            WriteInt16BigEndian(table[24..], (short)columns.Length);
            WriteInt16BigEndian(table[26..], (short)stride);
            WriteInt32BigEndian(table[28..], count);
        }
    }
}
