namespace WiiCompiled.Setup.Linux;

/// <summary>Stable stage identifiers reported by <c>--progress-json</c>, next to those of the builds.</summary>
internal static class InstallStages
{
    public const string Validate = "validate";
    public const string ExtractDisc = "extract-disc";
    public const string Publish = "publish";
    public const string Shortcuts = "shortcuts";
}
