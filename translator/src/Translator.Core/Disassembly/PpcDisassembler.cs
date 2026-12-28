using System;
using System.Buffers;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Loading;

namespace Translator.Core.Disassembly;

/// <summary>
/// Simple disassembler that walks reachable instructions using the in-process PPC decoder.
/// Optimized for demand-driven decoding to avoid decoding unreachable instructions.
/// </summary>
public sealed class PpcDisassemblyLimitExceededException : InvalidOperationException
{
    public PpcDisassemblyLimitExceededException(
        uint entryPoint,
        int maxInstructions,
        int maxBytes,
        int decodedInstructions,
        uint blockedAddress)
        : base(
            $"Disassembly budget exhausted for 0x{entryPoint:X8} after {decodedInstructions} reachable instructions; " +
            $"next reachable address was 0x{blockedAddress:X8} (maxInstructions={maxInstructions}, maxBytes=0x{maxBytes:X}). " +
            "Increase the disassembly budget before trusting the generated control flow.")
    {
        EntryPoint = entryPoint;
        MaxInstructions = maxInstructions;
        MaxBytes = maxBytes;
        DecodedInstructions = decodedInstructions;
        BlockedAddress = blockedAddress;
    }

    public uint EntryPoint { get; }
    public int MaxInstructions { get; }
    public int MaxBytes { get; }
    public int DecodedInstructions { get; }
    public uint BlockedAddress { get; }
}

/// <summary>
/// Records every membership question asked of the known-function entry point set.
/// A cached decode is replayable only while all of these still answer the same way.
/// </summary>
public sealed class BoundaryProbeLog
{
    private List<uint>? _absent;

    /// <summary>Addresses that were asked about and were not boundaries.</summary>
    public IReadOnlyList<uint> AbsentBoundaries => (IReadOnlyList<uint>?)_absent ?? Array.Empty<uint>();

    public void RecordAbsent(uint address)
    {
        _absent ??= new List<uint>();
        if (!_absent.Contains(address))
        {
            _absent.Add(address);
        }
    }

    /// <summary>
    /// True while every recorded question still has the same answer. Boundary
    /// sets only ever grow during a run, so only the negative answers can flip.
    /// </summary>
    public bool IsStillValid(IReadOnlySet<uint>? knownFunctionEntryPoints)
    {
        if (_absent is null || knownFunctionEntryPoints is null)
        {
            return true;
        }

        for (var i = 0; i < _absent.Count; i++)
        {
            if (knownFunctionEntryPoints.Contains(_absent[i]))
            {
                return false;
            }
        }

        return true;
    }
}

public sealed class PpcDisassembler : IDisposable
{
    public IReadOnlyList<PpcInstruction> DisassembleFunction(
        ProgramImage image,
        uint entryPoint,
        int maxInstructions = 256,
        int maxBytes = 0x800,
        IReadOnlySet<uint>? knownFunctionEntryPoints = null,
        BoundaryProbeLog? boundaryProbes = null,
        IReadOnlySet<uint>? blockedTargets = null)
    {
        var instructions = DisassembleFunctionCore(
            image, entryPoint, maxInstructions, maxBytes, knownFunctionEntryPoints, boundaryProbes, blockedTargets, throwOnBudget: true);
        return instructions!;
    }

    /// <summary>
    /// Budget-tolerant variant for speculative decoding (leaf inlining), where an
    /// oversized body is a normal "not a candidate" answer, not an error to throw and swallow.
    /// </summary>
    public IReadOnlyList<PpcInstruction>? TryDisassembleFunction(
        ProgramImage image,
        uint entryPoint,
        int maxInstructions,
        int maxBytes,
        IReadOnlySet<uint>? knownFunctionEntryPoints = null,
        BoundaryProbeLog? boundaryProbes = null,
        IReadOnlySet<uint>? blockedTargets = null)
        => DisassembleFunctionCore(
            image, entryPoint, maxInstructions, maxBytes, knownFunctionEntryPoints, boundaryProbes, blockedTargets, throwOnBudget: false);

    // a linked branch can skip inline data and use lr to read it
    private static bool JumpsOverInlineData(ProgramImage image, uint address, uint word, uint endAddress)
    {
        const int maxLookahead = 8;

        if (!PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, word, out var target) ||
            target <= address + 4 || target + 4 > endAddress)
        {
            return false;
        }

        var mflr = PpcWordFields.ReadBigEndianWord(image.Memory, image.GetOffset(target, sizeof(uint)));
        var link = new PpcWordFields(mflr).GprField0;
        // r0 as a load base means address zero, not the register
        if ((mflr & 0xFC1FFFFFu) != 0x7C0802A6u || link == 0)
        {
            return false;
        }

        var skippedBytes = target - (address + 4);
        for (var i = 1; i <= maxLookahead; i++)
        {
            var next = target + (uint)i * 4;
            if (next + 4 > endAddress)
            {
                return false;
            }

            var nextWord = PpcWordFields.ReadBigEndianWord(image.Memory, image.GetOffset(next, sizeof(uint)));
            var fields = new PpcWordFields(nextWord);
            if (fields.PrimaryOpcode is 32 or 34 or 40 or 42 or 48 or 50 && fields.GprField1 == link &&
                fields.SignedImmediate16 >= 0 && fields.SignedImmediate16 < skippedBytes)
            {
                return true;
            }

            if (PpcControlFlow.MayChangeControlFlow(nextWord) || PpcRegisterEffects.MayWriteGpr(nextWord, link))
            {
                return false;
            }
        }

        return false;
    }

    // a linked branch can also skip data that nothing reads. returning to it would trap, and the target
    // drops lr and pops a frame it never made, so it has to be the rest of this function
    private static bool JumpsOverTrappingData(ProgramImage image, uint address, uint word, uint endAddress)
    {
        const int maxSteps = 512;

        if (!PpcControlFlow.TryDecodeRelativeBranchLinkTarget(address, word, out var target) ||
            target <= address + 4 || target + 4 > endAddress)
        {
            return false;
        }

        var skipped = DecodeAt(image, address + 4);
        while (!IsUnassignedOpcode(skipped))
        {
            if (skipped.Word >> 26 is >= 16 and <= 19 || skipped.EndAddress >= target ||
                skipped.EndAddress - address >= maxSteps * sizeof(uint))
            {
                return false;
            }

            skipped = DecodeAt(image, skipped.EndAddress);
        }

        // zeros are just padding after a call that never returns
        if (skipped.Word == 0)
        {
            return false;
        }

        var popsFrame = false;
        var seen = new HashSet<(uint Address, bool LinkReplaced)>();
        var pending = new Stack<(uint Address, bool LinkReplaced)>();
        pending.Push((target, false));
        while (pending.TryPop(out var step))
        {
            var (cursor, linkReplaced) = step;
            if ((linkReplaced && popsFrame) || !seen.Add(step))
            {
                continue;
            }

            if (seen.Count > maxSteps)
            {
                return false;
            }

            if (cursor >= endAddress || !image.Contains(cursor, sizeof(uint)))
            {
                if (!linkReplaced)
                {
                    return false;
                }

                continue;
            }

            var ins = DecodeAt(image, cursor);
            var fields = new PpcWordFields(ins.Word);
            var writesStackPointer = PpcRegisterEffects.MayWriteGpr(ins.Word, 1);
            var branchesToRegister = fields.PrimaryOpcode == 19 && fields.ExtendedOpcode is 16 or 528;
            if (!linkReplaced && (writesStackPointer || branchesToRegister || ins.IsReturn || IsUnassignedOpcode(ins) ||
                                  ins.Mnemonic is "mflr" or "sc"))
            {
                return false;
            }

            if (writesStackPointer)
            {
                popsFrame |= PpcInstructionPatterns.TryGetAddi(ins.Word, out var destination, out var source, out var size) &&
                             destination == 1 && source == 1 && size > 0;
                continue;
            }

            if (ins.IsCall)
            {
                pending.Push((JumpsOverInlineData(image, cursor, ins.Word, endAddress) ? ins.BranchTargets[0] : ins.EndAddress, true));
                continue;
            }

            linkReplaced |= ins.Mnemonic == "mtlr";
            foreach (var branchTarget in ins.BranchTargets)
            {
                pending.Push((branchTarget, linkReplaced));
            }

            if (!ins.IsUnconditionalBranch && !IsUnassignedOpcode(ins) && (!ins.IsReturn || ins.IsConditionalBranch))
            {
                pending.Push((ins.EndAddress, linkReplaced));
            }
        }

        return popsFrame;
    }

    private static PpcInstruction DecodeAt(ProgramImage image, uint address) =>
        PpcDecoder.Decode(address, PpcWordFields.ReadBigEndianWord(image.Memory, image.GetOffset(address, sizeof(uint))));

    private static bool IsUnassignedOpcode(PpcInstruction ins) =>
        ins.Mnemonic.StartsWith("opc_", StringComparison.Ordinal) && ins.Word >> 26 is not (4 or 59);

    private static IReadOnlyList<PpcInstruction>? DisassembleFunctionCore(
        ProgramImage image,
        uint entryPoint,
        int maxInstructions,
        int maxBytes,
        IReadOnlySet<uint>? knownFunctionEntryPoints,
        BoundaryProbeLog? boundaryProbes,
        IReadOnlySet<uint>? blockedTargets,
        bool throwOnBudget)
    {
        if (!image.Contains(entryPoint, sizeof(uint)))
        {
            throw new ArgumentOutOfRangeException(nameof(entryPoint), $"Address 0x{entryPoint:X8} is outside the loaded RAM image.");
        }
        var offset = image.GetOffset(entryPoint, sizeof(uint));

        var available = Math.Min(maxBytes, image.Memory.Length - offset);

        // Demand-driven decoding: decode only the instructions we actually visit
        var instructionMap = new Dictionary<uint, PpcInstruction>();
        var reachable = new HashSet<uint>();
        var localControlFlowTargets = new HashSet<uint>();
        var worklist = new Queue<uint>();
        worklist.Enqueue(entryPoint);

        var endAddress = entryPoint + (uint)available;

        // Ordered view used by jump-table recognition, rebuilt lazily when the decoded set grows.
        List<PpcInstruction>? orderedCache = null;
        Dictionary<uint, int>? indexByAddressCache = null;
        var orderedCacheCount = -1;

        while (worklist.Count > 0)
        {
            if (reachable.Count >= maxInstructions)
            {
                if (!throwOnBudget)
                {
                    return null;
                }

                throw new PpcDisassemblyLimitExceededException(
                    entryPoint,
                    maxInstructions,
                    maxBytes,
                    reachable.Count,
                    worklist.Peek());
            }

            var cursor = worklist.Dequeue();
            while (cursor >= entryPoint && cursor < endAddress)
            {
                if (reachable.Count >= maxInstructions)
                {
                    if (!throwOnBudget)
                    {
                        return null;
                    }

                    throw new PpcDisassemblyLimitExceededException(
                        entryPoint,
                        maxInstructions,
                        maxBytes,
                        reachable.Count,
                        cursor);
                }

                // Decode on demand
                if (!instructionMap.TryGetValue(cursor, out var ins))
                {
                    if (!image.Contains(cursor, sizeof(uint)))
                    {
                        break;
                    }
                    var cursorOffset = image.GetOffset(cursor, sizeof(uint));
                    var word = BinaryPrimitives.ReadUInt32BigEndian(image.Memory.AsSpan(cursorOffset, 4));
                    ins = PpcDecoder.Decode(cursor, word);
                    if (ins.BranchTargets.Count == 1 && !image.Contains(ins.BranchTargets[0], sizeof(uint)))
                    {
                        // keep the absolute operand for runtime dispatch, but never queue it as guest code
                        ins = new PpcInstruction(ins.Address, ins.Word, ins.Mnemonic, ins.Operands, Array.Empty<uint>(),
                            ins.IsReturn, ins.IsCall, ins.IsConditionalBranch);
                    }
                    else if (ins.IsCall && ins.BranchTargets.Count == 1 &&
                             (JumpsOverInlineData(image, cursor, word, endAddress) ||
                              (blockedTargets?.Contains(ins.BranchTargets[0]) != true &&
                               JumpsOverTrappingData(image, cursor, word, endAddress))))
                    {
                        // nothing ever returns to lr here
                        ins = new PpcInstruction(ins.Address, ins.Word, ins.Mnemonic, ins.Operands, ins.BranchTargets,
                            isReturn: false, isCall: false, isConditionalBranch: false);
                        localControlFlowTargets.Add(ins.BranchTargets[0]);
                    }
                    instructionMap[cursor] = ins;
                }

                if (!reachable.Add(ins.Address))
                {
                    break;
                }

                var recognizedJumpTable = false;
                if (ins.BranchTargets.Count == 0 && string.Equals(ins.Mnemonic, "bctr", StringComparison.OrdinalIgnoreCase))
                {
                    // For jump tables, we need the ordered list - build it lazily
                    if (orderedCache is null || indexByAddressCache is null || orderedCacheCount != instructionMap.Count)
                    {
                        orderedCache = instructionMap.Values.OrderBy(i => i.Address).ToList();
                        indexByAddressCache = new Dictionary<uint, int>(orderedCache.Count);
                        for (var idx = 0; idx < orderedCache.Count; idx++)
                        {
                            indexByAddressCache[orderedCache[idx].Address] = idx;
                        }

                        orderedCacheCount = instructionMap.Count;
                    }

                    if (JumpTableDetector.TryRecognize(orderedCache, indexByAddressCache, ins.Address, entryPoint, endAddress, image, out var jtTargets, out var jtBoundGuessed))
                    {
                        ins = new PpcInstruction(ins.Address, ins.Word, ins.Mnemonic, ins.Operands, jtTargets, isReturn: false, ins.IsCall,
                                                 ins.IsConditionalBranch, jtBoundGuessed);
                        instructionMap[ins.Address] = ins;
                        // Same address, so the ordered view's count is unchanged but its content is stale; drop it.
                        orderedCache = null;
                        indexByAddressCache = null;
                        orderedCacheCount = -1;
                        foreach (var target in jtTargets)
                        {
                            localControlFlowTargets.Add(target);
                        }
                        recognizedJumpTable = true;
                    }
                }

                if (ins.IsConditionalBranch)
                {
                    foreach (var target in ins.BranchTargets)
                    {
                        // A conditional call to another function returns to its fallthrough.
                        if (ins.IsCall && IsKnownExternalFunctionEntry(target))
                        {
                            continue;
                        }
                        localControlFlowTargets.Add(target);
                        if (!reachable.Contains(target))
                        {
                            worklist.Enqueue(target);
                        }
                    }
                    cursor = ins.EndAddress;
                    continue;
                }

                if (ins.IsUnconditionalBranch)
                {
                    foreach (var target in ins.BranchTargets)
                    {
                        if ((recognizedJumpTable || !IsKnownExternalFunctionEntry(target)) && !reachable.Contains(target))
                        {
                            worklist.Enqueue(target);
                        }
                    }
                    break; // no fallthrough
                }

                // an unassigned primary opcode traps, so padding cannot extend a function
                if (ins.IsReturn || IsUnassignedOpcode(ins))
                {
                    break;
                }

                cursor = ins.EndAddress;
            }
        }

        var addresses = new uint[reachable.Count];
        reachable.CopyTo(addresses);
        Array.Sort(addresses);
        var ordered = new List<PpcInstruction>(addresses.Length);
        foreach (var address in addresses)
        {
            ordered.Add(instructionMap[address]);
        }

        // A proven bound was checked against the instructions decoded at that point. Cases
        // decoded later can branch back into the dispatch, so check again on the whole function.
        var provenTables = ordered.Where(i => i.BranchTargets.Count > 0 && !i.JumpTableBoundIsGuessed &&
                                              string.Equals(i.Mnemonic, "bctr", StringComparison.OrdinalIgnoreCase)).ToList();
        if (provenTables.Count > 0)
        {
            var indexByAddress = new Dictionary<uint, int>(ordered.Count);
            for (var idx = 0; idx < ordered.Count; idx++)
            {
                indexByAddress[ordered[idx].Address] = idx;
            }

            foreach (var table in provenTables)
            {
                if (JumpTableDetector.TryRecognize(ordered, indexByAddress, table.Address, entryPoint, endAddress, image, out _, out var stillGuessed) &&
                    !stillGuessed)
                {
                    continue;
                }

                var index = indexByAddress[table.Address];
                ordered[index] = new PpcInstruction(table.Address, table.Word, table.Mnemonic, table.Operands, table.BranchTargets,
                                                    table.IsReturn, table.IsCall, table.IsConditionalBranch, jumpTableBoundIsGuessed: true);
            }
        }

        return ordered;

        bool IsKnownExternalFunctionEntry(uint target)
        {
            if (target == entryPoint || localControlFlowTargets.Contains(target))
            {
                return false;
            }

            if (knownFunctionEntryPoints is null)
            {
                return false;
            }

            var known = knownFunctionEntryPoints.Contains(target);
            if (!known)
            {
                boundaryProbes?.RecordAbsent(target);
            }

            return known;
        }
    }

    public void Dispose()
    {
        // nothing to dispose currently
    }
}
