using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <summary>how a check treats builds the player went back to.</summary>
public enum RestoredBuilds
{
    /// <summary>they stay current until the sdk, the game or Retro Rewind changes again.</summary>
    Honor,

    /// <summary>only what this sdk would build now is current.</summary>
    Ignore,

    /// <summary>the player goes back to the checked build now, if it still fits.</summary>
    Accept
}

/// <summary>restored.json, next to a game the player went back to. a new build never has it.</summary>
/// <param name="InsteadOf">fingerprint of what would have been built at that moment. another one is a real update.</param>
/// <param name="UsesSavedCode">the game runs with the code files it was built from, Retro Rewind had other ones.</param>
internal sealed record RestoredBuild(string InsteadOf, bool UsesSavedCode)
{
    public const string FileName = "restored.json";

    private static string PathOf(string folder) => Path.Combine(folder, FileName);

    public static RestoredBuild? Read(string folder) => JsonState.TryRead<RestoredBuild>(PathOf(folder));

    public void Write(string folder) => JsonState.Write(PathOf(folder), this);

    public static void Forget(string folder)
    {
        if (File.Exists(PathOf(folder))) File.Delete(PathOf(folder));
    }
}
