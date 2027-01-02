using Translator.Core.Analysis;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Ir;
using Translator.Core.Translation;

namespace Translator.Tests;

// these are inputs to the post-SSA emitter. keep them separate from the decoder sweep.
internal static class FastgenCanonicalCorpus
{
    public static IEnumerable<(uint Address, string Code)> Emit(FunctionTranslator translator)
    {
        var pc = 0x80090000u;
        (uint Address, string Code) Lower(string name, IrBasicBlock[] blocks, TranslationOptions? options = null)
        {
            var function = new IrFunction(name, "entry", blocks);
            var ssa = new SsaTransformer().Convert(function);
            var result = translator.LowerCanonical(pc, ssa.Function, options ?? TranslationOptions.Default);
            Assert.Equal(0, result.Metrics.UnsupportedInstructionCount);
            return (pc, result.CxxCode);
        }
        var leaf = Lower("func_named_leaf",
            [new IrBasicBlock("entry", [new IrAssign("r3", IrValue.Imm(6)), new IrReturn(null)])]);
        // trailing whitespace after the marker must not join the next shard directive.
        yield return (pc, leaf.Code + " ");
        pc += 64;
        yield return Lower("", [new IrBasicBlock("entry",
            [new IrCall("", "func_named_leaf", []), new IrReturn(null)])]);
        foreach (var blocks in Bodies().Concat(FastgenBackendCorpus.Bodies()))
        {
            pc += 64;
            yield return Lower($"func_{pc:X8}", blocks);
        }
        foreach (var blocks in FastgenBackendCorpus.NativeSingleRanges())
        {
            pc += 64;
            var single = Lower($"func_{pc:X8}", blocks);
            var stores = blocks[0].Instructions.OfType<IrResolvedStore>().ToArray();
            Assert.NotEmpty(stores);
            foreach (var store in stores)
                Assert.Contains($"WriteResolvedFloat32Native({store.Range}, 0u, (r3 + {store.OriginalAddress.Offset}), fpr_single_1)", single.Code);
            yield return single;
        }
        foreach (var (width, constant) in new[] { (4, false), (1, true), (2, true), (4, true) })
        foreach (bool resolved in new[] { false, true })
        foreach (var (count, crossing) in new[] { (8, false), (12, false), (12, true) })
        {
            if (constant && count == 8) continue;
            pc += 64;
            var stores = FastgenBackendCorpus.AscendingFill(resolved, count, crossing, width, constant);
            var fill = Lower($"func_{pc:X8}", [new IrBasicBlock("entry", [.. stores, new IrReturn(null)])]);
            int bits = width * 8;
            var source = !constant ? "r4" : width == 4 ? "19088743" : $"static_cast<uint{bits}_t>(19088743)";
            for (int i = 0; i < count; i++)
            {
                int offset = i * width;
                var address = i == 0 ? "r3" : $"(r3 + {offset})";
                var suffix = i == 0 ? "" : $"D<{offset}>";
                Assert.Contains(resolved
                    ? $"MemoryInline::WriteResolved{bits}(guest_range_0, {offset}u, {address}, {source});"
                    : $"MemoryInline::FlatWrite{bits}{suffix}(r3, {source});", fill.Code);
            }
            yield return fill;
        }
        pc = 0x8009F000;
        yield return Lower($"func_{pc:X8}", [new IrBasicBlock("entry",
        [
            new IrAssign("r3", IrValue.Imm(0xCC000000)),
            new IrLoad("r4", new IrAddress("r3", 0x6000), 8),
            new IrReturn(null)
        ])]);

        // read a cr field in both the resident body and the state-free clone, returning r3 and cr together.
        pc += 64;
        var name = $"func_{pc:X8}";
        IrBasicBlock[] field =
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("r3", IrValue.Register("cr7")),
                new IrAssign("cr", IrValue.Register("r3")),
                new IrReturn(null)
            ])
        ];
        var contract = GuestAbiContractAnalyzer.Analyze(new IrFunction(name, "entry", field));
        var contracts = new Dictionary<uint, GuestAbiContract> { [pc] = contract };
        var options = new TranslationOptions(
            EnableLeafInlining: false, GuestAbiContracts: contracts, StateFreeAbiContracts: contracts,
            StateFreeCallSymbols: new Dictionary<uint, string> { [pc] = name + "_statefree" });
        var body = Lower(name, field, options with { EmitStateFreeLeafVariant = true });
        Assert.Contains("static_cast<uint64_t>(cached_cr)", body.Code);
        yield return body;
        pc += 64;
        var caller = Lower($"func_{pc:X8}", [new IrBasicBlock("entry", [new IrCall("", name, []), new IrReturn(null)])], options);
        Assert.Contains($" = {name}_statefree(", caller.Code);
        yield return caller;

        // exercise checked, stack and after-read stores, with both widened words and nonzero upper bits.
        foreach (var offset in new[] { 0, -8, 16 })
        {
            pc += 64;
            var address = new IrAddress("r5", offset);
            var stores = Lower($"func_{pc:X8}", [new IrBasicBlock("entry",
            [
                new IrStore(new IrAddress("r3", offset), IrValue.Register("r4"), 8),
                new IrStore(new IrAddress("r7", offset), IrValue.Imm(0x0123456789ABCDEF), 8),
                new IrStore(new IrAddress("r1", offset), IrValue.Imm(0x0123456789ABCDEF), 8),
                new IrLoad("r6", address, 4),
                new IrStore(address, IrValue.Register("r6"), 8),
                new IrReturn(null)
            ])]);
            var suffix = offset == 0 ? "(" : $"D<{offset}>(";
            Assert.Contains("MemoryInline::FlatWrite64" + suffix, stores.Code);
            Assert.Contains($"MemoryInline::FlatWrite64{suffix}r7, static_cast<uint64_t>(81985529216486895));", stores.Code);
            Assert.Contains("MemoryInline::FlatWriteRam64" + suffix, stores.Code);
            Assert.Contains("MemoryInline::FlatReadWitness(", stores.Code);
            Assert.Contains("MemoryInline::FlatWriteAfterRead64" + suffix, stores.Code);
            yield return stores;
        }

        pc += 64;
        var spill = Lower($"func_{pc:X8}", [new IrBasicBlock("entry",
        [
            new IrBinary("r1", IrValue.Register("r1"), IrValue.Imm(-128), "add"),
            new IrStore(new IrAddress("r1", 112), IrValue.Register("f31"), 8),
            new IrBinary("save_ps1", IrValue.Register("r1"), IrValue.Imm(120), "add"),
            new IrCall("", "PPC_PsqSt", [IrValue.Register("save_ps1"), IrValue.Register("f31"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrCall("f31", "PPC_PsAdd", [IrValue.Register("f1"), IrValue.Register("f2")]),
            new IrBinary("restore_ps1", IrValue.Register("r1"), IrValue.Imm(120), "add"),
            new IrCall("f31", "PPC_PsqL", [IrValue.Register("restore_ps1"), IrValue.Imm(0), IrValue.Imm(0)]),
            new IrLoad("f31", new IrAddress("r1", 112), 8),
            new IrBinary("r1", IrValue.Register("r1"), IrValue.Imm(128), "add"),
            new IrReturn(null)
        ])], new TranslationOptions(EnableLeafAbiSpillElision: true));
        Assert.Contains("leaf_stack_saved_f31_entry", spill.Code);
        yield return spill;

        // a displaced span can wrap even though every individual word is aligned and in bounds.
        foreach (var wrap in new[] { false, true })
        foreach (var write in new[] { false, true })
        {
            pc += 64;
            var pointer = IrValue.Register("r3");
            var operations = new List<IrInstruction>
            {
                new IrBinary("r3", pointer, IrValue.Imm(4), "and"),
                new IrBinary("r3", pointer, IrValue.Imm(wrap ? -16 : 0x1000), "or"),
                new IrResolveGuestMemoryRange("guest_range_0", pointer, 8, 16, !write, write)
            };
            if (write)
            {
                operations.Add(new IrResolvedStore("guest_range_0", new IrAddress("r3", 8), 0, IrValue.Register("r4"), 4));
                operations.Add(new IrResolvedStore("guest_range_0", new IrAddress("r3", 20), 12, IrValue.Register("r5"), 4));
            }
            else
            {
                operations.Add(new IrResolvedLoad("r4", "guest_range_0", new IrAddress("r3", 8), 0, 4));
                operations.Add(new IrResolvedLoad("r5", "guest_range_0", new IrAddress("r3", 12), 4, 4));
                operations.Add(new IrResolvedLoad("r6", "guest_range_0", new IrAddress("r3", 14), 6, 2));
                operations.Add(new IrResolvedLoad("r7", "guest_range_0", new IrAddress("r3", 16), 8, 2));
            }
            operations.Add(new IrReturn(null));
            var range = Lower($"func-{pc:X8}", [new IrBasicBlock("entry", operations)]);
            Assert.Contains($"MKW_TRANSLATED_ENTRY(func_{pc:X8})", range.Code);
            Assert.Contains("ResolveRangeHost((r3 + 8), 0, 16u, " + (write ? "false, true)" : "true, false)"), range.Code);
            if (write)
            {
                Assert.Contains("WriteResolved32(guest_range_0, 0u, (r3 + 8), r4)", range.Code);
                Assert.Contains("WriteResolved32(guest_range_0, 12u, (r3 + 20), r5)", range.Code);
            }
            else
            {
                Assert.Contains("ReadResolvedPair32(guest_range_0, 0u)", range.Code);
                Assert.Contains("ReadResolvedPair16(guest_range_0, 6u)", range.Code);
                Assert.Contains("ReadResolved32(guest_range_0, 4u, (r3 + 12))", range.Code);
                Assert.Contains("ReadResolved16(guest_range_0, 8u, (r3 + 16))", range.Code);
            }
            yield return range;
        }

        pc += 64;
        var lr = Lower($"func_{pc:X8}", [new IrBasicBlock("entry",
        [
            new IrAssign("abi_saved_lr_copy", IrValue.Register("lr")),
            new IrAssign("r3", IrValue.Register("abi_saved_lr_copy")),
            new IrReturn(null)
        ])]);
        Assert.Contains("volatile uint32_t abi_saved_lr_copy", lr.Code);
        yield return lr;

        // relocation is known at the resolve, but the dominated block only has the original register.
        var relocated = new TranslationOptions(ModuleLinkBase: 0x80500000, ModuleGuestBase: 0x80600000, ModuleLinkedCodeSize: 64);
        foreach (var (read, write) in new[] { (true, false), (false, true), (true, true) })
        {
            pc += 64;
            var psq = read && write;
            var offset = psq ? 0 : 8;
            var setup = new List<IrInstruction>
            {
                new IrStore(new IrAddress("r11", offset), IrValue.Imm(0x3F800000), 4),
                new IrStore(new IrAddress("r12", offset), IrValue.Imm(0x40000000), 4),
                new IrAssign("r3", IrValue.Imm(0x80500000))
            };
            var access = new List<IrInstruction>();
            if (psq)
            {
                var pointer = IrValue.Register("r3");
                setup.Add(new IrResolveGuestMemoryRange("guest_range_0", pointer, 0, 8, true, true));
                access.Add(new IrResolvedPsqLoad("f2", "guest_range_0", pointer, 0, 0, 0, 0));
                access.Add(new IrResolvedPsqStore("guest_range_0", pointer, 0, IrValue.Register("f1"), 0, 0, 0));
            }
            else
            {
                for (var i = 0; i < 8; i++)
                {
                    var address = new IrAddress("r3", i * 8);
                    (i == 0 ? setup : access).Add(read ? new IrLoad($"r{4 + i}", address, 4)
                        : new IrStore(address, IrValue.Register($"r{4 + i}"), 4));
                }
            }
            setup.Add(new IrJump("access"));
            access.Add(new IrReturn(null));
            var range = Lower($"func_{pc:X8}", [
                new IrBasicBlock("entry", [
                    new IrAssign("r11", IrValue.Imm(0x80500000)),
                    new IrAssign("r12", IrValue.Imm(0x80600000)),
                    new IrJump("setup")
                ]),
                new IrBasicBlock("setup", setup),
                new IrBasicBlock("access", access)
            ], relocated);
            Assert.Contains("ResolveRangeHost(0x80600000u, 0, ", range.Code);
            if (psq)
            {
                Assert.Contains("PPC_PsqLKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, guest_range_0, 0u, r3)", range.Code);
                Assert.Contains("PPC_PsqStKnownResolvedInline<0u, 0u, 0x00000000u>(ctx, guest_range_0, 0u, r3,", range.Code);
            }
            else
            {
                Assert.Contains((read ? "Read" : "Write") + "Resolved32(guest_range_0, 8u, (r3 + 8)", range.Code);
            }
            yield return range;
        }

        // ba and bla use the same absolute target, outside the synthetic MEM1 image.
        pc = 8;
        yield return Lower($"func_{pc:X8}", [new IrBasicBlock("entry", [new IrReturn(null)])]);
    }

    private static IEnumerable<IrBasicBlock[]> Bodies()
    {
        var a = IrValue.Register("f1");
        var b = IrValue.Register("f2");
        var c = IrValue.Register("f3");
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrCall("f4", "PPC_PsFromScalar", [a]),
                new IrCall("f5", "PPC_FaddsNoNi", [a, b]),
                new IrCall("f6", "PPC_FsubsNoNi", [a, b]),
                new IrCall("f7", "PPC_FdivsNoNi", [a, b]),
                new IrCall("f8", "PPC_FmulsNoNi", [a, b]),
                new IrStore(new IrAddress("r4", 0), IrValue.Register("f8"), 4),
                new IrReturn(null)
            ])
        ];
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrBinary("f1", IrValue.Register("f10"), IrValue.Imm(0), "fneg"),
                new IrCall("f4", "PPC_PsAddNoNi", [a, b]),
                new IrCall("f5", "PPC_PsSubNoNi", [a, b]),
                new IrCall("f6", "PPC_PsMulNoNi", [a, b]),
                new IrCall("f7", "PPC_PsMaddNoNi", [a, b, c]),
                new IrCall("f8", "PPC_PsMsubNoNi", [a, b, c]),
                new IrCall("f9", "PPC_PsNmsubNoNi", [a, b, c]),
                new IrReturn(null)
            ])
        ];
        // the intervening instruction can either use the restored pair, replace it or leave it alone.
        foreach (var between in new[] { new IrAssign("f8", IrValue.Register("f31")),
                     new IrAssign("f31", IrValue.Register("f8")), new IrAssign("r4", IrValue.Imm(3)) })
        {
            yield return
            [
                new IrBasicBlock("entry",
                [
                    new IrBinary("restore", IrValue.Register("r1"), IrValue.Imm(120), "add"),
                    new IrCall("f31", "PPC_PsqL", [IrValue.Register("restore"), IrValue.Imm(0), IrValue.Imm(0)]),
                    between,
                    new IrLoad("f31", new IrAddress("r1", 112), 8),
                    new IrReturn(null)
                ])
            ];
        }
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrBinary("r5", IrValue.Register("r3"), IrValue.Imm(32), "sext"),
                new IrBinary("r6", IrValue.Register("r4"), IrValue.Imm(0), "sext16"),
                new IrBinary("r7", IrValue.Register("r5"), IrValue.Register("r6"), "sub_u"),
                new IrBinary("f2", IrValue.Register("f1"), IrValue.Imm(0), "fsqrt"),
                new IrBinary("f4", IrValue.Register("f2"), IrValue.Register("f3"), "fcmp"),
                new IrAssign("r8", IrValue.Register("cr7")),
                new IrReturn(null)
            ])
        ];
        // omitted helper operands and an unspecified value lower to literal zero.
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrAssign("r5", new IrValue("undefined")),
                new IrCall("cr", "PPC_CrSetBit", [IrValue.Imm(3)]),
                new IrCall("f2", "PPC_PsAdd", [IrValue.Imm(1)]),
                new IrCall("f3", "PPC_Fadds", [IrValue.Register("f1")]),
                new IrAssign("pair", IrValue.Register("f3")),
                new IrCall("pair", "PPC_PsAdd", [IrValue.Register("f2"), IrValue.Register("pair")]),
                new IrCall("f4", "PPC_PsToScalar", [IrValue.Register("pair")]),
                new IrReturn(null)
            ])
        ];
        foreach (var condition in new[] { "bne", "beq", "bgt", "blt", "bge", "ble", "bso", "bns" })
        {
            yield return
            [
                new IrBasicBlock("entry", [new IrBranch(condition, "taken", "fallthrough", "r3")]),
                new IrBasicBlock("fallthrough", [new IrAssign("r4", IrValue.Imm(0)), new IrReturn(null)]),
                new IrBasicBlock("taken", [new IrAssign("r4", IrValue.Imm(1)), new IrReturn(null)])
            ];
        }
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrBinary("r3", IrValue.Register("r4"), IrValue.Imm(7), "shr"),
                new IrCall("cr", "PPC_CrSetBit", [IrValue.Imm(3), IrValue.Imm(1)]),
                new IrBinary("f5", IrValue.Register("f3"), IrValue.Imm(0), "frsp_noni"),
                new IrBinary("f2", IrValue.Register("f6"), IrValue.Imm(0), "frsp_noni"),
                new IrStore(new IrAddress("r4", 0), IrValue.Register("f2"), 4),
                new IrCall("f4", "PPC_PsToScalar", [IrValue.Register("f5")]),
                new IrReturn(null)
            ])
        ];
        var address = IrValue.Register("r4");
        yield return
        [
            new IrBasicBlock("entry",
            [
                new IrResolveGuestMemoryRange("guest_range_0", address, 0, 32, true, true),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 0), 0, IrValue.Register("r5"), 1),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 2), 2, IrValue.Register("r6"), 2),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 4), 4, IrValue.Register("r7"), 4),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 8), 8, IrValue.Register("f8"), 8),
                new IrResolvedStore("guest_range_0", new IrAddress("r4", 16), 16, IrValue.Imm(0x0123456789ABCDEF), 8),
                new IrResolvedLoad("r8", "guest_range_0", new IrAddress("r4", 24), 24, 8),
                new IrResolvedPsqLoad("f2", "guest_range_0", address, 0, 0, 2, 4, GuardKnownGqr: true),
                new IrResolvedPsqStore("guest_range_0", address, 0, IrValue.Register("f2"), 0, 2, 4, GuardKnownGqr: true),
                new IrReturn(null)
            ])
        ];
    }
}
