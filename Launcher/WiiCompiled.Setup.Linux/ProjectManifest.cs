using System.Diagnostics;
using System.Text.Json;

namespace WiiCompiled.Setup.Linux;

internal sealed class ProjectManifest
{
    public required string GameId { get; init; }
    public required string Region { get; init; }
    public required string DolSha256 { get; init; }
    public required string RelSha256 { get; init; }

    internal static ProjectManifest FromProjectInfo(string json)
    {
        using var document = JsonDocument.Parse(json);
        var project = document.RootElement;
        var rel = project.GetProperty("rels").EnumerateArray().Single();
        if (Path.GetFileName(rel.GetProperty("path").GetString()) != "StaticR.rel")
            throw new InvalidDataException("The Mario Kart Wii installer requires StaticR.rel.");
        return new ProjectManifest
        {
            GameId = project.GetProperty("gameId").GetString()!,
            Region = project.GetProperty("region").GetString()!,
            DolSha256 = project.GetProperty("dol").GetProperty("sha256").GetString()!,
            RelSha256 = rel.GetProperty("sha256").GetString()!
        };
    }

    private static ProjectManifest Load(string workspace, string path, string? translator)
    {
        if (string.IsNullOrEmpty(translator))
        {
            // in a source checkout, disc extraction precedes the first translator build.
            var lines = File.ReadAllLines(path);
            string Pin(string key) => lines.Select(line => line.TrimStart())
                .Single(line => line.StartsWith(key + ":", StringComparison.Ordinal))
                .Split('#')[0][(key.Length + 1)..].Trim().Trim('"', '\'');
            var id = Pin("game_id");
            return new ProjectManifest
            {
                GameId = id,
                Region = id[3].ToString(),
                DolSha256 = Pin("dol_sha256").ToLowerInvariant(),
                RelSha256 = Pin("sha256").ToLowerInvariant()
            };
        }

        var start = new ProcessStartInfo(translator)
        {
            WorkingDirectory = workspace,
            UseShellExecute = false,
            RedirectStandardOutput = true,
            ArgumentList = { "project-info", "--project", path }
        };
        using var process = Process.Start(start) ?? throw new InvalidOperationException("Could not start the translator.");
        var json = process.StandardOutput.ReadToEnd();
        process.WaitForExit();
        if (process.ExitCode != 0) throw new InvalidDataException($"Could not read translation project {path}.");
        return FromProjectInfo(json);
    }

    public static IReadOnlyList<ProjectManifest> LoadAll(string workspace, string? translator)
    {
        string[] releases = ["mkwii", "mkwii-ntsc-j", "mkwii-ntsc-u"];
        var projects = releases.Select(name => Path.GetFullPath(Path.Combine(workspace, "projects", name, "recomp.yml")))
            .Where(File.Exists)
            .Select(path => Load(workspace, path, translator))
            .ToArray();
        if (projects.Length == 0)
            throw new InvalidOperationException($"No Mario Kart Wii projects were found under {workspace}.");
        return projects;
    }

    public static string Describe(IEnumerable<ProjectManifest> projects) =>
        string.Join(", ", projects.Select(project => $"{project.GameId} (region {project.Region})"));
}
