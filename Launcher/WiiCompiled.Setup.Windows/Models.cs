using System.Text.Json.Serialization;
using WiiCompiled.Setup.Common;
using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Windows;

internal enum RetroWfcPayloadMode
{
    NotApplicable,
    Online,
    Skipped
}

internal sealed class InstallOptions
{
    public required string GamePath { get; init; }

    /// <summary>
    /// The canonical Retro Rewind installation Wheel Wizard owns. Its resolved path is recorded as
    /// <c>retro_rewind_root</c>; it is only read here, never copied.
    /// </summary>
    public string? RetroDirectoryPath { get; init; }

    public RetroWfcPayloadMode RetroWfcPayloadMode { get; init; }
    public required string InstallDirectory { get; init; }

    /// <summary>
    /// Establish a portable installation: the parent of <see cref="InstallDirectory"/> becomes the
    /// portable root, gets the <c>portable.txt</c> marker and a <c>UserData</c> directory, and all
    /// runtime user state and <c>[paths]</c> settings stay inside it.
    /// </summary>
    public bool Portable { get; init; }
}

/// <summary>A clean retail release the payload installs, as pinned by its projects/*/recomp.yml.</summary>
internal sealed class GameRelease
{
    public string GameId { get; set; } = "";
    public string DolSha256 { get; set; } = "";
    public string RelSha256 { get; set; } = "";
}

internal sealed class PayloadManifest
{
    public const int CurrentSchemaVersion = 4;

    public int SchemaVersion { get; set; }
    public string ProductVersion { get; set; } = "";
    public List<GameRelease> SupportedReleases { get; set; } = [];
    public string ToolkitReleaseTag { get; set; } = "";
}

internal sealed class DiscHeader
{
    [JsonPropertyName("game_id")]
    public string GameId { get; set; } = "";

    [JsonPropertyName("internal_name")]
    public string InternalName { get; set; } = "";

    [JsonPropertyName("region")]
    public string Region { get; set; } = "";

    [JsonPropertyName("revision")]
    public int Revision { get; set; }
}

internal sealed class InstallState
{
    [JsonRequired]
    public int SchemaVersion { get; set; } = 1;

    /// <summary>
    /// The setup version that produced this installation. This is the field WheelWizard compares
    /// against the latest published <c>v*</c> release tag; see docs/WHEELWIZARD_CONTRACT.md.
    /// </summary>
    public string SetupVersion { get; set; } = ProductInfo.Version;

    public string ProductVersion { get; set; } = ProductInfo.Version;

    /// <summary>The setup version the player went back from. WheelWizard only offers newer ones than that.</summary>
    [JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? LeftVersion { get; set; }

    /// <summary>The directory this state describes, so a frontend can confirm what it found.</summary>
    public string InstallDir { get; set; } = "";

    public DateTime InstalledUtc { get; set; } = DateTime.UtcNow;
    public bool RetroRewindInstalled { get; set; }
    public string ToolkitReleaseTag { get; set; } = "";
    public string DolSha256 { get; set; } = "";
    public string RelSha256 { get; set; } = "";
    public string RetroRewindCodePulSha256 { get; set; } = "";
    public string RetroRewindCompileInputsSha256 { get; set; } = "";

    /// <summary><c>downloaded</c> or <c>skipped</c>. WheelWizard reads this and the hash.</summary>
    public string RetroWfcPayloadMode { get; set; } = "";
    public string RetroWfcPayloadSha256 { get; set; } = "";
    public long RetroWfcPayloadLength { get; set; }

    /// <summary>
    /// The <c>RetroRewind6</c> directory this installation was pointed at. The runtime's actual copy is
    /// <c>[paths] retro_rewind_root</c>; this mirror lets uninstall drop only the setting it owns.
    /// </summary>
    public string RetroRewindRoot { get; set; } = "";

    public void RecordRetroRewind(string root, RetroRewindInputs inputs)
    {
        RetroRewindInstalled = true;
        RetroRewindRoot = Path.GetFullPath(root);
        RetroRewindCodePulSha256 = inputs.Pack.CodePulSha256;
        RetroRewindCompileInputsSha256 = inputs.Pack.Code;
        RetroWfcPayloadMode = inputs.Payload is null ? "skipped" : "downloaded";
        RetroWfcPayloadSha256 = inputs.Payload is null ? "" : InputValidation.Sha256File(inputs.Payload);
        RetroWfcPayloadLength = inputs.Payload is null ? 0 : new FileInfo(inputs.Payload).Length;
    }
}
