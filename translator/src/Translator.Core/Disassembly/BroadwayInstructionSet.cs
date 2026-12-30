using System.Collections.Generic;

namespace Translator.Core.Disassembly;

/// <summary>
/// Which words the Wii's CPU can execute. Data that gets decoded as code usually is none of them.
/// </summary>
public static class BroadwayInstructionSet
{
    private static readonly HashSet<int> Primary =
    [
        3, 7, 8, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20, 21, 23, 24, 25, 26, 27, 28, 29,
        32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55,
        56, 57, 60, 61
    ];

    private static readonly HashSet<int> PairedArithmetic =
        [10, 11, 12, 13, 14, 15, 18, 20, 21, 23, 24, 25, 26, 28, 29, 30, 31];

    private static readonly HashSet<int> PairedExtended =
        [0, 32, 40, 64, 72, 96, 136, 264, 528, 560, 592, 624, 1014];

    private static readonly HashSet<int> Branch =
        [0, 16, 33, 50, 129, 150, 193, 225, 257, 289, 417, 449, 528];

    private static readonly HashSet<int> Integer =
    [
        0, 4, 8, 10, 11, 19, 20, 23, 24, 26, 28, 32, 40, 54, 55, 60, 75, 83, 86, 87, 104, 119, 124, 136, 138,
        144, 146, 150, 151, 183, 200, 202, 210, 215, 232, 234, 235, 242, 246, 247, 266, 278, 279, 284, 306, 310,
        311, 316, 339, 343, 371, 375, 407, 412, 438, 439, 444, 459, 467, 470, 476, 491, 512, 533, 534, 535, 536,
        566, 567, 595, 597, 598, 599, 631, 659, 661, 662, 663, 695, 725, 727, 759, 790, 792, 824, 854, 918, 922,
        954, 982, 983, 1014
    ];

    // the ones that also exist with the overflow bit set.
    private static readonly HashSet<int> IntegerOverflow =
        [8, 10, 40, 104, 136, 138, 200, 202, 232, 234, 235, 266, 459, 491];

    private static readonly HashSet<int> IntegerUpdates =
        [55, 119, 183, 247, 311, 375, 439, 567, 631, 695, 759];

    private static readonly HashSet<int> Single = [18, 20, 21, 24, 25, 28, 29, 30, 31];

    private static readonly HashSet<int> Double = [18, 20, 21, 23, 25, 26, 28, 29, 30, 31];

    private static readonly HashSet<int> DoubleExtended =
        [0, 12, 14, 15, 32, 38, 40, 64, 70, 72, 134, 136, 264, 583, 711];

    public static bool Contains(uint word)
    {
        var fields = new PpcWordFields(word);
        var extended = fields.ExtendedOpcode;
        var arithmetic = extended & 0x1F;
        var known = fields.PrimaryOpcode switch
        {
            4 => PairedArithmetic.Contains(arithmetic) || PairedExtended.Contains(extended) ||
                 (extended & 0x3F) is 6 or 7 or 38 or 39,
            19 => Branch.Contains(extended),
            31 => Integer.Contains(extended) || (extended >= 512 && IntegerOverflow.Contains(extended - 512)),
            59 => Single.Contains(arithmetic),
            63 => Double.Contains(arithmetic) || DoubleExtended.Contains(extended),
            var primary => Primary.Contains(primary)
        };
        return known && !IsInvalidForm(word, fields) && !IsInvalidUpdate(fields);
    }

    // compilers leave reserved fields empty, so one that is set gives data away.
    private static bool IsInvalidForm(uint word, PpcWordFields fields)
    {
        var (a, b, c) = (fields.GprField1, fields.GprField2, fields.ExtendedOpcode >> 5);
        switch (fields.PrimaryOpcode)
        {
            case 4 when PairedArithmetic.Contains(fields.ExtendedOpcode & 0x1F) &&
                        !PairedExtended.Contains(fields.ExtendedOpcode):
                return (fields.ExtendedOpcode & 0x1F) switch
                {
                    18 or 20 or 21 => c != 0, // ps_div, ps_sub, ps_add
                    24 or 26 => a != 0 || c != 0, // ps_res, ps_rsqrte
                    12 or 13 or 25 => b != 0, // ps_muls0, ps_muls1, ps_mul
                    _ => false
                };
            case 10 or 11:
            case 31 when fields.ExtendedOpcode is 0 or 32:
                return (word & 0x00200000u) != 0; // a 64-bit compare
            case 19 when fields.ExtendedOpcode == 528:
                return (word & 0x00800000u) == 0; // bcctr can't count down the register it jumps to
            case 31 when fields.ExtendedOpcode == 150:
                return (word & 1u) == 0; // stwcx. always records
            default:
                return false;
        }
    }

    // an update needs a base register, and an integer load can't write that same register.
    private static bool IsInvalidUpdate(PpcWordFields fields)
    {
        var extended = fields.ExtendedOpcode;
        var update = fields.PrimaryOpcode switch
        {
            4 => (extended & 0x3F) is 38 or 39,
            31 => IntegerUpdates.Contains(extended),
            33 or 35 or 37 or 39 or 41 or 43 or 45 or 49 or 51 or 53 or 55 or 57 or 61 => true,
            _ => false
        };
        var integerLoad = fields.PrimaryOpcode is 33 or 35 or 41 or 43 ||
                          (fields.PrimaryOpcode == 31 && extended is 55 or 119 or 311 or 375);
        return update && (fields.GprField1 == 0 || (integerLoad && fields.GprField0 == fields.GprField1));
    }
}
