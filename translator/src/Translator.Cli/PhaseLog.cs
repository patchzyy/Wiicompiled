using Translator.Core.CodeGen;

/// <summary>Prints how long each phase of a translation took, so a slower one is visible in the build log.</summary>
internal sealed class PhaseLog(string name, DateTime start)
{
    private double _lastPhaseSeconds;

    public void Log(string label)
    {
        var now = (DateTime.Now - start).TotalSeconds;
        Console.WriteLine($"[translator] {name} '{label}': {now - _lastPhaseSeconds:F1}s (t={now:F1}s)");
        _lastPhaseSeconds = now;
    }

    // Small prewarm passes happen constantly (every discovered continuation wave);
    // only a whole-image-sized one is worth a line of output.
    public static void ReportAbiPrewarm(GuestAbiPrewarmReport report)
    {
        if (report.AddressCount <= 1024) return;
        Console.WriteLine(
            $"[translator] ABI prewarm: {report.AddressCount:N0} address(es); " +
            $"phase A {report.PhaseASeconds:F1}s, phase B {report.PhaseBSeconds:F1}s " +
            $"over {report.PhaseBComputedCount:N0} deferred address(es).");
    }
}
