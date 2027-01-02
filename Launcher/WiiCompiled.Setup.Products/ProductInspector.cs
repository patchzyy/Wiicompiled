using System.Security.Cryptography;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <param name="Sdk">the sdk a new build would use.</param>
/// <param name="GameData">the extracted data partition.</param>
/// <param name="Base">the installed Mario Kart Wii.</param>
/// <param name="RetroRewind">the installed Retro Rewind.</param>
public sealed record ProductFolders(string Sdk, string GameData, string Base, string RetroRewind)
{
    public string Of(ProductKind kind) => kind == ProductKind.Base ? Base : RetroRewind;
}

/// <param name="File">null is a build without Retro WFC.</param>
public sealed record WantedPayload(string? File);

/// <summary>compares installed products with what this sdk would build now.</summary>
public sealed class ProductInspector(SdkTools tools, ProductFolders folders)
{
    // a real game is many megabytes, a smaller file is what is left of an interrupted copy
    private const long SmallestExecutable = 64 * 1024;

    public RestoredBuilds Restored { get; init; } = RestoredBuilds.Honor;

    /// <summary>the installed product an accepted build takes the place of.</summary>
    public string? Replaces { get; init; }

    public static string ExecutableName(ProductKind kind) =>
        (kind == ProductKind.Base ? "WiiCompiled" : "RetroRewind") + (OperatingSystem.IsWindows() ? ".exe" : "");

    public static bool HasExecutable(ProductKind kind, string folder) => File.Exists(Path.Combine(folder, ExecutableName(kind)));

    /// <summary>the mod description an installed build was made from.</summary>
    public static string InstalledPack(string folder) => Path.Combine(folder, "inputs", "pack.json");

    /// <summary>the payload an installed build was made with, or null when it has none.</summary>
    public static string? InstalledPayload(string folder) =>
        ReadRecord(folder)?.Mod?.Payload != null ? Path.Combine(folder, "inputs", "payload.bin") : null;

    /// <summary>where a build keeps its own copy of a file it was translated from.</summary>
    internal static string SavedCode(string folder, string path) => Path.Combine(folder, "inputs", "files", path);

    /// <summary>whether the player went back to this build while Retro Rewind had other code.</summary>
    public static bool RunsWithSavedCode(string folder) => RestoredBuild.Read(folder)?.UsesSavedCode == true;

    /// <summary>
    /// whether the kept build is the newer one: the player went back to this one before, or it is from a release without
    /// the sdk or not there at all.
    /// </summary>
    public static bool GoesForwardFrom(string folder) =>
        RestoredBuild.Read(folder) != null || !File.Exists(Path.Combine(folder, BuildRecord.FileName));

    public Task<ProductState> CheckBaseAsync(CancellationToken ct) => CheckAsync(ProductKind.Base, folders.Base, null, null, ct);

    /// <summary>compares with the real Retro Rewind folder, and keeps the description of a current build up to date.</summary>
    /// <param name="recorded">the installation says that it has Retro Rewind.</param>
    /// <param name="source">the Retro Rewind folder, or null for the one in the runtime's settings.</param>
    public async Task<ProductState> RefreshRetroRewindAsync(bool recorded, string? source, string configPath, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(source) && HasExecutable(ProductKind.RetroRewind, folders.RetroRewind) &&
            RuntimeConfiguration.GetParseError(configPath) is { } error)
            return new ProductState(ProductStatus.Blocked, error);

        var scratch = Directory.CreateTempSubdirectory("wiicompiled-check-").FullName;
        try
        {
            RetroRewindPack? pack = null;
            var state = await CheckRetroRewindAsync(recorded,
                async token => pack = await ResolvePackAsync(source, configPath, Path.Combine(scratch, "pack.json"), token), null, ct);
            if (pack == null || state.Status != ProductStatus.Current) return state;
            if (state.UsesSavedCode) pack.SaveRootTo(folders.RetroRewind);
            else pack.SaveTo(folders.RetroRewind);
            return state;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return new ProductState(ProductStatus.Blocked, "The installed Retro Rewind could not be refreshed: " + ex.Message);
        }
        finally
        {
            FileSystemUtilities.DeleteDirectoryIfExists(scratch);
        }
    }

    private Task<RetroRewindPack> ResolvePackAsync(string? source, string configPath, string output, CancellationToken ct)
    {
        if (string.IsNullOrWhiteSpace(source)) source = RuntimeConfiguration.GetRetroRewindRoot(configPath);
        if (string.IsNullOrWhiteSpace(source))
            throw new PackUnusableException(
                "No canonical Retro Rewind folder is recorded for this installation. " +
                "Repair it with Wheel Wizard's current Retro Rewind folder.");
        return RetroRewindPack.ResolveAsync(tools, folders.Sdk, folders.GameData, RetroRewindSource.ResolveRetroRewind6(source), output,
            InstalledPack(folders.RetroRewind), ct);
    }

    /// <param name="recorded">the installation says that it has Retro Rewind.</param>
    /// <param name="pack">only called when there is a build to compare it with.</param>
    /// <param name="payload">null compares with the payload that is installed.</param>
    public Task<ProductState> CheckRetroRewindAsync(bool recorded, Func<CancellationToken, Task<RetroRewindPack>> pack,
        WantedPayload? payload, CancellationToken ct)
    {
        if (!HasExecutable(ProductKind.RetroRewind, folders.RetroRewind))
            return Task.FromResult(recorded
                ? new ProductState(ProductStatus.Broken, "Retro Rewind is recorded as installed, but its executable is missing.")
                : new ProductState(ProductStatus.Absent, "Retro Rewind is not installed."));
        return CheckAsync(ProductKind.RetroRewind, folders.RetroRewind, pack, payload, ct);
    }

    /// <summary>checks a build in another folder than the installed one.</summary>
    internal async Task<ProductState> CheckAsync(ProductKind kind, string folder, Func<CancellationToken, Task<RetroRewindPack>>? findPack,
        WantedPayload? payload, CancellationToken ct)
    {
        var name = kind == ProductKind.Base ? "base recomp" : "Retro Rewind";
        BuildRecord? record;
        try
        {
            var executable = new FileInfo(Path.Combine(folder, ExecutableName(kind)));
            if (!executable.Exists || executable.Length < SmallestExecutable)
                return new ProductState(ProductStatus.Broken, $"The {name} executable is missing.");
            record = BuildRecord.Read(folder);
            if (record == null)
                return new ProductState(ProductStatus.ToolkitChanged, $"The {name} was produced by an older version of WiiCompiled.");
            if (record.Mod == null != (kind == ProductKind.Base) || record.Executable != executable.Name || Hash(executable.FullName) != record.ExeSha256)
                return new ProductState(ProductStatus.Blocked, $"The {name} executable no longer matches its recorded build identity.");
            if (record.FindDamage(folder, ct) is { } damaged)
                return new ProductState(ProductStatus.Broken, $"A file of the {name} is missing or damaged: {damaged}");
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            return new ProductState(ProductStatus.Blocked, $"The {name} cannot be verified: {ex.Message}");
        }

        try
        {
            var pack = findPack == null ? null : await findPack(ct);
            payload ??= new WantedPayload(InstalledPayload(folder));
            if (payload.File != null && !File.Exists(payload.File))
                return new ProductState(ProductStatus.PayloadChanged, "The cached Retro-WFC payload is missing.");

            var sdk = Sdk.Open(folders.Sdk);
            var wanted = await tools.Fingerprint(new BuildInputs(folders.GameData)
            {
                Sdk = folders.Sdk, Mod = pack?.Description, Payload = payload.File
            }, ct);
            var state = Restored == RestoredBuilds.Accept
                ? await AcceptAsync(name, record, sdk, wanted, folder, pack, payload, ct)
                : Compare(name, record, sdk, wanted, folder, pack, payload);
            return state with { UnprovenKinds = record.UnprovenKinds };
        }
        catch (BuildException ex) when (ex.Error == BuildError.ModUnusable)
        {
            return new ProductState(ProductStatus.InputsMissing, ex.Message);
        }
        catch (BuildException ex) when (ex.Error == BuildError.GameUnusable)
        {
            return new ProductState(ProductStatus.Blocked,
                "The installed game assets are incomplete. Apply setup again with the disc image. " + ex.Message);
        }
        catch (Exception ex) when (ex is BuildException or ToolkitIntegrityException or AppControlBlockedException)
        {
            return new ProductState(ProductStatus.Blocked, ex.Message);
        }
        catch (PackUnusableException ex)
        {
            return new ProductState(ProductStatus.InputsMissing, ex.Message);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or InvalidDataException or ArgumentException)
        {
            return new ProductState(ProductStatus.InputsMissing, "The canonical Retro Rewind folder cannot be read: " + ex.Message);
        }
    }

    private ProductState Compare(string name, BuildRecord record, Sdk sdk, BuildFingerprint wanted, string folder,
        RetroRewindPack? pack, WantedPayload payload)
    {
        var restored = Restored == RestoredBuilds.Ignore ? null : RestoredBuild.Read(folder);
        if (wanted.Value == record.Fingerprint) return new ProductState(ProductStatus.Current) { Restored = restored != null };

        var otherCode = UsesOtherCode(record, pack);
        return restored?.InsteadOf == wanted.Value && (!otherCode || FindDifference(record, folder, pack!, payload) == null)
            ? new ProductState(ProductStatus.Current) { Restored = true, UsesSavedCode = otherCode }
            : Explain(name, record, sdk, wanted, folder, pack, payload);
    }

    /// <summary>checks a build the player wants back, and remembers in its folder that it replaces a newer one.</summary>
    private async Task<ProductState> AcceptAsync(string name, BuildRecord record, Sdk sdk, BuildFingerprint wanted, string folder,
        RetroRewindPack? pack, WantedPayload payload, CancellationToken ct)
    {
        if (pack != null && FindDifference(record, folder, pack, payload) is { } difference) return difference;
        if (record.Cpu != Sdk.LongName(wanted.Cpu)) return OtherProcessor(name);
        if (Hash(Path.Combine(folders.GameData, "sys", "main.dol")) != record.Dol)
            return new ProductState(ProductStatus.Blocked, $"The {name} was made from another version of the game.");

        // the sdk of an appimage doesn't go back with its games. any other difference is a problem.
        var saved = pack == null ? null : RetroRewindPack.Read(InstalledPack(folder));
        var own = saved == null ? wanted : await tools.Fingerprint(new BuildInputs(folders.GameData)
        {
            Sdk = folders.Sdk, Mod = saved.Description, Payload = payload.File
        }, ct);
        if (own.Value != record.Fingerprint && IsFrom(record, sdk, own.GameId))
            return Explain(name, record, sdk, own, folder, saved, payload);

        if (wanted.Value == record.Fingerprint && Replaces != null && GoesForwardFrom(Replaces))
        {
            // it is the newest build again, which gets updates like any other
            RestoredBuild.Forget(folder);
            return new ProductState(ProductStatus.Current);
        }
        var otherCode = UsesOtherCode(record, pack);
        new RestoredBuild(wanted.Value, otherCode).Write(folder);
        return new ProductState(ProductStatus.Current) { Restored = true, UsesSavedCode = otherCode };
    }

    private static bool UsesOtherCode(BuildRecord record, RetroRewindPack? pack) => pack != null && pack.Code != record.Mod!.Code;

    /// <summary>looks for a reason why a build can't run with its saved code and the other files of this Retro Rewind.</summary>
    private static ProductState? FindDifference(BuildRecord record, string folder, RetroRewindPack pack, WantedPayload payload)
    {
        var saved = RetroRewindPack.Read(InstalledPack(folder));
        if (saved.Code != record.Mod!.Code)
            return new ProductState(ProductStatus.Broken, "The saved description of Retro Rewind belongs to another build.");
        if (saved.FindOtherAsset(pack) is { } asset)
            return new ProductState(ProductStatus.CompileInputsChanged, $"Retro Rewind has other files than this build was used with: {asset}");
        foreach (var file in saved.Files.Where(file => file.Code))
        {
            var copy = SavedCode(folder, file.Path);
            if (!File.Exists(copy) || Hash(copy) != file.Sha256)
                return new ProductState(ProductStatus.Broken, $"A saved file of Retro Rewind is missing or damaged: {file.Path}");
        }
        return (payload.File == null ? null : Hash(payload.File)) == record.Mod.Payload ? null : OtherPayload;
    }

    // the fingerprint decides, this only finds the reason
    private static ProductState Explain(string name, BuildRecord record, Sdk sdk, BuildFingerprint wanted, string folder,
        RetroRewindPack? pack, WantedPayload payload)
    {
        if (!IsFrom(record, sdk, wanted.GameId))
            return new ProductState(ProductStatus.ToolkitChanged, $"The {name} was produced by a different version of WiiCompiled.");
        if (record.Cpu != Sdk.LongName(wanted.Cpu)) return OtherProcessor(name);
        if (pack != null && pack.Code != record.Mod!.Code)
            return pack.CodePulSha256 != InstalledCodePul(folder)
                ? new ProductState(ProductStatus.CodePulChanged, "The canonical Retro Rewind Code.pul changed since WiiCompiled was translated.")
                : new ProductState(ProductStatus.CompileInputsChanged, "Translator-consumed Retro Rewind inputs changed since WiiCompiled was built.");
        if (pack != null && (payload.File == null ? null : Hash(payload.File)) != record.Mod!.Payload) return OtherPayload;
        return new ProductState(ProductStatus.Blocked, "The installed game inputs do not match the product provenance.");
    }

    private static ProductState OtherProcessor(string name) =>
        new(ProductStatus.ToolkitChanged, $"The {name} was produced for another processor.");

    private static ProductState OtherPayload =>
        new(ProductStatus.PayloadChanged, "The Retro-WFC payload is not the one this product was built with.");

    private static bool IsFrom(BuildRecord record, Sdk sdk, string gameId)
    {
        var game = sdk.Game(gameId);
        string? DataOf(string? dol) => game?.Versions.Values.FirstOrDefault(version => version.Dol == dol)?.Data;
        return Same(sdk.Info.Shared, record.Shared) && record.Code == game?.Code && record.Data == DataOf(record.Dol) &&
               record.Programs.All(program => program.DiscDol != null && program.Data == DataOf(program.DiscDol)) && record.Rid == sdk.Info.Rid;
    }

    private static bool Same(IReadOnlyDictionary<string, string> left, IReadOnlyDictionary<string, string> right) =>
        left.Count == right.Count && left.All(entry => right.TryGetValue(entry.Key, out var value) && value == entry.Value);

    private static string? InstalledCodePul(string folder)
    {
        try { return RetroRewindPack.Read(InstalledPack(folder)).CodePulSha256; }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or PackUnusableException) { return null; }
    }

    private static BuildRecord? ReadRecord(string folder)
    {
        try { return BuildRecord.Read(folder); }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { return null; }
    }

    internal static string Hash(string path)
    {
        using var file = File.OpenRead(path);
        return Convert.ToHexString(SHA256.HashData(file)).ToLowerInvariant();
    }
}
