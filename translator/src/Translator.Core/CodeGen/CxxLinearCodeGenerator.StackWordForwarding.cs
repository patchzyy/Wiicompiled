using System;
using System.Collections.Generic;
using System.Linq;
using Translator.Core.Ir;
using Translator.Core.Representation;

namespace Translator.Core.CodeGen;

public sealed partial class CxxLinearCodeGenerator
{
    // int to float conversions build a double from two stw. the host cannot forward two stores to one
    // lfd and waits for both to reach the cache, so take the stored words from their registers.
    private static IrFunction ForwardStackWordsToFprLoads(IrFunction func, RepresentationEnvironment types)
    {
        if (!func.Blocks.Any(static block => block.Instructions.Any(IsFprDoubleLoad)))
            return func;

        var stackFacts = new StackSlotOffsets(func);
        var stores = new Dictionary<int, int>();
        var nextTemp = 0;
        var rewrittenBlocks = new List<IrBasicBlock>(func.Blocks.Count);
        foreach (var block in func.Blocks)
        {
            var words = new Dictionary<int, string>();
            var reloads = new Dictionary<int, List<IrInstruction>>();
            stores.Clear();
            for (var index = 0; index < block.Instructions.Count; index++)
            {
                var instruction = block.Instructions[index];
                if (!TryGetStackAccessInfo(instruction, stackFacts, out var info))
                {
                    // a load cannot change the words, whatever it reads.
                    if (instruction is not IrLoad)
                        stores.Clear();
                    continue;
                }

                if (info is not { } access)
                    continue;

                if (access.IsStore)
                {
                    for (var offset = access.Offset - 3; offset < access.Offset + access.SizeBytes; offset++)
                        stores.Remove(offset);
                    // the caller's part of the stack can have other pointers to it.
                    if (access.Offset <= -4 &&
                        instruction is IrStore { SizeBytes: 4, Source.RegisterName: { } source } &&
                        TryParseGprRegisterIndex(source, out _))
                        stores[access.Offset] = index;
                    continue;
                }

                if (!IsFprDoubleLoad(instruction) ||
                    !stores.ContainsKey(access.Offset) && !stores.ContainsKey(access.Offset + 4))
                    continue;

                var load = (IrLoad)instruction;
                var rewritten = new List<IrInstruction>(3);
                var high = Word(access.Offset, load.Address);
                var low = Word(access.Offset + 4, load.Address with { Offset = load.Address.Offset + 4 });
                rewritten.Add(new IrBinary(load.Destination, high, low, "fpr_words"));
                reloads[index] = rewritten;

                IrValue Word(int offset, IrAddress address)
                {
                    if (stores.TryGetValue(offset, out var store) && words.TryGetValue(store, out var word))
                        return IrValue.Register(word);

                    word = $"stackword{nextTemp++}";
                    types.Unify(word, ValueRepresentation.UInt32);
                    if (stores.ContainsKey(offset))
                        words[store] = word;
                    else
                        rewritten.Add(new IrLoad(word, address, 4));
                    return IrValue.Register(word);
                }
            }

            if (reloads.Count == 0)
            {
                rewrittenBlocks.Add(block);
                continue;
            }

            var instructions = new List<IrInstruction>(block.Instructions.Count + words.Count + reloads.Count);
            for (var index = 0; index < block.Instructions.Count; index++)
            {
                var instruction = block.Instructions[index];
                if (words.TryGetValue(index, out var word))
                    instructions.Add(new IrAssign(word, ((IrStore)instruction).Source));
                if (reloads.TryGetValue(index, out var rewritten))
                    instructions.AddRange(rewritten);
                else
                    instructions.Add(instruction);
            }
            rewrittenBlocks.Add(new IrBasicBlock(block.Label, instructions));
        }

        return nextTemp == 0 ? func : new IrFunction(func.Name, func.EntryLabel, rewrittenBlocks);
    }

    private static bool IsFprDoubleLoad(IrInstruction instruction) =>
        instruction is IrLoad { SizeBytes: 8 } load && IsFloatRegister(load.Destination);
}
