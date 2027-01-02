namespace Translator.Core.Mods.Packs;

/// <summary>A pack that can't be used. The message is one sentence for the player.</summary>
public sealed class PackException(string message, Exception? inner = null) : Exception(message, inner)
{
    /// <summary>Tells the launchers that the last line on stderr is for the player.</summary>
    public const int ExitCode = 2;
}
