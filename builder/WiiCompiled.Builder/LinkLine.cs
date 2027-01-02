using System.Text;
using System.Text.Json;

namespace WiiCompiled.Builder;

/// <summary>where the linker finds and puts the parts of one game.</summary>
/// <param name="Runtime">the game's own runtime code, if it has any.</param>
internal sealed record LinkFiles(string Sdk, string Library, IReadOnlyList<string> Objects, string? Runtime, string Output, string Symbols, string Map);

/// <summary>fills in the linker command that was recorded when the sdk was made.</summary>
internal static class LinkLine
{
    public const string FileName = "link.json";
    private const int KnownSchema = 1;
    private const string Objects = "{objects}", Runtime = "{game-runtime}", Output = "{out}";
    private const string ForceLoad = "-force_load";

    private static readonly JsonSerializerOptions Json = new() { PropertyNamingPolicy = JsonNamingPolicy.CamelCase };

    private sealed record Template(int Schema, IReadOnlyList<string> Arguments);

    public static IReadOnlyList<string> Read(string path)
    {
        Template? template;
        try { template = JsonSerializer.Deserialize<Template>(File.ReadAllText(path), Json); }
        catch (JsonException ex) { throw Sdk.Damaged($"{path} can't be read", ex); }
        if (template is not { Schema: KnownSchema, Arguments: { } arguments } || arguments.Contains(null!) ||
            arguments.Count(argument => argument == Objects) != 1 || arguments.Count(argument => argument == Runtime) != 1 ||
            !arguments.Any(argument => argument.Contains(Output, StringComparison.Ordinal)))
            throw Sdk.Damaged($"{path} is not complete");
        return arguments;
    }

    public static IEnumerable<string> Expand(IReadOnlyList<string> arguments, LinkFiles files)
    {
        // the order decides the layout of the program, so it can't depend on the file system
        var objects = files.Objects.OrderBy(path => Path.GetFileName(path), StringComparer.Ordinal).Select(Portable).ToArray();
        string[] runtime = files.Runtime == null ? [] : [Portable(files.Runtime)];
        for (var index = 0; index < arguments.Count; index++)
        {
            var argument = arguments[index];
            // macos has this option per archive, so it goes together with the file
            if (argument == ForceLoad && runtime.Length == 0 && arguments.ElementAtOrDefault(index + 1) == Runtime) continue;
            if (argument == Objects) foreach (var file in objects) yield return file;
            else if (argument == Runtime) foreach (var file in runtime) yield return file;
            else yield return Fill(argument, files);
        }
    }

    private static string Fill(string argument, LinkFiles files)
    {
        foreach (var (name, path) in new[]
                 {
                     ("{cpu}", files.Library), ("{sdk}", files.Sdk), (Output, files.Output), ("{pdb}", files.Symbols), ("{map}", files.Map)
                 })
            argument = argument.Replace(name, Portable(path), StringComparison.Ordinal);
        return argument;
    }

    // a backslash is an escape sign in some of lld's inputs. on linux it can be part of a name
    private static string Portable(string path) => OperatingSystem.IsWindows() ? path.Replace('\\', '/') : path;

    /// <summary>a big game has more objects than fit in a command line.</summary>
    public static void WriteResponse(string path, IEnumerable<string> arguments)
    {
        var text = new StringBuilder();
        foreach (var argument in arguments)
        {
            // lld reads these files with the quoting rules of the system it runs on
            var escaped = OperatingSystem.IsWindows() ? argument : argument.Replace("\\", "\\\\", StringComparison.Ordinal);
            text.Append('"').Append(escaped.Replace("\"", "\\\"", StringComparison.Ordinal)).Append("\"\n");
        }
        File.WriteAllText(path, text.ToString());
    }
}
