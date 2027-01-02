namespace WiiCompiled.Setup.Windows;

/// <summary>Names of the installed and staged layout. Build-Installer.ps1 packs the payload with the same ones.</summary>
internal static class InstalledLayout
{
    public const string SdkDirectoryName = "Sdk";
    public const string GameAssetsDirectoryName = "GameAssets";
    public const string LicensesDirectoryName = "licenses";
    public const string InstallStateFileName = "install-state.json";
    public const string PayloadManifestFileName = "payload-manifest.json";

    /// <summary>What setups from before the SDK installed. Only those setups read it.</summary>
    public static readonly string[] Retired = ["Toolkit", "BuildWorkspace", "toolkit-state.json"];

    /// <summary>Each of these proves that the retired paths next to it came from such a setup.</summary>
    private static readonly string[] RetiredMarkers = ["toolkit-state.json", Path.Combine("BuildWorkspace", "LocalBuild.ps1")];

    /// <summary>The build records of this and every earlier setup.</summary>
    public static readonly string[] ProductRecords = ["build.json", "build-fingerprint.json", "local-build.json"];

    public static bool HasRetiredToolchain(string root) => RetiredMarkers.Any(name => File.Exists(Path.Combine(root, name)));
}
