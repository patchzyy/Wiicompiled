using System.Reflection;

/// <summary>Prints the version of the translator and the inputs of the project.</summary>
internal static class InfoCommand
{
    public static int Run(CommandContext context, GameInputs game)
    {
        var asm = Assembly.GetExecutingAssembly();
        var version = asm.GetName().Version?.ToString() ?? "0.0.0";
        Console.WriteLine($"PowerPC static recompiler (C#)\nVersion : {version}\nRuntime : {System.Runtime.InteropServices.RuntimeInformation.FrameworkDescription}");
        if (context.Project is not null)
        {
            Console.WriteLine($"Project : {context.Project.Identity.Id} ({context.Project.Identity.GameId})");
            Console.WriteLine($"Memory  : 0x{context.Project.Memory.Base:X8}+0x{context.Project.Memory.Size:X}");
            Console.WriteLine($"DOL     : {context.Project.Inputs.Dol.Path}");
            foreach (var (rel, linked) in context.Project.Inputs.Rels.Zip(game.Rels.Value))
                Console.WriteLine($"REL     : {rel.Path} @ 0x{linked.BaseAddress:X8}");
            foreach (var (rso, linked) in context.Project.Inputs.Rsos.Zip(game.Rels.Value.Skip(context.Project.Inputs.Rels.Count)))
                Console.WriteLine($"RSO     : {rso.Path} @ 0x{linked.BaseAddress:X8}");
            foreach (var sel in context.Project.Inputs.Sels)
                Console.WriteLine($"SEL     : {sel.Path}");
        }
        return 0;
    }
}
