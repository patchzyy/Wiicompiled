using System.Buffers.Binary;
using Translator.Core.Loading;

namespace Translator.Core.NewGame;

internal sealed class SignatureCode
{
    private readonly byte[] _masked;
    public Dictionary<int, uint> References { get; } = new();

    public SignatureCode(ReadOnlySpan<uint> words, uint start, BootRegisters boot)
    {
        _masked = new byte[words.Length * 4];
        Span<uint> bases = stackalloc uint[32];
        bases.Clear();
        for (var i = 0; i < words.Length; i++)
        {
            var word = words[i];
            var op = word >> 26;
            var first = (int)(word >> 21 & 31);
            var second = (int)(word >> 16 & 31);
            var low = word & 0xFFFF;
            var masked = word;
            uint result = 0;
            if (op == 18)
            {
                References[i] = BranchTarget(start + (uint)i * 4, word);
                masked &= 0xFC000003;
            }
            else if (op == 15) // lis
            {
                bases[first] = second == 0 && low is >= 0x8000 and <= 0x8200 ? low << 16 : 0;
                if (bases[first] != 0) masked &= 0xFFFF0000;
            }
            else if (op is 12 or 13 or 14 or 24 or >= 32 and <= 55)
            {
                // ori reads rs, addi and d-form loads and stores read ra
                var source = op == 24 ? first : second;
                var basis = bases[source];
                if (basis == 0 && op != 24)
                    basis = source switch { 2 => boot.Sda2Base, 13 => boot.SdaBase, _ => 0 };
                if ((source != 0 || op is 12 or 13 or 24) && basis != 0)
                {
                    var address = op == 24 ? basis | low : basis + (uint)(short)low;
                    References[i] = address;
                    if (op is 14 or 24) result = address;
                    // retain offsets within a structure, mask only relocated operands
                    if (source is 2 or 13 || (basis & 0xFFFF) == 0) masked &= 0xFFFF0000;
                }
            }

            // calls preserve nonvolatile registers, often used as a base for several globals
            if (op is 16 or 18 or 19)
            {
                if (op == 16 || (word & 1) != 0) bases[..14].Clear();
                else bases.Clear();
            }
            if (op is 20 or 21 or 23 or >= 24 and <= 29 or 31 or 33 or 35 or 37 or 39 or 41 or 43 or 45 or 49 or 51 or 53 or 55)
                bases[second] = 0;
            if (op is 7 or 8 or 12 or 13 or 14 or 31 or >= 32 and <= 35 or >= 40 and <= 43)
                bases[first] = 0;
            if (op == 14) bases[first] = result;
            if (op == 24) bases[second] = result;
            if (op == 46) bases[first..].Clear();
            BinaryPrimitives.WriteUInt32BigEndian(_masked.AsSpan(i * 4), masked);
        }
    }

    public string Hash(int length) => ChecksumUtilities.Sha256Hex(_masked.AsSpan(0, length * 4))[..32];

    // ignore linker padding, but require an exact match on both sides of a short function
    public static string? Context(ReadOnlySpan<uint> words, int start, int length, BootRegisters boot)
    {
        if (length is < 2 or > 64) return null;
        var end = start + length;
        while (start > 0 && words[start - 1] == 0) start--;
        while (end < words.Length && words[end] == 0) end++;
        if (start < 8 || end + 8 > words.Length) return null;
        var before = new SignatureCode(words.Slice(start - 8, 8), 0, boot);
        var after = new SignatureCode(words.Slice(end, 8), 0, boot);
        return before.Hash(8)[..16] + after.Hash(8)[..16];
    }

    public static uint BranchTarget(uint pc, uint word) =>
        ((word & 2) == 0 ? pc : 0) + (uint)((int)(word << 6) >> 6 & ~3);

    public static uint[] Words(ReadOnlySpan<byte> data)
    {
        var words = new uint[data.Length / 4];
        for (var i = 0; i < words.Length; i++)
            words[i] = BinaryPrimitives.ReadUInt32BigEndian(data[(i * 4)..]);
        return words;
    }
}
