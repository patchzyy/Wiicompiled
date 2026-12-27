using System;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Loading;

namespace Translator.Core.Disassembly;

internal static class JumpTableDetector
{
    private const int MaxBacktrackInstructions = 512;
    private const int MaxEntryCount = ushort.MaxValue + 1;

    public static bool TryRecognize(
        IReadOnlyList<PpcInstruction> ordered,
        IReadOnlyDictionary<uint, int> indexByAddress,
        uint bctrAddress,
        uint functionStart,
        uint functionEnd,
        ProgramImage image,
        out IReadOnlyList<uint> targets,
        out bool boundIsGuessed)
    {
        targets = Array.Empty<uint>();
        boundIsGuessed = false;
        if (!indexByAddress.TryGetValue(bctrAddress, out var bctrIndex))
        {
            return false;
        }

        var mtctrIndex = FindPrevious(ordered, bctrIndex, "mtctr", limit: 6);
        if (mtctrIndex < 0)
        {
            return false;
        }

        if (ordered[mtctrIndex].Operands.Count == 0 || ordered[mtctrIndex].Operands[0] is not PpcRegisterOperand ctrOperand)
        {
            return false;
        }
        var targetRegister = ctrOperand.Name;

        var loadIndex = FindPreviousLoad(ordered, mtctrIndex, targetRegister);
        if (loadIndex < 0)
        {
            return false;
        }

        var load = ordered[loadIndex];
        var stride = load.Mnemonic switch { "lbzx" => 1, "lhzx" or "lhax" => 2, "lwzx" => 4, _ => 0 };
        if (stride == 0 || !TryResolveTable(ordered, loadIndex, image, out var tableBase, out var indexReg))
            return false;

        var baseReg = (PpcRegisterOperand)load.Operands[1];
        if (!TryResolveOffset(ordered, loadIndex, mtctrIndex, ctrOperand.Number, baseReg.Number, out var relative, out var shift) ||
            (stride < 4 && !relative))
            return false;

        // some switches remap selectors through a compact table before indexing the word table
        var indexLoad = stride == 4 ? FindIndexLoad(ordered, loadIndex, indexReg.Number) : -1;
        var indexBase = 0u;
        var indexStride = stride;
        if (indexLoad >= 0)
        {
            if (!TryResolveTable(ordered, indexLoad, image, out indexBase, out indexReg))
                return false;
            indexStride = ordered[indexLoad].Mnemonic == "lbzx" ? 1 : 2;
        }

        if (!TryFindUpperBound(ordered, indexLoad >= 0 ? indexLoad : loadIndex, bctrIndex, indexReg,
                indexStride, out var upperBound, out var guessed) || upperBound < 0 || upperBound >= MaxEntryCount)
            return false;

        var dedupList = new List<uint>();
        var seen = new HashSet<uint>();
        for (var i = 0; i <= upperBound; i++)
        {
            var slot = (uint)i;
            if (indexLoad >= 0 && !TryReadEntry(image, indexBase, slot, indexStride, out slot))
                return false;
            if (!TryReadEntry(image, tableBase, slot, stride, out var entry))
                return false;
            if (load.Mnemonic == "lhax")
                entry = unchecked((uint)(short)entry);
            var target = relative ? unchecked(tableBase + (entry << shift)) : entry;

            if (!indexByAddress.ContainsKey(target))
            {
                // Allow targets that haven't been decoded yet as long as they
                // fall within the current function's decoding window.
                if (target < functionStart || target >= functionEnd || (target & 3) != 0)
                {
                    return false;
                }
            }

            if (seen.Add(target))
            {
                dedupList.Add(target);
            }
        }

        if (dedupList.Count == 0)
        {
            return false; // Not a real switch.
        }

        targets = dedupList;
        boundIsGuessed = guessed;
        return true;
    }

    private static bool TryResolveTable(IReadOnlyList<PpcInstruction> ordered, int loadIndex,
        ProgramImage image, out uint tableBase, out PpcRegisterOperand index)
    {
        tableBase = 0;
        index = null!;
        if (ordered[loadIndex].Operands is not [_, PpcRegisterOperand baseReg, PpcRegisterOperand indexReg])
            return false;

        index = indexReg;
        return TryResolveLisAddiConstant(ordered, loadIndex, baseReg.Name, out tableBase) ||
               TryResolvePcRelativeLoadedConstant(ordered, loadIndex, baseReg.Name, image, out tableBase);
    }

    private static bool TryReadEntry(ProgramImage image, uint table, uint slot, int stride, out uint value)
    {
        value = 0;
        var address = (ulong)table + slot * (uint)stride;
        if (address > uint.MaxValue || !image.Contains((uint)address, stride))
            return false;

        var bytes = image.Memory.AsSpan(image.GetOffset((uint)address, stride), stride);
        value = stride switch
        {
            1 => bytes[0],
            2 => BinaryPrimitives.ReadUInt16BigEndian(bytes),
            _ => BinaryPrimitives.ReadUInt32BigEndian(bytes)
        };
        return true;
    }

    private static bool TryResolveOffset(IReadOnlyList<PpcInstruction> ordered, int load, int mtctr,
        int register, int tableBase, out bool relative, out int shift)
    {
        relative = false;
        shift = 0;
        for (var i = load + 1; i < mtctr; i++)
        {
            var ins = ordered[i];
            if (ins.IsCall || DefinesGpr(ins, tableBase))
                return false;
            if (ins.Operands.Count == 0 || ins.Operands[0] is not PpcRegisterOperand dest || dest.Number != register)
                continue;
            if (!relative && ins.Mnemonic == "add" &&
                ins.Operands is [_, PpcRegisterOperand left, PpcRegisterOperand right] &&
                ((left.Number == register && right.Number == tableBase) ||
                 (right.Number == register && left.Number == tableBase)))
                relative = true;
            else if (!relative && shift == 0 && ins.Mnemonic == "rlwinm" &&
                     ins.Operands is [_, PpcRegisterOperand src, PpcImmediateOperand { Value: 2 },
                         PpcImmediateOperand { Value: 0 }, PpcImmediateOperand { Value: 29 }] && src.Number == register)
                shift = 2;
            else if (DefinesGpr(ins, register))
                return false;
        }
        return relative || shift == 0;
    }

    private static int FindIndexLoad(IReadOnlyList<PpcInstruction> ordered, int load, int tracked)
    {
        var scaled = false;
        for (var i = load - 1; i >= 0 && load - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.IsCall || (TryGetCompareImmediate(ins, out var compared, out _) && compared == tracked))
                break;
            if (!DefinesGpr(ins, tracked))
                continue;
            if (scaled && ins.Mnemonic is ("lbzx" or "lhzx"))
                return i;
            if (scaled || ins.Mnemonic != "rlwinm" ||
                ins.Operands is not [_, PpcRegisterOperand src, PpcImmediateOperand { Value: 2 },
                    PpcImmediateOperand { Value: <= 14 }, PpcImmediateOperand { Value: 29 }])
                break;
            tracked = src.Number;
            scaled = true;
        }
        return -1;
    }

    private static int FindPrevious(IReadOnlyList<PpcInstruction> ordered, int startIndex, string mnemonic, int limit)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= limit; i--)
        {
            // Comparison already ignores case, so lowering the needle only
            // allocated a copy of it.
            if (string.Equals(ordered[i].Mnemonic, mnemonic, StringComparison.OrdinalIgnoreCase))
            {
                return i;
            }
        }
        return -1;
    }

    private static int FindPreviousLoad(IReadOnlyList<PpcInstruction> ordered, int startIndex, string register)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.Operands.Count == 0 || ins.Operands[0] is not PpcRegisterOperand dest)
            {
                continue;
            }

            if (!string.Equals(dest.Name, register, StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }

            // Decoder mnemonics are lowercase by construction.
            if (ins.Mnemonic is "lwzx" or "lwz" or "lbzx" or "lhzx" or "lhax")
            {
                return i;
            }
        }

        return -1;
    }

    private static bool TryResolveLisAddiConstant(IReadOnlyList<PpcInstruction> ordered, int startIndex, string register, out uint value)
    {
        var haveOffset = false;
        int offset = 0;
        var baseRegister = register;
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.Operands.Count == 0 || ins.Operands[0] is not PpcRegisterOperand dest)
            {
                continue;
            }

            if (!string.Equals(dest.Name, baseRegister, StringComparison.OrdinalIgnoreCase))
            {
                continue;
            }

            var mnemonic = ins.Mnemonic;
            if (!haveOffset && mnemonic == "addi" && ins.Operands.Count >= 3 && ins.Operands[1] is PpcRegisterOperand addBase &&
                ins.Operands[2] is PpcImmediateOperand addImm)
            {
                offset = (short)addImm.Value;
                haveOffset = true;
                // Track the source register so we can resolve lis/addi from a different base.
                baseRegister = addBase.Name;
                continue;
            }

            if (mnemonic == "lis" && ins.Operands.Count >= 2 && ins.Operands[1] is PpcImmediateOperand hiImm)
            {
                var hi = hiImm.Value << 16;
                var low = haveOffset ? offset : 0;
                value = unchecked((uint)(hi + low));
                return true;
            }
        }

        value = 0;
        return false;
    }

    private static bool TryResolvePcRelativeLoadedConstant(
        IReadOnlyList<PpcInstruction> ordered,
        int startIndex,
        string register,
        ProgramImage image,
        out uint value)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (!string.Equals(ins.Mnemonic, "lwz", StringComparison.OrdinalIgnoreCase) ||
                ins.Operands.Count < 2 ||
                ins.Operands[0] is not PpcRegisterOperand dest ||
                ins.Operands[1] is not PpcDisplacementOperand displacement ||
                !RegistersEqual(dest.Name, register))
            {
                continue;
            }

            if (!TryResolvePicBaseRegister(ordered, i, displacement.BaseRegister, image, out var picBase))
            {
                continue;
            }

            var literalAddress = AddSigned(picBase, displacement.Offset);
            if (TryReadWord(image, literalAddress, out value))
            {
                return true;
            }
        }

        value = 0;
        return false;
    }

    private static bool TryResolvePicBaseRegister(
        IReadOnlyList<PpcInstruction> ordered,
        int startIndex,
        string register,
        ProgramImage image,
        out uint value)
    {
        for (var addIndex = startIndex - 1; addIndex >= 0 && startIndex - addIndex <= MaxBacktrackInstructions; addIndex--)
        {
            var add = ordered[addIndex];
            if (!string.Equals(add.Mnemonic, "add", StringComparison.OrdinalIgnoreCase) ||
                add.Operands.Count < 3 ||
                add.Operands[0] is not PpcRegisterOperand dest ||
                add.Operands[1] is not PpcRegisterOperand left ||
                add.Operands[2] is not PpcRegisterOperand right ||
                !RegistersEqual(dest.Name, register))
            {
                continue;
            }

            string offsetRegister;
            if (RegistersEqual(left.Name, register))
            {
                offsetRegister = right.Name;
            }
            else if (RegistersEqual(right.Name, register))
            {
                offsetRegister = left.Name;
            }
            else
            {
                continue;
            }

            if (!TryFindRegisterDisplacementLoadBefore(ordered, addIndex, offsetRegister, register, out var offsetLoad) ||
                !TryFindMflrBefore(ordered, offsetLoad.Index, register, out var mflrIndex) ||
                !TryFindLinkCallBefore(ordered, mflrIndex, out var linkAddress))
            {
                continue;
            }

            var offsetAddress = AddSigned(linkAddress, offsetLoad.Displacement);
            if (!TryReadWord(image, offsetAddress, out var picOffset))
            {
                continue;
            }

            value = unchecked(linkAddress + picOffset);
            return true;
        }

        value = 0;
        return false;
    }

    private static bool TryFindRegisterDisplacementLoadBefore(
        IReadOnlyList<PpcInstruction> ordered,
        int startIndex,
        string destinationRegister,
        string baseRegister,
        out (int Index, int Displacement) result)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (string.Equals(ins.Mnemonic, "lwz", StringComparison.OrdinalIgnoreCase) &&
                ins.Operands.Count >= 2 &&
                ins.Operands[0] is PpcRegisterOperand dest &&
                ins.Operands[1] is PpcDisplacementOperand displacement &&
                RegistersEqual(dest.Name, destinationRegister) &&
                RegistersEqual(displacement.BaseRegister, baseRegister))
            {
                result = (i, displacement.Offset);
                return true;
            }
        }

        result = default;
        return false;
    }

    private static bool TryFindMflrBefore(
        IReadOnlyList<PpcInstruction> ordered,
        int startIndex,
        string destinationRegister,
        out int mflrIndex)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (string.Equals(ins.Mnemonic, "mflr", StringComparison.OrdinalIgnoreCase) &&
                ins.Operands.Count >= 1 &&
                ins.Operands[0] is PpcRegisterOperand dest &&
                RegistersEqual(dest.Name, destinationRegister))
            {
                mflrIndex = i;
                return true;
            }
        }

        mflrIndex = -1;
        return false;
    }

    private static bool TryFindLinkCallBefore(
        IReadOnlyList<PpcInstruction> ordered,
        int startIndex,
        out uint linkAddress)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.IsCall)
            {
                linkAddress = ins.EndAddress;
                return true;
            }
        }

        linkAddress = 0;
        return false;
    }

    private static bool TryFindUpperBound(IReadOnlyList<PpcInstruction> ordered, int startIndex, int bctrIndex, PpcRegisterOperand register,
                                          int stride, out int upperBound, out bool guessed)
    {
        guessed = false;
        // Preferred: the compare on the lwzx index, followed back through the copies and
        // shifts that derived it. A compare older than the value's definition bounds
        // something else.
        var tracked = register.Number;
        var derivations = new List<PpcInstruction>();
        var maskBound = -1;
        var maskIndex = -1;
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (TryGetCompareImmediate(ins, out var compared, out var bound))
            {
                if (compared == tracked)
                {
                    // The compare alone does not limit the index. Only a guard branch that
                    // leaves on greater than proves the compared value is 0..bound, and only
                    // a derivation that maps that value to entry 0..bound keeps the bound.
                    guessed = !IsBoundedDispatch(ordered, i, startIndex, bctrIndex) ||
                              !DerivationKeepsEntryBound(derivations, bound, stride);
                    if (maskBound >= 0 && (guessed || bound > maskBound || bound < 0))
                        break;
                    upperBound = bound;
                    return true;
                }
                continue;
            }

            if (ins.IsCall)
            {
                break;
            }

            if (!DefinesGpr(ins, tracked))
            {
                continue;
            }

            if (TryMaskBound(ins, derivations, stride, out var masked) && (maskBound < 0 || masked < maskBound))
            {
                maskBound = masked;
                maskIndex = i;
            }

            if (IsIndexDerivation(ins) &&
                ins.Operands[0] is PpcRegisterOperand dest && dest.Number == tracked &&
                ins.Operands[1] is PpcRegisterOperand source)
            {
                derivations.Add(ins);
                tracked = source.Number;
                continue;
            }

            break;
        }

        if (maskIndex >= 0)
        {
            upperBound = maskBound;
            guessed = !IsBoundedDispatch(ordered, maskIndex, startIndex, bctrIndex, masked: true);
            return true;
        }

        // Fallback: some loops compare a logical counter (e.g. r18) distinct from the byte-offset
        // register (e.g. r30) that feeds lwzx, so the bound check may not target the index register.
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            if (ordered[i].Operands.Count > 0 && ordered[i].Operands[0] is PpcConditionRegisterOperand)
            {
                continue;
            }
            if (!TryGetCompareImmediate(ordered[i], out _, out var bound) || bound < 0 || bound >= MaxEntryCount)
            {
                continue;
            }

            upperBound = bound;
            guessed = true;
            return true;
        }

        upperBound = 0;
        return false;
    }

    private static bool TryMaskBound(PpcInstruction ins, List<PpcInstruction> derivations, int stride, out int bound)
    {
        bound = 0;
        uint mask;
        if (ins.Mnemonic == "andi." && ins.Operands is [_, _, PpcImmediateOperand imm])
            mask = (uint)imm.Value;
        else if (ins.Mnemonic is ("rlwinm" or "rlwinm.") &&
                 ins.Operands is [_, _, _, PpcImmediateOperand mb, PpcImmediateOperand me] && mb.Value <= me.Value)
            mask = (uint.MaxValue >> mb.Value) & (uint.MaxValue << (31 - me.Value));
        else
            return false;

        if (mask >= MaxEntryCount * stride)
            return false;
        if (DerivationKeepsEntryBound(derivations, (int)mask, stride))
            bound = (int)mask;
        else if ((mask & (stride - 1)) == 0 && DerivationKeepsEntryBound(derivations, (int)mask, 1))
            bound = (int)mask / stride;
        else
            return false;
        return bound < MaxEntryCount;
    }

    // walk from the bounded selector to the byte offset, allowing exactly the table stride
    private static bool DerivationKeepsEntryBound(List<PpcInstruction> derivations, int bound, int stride)
    {
        var scale = 1;
        long max = bound;
        for (var i = derivations.Count - 1; i >= 0; i--)
        {
            var ins = derivations[i];
            switch (ins.Mnemonic)
            {
                case "mr":
                    break;
                case "extsb" when max <= sbyte.MaxValue:
                case "extsh" when max <= short.MaxValue:
                    break;
                case "rlwinm" when ins.Operands[2] is PpcImmediateOperand { Value: <= 2 } shift:
                    scale <<= shift.Value;
                    max <<= shift.Value;
                    if (scale > stride)
                        return false;
                    break;
                default:
                    return false;
            }
        }

        return scale == stride;
    }

    // An unsigned compare followed by "bgt" on the same CR field, with nothing in between
    // that could rewrite that field. Signed compares let negative indexes through. From the
    // compare to the bctr the code must be straight-line apart from that bgt, the bgt must
    // leave that range, and nothing else may branch into it, so every path to the dispatch
    // passed the guard and every derivation of the index. The disassembler repeats this
    // check once the whole function is decoded, since later cases can add incoming edges.
    private static bool IsBoundedDispatch(IReadOnlyList<PpcInstruction> ordered, int compareIndex, int loadIndex, int bctrIndex, bool masked = false)
    {
        var compare = ordered[compareIndex];
        if (!masked && compare.Mnemonic != "cmplwi")
        {
            return false;
        }

        var rangeStart = compare.EndAddress;
        var rangeEnd = ordered[bctrIndex].Address;
        bool InsideRange(uint target) => target >= rangeStart && target <= rangeEnd;
        for (var i = 0; i < ordered.Count; i++)
        {
            if (i > compareIndex && i < bctrIndex)
            {
                continue;
            }

            foreach (var target in ordered[i].BranchTargets)
            {
                if (InsideRange(target))
                {
                    return false;
                }
            }
        }

        var field = CrFieldOf(compare);
        var guarded = false;
        for (var i = compareIndex + 1; i < bctrIndex; i++)
        {
            var ins = ordered[i];
            if (ins.Address != ordered[i - 1].EndAddress ||
                ins.IsCall || ins.IsReturn || ins.IsUnconditionalBranch)
            {
                return false;
            }

            if (masked)
            {
                if (ins.BranchTargets.Count > 0)
                    return false;
                continue;
            }

            // The decoder flags compares as conditional too, so look at CR writers first.
            if (MayWriteCr(ins))
            {
                if (i < loadIndex && ins.Mnemonic.StartsWith("cmp", StringComparison.Ordinal) && CrFieldOf(ins) != field)
                {
                    continue;
                }

                return false;
            }

            if (!ins.IsConditionalBranch && ins.BranchTargets.Count == 0)
            {
                continue;
            }

            if (guarded || i >= loadIndex || ins.Mnemonic != "bgt" || CrFieldOf(ins) != field ||
                ins.BranchTargets.Count == 0)
            {
                return false;
            }

            foreach (var target in ins.BranchTargets)
            {
                if (InsideRange(target))
                {
                    return false;
                }
            }

            guarded = true;
        }

        return masked || guarded;
    }

    private static int CrFieldOf(PpcInstruction ins) =>
        ins.Operands.Count > 0 && ins.Operands[0] is PpcConditionRegisterOperand cr ? cr.BitIndex / 4 : 0;

    private static bool MayWriteCr(PpcInstruction ins)
    {
        var mnemonic = ins.Mnemonic;
        return mnemonic.EndsWith('.') ||
               mnemonic.StartsWith("cmp", StringComparison.Ordinal) ||
               mnemonic.StartsWith("fcmp", StringComparison.Ordinal) ||
               mnemonic.StartsWith("mtcr", StringComparison.Ordinal) ||
               mnemonic.StartsWith("mcr", StringComparison.Ordinal) ||
               mnemonic.StartsWith("cr", StringComparison.Ordinal);
    }

    // Copies, sign extensions and left shifts (slwi, clrlwi, clrlslwi) keep a bound on
    // the source a bound on the result's entry index.
    private static bool IsIndexDerivation(PpcInstruction ins) => ins.Mnemonic switch
    {
        "mr" or "extsb" or "extsh" => ins.Operands.Count >= 2,
        "rlwinm" => ins.Operands.Count == 5 &&
            ins.Operands[2] is PpcImmediateOperand sh &&
            ins.Operands[4] is PpcImmediateOperand me &&
            me.Value == 31 - sh.Value,
        _ => false,
    };

    // MayWriteGpr treats both register fields of an X-form as written, which also
    // counts sources (or, extsb, stwx, cmpw); read the decoded destination instead.
    private static bool DefinesGpr(PpcInstruction ins, int register)
    {
        if (ins.Mnemonic is "rlwinm" or "rlwinm." or "andi." or "lbzx" or "lhzx")
            return ins.Operands.Count > 0 && ins.Operands[0] is PpcRegisterOperand target && target.Number == register;

        // string loads write a run of registers, not just the first operand
        if (ins.Word >> 26 != 31 || ins.Mnemonic is "lswi" or "lswx")
        {
            return PpcRegisterEffects.MayWriteGpr(ins.Word, register);
        }

        var mnemonic = ins.Mnemonic;
        if (mnemonic.EndsWith("ux", StringComparison.Ordinal) &&
            ins.Operands.Count > 1 && ins.Operands[1] is PpcRegisterOperand updated && updated.Number == register)
        {
            return true;
        }

        if (mnemonic.StartsWith("st", StringComparison.Ordinal) ||
            mnemonic.StartsWith("cmp", StringComparison.Ordinal) ||
            mnemonic.StartsWith("mt", StringComparison.Ordinal) ||
            mnemonic.StartsWith("dcb", StringComparison.Ordinal) ||
            mnemonic.StartsWith("icb", StringComparison.Ordinal) ||
            mnemonic.StartsWith("tw", StringComparison.Ordinal))
        {
            return false;
        }

        return ins.Operands.Count > 0 && ins.Operands[0] is PpcRegisterOperand dest && dest.Number == register;
    }

    private static bool TryGetCompareImmediate(PpcInstruction ins, out int register, out int immediate)
    {
        register = -1;
        immediate = 0;
        if (ins.Mnemonic is not ("cmplwi" or "cmpwi"))
        {
            return false;
        }

        var operands = ins.Operands;
        var first = operands.Count > 0 && operands[0] is PpcConditionRegisterOperand ? 1 : 0;
        if (operands.Count < first + 2 ||
            operands[first] is not PpcRegisterOperand reg ||
            operands[first + 1] is not PpcImmediateOperand imm)
        {
            return false;
        }

        register = reg.Number;
        immediate = imm.Value;
        return true;
    }

    private static bool TryReadWord(ProgramImage image, uint address, out uint value) =>
        TryReadEntry(image, address, 0, sizeof(uint), out value);

    private static bool RegistersEqual(string left, string right) =>
        string.Equals(left, right, StringComparison.OrdinalIgnoreCase);

    private static uint AddSigned(uint value, int offset) =>
        unchecked(value + (uint)offset);

}
