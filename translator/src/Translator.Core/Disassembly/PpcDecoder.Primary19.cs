using System.Buffers.Binary;

namespace Translator.Core.Disassembly;

public static partial class PpcDecoder
{
    private static void DecodePrimary19(uint address, uint word, List<PpcOperand> operands, List<uint> branches,
        ref string mnemonic, ref bool isReturn, ref bool isCall, ref bool isCond)
    {
        var field0 = GetField(word, 21, 5);
        var field1 = GetField(word, 16, 5);
        var field2 = GetField(word, 11, 5);
        var xo = GetField(word, 1, 10);
        var lk = (word & 1) != 0;
        var bo = field0;
        var bi = field1;

        if (xo is 16 or 528)
        {
            var isAlways = IsBranchAlways(bo);
            if (xo == 528)
            {
                mnemonic = isAlways ? (lk ? "bctrl" : "bctr") : (lk ? "bcctrl" : "bcctr");
            }
            else if (isAlways)
            {
                mnemonic = lk ? "blrl" : "blr";
            }
            else if (TryDecodeCrBranchMnemonic(bo, bi) is { } branchMnemonic)
            {
                mnemonic = branchMnemonic + (lk ? "lrl" : "lr");
            }
            else
            {
                mnemonic = lk ? "bclrl" : "bclr";
            }

            isCall = lk;
            // an unlinked, unconditional bctr ends the block unless it resolves to a jump table
            isReturn = !lk && (xo == 16 || isAlways);
            isCond = !isAlways;
            if ((bo & 0x10) == 0 && bi / 4 != 0)
            {
                operands.Add(CrField(bi / 4));
            }
        }
        else if (xo == 50)
        {
            mnemonic = "rfi";
            isReturn = true;
        }
        else if (xo == 150)
        {
            mnemonic = "isync";
        }
        else if (xo == 0)
        {
            mnemonic = "mcrf";
            operands.Add(CrField(field0 / 4));
            operands.Add(CrField(field1 / 4));
        }
        else if (xo is 33 or 129 or 193 or 225 or 257 or 289 or 417 or 449)
        {
            mnemonic = xo switch
            {
                33 => "crnor",
                129 => "crandc",
                193 => "crxor",
                225 => "crnand",
                257 => "crand",
                289 => "creqv",
                417 => "crorc",
                449 => "cror",
                _ => "unk19"
            };

            operands.Add(CrBit(field0));
            operands.Add(CrBit(field1));
            operands.Add(CrBit(field2));
        }
        else
        {
            mnemonic = "unk19";
        }
    }
}
