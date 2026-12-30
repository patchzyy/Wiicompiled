using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using Translator.Core.Ir;

/// <summary>Reports instructions the game needs but the translator can't translate yet.</summary>
static class MissingInstructionReport
{
    public static string Describe(IrUndefined missing) =>
        $"unsupported instruction at 0x{missing.Address:X8}: {missing.Disassembly} (0x{missing.RawInstruction:X8})";

    /// <summary>True when there was something to report and the translation has to stop.</summary>
    public static bool Print(IEnumerable<IrUndefined> instructions, TextWriter output)
    {
        var missing = instructions.DistinctBy(static ins => ins.Address).OrderBy(static ins => ins.Address).ToArray();
        if (missing.Length == 0) return false;

        output.WriteLine($"[translator] Translation stopped: {missing.Length:N0} unsupported instruction(s).");
        foreach (var ins in missing.Take(50))
            output.WriteLine($"[translator]   {Describe(ins)}");
        if (missing.Length > 50)
            output.WriteLine($"[translator]   and {missing.Length - 50:N0} more");
        return true;
    }
}
