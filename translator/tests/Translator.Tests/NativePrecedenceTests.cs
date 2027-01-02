using Translator.Core;
using Translator.Core.Loading;
using Translator.Core.Mods.Packs;
using Xunit;

namespace Translator.Tests;

public sealed class NativePrecedenceTests
{
    private const uint Main = 0x80004000, Native = 0x80004010, Helper = 0x80004020, Other = 0x80004030;
    private const string Game = "games/TES/native.cpp", Os = "hle/os/native.cpp";

    private static NativePrecedenceResult Resolve(uint patch, uint value, string source = Game, string name = "Native",
        NativeModOverlay overlay = NativeModOverlay.Unspecified, bool official = false, uint pointer = 0, bool helperHasCaller = false,
        params PackMemory[] more)
    {
        var dol = SyntheticDolFactory.Create(Main, sections:
        [
            SyntheticDolFactory.Text(0, Main,
                // calls the native and the other one
                0x48000011, 0x4800002D, 0x4E800020, 0,
                // the native calls the helper
                0x7C0802A6, 0x38600001, 0x48000009, 0x4E800020,
                0x38600002, 0x4E800020, 0, 0,
                helperHasCaller ? 0x4BFFFFF1u : 0x38600003, 0x4E800020),
            SyntheticDolFactory.Data(1, 0x80006000, PackFixture.Words(pointer))
        ]);
        var patched = StartupPatches.Apply(dol, [PackMemory.Create(PackMemory.Write, patch, PackFixture.Words(value), [], 1), .. more]);
        var changes = new CodeChanges();
        changes.AddProgram(dol, patched.Dol);
        var natives = new RuntimeNativeIndex(
            [new RuntimeNativeRegistration(name, "Symbol", source, false, true, overlay, Native)], [], [], [name]);
        var map = FunctionMap.Parse([$"{Main:X8} main", $"{Native:X8} {name}", $"{Helper:X8} helper", $"{Other:X8} other"], "test-map");
        return new NativePrecedence(natives, new ProgramImageBuilder().Build(patched.Dol), map, Main,
            patched.Dol.ExecutableSections.Select(section => section.Range).ToArray(), patched.AddedCode, changes).Resolve(official);
    }

    [Fact]
    public void ANativeStepsBackForAPatchInItsFunction()
    {
        Assert.Equal([Native], Resolve(Native + 4, 0x38600005).Disabled);
        Assert.Empty(Resolve(Other, 0x38600005).Disabled);
        Assert.Equal([Native], Resolve(Native + 4, 0x38600005, overlay: NativeModOverlay.Replacement).Disabled);
    }

    [Fact]
    public void AWrapperStaysBecauseItRunsThePatchedFunction()
    {
        var result = Resolve(Native + 4, 0x38600005, Os, overlay: NativeModOverlay.Wrapper);
        Assert.Empty(result.Disabled);
        Assert.Empty(result.Notes);
        Assert.Empty(Resolve(Helper, 0x38600005, Os, overlay: NativeModOverlay.Wrapper).Disabled);
    }

    [Fact]
    public void AFunctionThatNeedsTheConsoleCantTakeTheNativesPlace()
    {
        var refused = Assert.Throws<PackException>(() => Resolve(Native + 4, 0x38600005, Os, "OSSomething"));
        Assert.Contains("OSSomething (0x80004010)", refused.Message);
        Assert.Equal([Native], Resolve(Native + 4, 0x38600005, Os, "OSReport").Disabled);
        // nothing of the original is left
        Assert.Equal([Native], Resolve(Native, 0x4E800020, Os, "OSSomething").Disabled);
    }

    [Fact]
    public void NativesWrittenForAPackKeepTheirFunction()
    {
        var result = Resolve(Native + 4, 0x38600005, Os, official: true);
        Assert.Empty(result.Disabled);
        Assert.Single(result.Notes);
        Assert.Empty(Resolve(Native + 4, 0x38600005, Os, overlay: NativeModOverlay.Replacement, official: true).Notes);
    }

    [Fact]
    public void APatchThatOnlyANativesFunctionReachesIsNotLost()
    {
        Assert.Contains("helper (0x80004020)", Assert.Throws<PackException>(() => Resolve(Helper, 0x38600005)).Message);
        Assert.Single(Resolve(Helper, 0x38600005, official: true).Notes);

        // the game gets there on another way, or the native steps back for its own patch
        Assert.Empty(Resolve(Helper, 0x38600005, pointer: Helper).Disabled);
        Assert.Empty(Resolve(Helper, 0x38600005, helperHasCaller: true).Disabled);
        Assert.Equal([Native], Resolve(Helper, 0x38600005,
            more: PackMemory.Create(PackMemory.Write, Native + 4, PackFixture.Words(0x38600005), [], 1)).Disabled);
    }

    /// <param name="native">The words from <see cref="Native"/> on. The program calls it with its first one.</param>
    private static NativePrecedenceResult ResolveIn(uint[] native, uint patch, uint value, string source = Game,
        uint afterCall = 0x4E800020, uint[]? data = null, params uint[] unnamed)
    {
        var dol = SyntheticDolFactory.Create(Main, sections:
        [
            SyntheticDolFactory.Text(0, Main, [0x48000011, afterCall, 0, 0, .. native]),
            SyntheticDolFactory.Data(1, 0x80006000, PackFixture.Words(data ?? [0]))
        ]);
        var patched = StartupPatches.Apply(dol, [PackMemory.Create(PackMemory.Write, patch, PackFixture.Words(value), [], 1)]);
        var changes = new CodeChanges();
        changes.AddProgram(dol, patched.Dol);
        var natives = new RuntimeNativeIndex(
            [new RuntimeNativeRegistration("Native", "Symbol", source, false, true, NativeModOverlay.Unspecified, Native)], [], [], ["Native"]);
        var map = FunctionMap.Parse([$"{Main:X8} main", $"{Native:X8} Native", .. unnamed.Select(address => $"{address:X8} 0x{address:X8}")], "test-map");
        return new NativePrecedence(natives, new ProgramImageBuilder().Build(patched.Dol), map, Main,
            patched.Dol.ExecutableSections.Select(section => section.Range).ToArray(), patched.AddedCode, changes).Resolve(official: false);
    }

    [Theory]
    [InlineData(false)]
    // the table points at them, so an automatic map has them as functions
    [InlineData(true)]
    public void ACaseOfASwitchThatCantBeFollowedStillBelongsToTheNative(bool inMap)
    {
        // nothing says where the table is or how long it is
        uint[] native = [0x7C04002E, .. Enumerable.Repeat(0x60000000u, 9), 0x7C0903A6, 0x4E800420,
            0x38600001, 0x4E800020, 0x38600002, 0x4E800020];
        const uint first = Native + 12 * 4, second = Native + 14 * 4;
        uint[] cases = inMap ? [first, second] : [];
        foreach (var patch in new[] { first, second })
        {
            Assert.Equal([Native], ResolveIn(native, patch, 0x38600005, unnamed: cases).Disabled);
            Assert.Contains("Native (0x80004010)",
                Assert.Throws<PackException>(() => ResolveIn(native, patch, 0x38600005, Os, unnamed: cases)).Message);
        }
    }

    [Fact]
    public void APatchInACaseOrInTheTableOfASwitchReachesTheNative()
    {
        // cmplwi r3,1; bgt end; lis, addi, rlwinm, lwzx, mtctr, bctr; two cases; end
        uint[] native = [0x28030001, 0x4181002C, 0x3C808000, 0x38846000, 0x5460103A, 0x7C04002E, 0x7C0903A6, 0x4E800420,
            0x38600001, 0x4E800020, 0x38600002, 0x4E800020, 0x38600000, 0x4E800020];
        const uint first = Native + 8 * 4, second = Native + 10 * 4, end = Native + 12 * 4;
        NativePrecedenceResult Patch(uint address, uint value, string source = Game) =>
            ResolveIn(native, address, value, source, data: [first, second], unnamed: [first, second]);

        Assert.Equal([Native], Patch(second, 0x38600005).Disabled);
        Assert.Throws<PackException>(() => Patch(second, 0x38600005, Os));
        Assert.Equal([Native], Patch(0x80006004, end).Disabled);
    }

    [Fact]
    public void AFunctionBehindTheNativesIsOnlyItsOwnWhenTheGameJumpsThere()
    {
        // the map has neither of the two
        uint[] native = [0x38600001, 0x4E800020, 0, 0, 0x38600002, 0x4E800020];
        const uint behind = Native + 4 * 4;
        var result = ResolveIn(native, behind, 0x38600005, Os, afterCall: 0x4800001C);
        Assert.Empty(result.Disabled);
        Assert.Empty(result.Notes);
        Assert.Empty(ResolveIn(native, behind, 0x38600005, Os, data: [behind]).Disabled);

        Assert.Throws<PackException>(() => ResolveIn(native, behind, 0x38600005, Os));
        Assert.Equal([Native], ResolveIn(native, behind, 0x38600005).Disabled);
    }
}
