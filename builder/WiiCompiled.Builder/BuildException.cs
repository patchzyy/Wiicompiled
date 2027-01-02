namespace WiiCompiled.Builder;

public enum BuildError
{
    Usage,
    GameUnusable,
    ModUnusable,
    GameChanged,
    SdkDamaged,
    Unsupported,
    BuildFailed,
    OutOfMemory,
    NoSpace,
    FilesBlocked,
    Unexpected,
    Cancelled
}

/// <summary>a build that could not be finished. the message is meant for the player, the log has the details.</summary>
public sealed class BuildException(BuildError error, string message, Exception? inner = null) : Exception(message, inner)
{
    public BuildError Error => error;
    public BuildStep? Step { get; internal set; }
    public string? LogPath { get; internal set; }

    /// <summary>the name launchers know this error by.</summary>
    public string Code => error.Code();

    public int ExitCode => error.ExitCode();
}

public static class BuildErrors
{
    public static string Code(this BuildError error) => error switch
    {
        BuildError.Usage => "usage",
        BuildError.GameUnusable => "game-unusable",
        BuildError.ModUnusable => "mod-unusable",
        BuildError.GameChanged => "game-changed",
        BuildError.SdkDamaged => "sdk-damaged",
        BuildError.Unsupported => "unsupported",
        BuildError.BuildFailed => "build-failed",
        BuildError.OutOfMemory => "out-of-memory",
        BuildError.NoSpace => "no-space",
        BuildError.FilesBlocked => "files-blocked",
        BuildError.Cancelled => "cancelled",
        _ => "unexpected"
    };

    public static int ExitCode(this BuildError error) => error switch
    {
        BuildError.Usage => 1,
        BuildError.GameUnusable or BuildError.ModUnusable or BuildError.GameChanged => 2,
        BuildError.SdkDamaged => 3,
        BuildError.Unsupported => 4,
        BuildError.BuildFailed or BuildError.OutOfMemory => 5,
        BuildError.NoSpace or BuildError.FilesBlocked => 6,
        BuildError.Cancelled => 130,
        _ => 7
    };

    internal static BuildException NoSpace(Exception? inner = null) =>
        new(BuildError.NoSpace, "There is not enough free disk space to build this game. Free up some space and try again.", inner);

    /// <summary>says what an error that nobody handled means for the player.</summary>
    internal static BuildException Explain(Exception error) => error switch
    {
        BuildException known => known,
        _ when Disk.IsFull(error) => NoSpace(error),
        _ when Disk.IsBlocked(error) => new BuildException(BuildError.FilesBlocked,
            $"A file could not be used: {error.Message} Close programs that use it, or allow WiiCompiled in your security software.", error),
        _ => new BuildException(BuildError.Unexpected, $"Something went wrong: {error.Message}", error)
    };
}
