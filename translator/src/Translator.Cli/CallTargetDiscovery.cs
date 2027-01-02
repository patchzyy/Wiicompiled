using Translator.Core;
using Translator.Core.Analysis;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Translation;

/// <summary>Finds the functions a translated one leads to: calls, tail calls and callbacks it passes on or stores.</summary>
internal sealed class CallTargetDiscovery(FunctionStartProbe probe)
{
    // Argument registers checked for callback function pointers at every call site
    public static readonly string[] ArgumentRegisters = { "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10" };

    public IEnumerable<uint> DiscoverTranslationTargets(FunctionTranslationResult result)
    {
        return DiscoverTranslationTargetsCore(result.Instructions, result.LinearIr);
    }

    public IEnumerable<uint> DiscoverDiscoveryTranslationTargets(FunctionDiscoveryResult result)
    {
        return DiscoverTranslationTargetsCore(result.Instructions, result.LinearIr);
    }

    private IEnumerable<uint> DiscoverTranslationTargetsCore(
        IReadOnlyList<PpcInstruction> instructions,
        IrFunction linearIr)
    {
        var localInstructions = new HashSet<uint>(instructions.Select(i => i.Address));
        var emitted = new HashSet<uint>();

        foreach (var ins in instructions)
        {
            if (ins.BranchTargets.Count == 0)
            {
                continue;
            }

            var shouldFollow = ins.IsCall;
            if (!shouldFollow && ins.IsUnconditionalBranch)
            {
                // If the branch jumps outside this function, treat it as a tail call.
                shouldFollow = ins.BranchTargets.Any(target => !localInstructions.Contains(target));
            }

            if (!shouldFollow)
            {
                continue;
            }

            foreach (var target in ins.BranchTargets)
            {
                if (emitted.Add(target))
                {
                    yield return target;
                }
            }
        }

        foreach (var target in DiscoverCallbackTargetsCore(instructions, ArgumentRegisters, requireFunctionStart: true))
        {
            if (emitted.Add(target))
            {
                yield return target;
            }
        }

        foreach (var call in linearIr.Blocks.SelectMany(static block => block.Instructions.OfType<IrCall>()))
        {
            if (GuestTargetParser.TryParseAddress(call.Target, out var target) && emitted.Add(target))
            {
                yield return target;
            }
        }
    }

    // Discovers callback function pointers by checking all argument registers at every call site
    public IEnumerable<uint> DiscoverCallbackTargets(
        FunctionTranslationResult result,
        string[] argRegs,
        bool requireFunctionStart = true)
    {
        return DiscoverCallbackTargetsCore(result.Instructions, argRegs, requireFunctionStart);
    }

    private IEnumerable<uint> DiscoverCallbackTargetsCore(
        IReadOnlyList<PpcInstruction> instructions,
        string[] argRegs,
        bool requireFunctionStart = true)
    {
        var constants = new Dictionary<string, uint>(StringComparer.OrdinalIgnoreCase);
        var spilled = new SpilledConstants(instructions);

        for (var i = 0; i < instructions.Count; i++)
        {
            var ins = instructions[i];
            TrackConstants(ins, constants);
            spilled.Track(ins, constants);

            // an address built in place can reach an indirect call through any register.
            if (ins.Mnemonic is "addi" or "ori" && TryGetReg(ins, 0, out var built) &&
                constants.TryGetValue(built, out var pointer) &&
                probe.LooksExecutable(pointer) && probe.LooksLikeFunctionStart(pointer) && probe.FollowsFunctionEnd(pointer))
            {
                yield return pointer;
            }

            // Discover function pointers stored to memory (vtable/dispatcher init).
            if (IsStoreMnemonic(ins.Mnemonic) && TryGetReg(ins, 0, out var rs))
            {
                if (constants.TryGetValue(rs, out var stored) &&
                    probe.LooksExecutable(stored) &&
                    (!requireFunctionStart || probe.LooksLikeFunctionStart(stored)))
                {
                    yield return stored;
                }
            }

            // Discover function-pointer getters that return an executable callback in r3.
            if (ins.IsReturn &&
                constants.TryGetValue("r3", out var returned) &&
                probe.LooksExecutable(returned) &&
                (!requireFunctionStart || probe.LooksLikeFunctionStart(returned)))
            {
                yield return returned;
            }

            // a direct jump to the next instruction preserves the argument registers
            if (!ins.IsCall && ins.Mnemonic == "b" && ins.BranchTargets is [var target] && target == ins.EndAddress &&
                i + 1 < instructions.Count && instructions[i + 1].Address == target)
            {
                continue;
            }

            // check calls and tail calls. calls through a register have no branch target
            if (ins.IsCall || (ins.IsUnconditionalBranch && ins.BranchTargets.Count == 1))
            {
                // Check all argument registers for values that look like function pointers
                foreach (var reg in argRegs)
                {
                    if (constants.TryGetValue(reg, out var candidate) && 
                        probe.LooksExecutable(candidate) && 
                        (!requireFunctionStart || probe.LooksLikeFunctionStart(candidate)))
                    {
                        yield return candidate;
                    }
                }

                ClearVolatileAfterCall(constants);
            }
        }

        // PpcDecoder only ever produces lowercase mnemonics (every literal and the
        // `opc_`/`xo_`/`fp_` fallbacks), so the per-instruction ToLowerInvariant
        // allocation this used to make was pure overhead.
        static bool IsStoreMnemonic(string mnemonic) =>
            mnemonic.StartsWith("stw", StringComparison.Ordinal) ||
            mnemonic.StartsWith("std", StringComparison.Ordinal);

        void ClearVolatileAfterCall(IDictionary<string, uint> constants)
        {
            constants.Remove("r3");
            constants.Remove("r4");
            constants.Remove("r5");
            constants.Remove("r6");
            constants.Remove("r7");
            constants.Remove("r8");
            constants.Remove("r9");
            constants.Remove("r10");
            constants.Remove("r11");
            constants.Remove("r12");
        }

        void TrackConstants(PpcInstruction ins, IDictionary<string, uint> constants)
        {
            // Decoder mnemonics are lowercase by construction; comparing the string
            // directly avoids one allocation per decoded instruction.
            var mnem = ins.Mnemonic;

            if (TryHandleMove(ins, mnem, constants))
            {
                return;
            }

            if (mnem == "li")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetImm(ins, 1, out var imm))
                {
                    constants[rd] = unchecked((uint)imm);
                    return;
                }
            }
            else if (mnem == "lis")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetImm(ins, 1, out var imm))
                {
                    constants[rd] = unchecked((uint)(imm << 16));
                    return;
                }
            }
            else if (mnem == "addi")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetReg(ins, 1, out var ra) && TryGetImm(ins, 2, out var imm))
                {
                    if (TryGetBaseValue(ra, constants, out var baseVal))
                    {
                        constants[rd] = AddImm(baseVal, imm);
                    }
                    else
                    {
                        constants.Remove(rd);
                    }
                    return;
                }
            }
            else if (mnem == "addis")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetReg(ins, 1, out var ra) && TryGetImm(ins, 2, out var imm))
                {
                    if (TryGetBaseValue(ra, constants, out var baseValHi))
                    {
                        constants[rd] = AddImm(baseValHi, imm << 16);
                    }
                    else
                    {
                        constants.Remove(rd);
                    }
                    return;
                }
            }
            else if (mnem == "ori")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetReg(ins, 1, out var ra) && TryGetImm(ins, 2, out var imm))
                {
                    if (TryGetBaseValue(ra, constants, out var orBase))
                    {
                        constants[rd] = unchecked(orBase | (uint)(imm & 0xFFFF));
                    }
                    else
                    {
                        constants.Remove(rd);
                    }
                    return;
                }
            }
            else if (mnem == "oris")
            {
                if (TryGetReg(ins, 0, out var rd) && TryGetReg(ins, 1, out var ra) && TryGetImm(ins, 2, out var imm))
                {
                    if (TryGetBaseValue(ra, constants, out var orisBase))
                    {
                        constants[rd] = unchecked(orisBase | ((uint)imm << 16));
                    }
                    else
                    {
                        constants.Remove(rd);
                    }
                    return;
                }
            }

            if (TryWritesDest(ins, out var dest))
            {
                constants.Remove(dest);
            }
        }

        bool TryHandleMove(PpcInstruction ins, string mnemonic, IDictionary<string, uint> constants)
        {
            if (string.Equals(mnemonic, "mr", StringComparison.OrdinalIgnoreCase) && TryGetReg(ins, 0, out var rd) && TryGetReg(ins, 1, out var rs))
            {
                if (constants.TryGetValue(rs, out var value))
                {
                    constants[rd] = value;
                }
                else
                {
                    constants.Remove(rd);
                }
                return true;
            }

            if (string.Equals(mnemonic, "or", StringComparison.OrdinalIgnoreCase) &&
                ins.Operands.Count == 3 &&
                ins.Operands[0] is PpcRegisterOperand dest &&
                ins.Operands[1] is PpcRegisterOperand src1 &&
                ins.Operands[2] is PpcRegisterOperand src2 &&
                string.Equals(src1.Name, src2.Name, StringComparison.OrdinalIgnoreCase))
            {
                var srcName = NormalizeReg(src1.Name);
                var destName = NormalizeReg(dest.Name);
                if (constants.TryGetValue(srcName, out var value))
                {
                    constants[destName] = value;
                }
                else
                {
                    constants.Remove(destName);
                }
                return true;
            }

            return false;
        }

        bool TryGetBaseValue(string reg, IDictionary<string, uint> constants, out uint value)
        {
            if (string.Equals(reg, "r0", StringComparison.OrdinalIgnoreCase))
            {
                value = 0;
                return true;
            }

            return constants.TryGetValue(reg, out value);
        }

        bool TryWritesDest(PpcInstruction ins, out string dest)
        {
            dest = string.Empty;
            if (ins.Operands.Count == 0 || ins.Operands[0] is not PpcRegisterOperand reg)
            {
                return false;
            }

            var m = ins.Mnemonic.ToLowerInvariant();
            if (m.StartsWith("st", StringComparison.Ordinal) || m.StartsWith("b", StringComparison.Ordinal) || m.StartsWith("cmp", StringComparison.Ordinal))
            {
                return false;
            }

            dest = NormalizeReg(reg.Name);
            return true;
        }

        bool TryGetReg(PpcInstruction ins, int index, out string reg)
        {
            if (ins.Operands.Count > index && ins.Operands[index] is PpcRegisterOperand r)
            {
                reg = NormalizeReg(r.Name);
                return true;
            }

            reg = string.Empty;
            return false;
        }

        bool TryGetImm(PpcInstruction ins, int index, out int imm)
        {
            if (ins.Operands.Count > index && ins.Operands[index] is PpcImmediateOperand i)
            {
                imm = i.Value;
                return true;
            }

            imm = 0;
            return false;
        }

        uint AddImm(uint baseVal, int imm) => unchecked(baseVal + (uint)imm);

        string NormalizeReg(string reg) => reg.ToLowerInvariant();
    }

    public static IEnumerable<uint> DirectModuleTargets(FunctionTranslationResult result, uint moduleStart, uint moduleEnd)
    {
        var localInstructions = result.Instructions
            .Select(instruction => instruction.Address)
            .ToHashSet();

        foreach (var instruction in result.Instructions)
        {
            foreach (var target in instruction.BranchTargets)
            {
                if (target >= moduleStart &&
                    target < moduleEnd &&
                    (target & 0x3u) == 0 &&
                    !localInstructions.Contains(target))
                {
                    yield return target;
                }
            }
        }
    }
}
