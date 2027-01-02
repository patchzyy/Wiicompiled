using Translator.Core.IO;

/// <summary>Reads an input of a mod that is a file or a download.</summary>
internal static class ModInputDownload
{
    /// <param name="cacheDirectory">The output of the last translation, which can hold the same download.</param>
    public static byte[] Load(CommandContext context, string spec, string outDir, string downloadFileName, string? cacheDirectory)
    {
        if (Uri.TryCreate(spec, UriKind.Absolute, out var uri) &&
            (uri.Scheme == Uri.UriSchemeHttp || uri.Scheme == Uri.UriSchemeHttps))
        {
            TrackedFs.CreateDirectory(outDir);
            var downloadPath = Path.Combine(outDir, downloadFileName);
            var cachedPath = ResolveCachedInput(downloadPath, downloadFileName, spec, cacheDirectory);
            if (context.EnabledFlags.Contains("--prefer-cached-inputs") && cachedPath is not null)
            {
                Console.Error.WriteLine($"[translator] using cached input {cachedPath}");
                var cachedBytes = TrackedFs.ReadAllBytes(cachedPath);
                if (!string.Equals(cachedPath, downloadPath, StringComparison.OrdinalIgnoreCase))
                {
                    TrackedFs.WriteAllBytes(downloadPath, cachedBytes);
                    TrackedFs.WriteAllText(downloadPath + ".source", spec);
                }
                return cachedBytes;
            }
            Console.Error.WriteLine($"[translator] fetching {uri}");
            // A download can change under the same URL; no file record can prove it current.
            TrackedFs.NoteUntrackedInput($"a download of {uri}");
            using var client = new System.Net.Http.HttpClient();
            var bytes = client.GetByteArrayAsync(uri).GetAwaiter().GetResult();
            TrackedFs.WriteAllBytes(downloadPath, bytes);
            TrackedFs.WriteAllText(downloadPath + ".source", spec);
            return bytes;
        }

        return TrackedFs.ReadAllBytes(Path.GetFullPath(Path.Combine(context.Root, spec)));
    }

    private static string? ResolveCachedInput(string outputPath, string fileName, string spec, string? cacheDirectory)
    {
        if (CachedInputMatchesSpec(outputPath, spec))
        {
            return outputPath;
        }

        if (!string.IsNullOrWhiteSpace(cacheDirectory))
        {
            var priorPublishedPath = Path.Combine(cacheDirectory, fileName);
            if (CachedInputMatchesSpec(priorPublishedPath, spec))
            {
                return priorPublishedPath;
            }
        }

        return null;
    }

    private static bool CachedInputMatchesSpec(string path, string spec)
    {
        // A cached download is only valid for the spec that produced it; the
        // sidecar records that spec so a changed profile URL forces a re-fetch
        // instead of silently reusing bytes from the previous endpoint.
        var sourcePath = path + ".source";
        return TrackedFs.FileExists(path) &&
            TrackedFs.FileExists(sourcePath) &&
            string.Equals(TrackedFs.ReadAllText(sourcePath).Trim(), spec.Trim(), StringComparison.Ordinal);
    }
}
