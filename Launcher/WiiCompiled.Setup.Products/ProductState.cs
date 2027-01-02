using System.Diagnostics;
using System.Text.Json;

namespace WiiCompiled.Setup.Products;

public enum ProductKind { Base, RetroRewind }

/// <summary>the product statuses WheelWizard knows. it only looks at the status, never at the detail.</summary>
public enum ProductStatus
{
    Absent,
    Current,

    /// <summary>this sdk would build something else, or the product is older than the builder.</summary>
    ToolkitChanged,

    /// <summary>Retro Rewind has another Code.pul than the one that was built in.</summary>
    CodePulChanged,

    /// <summary>another file of Retro Rewind that decides the translation changed.</summary>
    CompileInputsChanged,
    PayloadChanged,

    /// <summary>the Retro Rewind folder is missing or can't be used.</summary>
    InputsMissing,

    /// <summary>the installation can't tell where this product came from, or misses what it needs to check it.</summary>
    Blocked,
    Broken
}

public sealed record ProductState(ProductStatus Status, string Detail = "")
{
    /// <summary>the runtime reads the code files next to the game when this is 1.</summary>
    public const string SavedCodeVariable = "WIICOMPILED_MOD_SNAPSHOT";

    /// <summary>kinds of machine code in this build that were never compared with the reference compiler.</summary>
    public IReadOnlyList<string> UnprovenKinds { get; init; } = [];

    /// <summary>the player went back to this build, so a newer one is no reason to replace it.</summary>
    public bool Restored { get; init; }

    /// <summary>Retro Rewind has other code now, this build needs the files it was made from.</summary>
    public bool UsesSavedCode { get; init; }

    public string Reason => Status switch
    {
        ProductStatus.Absent => "absent",
        ProductStatus.Current => "current",
        ProductStatus.ToolkitChanged => "toolkit-changed",
        ProductStatus.CodePulChanged => "code-pul-changed",
        ProductStatus.CompileInputsChanged => "compile-inputs-changed",
        ProductStatus.PayloadChanged => "payload-changed",
        ProductStatus.InputsMissing => "inputs-missing",
        ProductStatus.Blocked => "blocked",
        _ => "broken"
    };

    /// <summary>something has to be done before this product can be launched.</summary>
    public bool ActionRequired => Status is not (ProductStatus.Current or ProductStatus.Absent);

    /// <summary>starting a build that is not current could show a game that only looks like Retro Rewind.</summary>
    public void EnsureLaunchable()
    {
        if (Status == ProductStatus.Current) return;
        if (Status == ProductStatus.Absent)
            throw new InvalidOperationException("This game is not installed. Install it through Wheel Wizard first.");
        throw new InvalidOperationException(Detail != "" ? Detail
            : "This product must be repaired through Wheel Wizard before it can be launched.");
    }

    /// <summary>tells the game which code files it runs with. whoever started the setup has no say in that.</summary>
    public void ApplyTo(ProcessStartInfo start)
    {
        if (UsesSavedCode) start.Environment[SavedCodeVariable] = "1";
        else start.Environment.Remove(SavedCodeVariable);
    }
}

/// <summary>the answer to check-products, the same on every system.</summary>
public sealed record ProductsReport(string InstallDirectory, ProductState Base, ProductState RetroRewind)
{
    /// <summary>nothing was installed there yet. that is an answer, not a problem.</summary>
    public static ProductsReport Absent(string installDirectory) => new(installDirectory,
        new ProductState(ProductStatus.Absent, "WiiCompiled is not installed here."),
        new ProductState(ProductStatus.Absent, "Retro Rewind is not installed."));

    public bool RebuildRequired => Base.ActionRequired || RetroRewind.ActionRequired;

    public int ExitCode => RebuildRequired ? 2 : 0;

    public string ToJson(string setupVersion) => JsonSerializer.Serialize(new
    {
        type = "products",
        setupVersion,
        installDir = InstallDirectory,
        rebuildRequired = RebuildRequired,
        @base = Describe(Base),
        retroRewind = Describe(RetroRewind)
    });

    public IEnumerable<string> ToLines() =>
    [
        $"base: {Base.Reason} {Base.Detail}".TrimEnd(),
        $"retro-rewind: {RetroRewind.Reason} {RetroRewind.Detail}".TrimEnd()
    ];

    private static object Describe(ProductState state) => new
    {
        status = state.Reason, detail = state.Detail, unprovenKinds = state.UnprovenKinds,
        restored = state.Restored, modSnapshot = state.UsesSavedCode
    };
}
