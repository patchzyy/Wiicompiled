using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    /// <summary>Identifies one IR instruction by its position in the function.</summary>
    private readonly record struct InstructionKey(string BlockLabel, int Index);

    /// <summary>
    /// An <see cref="InstructionKey"/> plus a whole-function ordinal, so two
    /// sites in different blocks can be compared in emission order.
    /// </summary>
    private readonly record struct InstructionSite(string BlockLabel, int Index, int Order)
    {
        public InstructionKey Key => new(BlockLabel, Index);
    }

    private sealed record StackAccess(InstructionSite Site, int Offset, int SizeBytes);

    private sealed class FprStackSaveSlot
    {
        public List<InstructionSite> DirectStores { get; } = new();
        public List<InstructionSite> DirectLoads { get; } = new();
        public List<InstructionSite> PsqStores { get; } = new();
        public List<InstructionSite> PsqLoads { get; } = new();
    }

    /// <summary>Replaces a leaf function's private ABI FPR stack spill with a native local. Requires
    /// one entry save, one epilogue restore, one return, no overlapping stack access, and, for paired
    /// saves, canonical scalar+PSQ save / PSQ+scalar restore order.</summary>
    private static IrFunction ElideLeafStackFprSaveRestore(
        IrFunction func,
        RepresentationEnvironment types)
    {
        if (!FunctionEligibleForLeafRegisterCache(func))
            return func;

        var stackFacts = new StackSlotOffsets(func);
        var stackAccesses = new List<StackAccess>();
        var slots = new Dictionary<(int Fpr, int Offset), FprStackSaveSlot>();
        var returnSites = new List<InstructionSite>();
        var orderedInstructions = new List<(InstructionSite Site, IrInstruction Instruction)>();

        var order = 0;
        foreach (var block in func.Blocks)
        {
            for (var index = 0; index < block.Instructions.Count; ++index, ++order)
            {
                var instruction = block.Instructions[index];
                var site = new InstructionSite(block.Label, index, order);
                orderedInstructions.Add((site, instruction));
                if (instruction is IrReturn)
                    returnSites.Add(site);

                if (!TryGetStackAccessInfo(instruction, stackFacts, out var access))
                    return func;
                if (access is not { } slot)
                    continue;

                stackAccesses.Add(new StackAccess(site, slot.Offset, slot.SizeBytes));
                switch (instruction)
                {
                    case IrStore { SizeBytes: 8 } store when TryParseNonvolatileFpr(store.Source.RegisterName, out var saved):
                        GetSlot(saved, slot.Offset).DirectStores.Add(site);
                        break;
                    case IrLoad { SizeBytes: 8 } load when TryParseNonvolatileFpr(load.Destination, out var restored):
                        GetSlot(restored, slot.Offset).DirectLoads.Add(site);
                        break;
                    case IrCall when slot.PairedFpr is { } paired:
                        var pair = GetSlot(paired, slot.Offset - 8);
                        if (slot.IsStore) pair.PsqStores.Add(site); else pair.PsqLoads.Add(site);
                        break;
                }
            }
        }

        if (returnSites.Count != 1)
            return func;

        var replacements = new Dictionary<InstructionKey, IrInstruction>();
        var removals = new HashSet<InstructionKey>();
        var savedFprs = new SortedSet<int>();
        var returnSite = returnSites[0];

        foreach (var ((fpr, offset), slot) in slots.OrderBy(pair => pair.Key.Fpr).ThenBy(pair => pair.Key.Offset))
        {
            if (slot.DirectStores.Count != 1 || slot.DirectLoads.Count != 1)
                continue;

            var directStore = slot.DirectStores[0];
            var directLoad = slot.DirectLoads[0];
            if (!directStore.BlockLabel.Equals(func.EntryLabel, StringComparison.OrdinalIgnoreCase) ||
                !directLoad.BlockLabel.Equals(returnSite.BlockLabel, StringComparison.OrdinalIgnoreCase) ||
                directStore.Order >= directLoad.Order || directLoad.Order >= returnSite.Order ||
                HasFprDefinitionOutsideSave(fpr, directStore, directLoad))
            {
                continue;
            }

            var slotSites = new HashSet<InstructionKey> { directStore.Key, directLoad.Key };
            var accessSize = 8;
            var hasPairedSave = slot.PsqStores.Count == 1 && slot.PsqLoads.Count == 1;
            if (hasPairedSave)
            {
                var psqStore = slot.PsqStores[0];
                var psqLoad = slot.PsqLoads[0];
                if (!psqStore.BlockLabel.Equals(func.EntryLabel, StringComparison.OrdinalIgnoreCase) ||
                    !psqLoad.BlockLabel.Equals(returnSite.BlockLabel, StringComparison.OrdinalIgnoreCase) ||
                    !(directStore.Order < psqStore.Order && psqStore.Order < psqLoad.Order &&
                      psqLoad.Order < directLoad.Order) ||
                    HasFprAccessBetween(fpr, directStore.Order, psqStore.Order) ||
                    HasFprAccessBetween(fpr, psqLoad.Order, directLoad.Order) ||
                    !Ps1DeadInEpilogue(directLoad, fpr))
                {
                    continue;
                }

                slotSites.Add(psqStore.Key);
                slotSites.Add(psqLoad.Key);
                accessSize = 16;
            }
            else if (slot.PsqStores.Count != 0 || slot.PsqLoads.Count != 0)
            {
                continue;
            }

            if (offset > -accessSize || HasOverlappingStackAccess(stackAccesses, slotSites, offset, accessSize))
                continue;

            savedFprs.Add(fpr);
            removals.Add(directStore.Key);
            replacements[directLoad.Key] = new IrAssign($"f{fpr}", IrValue.Register(LeafStackSavedFprName(fpr)));

            if (hasPairedSave)
            {
                var psqStore = slot.PsqStores[0];
                var psqLoad = slot.PsqLoads[0];
                removals.Add(psqStore.Key);
                removals.Add(psqLoad.Key);
            }
        }

        if (savedFprs.Count == 0)
            return func;

        foreach (var fpr in savedFprs)
            types.Unify(LeafStackSavedFprName(fpr), ValueRepresentation.Float64);

        var rewrittenBlocks = new List<IrBasicBlock>(func.Blocks.Count);
        foreach (var block in func.Blocks)
        {
            var rewritten = new List<IrInstruction>(block.Instructions.Count + savedFprs.Count);
            if (block.Label.Equals(func.EntryLabel, StringComparison.OrdinalIgnoreCase))
            {
                foreach (var fpr in savedFprs)
                    // This pass runs after SSA construction. Preserve the
                    // explicit live-in version so later LLVM lowering never
                    // mistakes the epilogue's synthetic fN definition for the
                    // entry value being saved.
                    rewritten.Add(new IrAssign(LeafStackSavedFprName(fpr), IrValue.Register($"f{fpr}_0")));
            }

            for (var index = 0; index < block.Instructions.Count; ++index)
            {
                var key = new InstructionKey(block.Label, index);
                if (removals.Contains(key))
                    continue;
                rewritten.Add(replacements.TryGetValue(key, out var replacement)
                    ? replacement
                    : block.Instructions[index]);
            }
            rewrittenBlocks.Add(new IrBasicBlock(block.Label, rewritten));
        }

        return new IrFunction(func.Name, func.EntryLabel, rewrittenBlocks);

        bool HasFprDefinitionOutsideSave(int fpr, InstructionSite save, InstructionSite restore)
        {
            var name = $"f{fpr}";
            return orderedInstructions.Any(item =>
                (item.Site.Order < save.Order ||
                 item.Site.BlockLabel == restore.BlockLabel && item.Site.Index > restore.Index) &&
                InstructionDefinesRegister(item.Instruction, name));
        }

        bool HasFprAccessBetween(int fpr, int after, int before)
        {
            var name = $"f{fpr}";
            return orderedInstructions.Any(item => item.Site.Order > after && item.Site.Order < before &&
                (InstructionUsesRegister(item.Instruction, name) || InstructionDefinesRegister(item.Instruction, name)));
        }

        bool Ps1DeadInEpilogue(InstructionSite site, int fpr) =>
            Ps1DeadAfterRestore(func.Blocks.Single(block => block.Label == site.BlockLabel).Instructions,
                site.Index, fpr);

        FprStackSaveSlot GetSlot(int fpr, int offset)
        {
            var key = (fpr, offset);
            if (!slots.TryGetValue(key, out var slot))
                slots[key] = slot = new FprStackSaveSlot();
            return slot;
        }
    }

    private static string LeafStackSavedFprName(int fpr) => $"leaf_stack_saved_f{fpr}_entry";

    private static IrFunction ElideOverwrittenPsqStackLoads(IrFunction func)
    {
        var stackFacts = StackAddressFacts.Build(func);
        StackSlotOffsets? slots = null;
        var removals = new HashSet<InstructionKey>();

        foreach (var block in func.Blocks)
        {
            for (var index = 0; index + 1 < block.Instructions.Count; index++)
            {
                if (block.Instructions[index] is not IrCall
                    { Target: "PPC_PsqL", Arguments: [{ RegisterName: { } address }, _, _] } call ||
                    !stackFacts.TryResolve(call.Arguments[0], out var displacement) ||
                    displacement is < 8 or > FlatMaxDisplacement - 7 ||
                    !(slots ??= new StackSlotOffsets(func)).TryResolve(address, out var offset) ||
                    !TryGetPsqStackAccess(call, offset, out var psq) ||
                    psq.PairedFpr is null ||
                    !TryFindOverwritingScalarFprLoad(block.Instructions, index, slots, psq))
                {
                    continue;
                }

                // the later dead-local pass can drop the address calculation if it isn't a guest register.
                removals.Add(new InstructionKey(block.Label, index));
            }
        }

        if (removals.Count == 0)
        {
            return func;
        }

        var rewrittenBlocks = new List<IrBasicBlock>(func.Blocks.Count);
        foreach (var block in func.Blocks)
        {
            var rewrittenInstructions = new List<IrInstruction>(block.Instructions.Count);
            for (var index = 0; index < block.Instructions.Count; index++)
            {
                if (!removals.Contains(new InstructionKey(block.Label, index)))
                {
                    rewrittenInstructions.Add(block.Instructions[index]);
                }
            }

            rewrittenBlocks.Add(new IrBasicBlock(block.Label, rewrittenInstructions));
        }

        return new IrFunction(func.Name, func.EntryLabel, rewrittenBlocks);
    }

    // lfd restores ps0 only. the preceding psq_l still supplies ps1 until a full write or return.
    private static bool Ps1DeadAfterRestore(IReadOnlyList<IrInstruction> instructions, int index, int fpr)
    {
        var mask = 1u << fpr;
        for (var i = index + 1; i < instructions.Count; ++i)
        {
            var ins = instructions[i];
            if (ins is IrReturn) return true;
            if ((PairedInputs(ins) & mask) != 0) return false;
            if ((LaneWrites(ins, null, null).Both & mask) != 0) return true;
            if (ins is IrIndirectCall or IrBranch or IrJump or IrJumpTable or IrIndirectJump ||
                ins is IrCall call && IsGuestCallTarget(call.Target))
                return false;
        }
        return false;
    }

    private static bool TryFindOverwritingScalarFprLoad(
        IReadOnlyList<IrInstruction> instructions,
        int psqLoadIndex,
        StackSlotOffsets stackFacts,
        StackAccessInfo psq)
    {
        for (var index = psqLoadIndex + 1; index < instructions.Count; index++)
        {
            var instruction = instructions[index];
            switch (instruction)
            {
                case IrComment:
                case IrTracePpc:
                    continue;

                case IrLoad candidate
                    when candidate.SizeBytes == 8 &&
                         TryParseNonvolatileFpr(candidate.Destination, out var loadFpr) &&
                         loadFpr == psq.PairedFpr &&
                         stackFacts.TryResolve(candidate.Address, out var loadOffset) &&
                         loadOffset == psq.Offset - 8:
                    return Ps1DeadAfterRestore(instructions, index, loadFpr);

                case IrCall:
                case IrIndirectCall:
                case IrBranch:
                case IrJump:
                case IrIndirectJump:
                case IrJumpTable:
                case IrReturn:
                    return false;

                default:
                    if (InstructionUsesRegister(instruction, $"f{psq.PairedFpr}") ||
                        InstructionDefinesRegister(instruction, $"f{psq.PairedFpr}"))
                    {
                        return false;
                    }

                    continue;
            }
        }

        return false;
    }

    private static bool InstructionUsesRegister(IrInstruction instruction, string registerName)
    {
        var baseName = GetRegisterBaseName(registerName);
        return IrRegisterDataFlow.Uses(instruction).Any(name =>
            GetRegisterBaseName(name).Equals(baseName, StringComparison.OrdinalIgnoreCase));
    }

    private static bool InstructionDefinesRegister(IrInstruction instruction, string registerName)
    {
        var baseName = GetRegisterBaseName(registerName);
        return IrRegisterDataFlow.Definitions(instruction).Any(name =>
            GetRegisterBaseName(name).Equals(baseName, StringComparison.OrdinalIgnoreCase));
    }

    // stack helpers can use any version of r1, but two accesses alias by their
    // offsets from the same entry r1, including copies made before a frame change.
    private sealed class StackSlotOffsets
    {
        private readonly Dictionary<string, int> _offsets = new(StringComparer.OrdinalIgnoreCase);
        private readonly IrFunction _func;
        private bool? _frameIsPrivate;

        public StackSlotOffsets(IrFunction func, IrCfg? cfg = null)
        {
            _func = func;
            // a backedge can replace the entry stack pointer and the incoming fprs.
            if ((cfg ?? IrCfg.Build(func)).Predecessors(func.EntryLabel).Count != 0)
                return;

            _offsets["r1_0"] = 0;
            foreach (var block in func.Blocks)
            foreach (var instruction in block.Instructions)
            {
                // version zero is only the incoming stack pointer if it has no definition.
                if (IrRegisterDataFlow.Definitions(instruction).Contains("r1_0", StringComparer.OrdinalIgnoreCase) ||
                    (SsaTransformer.CallClobberedGprs(instruction) & (1u << 1)) != 0)
                {
                    _offsets.Clear();
                    return;
                }

                switch (instruction)
                {
                    case IrAssign { Value.RegisterName: { } source } copy when _offsets.TryGetValue(source, out var offset):
                        _offsets[copy.Destination] = offset;
                        break;
                    case IrBinary { Op: "add" or "sub", Left.RegisterName: { } source, Right.Constant: { } delta } binary
                        when delta is >= int.MinValue and <= int.MaxValue && _offsets.TryGetValue(source, out var start):
                        var sum = binary.Op == "add" ? start + delta : start - delta;
                        if (sum is >= FlatMinDisplacement and <= FlatMaxDisplacement)
                            _offsets[binary.Destination] = (int)sum;
                        break;
                }
            }
        }

        public bool TryResolve(IrAddress address, out int offset)
        {
            if (_offsets.TryGetValue(address.Base, out var start) &&
                (long)start + address.Offset is >= FlatMinDisplacement and <= FlatMaxDisplacement)
            {
                offset = start + address.Offset;
                return true;
            }
            offset = 0;
            return false;
        }

        public bool TryResolve(string register, out int offset) => _offsets.TryGetValue(register, out offset);

        // no other pointer can reach the frame while every address of it stays in a tracked register.
        public bool FrameIsPrivate => _frameIsPrivate ??= _offsets.Count != 0 && !FrameAddressEscapes();

        private bool FrameAddressEscapes()
        {
            var savedAddresses = new List<int>();
            var loads = new List<StackAccessInfo>();
            var passesAddress = false;
            var callsGuest = false;
            foreach (var instruction in _func.Blocks.SelectMany(static block => block.Instructions))
            {
                foreach (var name in IrRegisterDataFlow.Definitions(instruction))
                {
                    if (!TryParseGprRegisterIndex(GetRegisterBaseName(name), out var gpr))
                        continue;
                    var tracked = _offsets.ContainsKey(name);
                    if (gpr == 1 && !tracked)
                        return true;
                    // r11 only hands the frame to the register save thunks.
                    passesAddress |= tracked && gpr is not (1 or 11);
                }

                var allowed = 0;
                switch (instruction)
                {
                    case IrAssign { Value.RegisterName: { } source } copy when _offsets.ContainsKey(source):
                        if (!_offsets.ContainsKey(copy.Destination)) return true;
                        allowed = 1;
                        break;
                    case IrBinary { Left.RegisterName: { } left } binary when _offsets.ContainsKey(left):
                        if (!_offsets.ContainsKey(binary.Destination)) return true;
                        allowed = 1;
                        break;
                    case IrLoad load when TryResolve(load.Address, out var offset):
                        loads.Add(new StackAccessInfo(offset, load.SizeBytes, false));
                        allowed = 1;
                        break;
                    case IrStore store:
                        var inFrame = TryResolve(store.Address, out var target);
                        if (store.Source.RegisterName is { } value && _offsets.TryGetValue(value, out var saved))
                        {
                            if (!inFrame) return true;
                            // a callee can read stack arguments. the back chain only holds the incoming r1.
                            passesAddress |= saved != 0;
                            savedAddresses.Add(target);
                            allowed++;
                        }
                        if (inFrame) allowed++;
                        break;
                    case IrCall { Arguments: [{ RegisterName: { } address }, ..] } call
                        when TryResolve(address, out var offset) && TryGetPsqStackAccess(call, offset, out var psq):
                        if (!psq.IsStore) loads.Add(psq);
                        allowed = 1;
                        break;
                    case IrCall call when IsGuestCallTarget(call.Target):
                    case IrIndirectCall:
                        callsGuest = true;
                        break;
                }

                if (IrRegisterDataFlow.Uses(instruction).Count(_offsets.ContainsKey) > allowed)
                    return true;
            }

            return callsGuest && passesAddress ||
                   loads.Any(load => savedAddresses.Any(slot => RangesOverlap(load.Offset, load.SizeBytes, slot, 4)));
        }
    }

    private readonly record struct StackAccessInfo(int Offset, int SizeBytes, bool IsStore, int? PairedFpr = null);

    // false means the instruction can observe or change an unknown part of the stack.
    private static bool TryGetStackAccessInfo(IrInstruction instruction, StackSlotOffsets stack, out StackAccessInfo? access)
    {
        access = null;
        switch (instruction)
        {
            case IrStore store when stack.TryResolve(store.Address, out var storeOffset):
                access = new StackAccessInfo(storeOffset, store.SizeBytes, true);
                return true;

            case IrLoad load when stack.TryResolve(load.Address, out var loadOffset):
                access = new StackAccessInfo(loadOffset, load.SizeBytes, false);
                return true;

            case IrCall { Arguments: [{ RegisterName: { } address }, ..] } call
                when stack.TryResolve(address, out var offset) && TryGetPsqStackAccess(call, offset, out var psq):
                access = psq;
                return true;

            case IrLoad or IrStore:
                return stack.FrameIsPrivate;

            case IrCall call:
                return InlinePairedCallSpecs.ContainsKey(call.Target) ||
                       InlineScalarCallSpecs.ContainsKey(call.Target) ||
                       call.Target is "PPC_RecordFpscr" or "PPC_Fcmp" or "PPC_Fsel" or "PPC_PsMr" ||
                       // other helpers only reach memory through an address they are given.
                       !IsGuestCallTarget(call.Target) &&
                       !GuestHelperEffectCatalog.RequiresMaterializedContext(call.Target) &&
                       (GuestHelperEffectCatalog.Analyze(call).BoundaryFlags &
                        GuestCallBoundaryFlags.RequiresCompleteContext) == 0 &&
                       stack.FrameIsPrivate;

            case IrAssign or IrBinary or IrPhi or IrSetCrField or IrTracePpc or IrComment or IrBranch or IrJump or IrReturn:
                return true;

            default:
                return false;
        }
    }

    private static bool TryGetPsqStackAccess(
        IrCall call,
        int offset,
        out StackAccessInfo access)
    {
        access = default;
        var isStore = call.Target == "PPC_PsqSt";
        if ((!isStore && call.Target != "PPC_PsqL") || call.Arguments.Count < (isStore ? 4 : 3))
            return false;

        var width = call.Arguments[isStore ? 2 : 1];
        var quant = call.Arguments[isStore ? 3 : 2];
        var register = isStore ? call.Arguments[1].RegisterName : call.Destination;
        int? pairedFpr = width is { Kind: "const", Constant: 0 } && quant is { Kind: "const", Constant: 0 } &&
                         TryParseNonvolatileFpr(register, out var fpr) ? fpr : null;
        var maxSize = width is { Kind: "const", Constant: 1 } ? 4 : 8;
        access = new StackAccessInfo(offset, maxSize, isStore, pairedFpr);
        return true;
    }

    private static bool TryParseNonvolatileFpr(string? registerName, out int fpr)
    {
        if (!string.IsNullOrWhiteSpace(registerName) &&
            TryParseFloatRegisterIndex(GetRegisterBaseName(registerName), out fpr) &&
            fpr is >= 14 and <= 31)
        {
            return true;
        }

        fpr = -1;
        return false;
    }

    private static bool HasOverlappingStackAccess(
        IReadOnlyList<StackAccess> accesses,
        IReadOnlySet<InstructionKey> allowedSites,
        int offset,
        int sizeBytes)
    {
        foreach (var access in accesses)
        {
            if (allowedSites.Contains(access.Site.Key))
            {
                continue;
            }

            if (RangesOverlap(offset, sizeBytes, access.Offset, access.SizeBytes))
            {
                return true;
            }
        }

        return false;
    }

    private static bool RangesOverlap(int leftOffset, int leftSize, int rightOffset, int rightSize)
    {
        var leftEnd = leftOffset + leftSize;
        var rightEnd = rightOffset + rightSize;
        return leftOffset < rightEnd && rightOffset < leftEnd;
    }
}
