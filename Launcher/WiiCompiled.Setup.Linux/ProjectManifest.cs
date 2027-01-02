using System.Text.Json;

namespace WiiCompiled.Setup.Linux;

/// <summary>A clean retail release this setup installs, as pinned by its projects/*/recomp.yml.</summary>
internal sealed class ProjectManifest
{
    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };

    public required string GameId { get; init; }
    public required string Region { get; init; }
    public required string DolSha256 { get; init; }
    public required string RelSha256 { get; init; }

    /// <summary>Reads the list build-appimage.sh puts next to the SDK.</summary>
    public static IReadOnlyList<ProjectManifest> LoadAll(string path) =>
        JsonSerializer.Deserialize<ProjectManifest[]>(File.ReadAllText(path), Json) is { Length: > 0 } releases
            ? releases
            : throw new InvalidDataException($"{path} names no supported game.");

    public static string Describe(IEnumerable<ProjectManifest> projects) =>
        string.Join(", ", projects.Select(project => $"{project.GameId} (region {project.Region})"));
}
