using Translator.Core.Mods;

/// <summary>The output metadata of base translations, which is large and read from several places.</summary>
internal sealed class BaseMetadataCache
{
    private readonly Dictionary<string, BaseTranslationOutputMetadata> _baseMetadataCache = new(StringComparer.OrdinalIgnoreCase);

    public BaseTranslationOutputMetadata Read(string path)
    {
        var fullPath = Path.GetFullPath(path);
        if (!_baseMetadataCache.TryGetValue(fullPath, out var metadata))
            _baseMetadataCache[fullPath] = metadata = BaseTranslationOutputMetadataFile.Read(fullPath);
        return metadata;
    }
}
