using System.Text;

namespace Translator.Core.CodeGen;

internal static class CxxSource
{
    public static void AppendBlock(StringBuilder output, string source)
    {
        output.Append(source);
        if (!source.EndsWith('\n')) output.AppendLine();
    }
}
