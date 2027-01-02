namespace Translator.Core;

/// <summary>
/// Tells running out of memory apart from a function that can't be translated. The first says nothing about
/// the game, so it has to end the run instead of becoming a skipped function or a default ABI.
/// </summary>
public static class MemoryFailure
{
    public static bool IsCauseOf(Exception error) => error switch
    {
        OutOfMemoryException => true,
        AggregateException workers => workers.InnerExceptions.Any(IsCauseOf),
        _ => error.InnerException is { } inner && IsCauseOf(inner)
    };
}
