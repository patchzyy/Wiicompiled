using System.Text.Json;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Windows;

/// <summary>What a committed transaction does with the files it replaced.</summary>
internal enum ReplacedFiles
{
    Delete,

    /// <summary>A new build replaced a working one: this is now what the player can go back to.</summary>
    KeepAsPrevious,

    /// <summary>
    /// No working build was replaced. The kept one stays, and gets the files it needs to still fit together.
    /// </summary>
    AddToPrevious
}

/// <param name="Existed">false when the transaction put something where nothing was.</param>
internal sealed record ReplacedPath(string Destination, string Backup, InstallTransactionEntryKind Kind, bool Existed);

/// <summary>
/// The installation as it was before the last new build, as far as it differs from the installed one. It has the
/// games with their own code inputs, and the SDK, setup and state that belong to them. It lives in the
/// installation, so it moves and disappears together with it.
/// </summary>
internal sealed class PreviousBuild
{
    private const int SchemaVersion = 1;
    private const string FolderPrefix = ".mkwc-previous-";
    private const string RecordName = "previous-build.json";

    private readonly string _root;
    private readonly PreviousBuildRecord _record;

    private PreviousBuild(string root, string folder, PreviousBuildRecord record)
    {
        _root = root;
        Folder = folder;
        _record = record;
    }

    public string Folder { get; }

    /// <summary>Every path that differs, by its name in the installation. Kept is null when nothing was there.</summary>
    public IEnumerable<(string Name, string? Kept, InstallTransactionEntryKind Kind)> Items =>
        _record.Items.Select(item => (item.Name, item.Existed ? KeptPath(item) : null, item.Kind));

    /// <summary>The kept build, or null when there is none.</summary>
    public static PreviousBuild? Find(string root) =>
        Folders(root).Select(folder => Open(root, folder)).FirstOrDefault(previous => previous is not null);

    public static bool IsFolder(string path)
    {
        var name = Path.GetFileName(path);
        return name.StartsWith(FolderPrefix, StringComparison.Ordinal) &&
               Guid.TryParseExact(name[FolderPrefix.Length..], "N", out _);
    }

    /// <summary>
    /// Keeps the files of a committed transaction. An interrupted call is finished by calling it again with the
    /// same arguments, so only the transaction's recovery may do that.
    /// </summary>
    public static void Keep(string root, Guid transactionId, ReplacedFiles mode, IEnumerable<ReplacedPath> replaced)
    {
        var folder = Path.Combine(root, FolderPrefix + transactionId.ToString("N"));
        var previous = mode == ReplacedFiles.KeepAsPrevious
            ? Open(root, folder) ?? new PreviousBuild(root, folder, new PreviousBuildRecord { SchemaVersion = SchemaVersion })
            : Find(root);
        if (previous is null) return;

        foreach (var path in replaced) previous.Add(path);

        if (mode != ReplacedFiles.KeepAsPrevious) return;
        foreach (var older in Folders(root).Where(other => !FileSystemUtilities.PathsEqual(other, folder)).ToList())
            FileSystemUtilities.DeleteDirectoryIfExists(older);
    }

    private void Add(ReplacedPath path)
    {
        var name = Path.GetRelativePath(_root, path.Destination);
        var item = _record.Items.Find(known => known.Name.Equals(name, StringComparison.OrdinalIgnoreCase));
        if (item is null)
        {
            item = new PreviousBuildItem { Name = name, Kind = path.Kind, Existed = path.Existed };
            _record.Items.Add(item);
            // recorded before it is moved, so an interruption can't leave files nobody knows about
            FileSystemUtilities.WriteAtomic(Path.Combine(Folder, RecordName), JsonSerializer.Serialize(_record));
        }
        // what is already kept is older and belongs to the kept build
        if (item.Existed && Path.Exists(path.Backup) && !Path.Exists(KeptPath(item)))
            InstallTransaction.Move(path.Backup, KeptPath(item), path.Kind);
    }

    private string KeptPath(PreviousBuildItem item) => Path.Combine(Folder, _record.Items.IndexOf(item).ToString("D4"));

    private static PreviousBuild? Open(string root, string folder) =>
        JsonState.TryRead<PreviousBuildRecord>(Path.Combine(folder, RecordName)) is { SchemaVersion: SchemaVersion, Items: not null } record &&
        record.Items.All(item => item.Name.Length != 0 && item.Name == Path.GetFileName(item.Name) && item.Name is not ("." or ".."))
            ? new PreviousBuild(root, folder, record)
            : null;

    private static IEnumerable<string> Folders(string root) =>
        Directory.Exists(root) ? Directory.EnumerateDirectories(root, FolderPrefix + "*").Where(IsFolder) : [];

    private sealed class PreviousBuildRecord
    {
        public int SchemaVersion { get; set; }
        public List<PreviousBuildItem> Items { get; set; } = [];
    }

    private sealed class PreviousBuildItem
    {
        public string Name { get; set; } = "";
        public InstallTransactionEntryKind Kind { get; set; }
        public bool Existed { get; set; }
    }
}
