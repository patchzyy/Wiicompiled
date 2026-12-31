using System;
using System.Buffers.Binary;
using System.Collections.Generic;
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
        if (!indexByAddress.TryGetValue(bctrAddress, out var bctrIndex) || ordered[bctrIndex].Mnemonic != "bctr")
        {
            return false;
        }

        var mtctrIndex = FindMtctr(ordered, bctrIndex);
        if (mtctrIndex < 0)
        {
            return false;
        }

        if (ordered[mtctrIndex].Operands.Count == 0 || ordered[mtctrIndex].Operands[0] is not PpcRegisterOperand ctrOperand)
        {
            return false;
        }

        var loadIndex = FindDispatchLoad(ordered, mtctrIndex, ctrOperand.Number, out var relative, out var shift);
        if (loadIndex < 0)
        {
            return false;
        }

        var load = ordered[loadIndex];
        var stride = load.Mnemonic switch { "lbzx" => 1, "lhzx" or "lhax" => 2, "lwzx" => 4, _ => 0 };
        if (stride == 0 || (stride < 4 && !relative) ||
            !TryResolveTable(ordered, loadIndex, image, out var tableBase, out var indexReg, out var setupIndex))
            return false;

        // some switches remap selectors through a compact table before indexing the word table
        var indexLoad = stride == 4 ? FindIndexLoad(ordered, loadIndex, indexReg.Number) : -1;
        var indexBase = 0u;
        var indexStride = stride;
        if (indexLoad >= 0)
        {
            if (!TryResolveTable(ordered, indexLoad, image, out indexBase, out indexReg, out var indexSetup))
                return false;
            setupIndex = Math.Min(setupIndex, indexSetup);
            indexStride = ordered[indexLoad].Mnemonic == "lbzx" ? 1 : 2;
        }

        if (!TryFindUpperBound(ordered, setupIndex, indexLoad >= 0 ? indexLoad : loadIndex, bctrIndex, indexReg,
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
            var target = (relative ? unchecked(tableBase + (entry << shift)) : entry) & ~3u;

            if (!indexByAddress.ContainsKey(target))
            {
                // Allow targets that haven't been decoded yet as long as they
                // fall within the current function's decoding window.
                if (target < functionStart || target >= functionEnd)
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
        ProgramImage image, out uint tableBase, out PpcRegisterOperand index, out int setupIndex)
    {
        tableBase = 0;
        setupIndex = -1;
        index = null!;
        if (ordered[loadIndex].Operands is not [_, PpcRegisterOperand { Number: not 0 } baseReg, PpcRegisterOperand indexReg])
            return false;

        index = indexReg;
        setupIndex = PreviousDefinition(ordered, loadIndex, baseReg.Number);
        if (setupIndex < 0)
            return false;

        var ins = ordered[setupIndex];
        if (ins.Mnemonic == "lwz" && ins.Operands is [_, PpcDisplacementOperand literal])
            return TryResolvePicTable(ordered, setupIndex, literal, image, out tableBase, out setupIndex);

        var offset = 0;
        if (ins.Mnemonic is "addi" or "ori" &&
            ins.Operands is [_, PpcRegisterOperand source, PpcImmediateOperand imm])
        {
            offset = ins.Mnemonic == "addi" ? (short)imm.Value : (ushort)imm.Value;
            setupIndex = PreviousDefinition(ordered, setupIndex, source.Number);
            if (setupIndex < 0)
                return false;
            ins = ordered[setupIndex];
        }

        if (ins.Mnemonic != "lis" || ins.Operands is not [_, PpcImmediateOperand high])
            return false;

        tableBase = unchecked((uint)((high.Value << 16) + offset));
        return true;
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

    private static int FindDispatchLoad(IReadOnlyList<PpcInstruction> ordered, int mtctr,
        int register, out bool relative, out int shift)
    {
        relative = false;
        shift = 0;
        var index = FindDefinition(mtctr, register);
        if (index < 0 || ordered[index].Mnemonic != "add")
            return index;

        // the sum can overwrite either input or use a separate register
        if (ordered[index].Operands is not [_, PpcRegisterOperand left, PpcRegisterOperand right] ||
            left.Number == right.Number)
            return -1;

        relative = true;
        index = FindDefinition(index, left.Number, right.Number);
        if (index < 0)
            return -1;

        var scaledRegister = -1;
        if (ordered[index].Mnemonic == "rlwinm" &&
            ordered[index].Operands is [PpcRegisterOperand dest, PpcRegisterOperand src, PpcImmediateOperand { Value: 2 },
                PpcImmediateOperand { Value: 0 }, PpcImmediateOperand { Value: 29 }] && dest.Number == src.Number)
        {
            scaledRegister = dest.Number;
            shift = 2;
            index = FindDefinition(index, left.Number, right.Number);
        }

        if (index < 0 || ordered[index].Operands is not [PpcRegisterOperand offset, PpcRegisterOperand table, _] ||
            (scaledRegister >= 0 && scaledRegister != offset.Number))
            return -1;

        return (offset.Number == left.Number && table.Number == right.Number) ||
               (offset.Number == right.Number && table.Number == left.Number) ? index : -1;

        int FindDefinition(int before, int first, int? second = null)
        {
            for (var i = before - 1; i >= 0 && mtctr - i <= MaxBacktrackInstructions; i--)
            {
                var ins = ordered[i];
                if (!HasLocalFallthrough(ins, ordered[i + 1]))
                    break;
                if (DefinesGpr(ins, first) || (second.HasValue && DefinesGpr(ins, second.Value)))
                    return i;
            }
            return -1;
        }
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

    private static int FindMtctr(IReadOnlyList<PpcInstruction> ordered, int startIndex)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= 6; i--)
        {
            var ins = ordered[i];
            if (!HasLocalFallthrough(ins, ordered[i + 1]))
                break;
            if (ins.Mnemonic == "mtctr")
                return i;

            // a counted branch updates ctr even on fallthrough
            var fields = new PpcWordFields(ins.Word);
            if ((fields.PrimaryOpcode == 16 || (fields.PrimaryOpcode == 19 && fields.ExtendedOpcode == 16)) &&
                (fields.GprField0 & 4) == 0)
                break;
        }
        return -1;
    }

    private static bool HasLocalFallthrough(PpcInstruction ins, PpcInstruction next) =>
        ins.EndAddress == next.Address && !ins.IsCall && !ins.IsUnconditionalBranch &&
        (!ins.IsReturn || ins.IsConditionalBranch);

    private static int PreviousDefinition(IReadOnlyList<PpcInstruction> ordered, int startIndex, int register)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.IsCall && register is 0 or >= 3 and <= 12)
                break;
            if (DefinesGpr(ins, register))
                return i;
        }
        return -1;
    }

    private static bool TryResolvePicTable(IReadOnlyList<PpcInstruction> ordered, int loadIndex,
        PpcDisplacementOperand literal, ProgramImage image, out uint value, out int setupIndex)
    {
        value = 0;
        setupIndex = -1;
        var register = literal.BaseRegisterNumber;
        if (register == 0)
            return false;

        var add = PreviousDefinition(ordered, loadIndex, register);
        if (add < 0 || ordered[add].Mnemonic != "add" ||
            ordered[add].Operands is not [_, PpcRegisterOperand left, PpcRegisterOperand right] ||
            (left.Number == register) == (right.Number == register))
            return false;

        var offset = PreviousDefinition(ordered, add, left.Number == register ? right.Number : left.Number);
        if (offset < 0 || ordered[offset].Mnemonic != "lwz" ||
            ordered[offset].Operands is not [_, PpcDisplacementOperand displacement] ||
            displacement.BaseRegisterNumber != register)
            return false;

        var mflr = PreviousDefinition(ordered, add, register);
        if (mflr < 0 || mflr >= offset || ordered[mflr].Mnemonic != "mflr")
            return false;

        setupIndex = FindLinkBefore(ordered, mflr);
        if (setupIndex < 0)
            return false;
        var linkAddress = ordered[setupIndex].EndAddress;
        if (!TryReadWord(image, AddSigned(linkAddress, displacement.Offset), out var picOffset))
            return false;

        var picBase = unchecked(linkAddress + picOffset);
        return TryReadWord(image, AddSigned(picBase, literal.Offset), out value);
    }

    private static int FindLinkBefore(IReadOnlyList<PpcInstruction> ordered, int startIndex)
    {
        for (var i = startIndex - 1; i >= 0 && startIndex - i <= MaxBacktrackInstructions; i--)
        {
            var ins = ordered[i];
            if (ins.Mnemonic == "mtlr")
                break;

            // a bl over inline data still sets lr even when classified as a local jump
            if (ins.IsCall || ins.Mnemonic == "bl")
            {
                if (ins.IsConditionalBranch && ((ins.Word >> 21) & 0b10100) != 0b10100)
                    break;
                return i;
            }
        }
        return -1;
    }

    private static bool TryFindUpperBound(IReadOnlyList<PpcInstruction> ordered, int setupIndex, int startIndex,
                                          int bctrIndex, PpcRegisterOperand register,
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
                    guessed = !IsBoundedDispatch(ordered, setupIndex, i, startIndex, bctrIndex) ||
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
            guessed = !IsBoundedDispatch(ordered, setupIndex, maskIndex, startIndex, bctrIndex, masked: true);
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
    private static bool IsBoundedDispatch(IReadOnlyList<PpcInstruction> ordered, int setupIndex, int compareIndex,
                                          int loadIndex, int bctrIndex, bool masked = false)
    {
        var compare = ordered[compareIndex];
        if (!masked && compare.Mnemonic != "cmplwi")
        {
            return false;
        }

        // an edge can bypass the table base even when it still passes the selector guard
        var rangeStart = ordered[Math.Min(setupIndex, compareIndex)].EndAddress;
        var rangeEnd = ordered[bctrIndex].Address;
        bool InsideRange(uint target) => target >= rangeStart && target <= rangeEnd;
        for (var i = 0; i < ordered.Count; i++)
        {
            // the setup link itself reaches the next decoded instruction with lr initialized
            if (i == setupIndex && i < compareIndex && ordered[i].Mnemonic is ("bl" or "bcl") &&
                ordered[i].BranchTargets is [var linkTarget] && linkTarget == ordered[i + 1].Address)
                continue;
            if (i >= setupIndex && i < compareIndex && !HasLocalFallthrough(ordered[i], ordered[i + 1]))
                return false;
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
        if (ins.Mnemonic == "nop")
            return false;
        if (ins.Mnemonic is "rlwinm" or "rlwinm." or "andi." or "lbzx" or "lhzx" or "lhax" or "lwzx" or
            "lis" or "addi" or "ori" or "lwz" or "mflr" or "add")
            return ins.Operands.Count > 0 && ins.Operands[0] is PpcRegisterOperand target && target.Number == register;

        // lswi reads ra without updating it, even when it supplies the table base
        if (ins.Mnemonic == "lswi" &&
            ins.Operands is [PpcRegisterOperand first, _, PpcImmediateOperand count])
            return ((register - first.Number) & 31) * 4 < (count.Value == 0 ? 32 : count.Value);

        if (ins.Word >> 26 != 31 || ins.Mnemonic == "lswx")
        {
            return PpcRegisterEffects.MayWriteGpr(ins.Word, register);
        }

        var mnemonic = ins.Mnemonic;
        if (mnemonic.EndsWith("ux", StringComparison.Ordinal) &&
            ins.Operands.Count > 1 && ins.Operands[1] is PpcRegisterOperand updated && updated.Number == register)
        {
            return true;
        }

        if (mnemonic.StartsWith("lf", StringComparison.Ordinal) ||
            mnemonic.StartsWith("st", StringComparison.Ordinal) ||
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

    private static uint AddSigned(uint value, int offset) =>
        unchecked(value + (uint)offset);

}
