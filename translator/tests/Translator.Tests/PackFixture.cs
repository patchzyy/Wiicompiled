using System.Buffers.Binary;
using System.Text;
using Translator.Core.Mods.Packs;

namespace Translator.Tests;

/// <summary>A small extracted disc and an sd card for packs next to it.</summary>
internal sealed class PackFixture : IDisposable
{
    public const string GameId = "TESP01";

    private readonly string _root = Directory.CreateTempSubdirectory("translator-pack-").FullName;

    public string Disc => Path.Combine(_root, "disc");
    public string Card => Path.Combine(_root, "card");

    public PackFixture(string gameId = GameId, params (string Path, byte[] Data)[] files)
    {
        WriteDisc(Disc, gameId, Program(), files);
        Directory.CreateDirectory(Path.Combine(Card, "riivolution"));
    }

    /// <param name="word">An instruction behind the registers a program sets first, at 0x8000400C.</param>
    public static byte[] Program(uint word = 0x38600001) => SyntheticDolFactory.CreateBytes(0x80004000, sections:
    [
        SyntheticDolFactory.Text(0, 0x80004000, 0x3C208001, 0x3C408000, 0x3DA08000, word, 0x4E800020),
        SyntheticDolFactory.Data(1, 0x80006000, 0)
    ]);

    public void Dispose() => Directory.Delete(_root, recursive: true);

    public static void WriteDisc(string disc, string gameId, byte[] program, params (string Path, byte[] Data)[] files)
    {
        var sys = Directory.CreateDirectory(Path.Combine(disc, "sys")).FullName;
        Directory.CreateDirectory(Path.Combine(disc, "files"));
        File.WriteAllBytes(Path.Combine(sys, "boot.bin"), [.. Encoding.ASCII.GetBytes(gameId), .. new byte[90]]);
        File.WriteAllBytes(Path.Combine(sys, "main.dol"), program);
        File.WriteAllBytes(Path.Combine(sys, "fst.bin"), FileTable(files));
        foreach (var (path, data) in files) Write(Path.Combine(disc, "files"), path, data);
    }

    public void Add(string path, params byte[] data) => Write(Card, path, data);

    public void AddXml(string body, string path = "riivolution/pack.xml", string root = "") =>
        Add(path, Encoding.UTF8.GetBytes($"<wiidisc version=\"1\" root=\"{root}\">{body}</wiidisc>"));

    /// <summary>A patch file with one option that is on and applies <paramref name="patch"/>.</summary>
    public void AddPatch(string patch, string root = "") => AddXml($"""
        <options><section name="Main"><option name="Mod" default="1"><choice name="On"><patch id="p"/></choice></option></section></options>
        <patch id="p">{patch}</patch>
        """, root: root);

    public PackDescription Resolve(PackDescription? previous = null, string? product = null, params PackChoice[] choices) =>
        PackResolver.Resolve(new PackRequest(Disc, Card, choices, null, product, previous));

    public static byte[] Words(params uint[] words)
    {
        var bytes = new byte[words.Length * 4];
        for (var i = 0; i < words.Length; i++) BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(i * 4), words[i]);
        return bytes;
    }

    private static void Write(string root, string path, byte[] data)
    {
        var target = Path.Combine(root, path);
        Directory.CreateDirectory(Path.GetDirectoryName(target)!);
        File.WriteAllBytes(target, data);
    }

    private static byte[] FileTable((string Path, byte[] Data)[] files)
    {
        var entries = new List<(uint Kind, string Name, uint Offset, uint Size)> { (1, "", 0, 0) };
        void Add(string folder, uint parent)
        {
            var children = files.Where(file => file.Path.StartsWith(folder, StringComparison.Ordinal))
                .GroupBy(file => file.Path[folder.Length..].Split('/')[0]);
            foreach (var child in children)
            {
                var index = entries.Count;
                var path = folder + child.Key;
                if (child.First().Path == path) entries.Add((0, child.Key, 0, (uint)child.First().Data.Length));
                else
                {
                    entries.Add((1, child.Key, parent, 0));
                    Add(path + "/", (uint)index);
                    entries[index] = entries[index] with { Size = (uint)entries.Count };
                }
            }
        }
        Add("", 0);
        entries[0] = entries[0] with { Size = (uint)entries.Count };

        var names = new List<byte>();
        var words = new List<uint>();
        foreach (var (kind, name, offset, size) in entries)
        {
            words.AddRange([kind << 24 | (uint)names.Count, offset, size]);
            names.AddRange([.. Encoding.ASCII.GetBytes(name), 0]);
        }
        return [.. Words([.. words]), .. names];
    }
}
