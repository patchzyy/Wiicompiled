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

    [Theory]
    [InlineData("other.bin", "")]
    [InlineData("../module.rso", "")]
    [InlineData(@"dir\module.rso", "")]
    [InlineData("module.rso", "../folder")]
    [InlineData("module.rso", "/root")]
    [InlineData("bad:drive.sel", "")]
    public void IgnoresUnrelatedFilesAndUnsafePaths(string name, string folder) =>
        Assert.Empty(Read(Archive(name, folder, [1], 1)));

    [Fact]
    public void DecodesBackwardsLiteralsAndReferencesAfterTheVerbatimPrefix()
    {
        var payload = new byte[16 + 6 + 256];
        "CRILAYLA"u8.CopyTo(payload);
        WriteInt32LittleEndian(payload.AsSpan(8), 6);
        WriteInt32LittleEndian(payload.AsSpan(12), 6);
        // three literals (c,b,a), then distance three and length three
        new byte[] { 0, 0, 0x30, 0x88, 0x90, 0x21 }.CopyTo(payload, 16);
        payload[22] = 0x42;
        var entry = Assert.Single(Read(Archive("lib.rso", "", payload, 262)));
        Assert.Equal(0x42, entry.Data[0]);
        Assert.Equal("ABCABC"u8.ToArray(), entry.Data[256..]);

        payload[21] = 0x80; // reference before the first literal
        Assert.Empty(Read(Archive("lib.rso", "", payload, 262)));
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
            return CpkModules.Read(path).ToArray();
        }
        finally { File.Delete(path); }
    }

    private static byte[] Archive(string name, string folder, byte[] payload, int extracted)
    {
        var archive = new byte[0x200 + payload.Length];
        Table(0, "CPK ", "", ("TocOffset", 0x56, 0x100), ("ContentOffset", 0x56, 0x200));
        Table(0x100, "TOC ", $"{name}\0{folder}\0", ("FileName", 0x5a, 0), ("FileSize", 0x54, payload.Length),
            ("ExtractSize", 0x54, extracted), ("FileOffset", 0x56, 0x100), ("DirName", 0x3a, name.Length + 1));
        payload.CopyTo(archive, 0x200);
        return archive;

        void Table(int at, string tag, string names, params (string Name, byte Flags, int Value)[] columns)
        {
            var table = archive.AsSpan(at + 16);
            Encoding.ASCII.GetBytes(tag, archive.AsSpan(at));
            "@UTF"u8.CopyTo(table);
            var schema = 32;
            var row = schema + 5 * columns.Length + 4 * columns.Count(c => c.Flags == 0x3a);
            var end = row;
            foreach (var column in columns)
            {
                table[schema++] = column.Flags;
                WriteInt32BigEndian(table[schema..], names.Length);
                names += column.Name + "\0";
                schema += 4;
                if (column.Flags == 0x56) end += 4;
                var constant = column.Flags == 0x3a;
                WriteInt32BigEndian(table[(constant ? schema : end)..], column.Value);
                if (constant) schema += 4;
                else end += 4;
            }
            var length = end + Encoding.ASCII.GetBytes(names, table[end..]);
            WriteInt64LittleEndian(archive.AsSpan(at + 8), length);
            WriteInt32BigEndian(table[4..], length - 8);
            WriteInt32BigEndian(table[8..], row - 8);
            WriteInt32BigEndian(table[12..], end - 8);
            WriteInt32BigEndian(table[16..], length - 8);
            WriteInt16BigEndian(table[24..], (short)columns.Length);
            WriteInt16BigEndian(table[26..], (short)(end - row));
            WriteInt32BigEndian(table[28..], 1);
        }
    }
}
