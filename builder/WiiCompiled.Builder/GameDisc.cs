using System.Text;
using Translator.Core.NewGame;

namespace WiiCompiled.Builder;

/// <summary>a dol on the disc besides main.dol. the game may start it, or it may be a leftover.</summary>
/// <param name="Path">below the files folder, with forward slashes.</param>
internal sealed record DiscProgram(string Path, string Hash)
{
    /// <summary>what the runtime calls the executable of this program.</summary>
    public string Name => NameOf(Path);

    public static string NameOf(string path) => System.IO.Path.GetFileNameWithoutExtension(path).ToLowerInvariant();

    public static bool IsProgram(string path) => System.IO.Path.GetExtension(path).Equals(".dol", StringComparison.OrdinalIgnoreCase);
}

/// <summary>the player's extracted game.</summary>
/// <param name="Dol">hash of main.dol.</param>
/// <param name="Code">hash over everything on the disc a translation can depend on. only comparable on this computer.</param>
internal sealed record GameDisc(string Root, string Id, int Number, int Revision, string Dol, string Code, IReadOnlyList<DiscProgram> Programs)
{
    // written by file managers, never part of a game
    private static readonly string[] HostFiles = [".DS_Store", "Thumbs.db", "desktop.ini"];

    public static GameDisc Read(string folder, CancellationToken ct)
    {
        var root = Disk.FullPath(folder);
        if (!Directory.Exists(Path.Combine(root, "sys"))) root = Path.Combine(root, "DATA");
        var boot = Require(root, "sys/boot.bin");
        var dol = Require(root, "sys/main.dol");

        var header = new byte[8];
        using (var file = File.OpenRead(boot))
            if (file.ReadAtLeast(header, header.Length, throwOnEndOfStream: false) < header.Length)
                throw Unusable("its boot.bin is incomplete");
        var id = Encoding.ASCII.GetString(header, 0, 6);
        if (!id.All(char.IsAsciiLetterOrDigit)) throw Unusable("its boot.bin has no game ID");
        if (new FileInfo(dol).Length < 0x100) throw Unusable("its main.dol is incomplete");
        var programs = new List<DiscProgram>();
        return new GameDisc(root, id, header[6], header[7], Disk.Hash(dol), HashCode(root, programs, ct), programs);
    }

    public bool IsSameAs(GameDisc other) =>
        (Id, Number, Revision, Dol, Code) == (other.Id, other.Number, other.Revision, other.Dol, other.Code);

    /// <summary>the translator finds modules all over the disc, so names and sizes count for every file and contents for code.</summary>
    private static string HashCode(string root, List<DiscProgram> programs, CancellationToken ct)
    {
        var text = new StringBuilder();
        // a linked image lists the archives the translator reads from it here. only a launcher can look inside,
        // so a changed image is recognised by its size and time.
        var archives = Path.Combine(root, "archives.json");
        if (File.Exists(archives))
        {
            text.Append("archives ").Append(Disk.Hash(archives)).Append('\n');
            var link = Path.Combine(root, "disc-image.path");
            if (File.Exists(link) && new FileInfo(File.ReadAllText(link)) is { Exists: true } image)
                text.Append("image ").Append(image.Length).Append(' ').Append(image.LastWriteTimeUtc.Ticks).Append('\n');
        }
        var files = Path.Combine(root, "files");
        if (!Directory.Exists(files)) return Disk.HashText(text.ToString());
        foreach (var (name, file) in new DirectoryInfo(files).EnumerateFiles("*", SearchOption.AllDirectories)
            .Where(file => !IsHostFile(file.Name))
            .Select(file => (Name: Disk.Portable(files, file.FullName), File: file)).OrderBy(entry => entry.Name, StringComparer.Ordinal))
        {
            ct.ThrowIfCancellationRequested();
            text.Append(name).Append('\0').Append(file.Length);
            if (HashContent(name, file) is { } hash) text.Append('\0').Append(hash);
            text.Append('\n');
        }
        return Disk.HashText(text.ToString());

        string? HashContent(string name, FileInfo file)
        {
            var isProgram = DiscProgram.IsProgram(name);
            if (!isProgram && !IsModule(name) && !HoldsModules(name))
                return Path.GetExtension(name).Equals(".cpk", StringComparison.OrdinalIgnoreCase) ? HashArchive(file) : null;
            if (ModuleExtension(name) == ".bin" && !IsNamelessModule(file)) return null;
            var hash = Disk.Hash(file.FullName);
            if (isProgram) programs.Add(new DiscProgram(name, hash));
            return hash;
        }
    }

    // rels.arc has only modules. a .bin can be one too, which its first bytes tell.
    private static bool HoldsModules(string path) => ModuleExtension(path) == ".bin" ||
        Path.GetFileName(Unwrapped(path)).Equals("rels.arc", StringComparison.OrdinalIgnoreCase);

    private static bool IsNamelessModule(FileInfo file)
    {
        using var stream = file.OpenRead();
        var start = new byte[Math.Min(stream.Length, RelCompression.HeaderBytes)];
        stream.ReadExactly(start);
        return RelCompression.IsRel(start);
    }

    // these can be as big as the disc, so only the modules in them are read
    private static string HashArchive(FileInfo file)
    {
        using var stream = file.OpenRead();
        return Disk.HashText(string.Concat(CpkModules.Read(stream).Select(module => $"{module.Name}\0{Disk.Hash(module.Data)}\n")));
    }

    private static bool IsHostFile(string name) =>
        name.StartsWith("._", StringComparison.Ordinal) || HostFiles.Contains(name, StringComparer.OrdinalIgnoreCase);

    public static bool IsModule(string path) => ModuleExtension(path) is ".rel" or ".rso" or ".sel";

    /// <summary>the extension without the one of its compression.</summary>
    public static string ModuleExtension(string path) => Path.GetExtension(Unwrapped(path)).ToLowerInvariant();

    private static string Unwrapped(string path) =>
        Path.GetExtension(path).ToLowerInvariant() is ".lz" or ".szs" ? Path.ChangeExtension(path, null) : path;

    private static string Require(string root, string name)
    {
        var path = Path.Combine(root, name);
        return File.Exists(path) ? path : throw Unusable($"{path} is missing. Extract the game's data partition first");
    }

    private static BuildException Unusable(string problem) => new(BuildError.GameUnusable, $"This game can't be used: {problem}.");
}
