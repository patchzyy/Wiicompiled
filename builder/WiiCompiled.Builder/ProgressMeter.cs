using System.Diagnostics;

namespace WiiCompiled.Builder;

/// <summary>says what a build is doing and measures how long every step takes.</summary>
internal sealed class ProgressMeter(IProgress<BuildProgress>? progress)
{
    private readonly Dictionary<BuildStep, double> _seconds = [];
    private readonly Stopwatch _clock = new();

    public BuildStep Step { get; private set; } = BuildStep.Prepare;

    /// <summary>finished steps only.</summary>
    public IReadOnlyDictionary<BuildStep, double> Seconds => _seconds;

    /// <param name="fraction">how far the whole build is when this step starts.</param>
    public void Start(BuildStep step, double fraction, string message)
    {
        Stop();
        Step = step;
        _clock.Restart();
        progress?.Report(new BuildProgress(step, fraction, message));
    }

    public void Complete()
    {
        Stop();
        progress?.Report(new BuildProgress(Step, 1, "Done"));
    }

    private void Stop()
    {
        if (_clock.IsRunning) _seconds[Step] = _seconds.GetValueOrDefault(Step) + _clock.Elapsed.TotalSeconds;
    }
}
