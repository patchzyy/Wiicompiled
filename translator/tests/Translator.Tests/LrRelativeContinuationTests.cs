using System.Buffers.Binary;
using Translator.Core.Disassembly;
using Translator.Core.Ir;
using Translator.Core.Lifting;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Xunit;

namespace Translator.Tests;

public class LrRelativeContinuationTests
{
    [Theory]
    [InlineData(20, 40)]
    [InlineData(40, 20)]
    public void MutuallyExclusiveAdjustmentsKeepBothOffsets(int firstOffset, int secondOffset)
    {
        // Both arms start with the incoming LR and join at mtlr. Adding the
        // offsets together invents a continuation that neither arm can reach.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // +00: mflr r31
            0x2C030000u, // +04: cmpwi r3,0
            0x4182000Cu, // +08: beq +0x14
            AddiR31(firstOffset), // +0C: addi r31,r31,firstOffset
            0x48000008u, // +10: b +0x18
            AddiR31(secondOffset), // +14: addi r31,r31,secondOffset
            0x7FE803A6u, // +18: mtlr r31
            0x4E800020u);// +1C: blr

        Assert.Equal(new[] { 20, 40 }, offsets);
    }

    [Fact]
    public void NormalReturnArmDoesNotEraseSkipReturnAtSharedBlr()
    {
        // The normal arm writes the original LR; it must not overwrite the
        // other arm's LR + 20 in the analysis of the shared return.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // +00: mflr r31
            0x2C030000u, // +04: cmpwi r3,0
            0x41820010u, // +08: beq +0x18
            0x397F0014u, // +0C: addi r11,r31,20
            0x7D6803A6u, // +10: mtlr r11
            0x48000008u, // +14: b +0x1C
            0x7FE803A6u, // +18: mtlr r31
            0x4E800020u);// +1C: blr

        Assert.Equal(new[] { 20 }, offsets);
    }

    [Fact]
    public void ConditionalNormalReturnStillDiscoversSkipOnFallthrough()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x2C030000u, // cmpwi r3,0
            0x4D820020u, // beqlr
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Equal(new[] { 20 }, offsets);
    }

    [Fact]
    public void SavedNonvolatileLrSurvivesHelperCall()
    {
        // r31 survives a normal ABI call even though the call replaces LR.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x48000101u, // bl helper outside this function
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Equal(new[] { 20 }, offsets);
    }

    [Fact]
    public void ReloadingSavedRegisterAfterMtlrDoesNotEraseSkipReturn()
    {
        // A hook epilogue restores the caller's r31 after committing its
        // adjusted return address to LR.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x83E10008u, // lwz r31,8(r1)
            0x4E800020u);// blr

        Assert.Equal(new[] { 20 }, offsets);
    }

    [Fact]
    public void UnknownLrWriteReplacesEarlierSkipReturn()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x80010008u, // lwz r0,8(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void UnadjustedRegisterReturnDoesNotAddAContinuation()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void LoadMultipleWordOverwritesSavedRegistersThroughR31()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0xBB610008u, // lmw r30,8(r1)
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void BlrlCallIsNotTreatedAsReturn()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x4E800021u, // blrl
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Equal(new[] { 20 }, offsets);
    }

    [Fact]
    public void MflrAfterCallDoesNotTreatClobberedLrAsIncomingLr()
    {
        var offsets = DiscoverOffsets(
            0x48000101u, // bl helper
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x7FE803A6u, // mtlr r31
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void RestoredIncomingLrBeforeCtrSkipStillDiscoversOffset()
    {
        // The helper replaces LR, but the stack save/restore recovers the
        // incoming LR before the hook jumps to the caller's continuation.
        var offsets = DiscoverOffsets(
            0x7C0802A6u, // mflr r0
            0x90010004u, // stw r0,4(r1)
            0x9421FFF0u, // stwu r1,-16(r1)
            0x48000101u, // bl helper outside this function
            0x38210010u, // addi r1,r1,16
            0x80010004u, // lwz r0,4(r1)
            0x7C0803A6u, // mtlr r0
            0x7D6802A6u, // mflr r11
            0x396B0008u, // addi r11,r11,8
            0x7D6903A6u, // mtctr r11
            0x4E800420u);// bctr

        Assert.Equal(new[] { 8 }, offsets);
    }

    [Fact]
    public void BoundedLoopBeforeCtrSkipStillDiscoversOffset()
    {
        // Updating an LR-derived register in a two-iteration loop must not
        // starve analysis of the exit, whose target uses unchanged r31.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x7FC802A6u, // mflr r30
            0x38600002u, // li r3,2
            0x7C6903A6u, // mtctr r3
            0x3BDE0004u, // addi r30,r30,4
            0x4200FFFCu, // bdnz -4
            0x397F0008u, // addi r11,r31,8
            0x7D6903A6u, // mtctr r11
            0x4E800420u);// bctr

        Assert.Equal(new[] { 8 }, offsets);
    }

    [Fact]
    public void UntrackedR1WriteInvalidatesStackTracking()
    {
        // If r1 is overwritten from an untracked source, previously saved stack slots
        // must not be used to recover LR state.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10008u, // stw r31,8(r1)
            0x80230000u, // lwz r1,0(r3)
            0x80010008u, // lwz r0,8(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void LargeStraightLineHandlerStillDiscoversSkipReturn()
    {
        // The analyzer's global step budget is spent one step per (instruction,
        // state) pair, so a long enough handler exhausts it before reaching the
        // return and silently reports no continuation at all. Main's linear
        // scanner had no budget and always found the offset.
        var words = new List<uint>
        {
            0x7FE802A6u, // mflr r31
            0x3BFF0014u  // addi r31,r31,20
        };
        for (var i = 0; i < 10_010; i++)
        {
            words.Add(0x60000000u); // nop
        }
        words.Add(0x7FE803A6u); // mtlr r31
        words.Add(0x4E800020u); // blr

        Assert.Equal(new[] { 20 }, DiscoverOffsets(words.ToArray()));
    }

    [Fact]
    public void LargeBranchingHandlerStillDiscoversCtrSkip()
    {
        // Same budget, reached far sooner once the handler branches: this is the
        // bctr shape the pre-PR scanner discovered at any function size.
        var words = new List<uint> { 0x7FE802A6u }; // mflr r31
        for (var i = 0; i < 160; i++)
        {
            var displacement = (uint)((i + 1) * 4 & 0xFFFF);
            words.Add(0x2C030000u);                  // cmpwi r3,0
            words.Add(0x4182000Cu);                  // beq +0xC
            words.Add(0x3BDF0000u | displacement);   // addi r30,r31,disp
            words.Add(0x48000008u);                  // b +8
            words.Add(0x3BBF0000u | displacement);   // addi r29,r31,disp
        }
        words.Add(0x397F0008u); // addi r11,r31,8
        words.Add(0x7D6903A6u); // mtctr r11
        words.Add(0x4E800420u); // bctr

        Assert.Equal(new[] { 8 }, DiscoverOffsets(words.ToArray()));
    }

    [Fact]
    public void FloatStoreOverSavedSlotInvalidatesStackTracking()
    {
        // stfd writes 0x10..0x17, which covers the slot the adjusted LR was
        // saved to. Only stw/stwu invalidate slots today, so the reload is
        // credited with a return address the stack no longer holds.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10014u, // stw r31,0x14(r1)
            0xD8410010u, // stfd f2,0x10(r1)
            0x80010014u, // lwz r0,0x14(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void StoreMultipleOverSavedSlotInvalidatesStackTracking()
    {
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10008u, // stw r31,8(r1)
            0xBFC10008u, // stmw r30,8(r1)
            0x80010008u, // lwz r0,8(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void StackPointerUpdatePreservesAdjustedLrOffset()
    {
        var offsets = DiscoverOffsets(
            0x7C2802A6u, // mflr r1
            0xDC410004u, // stfdu f2,4(r1)
            0x7C2803A6u, // mtlr r1
            0x4E800020u);// blr

        Assert.Equal(new[] { 4 }, offsets);
    }

    [Fact]
    public void VolatileRegisterDoesNotSurviveHelperCall()
    {
        // r3 is caller-saved, so the callee is free to destroy the adjusted
        // return address this hook staged before the call.
        var offsets = DiscoverOffsets(
            0x7C6802A6u, // mflr r3
            0x38630014u, // addi r3,r3,20
            0x48000101u, // bl helper outside this function
            0x7C6803A6u, // mtlr r3
            0x4E800020u);// blr

        Assert.Empty(offsets);
    }

    [Fact]
    public void CtrDoesNotSurviveHelperCall()
    {
        // CTR is volatile across a call for the same reason.
        var offsets = DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x7FE903A6u, // mtctr r31
            0x48000101u, // bl helper outside this function
            0x4E800420u);// bctr

        Assert.Empty(offsets);
    }

    [Fact]
    public void MflrR1InvalidatesOldStackSlots()
    {
        // After mflr r1, 8(r1) refers to incoming LR + 8, not the old
        // stack slot. Its contents are unknown; do not invent a +20 return.
        Assert.Empty(DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10008u, // stw r31,8(r1)
            0x7C2802A6u, // mflr r1
            0x80010008u, // lwz r0,8(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u)); // blr
    }

    [Fact]
    public void AddiR1UpdatesLrRelativeOffset()
    {
        // Like StackPointerUpdatePreservesAdjustedLrOffset, r1 holds incoming
        // LR here. Updating r1 must update that relation as well as stack state.
        Assert.Equal(new[] { 4 }, DiscoverOffsets(
            0x7C2802A6u, // mflr r1
            0x38210004u, // addi r1,r1,4
            0x7C2803A6u, // mtlr r1
            0x4E800020u)); // blr
    }

    [Theory]
    [InlineData(0x38210004u, 4)] // addi r1,r1,4
    [InlineData(0x30210004u, 4)] // addic r1,r1,4
    [InlineData(0x94210004u, 4)] // stwu r1,4(r1)
    [InlineData(0xD4410004u, 4)] // stfsu f2,4(r1)
    [InlineData(0xDC410004u, 4)] // stfdu f2,4(r1)
    [InlineData(0x3821FFFCu, -4)] // addi r1,r1,-4
    public void StackPointerUpdatesPreserveLrRelation(uint update, int expectedOffset)
    {
        Assert.Equal(new[] { expectedOffset }, DiscoverOffsets(
            0x7C2802A6u, // mflr r1
            update,
            0x7C2803A6u, // mtlr r1
            0x4E800020u)); // blr
    }

    [Theory]
    [InlineData(0x7FE1FB78u)] // mr r1,r31
    [InlineData(0x383F0000u)] // addi r1,r31,0
    public void CopyingLrIntoR1PreservesReturnButInvalidatesOldStack(uint copy)
    {
        var prefix = new uint[]
        {
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10008u, // stw r31,8(r1)
            copy,
        };
        Assert.Equal(new[] { 20 }, DiscoverOffsets(
            prefix.Concat(new uint[] { 0x7C2803A6u, 0x4E800020u }).ToArray()));
        Assert.Empty(DiscoverOffsets(prefix.Concat(new uint[]
        {
            0x80010008u, // lwz r0,8(r1): no longer the old stack slot
            0x7C0803A6u, // mtlr r0
            0x4E800020u,
        }).ToArray()));
    }

    [Fact]
    public void StackPointerSelfMovePreservesSavedLr()
    {
        Assert.Equal(new[] { 20 }, DiscoverOffsets(
            0x7FE802A6u, // mflr r31
            0x3BFF0014u, // addi r31,r31,20
            0x93E10008u, // stw r31,8(r1)
            0x7C210B78u, // mr r1,r1
            0x80010008u, // lwz r0,8(r1)
            0x7C0803A6u, // mtlr r0
            0x4E800020u));
    }

    [Fact]
    public void IncompleteInstructionListDoesNotInventFallthroughAcrossGap()
    {
        // Defensive incomplete-input test, not a production disassembly trace:
        // the missing instruction could overwrite r31 or branch elsewhere.
        // Address sorting alone does not establish a fallthrough edge.
        var instructions = new[]
        {
            PpcDecoder.Decode(0x81800000u, 0x7FE802A6u), // mflr r31
            PpcDecoder.Decode(0x81800008u, 0x3BFF0014u), // addi r31,r31,20
            PpcDecoder.Decode(0x8180000Cu, 0x7FE803A6u), // mtlr r31
            PpcDecoder.Decode(0x81800010u, 0x4E800020u), // blr
        };

        Assert.Empty(ContinuationPlanner.DiscoverLrRelativeIndirectJumpOffsets(instructions));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_DetectsDirectMflrMtctrBctrAndLiftsToReturn()
    {
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x7D8903A6u, // +04: mtctr r12
            0x4E800420u);// +08: bctr

        var matches = ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u);
        Assert.Equal(new uint[] { 0x81800008u }, matches.ToArray());

        var lifted = new PpcLifter().Lift(instructions, functionEntryPoint: 0x81800000u);
        var bctrIr = lifted.Single(l => l.Origin.Address == 0x81800008u).Ir;
        Assert.Contains(bctrIr, ir => ir is IrReturn);
        Assert.DoesNotContain(bctrIr, ir => ir is IrIndirectJump);
    }

    [Fact]
    public void FindLrMatchingBctrReturns_DetectsAdjustedMflrMtlrMtctrBctrAndLiftsToReturn()
    {
        // Pattern used by Pulsar/MKWDX Kamek kmBranch hooks (e.g. rr_kamek_81801284):
        // mflr r12; addi r12, r12, 0xA4; mtlr r12; mtctr r12; bctr
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x398C00A4u, // +04: addi r12, r12, 0xA4
            0x7D8803A6u, // +08: mtlr r12
            0x7D8903A6u, // +0C: mtctr r12
            0x4E800420u);// +10: bctr

        var matches = ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u, allowAdjusted: true);
        Assert.Equal(new uint[] { 0x81800010u }, matches.ToArray());

        var lifted = new PpcLifter().Lift(instructions, functionEntryPoint: 0x81800000u, allowAdjustedReturns: true);
        var bctrIr = lifted.Single(l => l.Origin.Address == 0x81800010u).Ir;
        Assert.Contains(bctrIr, ir => ir is IrReturn);
        Assert.DoesNotContain(bctrIr, ir => ir is IrIndirectJump);

        // other callers would resume at the wrong place
        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_IgnoresAdjustedBctrWithoutMatchingMtlr()
    {
        // CTR is LR + 0x20, while LR remains LR + 0: CTR != LR so keep indirect jump.
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x398C0020u, // +04: addi r12, r12, 0x20
            0x7D8903A6u, // +08: mtctr r12
            0x4E800420u);// +0C: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));

        var lifted = new PpcLifter().Lift(instructions, functionEntryPoint: 0x81800000u);
        var bctrIr = lifted.Single(l => l.Origin.Address == 0x8180000Cu).Ir;
        Assert.Contains(bctrIr, ir => ir is IrIndirectJump);
        Assert.DoesNotContain(bctrIr, ir => ir is IrReturn);
    }

    [Fact]
    public void FindLrMatchingBctrReturns_IgnoresConstantAddressMtlrMtctrBctr()
    {
        // Trampoline loading a constant address into both LR and CTR is NOT an entry-LR return.
        var instructions = Disassemble(
            0x3C60801Au, // +00: lis r3, 0x801A
            0x6063B8C0u, // +04: ori r3, r3, 0xB8C0
            0x7C6803A6u, // +08: mtlr r3
            0x7C6903A6u, // +0C: mtctr r3
            0x4E800420u);// +10: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));

        var lifted = new PpcLifter().Lift(instructions, functionEntryPoint: 0x81800000u);
        var bctrIr = lifted.Single(l => l.Origin.Address == 0x81800010u).Ir;
        Assert.Contains(bctrIr, ir => ir is IrIndirectJump);
        Assert.DoesNotContain(bctrIr, ir => ir is IrReturn);
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsSharedBctrWhenAnyPathHasNonLrCtr()
    {
        // One arm puts entry LR into CTR, the other puts unknown r4 into CTR, joining at bctr.
        var instructions = Disassemble(
            0x2C030000u, // +00: cmpwi r3, 0
            0x41820010u, // +04: beq +0x14
            0x7D8802A6u, // +08: mflr r12
            0x7D8903A6u, // +0C: mtctr r12
            0x48000008u, // +10: b +0x18
            0x7C8903A6u, // +14: mtctr r4
            0x4E800420u);// +18: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsCtrDecrementBranchBeforeBctr()
    {
        // bdnz decrements CTR, so CTR no longer equals LR at the final bctr.
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x7D8903A6u, // +04: mtctr r12
            0x42000004u, // +08: bdnz +0x0C
            0x4E800420u);// +0C: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsOverlappingByteStoreBeforeStackReload()
    {
        // stb overwrites one byte of the saved LR word, so reloading it cannot preserve LR.
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x91810008u, // +04: stw r12, 8(r1)
            0x98610008u, // +08: stb r3, 8(r1)
            0x81810008u, // +0C: lwz r12, 8(r1)
            0x7D8903A6u, // +10: mtctr r12
            0x4E800420u);// +14: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsUpdateFormLoadModifyingLrBaseRegister()
    {
        // lwzu updates base register r12 to LR+4, so mtctr r12 no longer matches entry LR.
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x846C0004u, // +04: lwzu r3, 4(r12)
            0x7D8903A6u, // +08: mtctr r12
            0x4E800420u);// +0C: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Theory]
    [InlineData(0x7D4364AAu)] // lswi r10, r3, 12
    [InlineData(0x7D43242Au)] // lswx r10, r3, r4
    [InlineData(0xE42C0008u)] // psq_lu f1, 8(r12)
    [InlineData(0xF42C0008u)] // psq_stu f1, 8(r12)
    [InlineData(0x102C184Cu)] // psq_lux f1, r12, r3
    [InlineData(0x102C184Eu)] // psq_stux f1, r12, r3
    public void FindLrMatchingBctrReturns_RejectsImplicitWritesToTheLrCopy(uint clobber)
    {
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            clobber,     // +04: writes r12
            0x7D8903A6u, // +08: mtctr r12
            0x4E800420u);// +0C: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsSlotRewrittenThroughStackPointerAlias()
    {
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x7C2B0B78u, // +04: mr r11, r1
            0x91810008u, // +08: stw r12, 8(r1)
            0x906B0008u, // +0C: stw r3, 8(r11)
            0x81810008u, // +10: lwz r12, 8(r1)
            0x7D8903A6u, // +14: mtctr r12
            0x4E800420u);// +18: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_AcceptsLrRestoredFromTheFrame()
    {
        // lr and ctr both come from the same reload, so they match whatever the slot holds
        var instructions = Disassemble(
            0x7C0802A6u, // +00: mflr r0
            0x9421FFF0u, // +04: stwu r1, -16(r1)
            0x90010014u, // +08: stw r0, 20(r1)
            0x48000101u, // +0C: bl +0x100
            0x80010014u, // +10: lwz r0, 20(r1)
            0x7C0803A6u, // +14: mtlr r0
            0x38210010u, // +18: addi r1, r1, 16
            0x7D8802A6u, // +1C: mflr r12
            0x398C0008u, // +20: addi r12, r12, 8
            0x7D8803A6u, // +24: mtlr r12
            0x7D8903A6u, // +28: mtctr r12
            0x4E800420u);// +2C: bctr

        Assert.Equal(
            new uint[] { 0x8180002Cu },
            ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u, allowAdjusted: true).ToArray());
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsReloadShiftedOntoTheEntryLr()
    {
        var instructions = Disassemble(
            0x7D8802A6u, // +00: mflr r12
            0x91810008u, // +04: stw r12, 8(r1)
            0x81610008u, // +08: lwz r11, 8(r1)
            0x396B8000u, // +0C: addi r11, r11, -32768
            0x396B8000u, // +10: addi r11, r11, -32768
            0x396B8000u, // +14: addi r11, r11, -32768
            0x396B8000u, // +18: addi r11, r11, -32768
            0x396B8000u, // +1C: addi r11, r11, -32768
            0x396B8000u, // +20: addi r11, r11, -32768
            0x7D6903A6u, // +24: mtctr r11
            0x4E800420u);// +28: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u, allowAdjusted: true));
    }

    [Fact]
    public void FindLrMatchingBctrReturns_RejectsLinkedBranchIntoTheBctr()
    {
        var instructions = Disassemble(
            0x7FE802A6u, // +00: mflr r31
            0x4182000Du, // +04: beql +0x10
            0x7FE803A6u, // +08: mtlr r31
            0x7FE903A6u, // +0C: mtctr r31
            0x4E800420u);// +10: bctr

        Assert.Empty(ContinuationPlanner.FindLrMatchingBctrReturns(instructions, 0x81800000u));
    }

    private static uint AddiR31(int offset) => 0x3BFF0000u | (uint)(offset & 0xFFFF);

    private static IReadOnlyList<PpcInstruction> Disassemble(params uint[] words)
    {
        const uint entry = 0x81800000u;
        var memory = new byte[words.Length * 4];
        for (var i = 0; i < words.Length; i++)
        {
            BinaryPrimitives.WriteUInt32BigEndian(memory.AsSpan(i * 4, 4), words[i]);
        }

        var range = AddressRange.FromStartAndSize(entry, (uint)memory.Length);
        var image = new ProgramImage(memory, range, range, default, "lr-continuation-test", entry);
        using var disassembler = new PpcDisassembler();
        return disassembler.DisassembleFunction(
            image, entry, maxInstructions: words.Length + 1, maxBytes: memory.Length);
    }

    private static int[] DiscoverOffsets(params uint[] words)
    {
        var instructions = Disassemble(words);
        return ContinuationPlanner.DiscoverLrRelativeIndirectJumpOffsets(instructions)
            .Distinct().OrderBy(offset => offset).ToArray();
    }
}
