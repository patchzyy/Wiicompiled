using System.Buffers.Binary;
using System.Globalization;
using System.Text.Json;
using Translator.Core;
using Translator.Core.CodeGen;
using Translator.Core.IO;
using Translator.Core.Loading;
using Translator.Core.Mods.Packs;
using Translator.Core.NewGame;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using WiiCompiled.Setup.Common;
using YamlDotNet.Core;
using YamlDotNet.Serialization;
using YamlDotNet.Serialization.NamingConventions;

namespace Translator.Cli.Configuration;

internal sealed record TranslationProjectConfig(
    string SourcePath,
    string WorkspaceRoot,
    ProjectIdentity Identity,
    ProjectInputs Inputs,
    string FunctionMapPath,
    ProjectRuntime Runtime,
    ProjectOutput Output,
    IReadOnlyDictionary<string, ProjectProfile> Profiles)
{
    // mem1 plus the two mib reserved for mod code
    public ProjectMemory Memory { get; } = new(MemoryLayout.RamBase, MemoryLayout.RamSize + 2 * 1024 * 1024);

    /// <summary>The code hash of the mod whose program or modules the inputs are, if they aren't the game's own.</summary>
    public string? ModCode { get; private init; }

    /// <summary>The path on the disc of the program this project is for. Null for the one the disc starts with.</summary>
    public string? Program { get; private init; }

    /// <summary>What the mod changed in the code of the inputs. Only there with a <see cref="ModCode"/>.</summary>
    private string ReplacedCodePath => Path.Combine(Path.GetDirectoryName(SourcePath)!, ReplacedCode.FileName);
    private string? ReplacedCodeSha256 { get; init; }

    /// <summary>Makes sure the inputs are the game's own, for a translation that knows of no mod.</summary>
    /// <exception cref="PackException">They are the ones of a mod, which needs its checks.</exception>
    public void RequireOwnCode()
    {
        if (ModCode is not null || ReplacedCodeSha256 is not null || TrackedFs.FileExists(ReplacedCodePath))
            throw new PackException("This project was made with a mod. Choose that mod too, or make the project again without it.");
    }

    /// <summary>What the mod of this project changed in its inputs. Null when that's nothing.</summary>
    /// <exception cref="PackException">The project doesn't say that, or says something else than new-game did.</exception>
    public ReplacedCode? ReadReplacedCode()
    {
        var exists = TrackedFs.FileExists(ReplacedCodePath);
        if (ModCode is null && ReplacedCodeSha256 is null && !exists) return null;
        var contents = ModCode is not null && exists ? TrackedFs.ReadAllBytes(ReplacedCodePath) : null;
        try
        {
            if (contents is not null && ChecksumUtilities.Sha256Hex(contents).Equals(ReplacedCodeSha256, StringComparison.OrdinalIgnoreCase))
                return ReplacedCode.Parse(contents);
        }
        catch (InvalidDataException ex) { throw Damaged(ex); }
        throw Damaged(null);

        static PackException Damaged(Exception? inner) =>
            new($"The project's {ReplacedCode.FileName} is missing or isn't the one it was made with. Make the project again with this mod.", inner);
    }

    public static TranslationProjectConfig Load(string path)
    {
        var config = Parse(path);
        ValidateInput(config.Inputs.Dol, "DOL");
        foreach (var rel in config.Inputs.Rels)
            ValidateInput(rel, "REL");
        foreach (var rso in config.Inputs.Rsos)
            ValidateInput(rso, "RSO");
        foreach (var sel in config.Inputs.Sels)
            ValidateInput(sel, "SEL");
        if (!TrackedFs.FileExists(config.FunctionMapPath))
            throw new FileNotFoundException("Project MAP.txt was not found.", config.FunctionMapPath);
        return config;
    }

    public static TranslationProjectConfig Parse(string path)
    {
        var sourcePath = Path.GetFullPath(path);
        var dto = ReadManifest(sourcePath);
        var directory = Path.GetDirectoryName(sourcePath)!;
        var root = WorkspaceFor(directory);
        var gameId = Require(dto.GameId, "game_id");
        if (gameId.Length != 6 || !gameId.All(char.IsAsciiLetterOrDigit))
            throw new InvalidDataException("game_id must contain six ASCII letters or digits.");
        var identity = new ProjectIdentity(Path.GetFileName(directory), gameId);
        var assets = Path.Combine(TrackedFs.DirectoryExists(Path.Combine(directory, "Assets")) ? directory : root, "Assets");
        var dol = new ProjectBinaryInput(Path.Combine(assets, "main.dol"), Hash(dto.DolSha256, "dol_sha256"));
        var rels = (dto.Rels ?? []).Select((rel, i) => new ProjectRelInput(
            ResolvePath(assets, Require(rel?.Path, $"rels[{i}].path")),
            Hash(rel?.Sha256, $"rels[{i}].sha256"),
            ParseOptionalUInt32(rel?.Address, $"rels[{i}].address"))).ToArray();
        var modulePaths = new HashSet<string>(rels.Select(rel => rel.Path), StringComparer.OrdinalIgnoreCase) { dol.Path };
        ProjectBinaryInput[] ReadModules(List<BinaryInputDto>? entries, string field) =>
            (entries ?? []).Select((entry, i) =>
            {
                var path = ResolvePath(assets, Require(entry?.Path, $"{field}[{i}].path"));
                if (!modulePaths.Add(ProjectInputs.UnwrappedPath(path)))
                    throw new InvalidDataException($"Duplicate module path in {field}[{i}]: {path}.");
                return new ProjectBinaryInput(path, Hash(entry?.Sha256, $"{field}[{i}].sha256"));
            }).ToArray();
        var rsos = ReadModules(dto.Rsos, "rsos");
        var sels = ReadModules(dto.Sels, "sels");
        if (sels.Length > 0 && rsos.Length == 0)
            throw new InvalidDataException("A project with sels requires at least one entry in rsos.");

        var runtime = new ProjectRuntime(Path.Combine(root, "runtime", "src"),
            Path.Combine(root, "runtime", RuntimeNativeIndexFile.DefaultFileName));
        var generated = Path.Combine(root, "generated");
        var output = new ProjectOutput(
            generated,
            Path.Combine(generated, "functions"),
            Path.Combine(generated, "RuntimeConfig.h"),
            Path.Combine(generated, GameDataFile.FileName),
            Path.Combine(root, "build", "base", $"{identity.BaseManifestStem}_manifest.json"));

        var profiles = new Dictionary<string, ProjectProfile>(StringComparer.OrdinalIgnoreCase);
        foreach (var (name, profile) in dto.Profiles ?? [])
        {
            if (string.IsNullOrWhiteSpace(name) || name.Contains('/') || name.Contains('\\') || name.Contains(':') ||
                name.Equals("base", StringComparison.OrdinalIgnoreCase))
                throw new InvalidDataException($"Invalid profile name '{name}'.");
            if (profile is null)
                throw new InvalidDataException($"Translation project requires profiles.{name}.mod_root.");
            var modRoot = ResolvePath(root, Require(profile.ModRoot, $"profiles.{name}.mod_root"));
            profiles.Add(name, new ProjectProfile(
                name, modRoot, identity.Region,
                Path.Combine(root, "build", "mods", name.Replace('-', '_') + "_full_cpp"),
                profile.RetroWfc ? RetroWfcPayload.PayloadUri(gameId) : null));
        }

        return new TranslationProjectConfig(sourcePath, root, identity, new ProjectInputs(dol, rels, rsos, sels),
            Path.Combine(directory, "MAP.txt"), runtime, output, profiles)
        {
            ModCode = dto.ModCode, ReplacedCodeSha256 = dto.ReplacedCodeSha256, Program = dto.Program
        };
    }

    // also reads the recomp.yml of a game's version folder, which has the same fields
    internal static ProjectDto ReadManifest(string sourcePath)
    {
        if (!TrackedFs.FileExists(sourcePath))
            throw new FileNotFoundException("Translation project manifest not found.", sourcePath);

        var deserializer = new DeserializerBuilder()
            .WithNamingConvention(UnderscoredNamingConvention.Instance)
            .WithDuplicateKeyChecking()
            .Build();
        try
        {
            return deserializer.Deserialize<ProjectDto>(TrackedFs.ReadAllText(sourcePath))
                ?? throw new InvalidDataException($"Translation project manifest is empty: {sourcePath}");
        }
        catch (YamlException ex)
        {
            throw new InvalidDataException($"{sourcePath} line {ex.Start.Line}: {ex.GetBaseException().Message}", ex);
        }
    }

    private static string WorkspaceFor(string project)
    {
        // staged installs can have projects/<id> before the runtime is unpacked
        var parent = Path.GetDirectoryName(project);
        if (Path.GetFileName(parent) == "projects" && Path.GetDirectoryName(parent) is { } workspace)
            return workspace;

        for (var dir = project; dir is not null; dir = Path.GetDirectoryName(dir))
        {
            if (TrackedFs.DirectoryExists(Path.Combine(dir, "runtime")) ||
                TrackedFs.DirectoryExists(Path.Combine(dir, "translator")))
                return dir;
        }
        return project;
    }

    public string ProjectInfoJson()
    {
        string? entryPoint = null;
        if (TrackedFs.FileExists(Inputs.Dol.Path))
        {
            // only the entry word in the dol header is needed; a setup still has to replace a cut off file
            using var stream = TrackedFs.OpenRead(Inputs.Dol.Path);
            stream.Position = 0xE0;
            Span<byte> word = stackalloc byte[4];
            if (stream.ReadAtLeast(word, word.Length, throwOnEndOfStream: false) == word.Length)
                entryPoint = $"0x{BinaryPrimitives.ReadUInt32BigEndian(word):X8}";
        }
        return JsonSerializer.Serialize(new
        {
            Identity.Id,
            Identity.GameId,
            Identity.Region,
            Inputs.Dol,
            entryPoint,
            Rels = Inputs.Rels.Select(rel => new
            {
                rel.Path,
                rel.Sha256,
                Address = rel.LoadAddress is uint address ? $"0x{address:X8}" : null
            }),
            Inputs.Rsos,
            Inputs.Sels,
            FunctionMap = FunctionMapPath,
            Output,
            Profiles = Profiles.Values.ToDictionary(p => p.Name, p => new
            {
                p.CodePul, p.ModRoot, WfcPayload = p.RetroWfcPayload, p.Output
            })
        }, new JsonSerializerOptions { PropertyNamingPolicy = JsonNamingPolicy.CamelCase });
    }

    public IReadOnlyList<string> ListTranslationInputs()
    {
        var files = new SortedSet<string>(StringComparer.Ordinal);
        void Add(string candidate)
        {
            var full = Path.GetFullPath(candidate);
            if (TrackedFs.FileExists(full)) files.Add(full);
        }

        Add(SourcePath);
        Add(FunctionMapPath);
        Add(ReplacedCodePath);
        foreach (var profile in Profiles.Values)
            Add(profile.CodePul);
        Add(Runtime.NativeIndex);
        foreach (var source in RuntimeNativeIndexBuilder.EnumerateSourceFiles(Runtime.NativeRegistrationRoot, Identity.GameId))
            Add(source);
        Add(RuntimeNativeIndex.NativeCallCatalogPath(Runtime.NativeRegistrationRoot));
        Add(RuntimeNativeIndex.DispatchHeaderPath(Runtime.NativeRegistrationRoot));
        return files.ToArray();
    }

    public ProjectProfile? GetProfile(string? name)
    {
        if (string.IsNullOrWhiteSpace(name) || string.Equals(name, "base", StringComparison.OrdinalIgnoreCase))
            return null;

        return Profiles.TryGetValue(name, out var profile)
            ? profile
            : throw new InvalidDataException($"Project '{Identity.Id}' has no profile named '{name}'.");
    }

    private static void ValidateInput(ProjectBinaryInput input, string label)
    {
        if (!TrackedFs.FileExists(input.Path))
            throw new FileNotFoundException($"Configured {label} input was not found.", input.Path);
        var actual = ChecksumUtilities.Sha256HexOfFile(input.Path);
        if (actual != input.Sha256)
            throw new InvalidDataException($"Configured {label} SHA-256 does not match {input.Path}. Expected {input.Sha256}, got {actual}.");
    }

    internal static string Hash(string? value, string field)
    {
        var hash = Require(value, field).Trim();
        if (hash.Length != 64 || !hash.All(char.IsAsciiHexDigit))
            throw new InvalidDataException($"{field} must be a SHA-256 digest (64 hex digits).");
        return hash.ToLowerInvariant();
    }

    private static string ResolvePath(string root, string value) =>
        Path.GetFullPath(TrackedFs.ExpandEnvironmentVariables(value), root);

    internal static string Require(string? value, string field) =>
        !string.IsNullOrWhiteSpace(value) ? value : throw new InvalidDataException($"Translation project requires {field}.");

    internal static uint? ParseOptionalUInt32(string? value, string field)
    {
        if (string.IsNullOrWhiteSpace(value)) return null;
        var text = value.Trim();
        var style = NumberStyles.Integer;
        if (text.StartsWith("0x", StringComparison.OrdinalIgnoreCase))
        {
            text = text[2..];
            style = NumberStyles.HexNumber;
        }
        return uint.TryParse(text, style, CultureInfo.InvariantCulture, out var result)
            ? result
            : throw new InvalidDataException($"Invalid unsigned integer '{value}' for {field}.");
    }

    internal sealed class ProjectDto
    {
        public string? GameId { get; init; }
        public string? DolSha256 { get; init; }
        public string? ModCode { get; init; }
        public string? ReplacedCodeSha256 { get; init; }
        public string? Program { get; init; }
        public List<RelInputDto>? Rels { get; init; }
        public List<BinaryInputDto>? Rsos { get; init; }
        public List<BinaryInputDto>? Sels { get; init; }
        public Dictionary<string, ProfileDto>? Profiles { get; init; }
    }

    internal class BinaryInputDto
    {
        public string? Path { get; init; }
        public string? Sha256 { get; init; }
    }

    internal sealed class RelInputDto : BinaryInputDto
    {
        public string? Address { get; init; }
    }

    internal sealed class ProfileDto
    {
        public string? ModRoot { get; init; }
        public bool RetroWfc { get; init; }
    }
}

internal sealed record ProjectIdentity(string Id, string GameId)
{
    public string Region => GameId[3].ToString();
    public string BaseManifestStem => GameId.StartsWith("RMC", StringComparison.Ordinal) ? "mkwii_base" : "base";
}

internal sealed record ProjectMemory(uint Base, int Size);
internal record ProjectBinaryInput(string Path, string Sha256);
internal sealed record ProjectRelInput(string Path, string Sha256, uint? LoadAddress) : ProjectBinaryInput(Path, Sha256);
internal sealed record ProjectInputs(ProjectBinaryInput Dol, IReadOnlyList<ProjectRelInput> Rels,
    IReadOnlyList<ProjectBinaryInput> Rsos, IReadOnlyList<ProjectBinaryInput> Sels)
{
    public static string UnwrappedPath(string path)
    {
        var extension = Path.GetExtension(path);
        return extension.Equals(".lz", StringComparison.OrdinalIgnoreCase) ||
            extension.Equals(".szs", StringComparison.OrdinalIgnoreCase) ? path[..^extension.Length] : path;
    }

    public static (string Path, byte[] Data) Decode(string path, byte[] data) =>
        (UnwrappedPath(path), RelCompression.Decode(data));

    public IReadOnlyList<RelImage> Link(DolFile dol)
    {
        static (string Path, byte[] Data) Read(ProjectBinaryInput input) => Decode(input.Path, TrackedFs.ReadAllBytes(input.Path));
        return RsoLinker.Link(dol, Rels.Select(rel =>
            (RelFile.Load(rel.Path, floating: rel.LoadAddress is null), rel.LoadAddress)), Rsos.Select(Read), Sels.Select(Read));
    }
}
internal sealed record ProjectRuntime(string NativeRegistrationRoot, string NativeIndex);
internal sealed record ProjectOutput(
    string Root,
    string Functions,
    string RuntimeConfig,
    string DataInitializer,
    string BaseManifest);
internal sealed record ProjectProfile(
    string Name,
    string ModRoot,
    string Region,
    string Output,
    string? RetroWfcPayload)
{
    public string CodePul => Path.Combine(ModRoot, "Binaries", "Code.pul");
}
