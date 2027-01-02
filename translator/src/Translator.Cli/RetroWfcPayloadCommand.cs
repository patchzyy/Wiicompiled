/// <summary>Checks the signature of a Retro WFC payload that is about to be used.</summary>
internal static class RetroWfcPayloadCommand
{
    public static int Run(CommandContext context)
    {
        var directory = context.OptionValues.GetValueOrDefault("--directory");
        if (string.IsNullOrWhiteSpace(directory))
        {
            Console.Error.WriteLine("--directory is required.");
            return 1;
        }

        try
        {
            WiiCompiled.Setup.Common.RetroWfcPayload.ValidateStagedRetroWfcPayloadDirectory(directory,
                gameId: context.OptionValues.GetValueOrDefault("--game-id")!);
            Console.WriteLine("[translator] Retro WFC payload signature validated.");
            return 0;
        }
        catch (InvalidDataException ex)
        {
            Console.Error.WriteLine($"[translator] Retro WFC payload validation failed: {ex.Message}");
            return 2;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            Console.Error.WriteLine($"[translator] Could not read Retro WFC payload: {ex.Message}");
            return 1;
        }
    }
}
