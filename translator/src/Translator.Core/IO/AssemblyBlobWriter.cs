using System;
using System.Collections.Generic;
using System.IO;
using System.Security.Cryptography;
using System.Text;
using Translator.Core.Loading;

namespace Translator.Core.IO;

internal sealed record AssemblyBlob(string FileName, string Symbol, ReadOnlyMemory<byte> Data, string Comment);

internal static class AssemblyBlobWriter
{
    public static void Write(
        string assemblyPath,
        string blobDirectory,
        string blobReferenceDirectory,
        IReadOnlyList<AssemblyBlob> blobs,
        params string[] headerLines)
    {
        TrackedFs.CreateDirectory(blobDirectory);
        var expectedFiles = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var assembly = new StringBuilder();
        foreach (var header in headerLines) assembly.AppendLine(header);
        // PE/COFF (Windows), Mach-O (macOS), and ELF (Linux/Android) spell read-only
        // data sections, symbol prefixes, and stack notes differently in GNU-as syntax.
        // Emit C-preprocessor target guards so .S files generated on any host (e.g.,
        // Windows) assemble cleanly when cross-compiling to another target (e.g., Android
        // ELF) without depending on the translator's host OS.
        assembly.AppendLine("#if defined(__ELF__)");
        assembly.AppendLine(".section .rodata,\"a\",@progbits");
        assembly.AppendLine("#elif defined(__APPLE__)");
        assembly.AppendLine(".section __TEXT,__const");
        assembly.AppendLine("#else");
        assembly.AppendLine(".section .rdata,\"dr\"");
        assembly.AppendLine("#endif");
        assembly.AppendLine();

        foreach (var blob in blobs)
        {
            var blobPath = Path.Combine(blobDirectory, blob.FileName);
            expectedFiles.Add(Path.GetFullPath(blobPath));
            FileOutput.WriteBytesIfChanged(blobPath, blob.Data.Span);
            var hash = ChecksumUtilities.Sha256Hex(blob.Data.Span);
            assembly.AppendLine($"// {blob.Comment}; sha256={hash}");
            assembly.AppendLine(".p2align 4");
            // C/C++ external symbols carry a leading underscore in Mach-O,
            // unlike ELF and 64-bit PE/COFF.
            assembly.AppendLine("#if defined(__APPLE__)");
            assembly.AppendLine($".globl _{blob.Symbol}");
            assembly.AppendLine($"_{blob.Symbol}:");
            assembly.AppendLine("#else");
            assembly.AppendLine($".globl {blob.Symbol}");
            assembly.AppendLine($"{blob.Symbol}:");
            assembly.AppendLine("#endif");
            var referencePath = Path.Combine(blobReferenceDirectory, blob.FileName);
            assembly.AppendLine($".incbin \"{SanitizeAssemblyPath(referencePath)}\"");
            assembly.AppendLine();
        }

        foreach (var stalePath in TrackedFs.EnumerateOutputFiles(blobDirectory, "*.bin"))
        {
            if (!expectedFiles.Contains(Path.GetFullPath(stalePath))) TrackedFs.Delete(stalePath);
        }
        // Absence of a .note.GNU-stack section on ELF makes the linker assume the oldest, most
        // conservative default for this object (an executable stack) and warn about it; this
        // file has no code needing one, so mark it explicitly like every other GNU-as ELF
        // object linked into the binary already does.
        assembly.AppendLine("#if defined(__ELF__)");
        assembly.AppendLine(".section .note.GNU-stack,\"\",@progbits");
        assembly.AppendLine("#endif");
        FileOutput.WriteTextIfChanged(assemblyPath, assembly.ToString());
    }

    private static string SanitizeAssemblyPath(string path) => Path.GetFullPath(path).Replace('\\', '/');
}
