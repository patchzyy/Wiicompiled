using Translator.Core;

if (args.Length != 2)
    throw new ArgumentException("Expected runtime/src and the staged workspace/runtime/src.");

var source = Path.GetFullPath(args[0]);
var target = Path.GetFullPath(args[1]);
WriteIndex(target, null);
foreach (var folder in Directory.EnumerateDirectories(Path.Combine(target, "games")))
{
    var game = Path.GetFileName(folder);
    if (RuntimeNativeIndexBuilder.EnumerateSourceFiles(source, game).Any(file =>
            Path.GetRelativePath(source, file).StartsWith($"games{Path.DirectorySeparatorChar}", StringComparison.Ordinal)))
        WriteIndex(folder, game);
}

void WriteIndex(string folder, string? game)
{
    var index = RuntimeNativeIndexBuilder.Build(source, game).WithNativeCallCatalog(source);
    var digest = RuntimeNativeIndexFile.ComputeSourceDigest(source, game);
    RuntimeNativeIndexFile.Write(Path.Combine(folder, RuntimeNativeIndexFile.SdkFileName), index, digest);
}
