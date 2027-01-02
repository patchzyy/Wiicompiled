using System.Reflection;

namespace WiiCompiled.Setup.Linux;

internal static class ProductInfo
{
    public static readonly string Version =
        typeof(ProductInfo).Assembly.GetCustomAttribute<AssemblyInformationalVersionAttribute>()!
            .InformationalVersion;
}

/// <summary>One installed product's record inside install-state.json.</summary>
internal sealed class ProductInstallRecord
{
    public string Profile { get; set; } = "";
    public string InstallDirectory { get; set; } = "";
    public string ExecutableName { get; set; } = "";
    public string DolSha256 { get; set; } = "";
    public string RelSha256 { get; set; } = "";
    public string BuiltUtc { get; set; } = "";
}

/// <summary>
/// The state document at ~/.local/share/WiiCompiled/install-state.json, which Wheel Wizard reads too.
/// It only says where things are. What a product was made from is in its own build.json.
/// </summary>
internal sealed class InstallState
{
    public int SchemaVersion { get; set; } = 1;
    public string Workspace { get; set; } = "";
    public List<ProductInstallRecord> Products { get; set; } = [];
}

/// <summary>The local-build.json next to Retro Rewind, for a Wheel Wizard without <c>check-products</c>.</summary>
internal sealed record LocalBuild(int SchemaVersion, string Profile, string CodePulSha256)
{
    public const string FileName = "local-build.json";
}
