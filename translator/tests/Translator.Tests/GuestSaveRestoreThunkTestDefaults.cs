using System.Runtime.CompilerServices;
using Translator.Core.Analysis;
using Translator.Core.Loading;

namespace Translator.Tests;

/// <summary>
/// Installs the MKWii PAL save/restore thunk address ranges once for the whole test assembly,
/// since several suites translate hand-assembled fragments that call these thunks by address.
/// </summary>
internal static class GuestSaveRestoreThunkTestDefaults
{
    // maps for tests that run the cli in this process need these too, since it installs its own ranges
    internal static readonly string[] MapLines =
    [
        "800214f8 _savefpr_23",
        "8002150c _savefpr_28",
        "80021544 _restfpr_23",
        "80021558 _restfpr_28",
        "8002156c _savegpr_14",
        "800215a0 _savegpr_27",
        "800215b8 _restgpr_14",
        "800215ec _restgpr_27"
    ];

    [ModuleInitializer]
    internal static void Install()
    {
        GuestSaveRestoreThunks.Current = GuestSaveRestoreThunks.FromFunctionMap(
            FunctionMap.Parse(MapLines, "mkwii-pal-test-defaults"));
    }
}
