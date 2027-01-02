using System.Text.Json;
using System.Text.Json.Serialization;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Linux;

/// <param name="Live">The installed file or folder. It doesn't have to exist yet.</param>
/// <param name="Incoming">What is moved into its place, or null to only take it away.</param>
/// <param name="Keep">Whether the old one is part of the previous version that <see cref="InstallTransaction.RollBack"/> brings back.</param>
internal sealed record Replacement(string Live, string? Incoming, bool Keep);

/// <summary>
/// Replaces everything that belongs to one version of an installation, or nothing. The old files wait next to
/// the new ones under a name only this transaction uses, and its journal is there before they are, so an
/// interrupted one is undone without touching anything else. Call it only with the lease of the assets.
/// </summary>
/// <param name="data">The folder for the journals.</param>
internal sealed class InstallTransaction(string data)
{
    private string CurrentPath => Path.Combine(data, "install-transaction.json");

    // the journal of the last finished transaction, which knows where the previous version is
    private string PreviousPath => Path.Combine(data, "previous-install.json");

    public bool IsPending => File.Exists(CurrentPath);

    /// <summary>Can be cancelled until the first installed file is moved.</summary>
    /// <param name="isVersion">
    /// Whether what is replaced becomes the previous version. Otherwise the one that is already kept stays, and only
    /// gets the files it had in common with what is replaced. When there is none, nothing is kept.
    /// </param>
    public void Replace(IEnumerable<Replacement> replacements, CancellationToken cancellationToken, bool isVersion = true) =>
        Run(replacements.Select(item => item with { Live = Target(item.Live) }).ToList(), isVersion, restoring: false, cancellationToken);

    /// <summary>
    /// Where the files of the previous version are now, by the path they belong to. Null is something that version
    /// didn't have. Fails when there is no previous version, or when a part of it is gone.
    /// </summary>
    public IReadOnlyDictionary<string, string?> FindPrevious()
    {
        var previous = ReadPrevious() ?? new Journal();
        var kept = previous.Entries.Where(entry => entry.Keep).ToList();
        if (kept.Count == 0) throw new InvalidOperationException("There is no previous version to go back to.");
        if (kept.FirstOrDefault(entry => entry.Existed && !Exists(previous.Old(entry))) is { } lost)
            throw new InvalidOperationException($"The previous version is not complete: {previous.Old(lost)} is missing.");
        return kept.ToDictionary(entry => entry.Live, entry => entry.Existed ? previous.Old(entry) : null);
    }

    /// <summary>Exchanges the installed version with the kept one, so doing it twice changes nothing.</summary>
    public void RollBack() =>
        Run(FindPrevious().Select(item => new Replacement(item.Key, item.Value, Keep: true)).ToList(), isVersion: true, restoring: true,
            CancellationToken.None);

    /// <summary>Undoes a transaction that was interrupted, or finishes cleaning up after one.</summary>
    public void Recover()
    {
        if (IsPending)
            Undo(JsonState.TryRead<Journal>(CurrentPath) is { IsUsable: true } journal
                ? journal
                : throw new InvalidDataException($"The last installation was interrupted, and its journal can't be read: {CurrentPath}"));
        CleanUp();
    }

    /// <summary>Deletes the previous version.</summary>
    public void Discard()
    {
        DeleteOld(ReadPrevious());
        File.Delete(PreviousPath);
    }

    /// <summary>Where a path really is. A player may keep a game on another drive through a link.</summary>
    public static string Target(string path)
    {
        path = FileSystemUtilities.NormalizePath(path);
        FileSystemInfo entry = Directory.Exists(path) ? new DirectoryInfo(path) : new FileInfo(path);
        return entry.LinkTarget is null ? path : entry.ResolveLinkTarget(returnFinalTarget: true)?.FullName ?? path;
    }

    private void Run(List<Replacement> replacements, bool isVersion, bool restoring, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        // a reused disc has no files to publish and must keep the last rollback.
        if (replacements.Count == 0) return;

        var journal = new Journal
        {
            Id = Guid.NewGuid().ToString("N"),
            Restoring = restoring,
            Adds = !isVersion,
            Older = ReadPrevious(),
            Entries = replacements.Select(item => new Entry
            {
                Live = item.Live, Existed = Exists(item.Live), Replaced = item.Incoming is not null, Keep = item.Keep
            }).ToList()
        };
        Write(CurrentPath, journal);
        try
        {
            // everything slow happens while the installed version is still in place
            foreach (var (entry, item) in journal.Entries.Zip(replacements))
                if (item.Incoming is not null) MoveOrCopy(item.Incoming, journal.New(entry), cancellationToken);
            cancellationToken.ThrowIfCancellationRequested();

            journal.Publishing = true;
            Write(CurrentPath, journal);
            foreach (var entry in journal.Entries)
            {
                if (entry.Existed) Move(entry.Live, journal.Old(entry));
                if (entry.Replaced) Move(journal.New(entry), entry.Live);
            }
            // from here on the new version is the installed one
            File.Move(CurrentPath, PreviousPath, overwrite: true);
        }
        catch (Exception failure)
        {
            try { Undo(journal); }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
            {
                throw new IOException($"{failure.Message} The installed version could not be put back yet, the next start tries again: {ex.Message}", failure);
            }
            throw;
        }
        CleanUp();
    }

    private void Undo(Journal journal)
    {
        if (journal.Publishing)
        {
            // look at everything before anything is moved
            foreach (var entry in journal.Entries)
            {
                var live = Exists(entry.Live);
                if (Exists(journal.Old(entry)) ? live && (!entry.Replaced || Exists(journal.New(entry))) : entry.Existed && !live)
                    throw new IOException($"An interrupted installation can't be undone, because {entry.Live} was changed since. Its files were kept.");
            }
            foreach (var entry in Enumerable.Reverse(journal.Entries))
            {
                var (incoming, old) = (journal.New(entry), journal.Old(entry));
                var isNew = entry.Existed ? Exists(old) : entry.Replaced && !Exists(incoming);
                if (isNew && Exists(entry.Live)) Move(entry.Live, incoming);
                if (Exists(old)) Move(old, entry.Live);
            }
        }
        foreach (var entry in journal.Entries.Where(entry => entry.Replaced))
        {
            // a rollback that failed can be tried again
            if (!journal.Restoring) Delete(journal.New(entry));
            else if (Exists(journal.New(entry)))
                Move(journal.New(entry), journal.Older!.Old(journal.Older.Entries.First(kept => kept.Keep && kept.Live == entry.Live)));
        }
        File.Delete(CurrentPath);
    }

    // it is only disk space, so a file that can't be deleted now is tried again the next time
    private void CleanUp()
    {
        try
        {
            while (ReadPrevious() is { } journal)
            {
                if (!journal.Adds && journal.Entries.Any(entry => entry.Keep))
                {
                    foreach (var entry in journal.Entries.Where(entry => !entry.Keep)) Delete(journal.Old(entry));
                    if (journal.Older is null) return;
                    DeleteOld(journal.Older);
                    (journal.Older, journal.Restoring) = (null, false);
                    Write(PreviousPath, journal);
                    return;
                }
                // the version before this one still is the previous one. what it already has is older and belongs to it.
                var older = journal.Older;
                var added = journal.Entries.Where(entry => older is not null && entry.Keep &&
                                                           !older.Entries.Exists(kept => kept.Keep && kept.Live == entry.Live)).ToList();
                foreach (var entry in journal.Entries.Except(added)) Delete(journal.Old(entry));
                if (older is null)
                {
                    File.Delete(PreviousPath);
                    return;
                }
                foreach (var entry in added) entry.KeptBy = journal.Id;
                older.Entries.AddRange(added);
                Write(PreviousPath, older);
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { }
    }

    private static void DeleteOld(Journal? journal)
    {
        for (; journal is not null; journal = journal.Older)
            foreach (var entry in journal.Entries) Delete(journal.Old(entry));
    }

    private Journal? ReadPrevious() => JsonState.TryRead<Journal>(PreviousPath) is { IsUsable: true } journal ? journal : null;

    private static void Write(string path, Journal journal) => FileSystemUtilities.WriteAtomic(path, JsonSerializer.Serialize(journal));

    private static bool Exists(string path) => Directory.Exists(path) || File.Exists(path);

    private static void Move(string source, string destination)
    {
        if (Directory.Exists(source)) Directory.Move(source, destination);
        else File.Move(source, destination);
    }

    private static void MoveOrCopy(string source, string destination, CancellationToken cancellationToken)
    {
        cancellationToken.ThrowIfCancellationRequested();
        Directory.CreateDirectory(Path.GetDirectoryName(destination)!);
        try { Move(source, destination); }
        catch (IOException) when (Directory.Exists(source) && !Exists(destination))
        {
            // a folder can't be renamed to another drive
            FileSystemUtilities.CopyDirectory(source, destination, cancellationToken);
        }
    }

    private static void Delete(string path)
    {
        if (Directory.Exists(path)) FileSystemUtilities.DeleteDirectoryIfExists(path);
        else if (File.Exists(path)) File.Delete(path);
    }

    private sealed class Entry
    {
        public Entry() { }
        public string Live { get; set; } = "";
        public bool Existed { get; set; }
        public bool Replaced { get; set; }
        public bool Keep { get; set; }

        /// <summary>The transaction that kept the old file, when it isn't the one of this journal.</summary>
        public string? KeptBy { get; set; }
    }

    private sealed class Journal
    {
        public Journal() { }
        public string Id { get; set; } = "";

        /// <summary>Installed files may have been moved.</summary>
        public bool Publishing { get; set; }

        /// <summary>The new files are the kept ones of <see cref="Older"/>.</summary>
        public bool Restoring { get; set; }

        /// <summary>The kept files are only an addition to those of <see cref="Older"/>.</summary>
        public bool Adds { get; set; }
        public List<Entry> Entries { get; set; } = [];

        /// <summary>The transaction before this one, until its files are gone.</summary>
        public Journal? Older { get; set; }

        [JsonIgnore]
        public bool IsUsable => Guid.TryParseExact(Id, "N", out _) && Entries is { Count: > 0 } &&
                                Entries.All(entry => entry is not null && Path.IsPathFullyQualified(entry.Live ?? "") &&
                                                     (entry.KeptBy is null || Guid.TryParseExact(entry.KeptBy, "N", out _))) &&
                                (Older is null ? !Restoring : Older.IsUsable);

        public string New(Entry entry) => Sibling(entry, Id, "new");
        public string Old(Entry entry) => Sibling(entry, entry.KeptBy ?? Id, "old");

        private static string Sibling(Entry entry, string id, string kind) =>
            Path.Combine(Path.GetDirectoryName(entry.Live)!, $".{Path.GetFileName(entry.Live)}.{id}.{kind}");
    }
}
