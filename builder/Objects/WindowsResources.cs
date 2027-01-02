using System.Buffers.Binary;
using System.Text;

namespace WiiCompiled.Builder.Objects;

/// <summary>The icon and version of an executable, as the object a resource compiler makes.</summary>
internal static class WindowsResources
{
    private const int Icon = 3;
    private const int GroupIcon = 14;
    private const int Version = 16;
    private const uint Subdirectory = 0x80000000;
    private const ushort English = 0x0409;
    private const ushort Unicode = 1200;

    private sealed record Resource(int Type, int Id, byte[] Data);

    public static IReadOnlyList<ObjectSection> Build(string iconPath, string title, string version)
    {
        var resources = ReadIcon(iconPath);
        resources.Add(new Resource(Version, 1, VersionInfo(title, version)));
        return Layout(resources);
    }

    // type, id and language are three levels of folders, sorted by number
    private static IReadOnlyList<ObjectSection> Layout(List<Resource> resources)
    {
        const int folder = 16;
        const int entry = 8;
        const int leaf = 16;
        var types = resources.GroupBy(resource => resource.Type).OrderBy(type => type.Key)
            .Select(type => (Id: type.Key, Resources: type.OrderBy(resource => resource.Id).ToArray())).ToArray();

        var data = new ObjectSection(".rsrc$02", 8);
        var next = folder + types.Length * entry;
        var languages = next + types.Sum(type => folder + type.Resources.Length * entry);
        var leaves = languages + resources.Count * (folder + entry);

        using var stream = new MemoryStream();
        using var writer = new BinaryWriter(stream);
        void Folder(int entries)
        {
            writer.Write(0);
            writer.Write(0);
            writer.Write(0);
            writer.Write((ushort)0); // named entries
            writer.Write(checked((ushort)entries));
        }

        Folder(types.Length);
        foreach (var type in types)
        {
            writer.Write(type.Id);
            writer.Write((uint)next | Subdirectory);
            next += folder + type.Resources.Length * entry;
        }
        var language = languages;
        foreach (var type in types)
        {
            Folder(type.Resources.Length);
            foreach (var resource in type.Resources)
            {
                writer.Write(resource.Id);
                writer.Write((uint)language | Subdirectory);
                language += folder + entry;
            }
        }
        var sorted = types.SelectMany(type => type.Resources).ToArray();
        for (var i = 0; i < sorted.Length; i++)
        {
            Folder(1);
            writer.Write((int)English);
            writer.Write(leaves + i * leaf);
        }

        var relocations = new List<(int, ObjectSymbol)>();
        foreach (var resource in sorted)
        {
            data.Add(resource.Data, 8);
            var symbol = new ObjectSymbol($"$R{relocations.Count:X6}", data.Size - resource.Data.Length, resource.Data.Length, Global: false);
            data.Symbols.Add(symbol);
            relocations.Add(((int)stream.Position, symbol));
            writer.Write(0); // the address of the data
            writer.Write(resource.Data.Length);
            writer.Write(0);
            writer.Write(0);
        }
        writer.Flush();

        var directory = new ObjectSection(".rsrc$01", 4);
        directory.Add(stream.ToArray(), 4);
        directory.Relocations.AddRange(relocations);
        return [directory, data];
    }

    private static List<Resource> ReadIcon(string path)
    {
        var file = File.ReadAllBytes(path);
        var resources = new List<Resource>();
        InvalidDataException Bad() => new($"{Path.GetFileName(path)} is not an icon.");
        if (file.Length < 6 || BinaryPrimitives.ReadUInt32LittleEndian(file) != 0x00010000) throw Bad();
        var count = BinaryPrimitives.ReadUInt16LittleEndian(file.AsSpan(4));
        if (count == 0 || file.Length < 6 + count * 16) throw Bad();

        using var stream = new MemoryStream();
        using var group = new BinaryWriter(stream);
        group.Write(file, 0, 6);
        for (var i = 0; i < count; i++)
        {
            var image = file.AsSpan(6 + i * 16, 16);
            var size = BinaryPrimitives.ReadUInt32LittleEndian(image[8..]);
            var offset = BinaryPrimitives.ReadUInt32LittleEndian(image[12..]);
            if (size == 0 || (ulong)offset + size > (ulong)file.Length) throw Bad();
            // the same entry, with the id of the image instead of its offset
            group.Write(image[..12]);
            group.Write((ushort)(i + 1));
            resources.Add(new Resource(Icon, i + 1, file.AsSpan((int)offset, (int)size).ToArray()));
        }
        group.Flush();
        resources.Add(new Resource(GroupIcon, 1, stream.ToArray()));
        return resources;
    }

    private static byte[] VersionInfo(string title, string version)
    {
        var parts = version.Split('-', '+')[0].Split('.')
            .Select(part => ushort.TryParse(part, out var number) ? number : (ushort)0)
            .Concat(new ushort[4]).Take(4).ToArray();
        var high = (uint)parts[0] << 16 | parts[1];
        var low = (uint)parts[2] << 16 | parts[3];

        using var stream = new MemoryStream();
        using var fields = new BinaryWriter(stream);
        fields.Write(0xFEEF04BDu);
        fields.Write(0x00010000u);
        fields.Write(high);
        fields.Write(low);
        fields.Write(high);
        fields.Write(low);
        fields.Write(0x3Fu);
        fields.Write(version.Contains('-') ? 2u : 0u); // prerelease
        fields.Write(0x00040004u); // windows nt
        fields.Write(1u); // an application
        fields.Write(0u);
        fields.Write(0ul);
        fields.Flush();

        byte[] Value(string name, string text) => Block(name, Encoding.Unicode.GetBytes(text + '\0'), text: true);
        var translation = new byte[4];
        BinaryPrimitives.WriteUInt16LittleEndian(translation, English);
        BinaryPrimitives.WriteUInt16LittleEndian(translation.AsSpan(2), Unicode);
        return Block("VS_VERSION_INFO", stream.ToArray(), text: false,
            Block("StringFileInfo", [], text: true,
                Block($"{English:X4}{Unicode:X4}", [], text: true,
                    Value("FileDescription", title),
                    Value("FileVersion", version),
                    Value("ProductName", "WiiCompiled"),
                    Value("ProductVersion", version))),
            Block("VarFileInfo", [], text: true, Block("Translation", translation, text: false)));
    }

    // every part of a version starts on a multiple of four
    private static byte[] Block(string key, byte[] value, bool text, params byte[][] children)
    {
        using var stream = new MemoryStream();
        using var writer = new BinaryWriter(stream);
        writer.Write((ushort)0);
        writer.Write(checked((ushort)(text ? value.Length / 2 : value.Length)));
        writer.Write((ushort)(text ? 1 : 0));
        writer.Write(Encoding.Unicode.GetBytes(key + '\0'));
        writer.Align(4);
        writer.Write(value);
        foreach (var child in children)
        {
            writer.Align(4);
            writer.Write(child);
        }
        writer.Flush();
        var bytes = stream.ToArray();
        BinaryPrimitives.WriteUInt16LittleEndian(bytes, checked((ushort)bytes.Length));
        return bytes;
    }
}
