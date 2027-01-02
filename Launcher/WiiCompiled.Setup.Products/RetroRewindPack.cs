using System.Security.Cryptography;
using System.Text.Encodings.Web;
using System.Text.Json;
using System.Text.Json.Nodes;
using WiiCompiled.Builder;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <summary>Retro Rewind can't be used the way it is now. the message is for the player.</summary>
public sealed class PackUnusableException(string message, Exception? inner = null) : InvalidOperationException(message, inner);

/// <param name="Path">below the root of the description, with forward slashes.</param>
/// <param name="Code">the game was translated with it.</param>
public sealed record RetroRewindFile(string Path, string Sha256, bool Code);

/// <summary>the translator's description of a Retro Rewind folder.</summary>
/// <param name="Description">the pack.json.</param>
/// <param name="Root">the folder its files are in.</param>
/// <param name="Code">hash of everything that decides the translation.</param>
public sealed record RetroRewindPack(string Description, string Root, string Code, string CodePulSha256, IReadOnlyList<RetroRewindFile> Files)
{
    private const int Refused = 2;
    private static readonly JsonSerializerOptions Json = new() { WriteIndented = true, Encoder = JavaScriptEncoder.UnsafeRelaxedJsonEscaping };

    /// <param name="source">the RetroRewind6 folder.</param>
    /// <param name="previous">an older description, which makes this one fast.</param>
    public static async Task<RetroRewindPack> ResolveAsync(SdkTools tools, string sdk, string gameData, string source, string output,
        string? previous, CancellationToken ct)
    {
        string translator;
        try { translator = Sdk.Open(sdk).Tool("translator"); }
        catch (BuildException ex) { throw SdkTools.ToSetupError(ex); }

        Directory.CreateDirectory(Path.GetDirectoryName(output)!);
        string[] known = previous != null && File.Exists(previous) ? ["--previous", previous] : [];
        var result = await tools.Translate(translator,
            ["resolve-mod", "--disc", gameData, "--pack", source, "--product", "retro-rewind", "--out", output, .. known], ct);
        var reason = result.Errors.Split('\n', StringSplitOptions.TrimEntries | StringSplitOptions.RemoveEmptyEntries).LastOrDefault();
        if (result.ExitCode == Refused) throw new PackUnusableException(reason ?? "This version of Retro Rewind can't be used.");
        if (result.ExitCode != 0)
            throw new IOException($"Retro Rewind could not be read: {reason ?? $"the translator ended with error {result.ExitCode}."}");
        return Read(output);
    }

    /// <summary>
    /// the runtime and the rooms compare the folder with the description next to the game, so that one has to follow
    /// changes that need no new build, like new tracks. so do the saved code files, which can change without changing the
    /// translation. index.json keeps telling what the game was built from.
    /// </summary>
    /// <param name="product">an installed build with the same code.</param>
    public void SaveTo(string product)
    {
        foreach (var file in Files.Where(file => file.Code))
        {
            var copy = ProductInspector.SavedCode(product, file.Path);
            if (File.Exists(copy) && ProductInspector.Hash(copy) == file.Sha256) continue;
            var code = File.ReadAllBytes(Path.Combine(Root, file.Path));
            if (Convert.ToHexString(SHA256.HashData(code)).ToLowerInvariant() != file.Sha256)
                throw new IOException($"{file.Path} changed while it was read. Try again.");
            FileSystemUtilities.WriteAtomic(copy, code);
        }
        var (path, content) = (ProductInspector.InstalledPack(product), File.ReadAllBytes(Description));
        if (!File.Exists(path) || !File.ReadAllBytes(path).AsSpan().SequenceEqual(content)) FileSystemUtilities.WriteAtomic(path, content);
    }

    /// <summary>a build that runs with its saved code keeps its own description. only the folder may have moved.</summary>
    public void SaveRootTo(string product)
    {
        var path = ProductInspector.InstalledPack(product);
        var saved = JsonNode.Parse(File.ReadAllText(path))!;
        if ((string?)saved["root"] == Root) return;
        saved["root"] = Root;
        FileSystemUtilities.WriteAtomic(path, saved.ToJsonString(Json));
    }

    /// <summary>looks for a file the game would read from the other folder that isn't the same there.</summary>
    /// <param name="other">may come from another translator, which can see other files as code.</param>
    public string? FindOtherAsset(RetroRewindPack other)
    {
        var mine = Files.ToDictionary(file => file.Path, StringComparer.Ordinal);
        var others = other.Files.ToDictionary(file => file.Path, StringComparer.Ordinal);
        return Files.FirstOrDefault(file => !file.Code && others.GetValueOrDefault(file.Path)?.Sha256 != file.Sha256)?.Path ??
               other.Files.FirstOrDefault(file => !file.Code && !mine.ContainsKey(file.Path))?.Path;
    }

    public static RetroRewindPack Read(string description)
    {
        try
        {
            using var document = JsonDocument.Parse(File.ReadAllBytes(description));
            var files = document.RootElement.GetProperty("files").EnumerateArray().Select(file => new RetroRewindFile(
                file.GetProperty("path").GetString()!, file.GetProperty("sha256").GetString()!, file.GetProperty("code").GetBoolean())).ToList();
            // saved code is read and written below the product
            if (files.Any(file => file.Path.Contains('\\') || file.Path.Contains(':') || file.Path.Split('/').Any(part => part is "" or "." or "..")))
                throw new InvalidOperationException("a path leaves the folder");
            return new RetroRewindPack(description, document.RootElement.GetProperty("root").GetString()!,
                document.RootElement.GetProperty("code").GetString()!,
                files.First(file => file.Path.EndsWith("/Binaries/Code.pul", StringComparison.OrdinalIgnoreCase)).Sha256, files);
        }
        catch (Exception ex) when (ex is JsonException or InvalidOperationException or KeyNotFoundException or NullReferenceException
                                       or FileNotFoundException or DirectoryNotFoundException)
        {
            throw new PackUnusableException("The description of Retro Rewind is not complete. Repair Retro Rewind in Wheel Wizard.", ex);
        }
    }
}
