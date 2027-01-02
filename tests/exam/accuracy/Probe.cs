using System.Buffers.Binary;
using System.Text;
using System.Text.Json;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Translation;

var destination = args[1];
var mode = args[2];
Directory.CreateDirectory(destination);
using var index = new StreamWriter(Path.Combine(destination, mode + ".inc"));
using var manifest = new StreamWriter(Path.Combine(destination, mode + ".tsv"));
int ordinal = 0;
StreamWriter? output = null;

void Emit(string code, string symbol, uint checkpoint)
{
    if (code.Contains("UNDEFINED(") || code.Contains("Unhandled"))
        throw new InvalidDataException($"unsupported instruction in {symbol}");
    var file = $"{mode}_{ordinal / 64}.cpp";
    if (ordinal++ % 64 == 0)
    {
        output?.Dispose();
        output = new StreamWriter(Path.Combine(destination, file), false, new UTF8Encoding(false));
    }
    // these blocks share the original pcs. only the named entries are called.
    var alias = code.IndexOf("extern \"C\" void func_", StringComparison.Ordinal);
    if (alias >= 0)
        code = code[..alias];
    output!.WriteLine($"#line 1 \"{symbol}.cpp\"");
    output.WriteLine(code);
    manifest.WriteLine($"base\tauxiliary\taccuracy/{file}\t{symbol}");
    index.WriteLine($"BLOCK({symbol}, 0x{checkpoint:X8}u)");
}

if (mode == "wii")
{
    using var inputs = JsonDocument.Parse(File.ReadAllBytes(args[0]));
    foreach (var word in inputs.RootElement.GetProperty("words").EnumerateArray())
    {
        var pc = 0x80004008u + (uint)ordinal * 8;
        var range = new AddressRange(pc, pc + 8);
        var offset = (int)(pc - MemoryLayout.RamBase);
        var bytes = new byte[offset + 8];
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(offset), word.GetUInt32());
        BinaryPrimitives.WriteUInt32BigEndian(bytes.AsSpan(offset + 4), 0x4e800020u);
        var image = new ProgramImage(bytes, range, range, new AddressRange(0, 0), sha256: "probe");
        var symbol = $"wii_{pc:X8}";
        Emit(new FunctionTranslator(image).Translate(pc, new TranslationOptions(symbol)).CxxCode, symbol, pc);
    }
}
else
{
    var dol = DolFile.Load(args[0]);
    var text = dol.ExecutableSections.Single();
    var pc = dol.EntryPoint;
    var end = text.VirtualAddress + text.Size - 4;
    if (text.VirtualAddress != pc || (text.Size & 3) != 0 ||
        BinaryPrimitives.ReadUInt32BigEndian(text.Data.Span[^4..]) != 0x48000000)
        throw new InvalidDataException("expected linear code ending in a self-branch");
    var memory = new byte[(int)(pc - MemoryLayout.RamBase) + text.Data.Length];
    text.Data.Span.CopyTo(memory.AsSpan((int)(pc - MemoryLayout.RamBase)));
    var image = new ProgramImage(memory, text.Range, text.Range, new AddressRange(0, 0), sha256: "probe");
    var translator = new FunctionTranslator(image);
    uint length = 256;
    while (pc < end)
    {
        var boundary = dol.EntryPoint + ((pc - dol.EntryPoint) / 1024 + 1) * 1024;
        var next = Math.Min(Math.Min(end, boundary), pc + 4 * length);
        var symbol = $"{mode}_{pc:X8}";
        // terminate one block in the private image, restoring the next instruction even on retry.
        var slot = memory.AsSpan((int)(next - MemoryLayout.RamBase), 4);
        var saved = BinaryPrimitives.ReadUInt32BigEndian(slot);
        string code;
        try
        {
            BinaryPrimitives.WriteUInt32BigEndian(slot, 0x4e800020u);
            code = translator.Translate(pc, new TranslationOptions(symbol)).CxxCode;
        }
        catch (OverflowException) when (length > 1)
        {
            length /= 2;
            continue;
        }
        finally
        {
            BinaryPrimitives.WriteUInt32BigEndian(slot, saved);
        }
        if (mode == "trace")
        {
            const string marker = "ReportMissingCpuTarget<true>(";
            int offset = 0;
            for (uint address = pc; address < next; address += 4)
            {
                offset = code.IndexOf(marker, offset, StringComparison.Ordinal);
                var expected = $"{marker}0x{address:X8}u, ctx);";
                if (offset < 0 || !code.AsSpan(offset).StartsWith(expected, StringComparison.Ordinal))
                    throw new InvalidDataException($"missing or out-of-order trace at {address:X8}");
                offset += expected.Length;
            }
            if (code.IndexOf(marker, offset, StringComparison.Ordinal) >= 0)
                throw new InvalidDataException($"extra trace in block {pc:X8}");
        }
        Emit(code, symbol, next == end || next == boundary ? next : 0);
        pc = next;
        length = 256;
    }
}
output?.Dispose();
