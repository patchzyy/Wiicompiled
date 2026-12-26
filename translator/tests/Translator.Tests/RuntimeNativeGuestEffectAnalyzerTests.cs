using System;
using System.IO;
using Translator.Core.Analysis;
using Xunit;

namespace Translator.Tests;

public sealed class RuntimeNativeGuestEffectAnalyzerTests
{
    [Fact]
    public void TypedStubDerivesArgumentsAndReturnWithoutContextFence()
    {
        using var fixture = new SourceFixture("""
            extern "C" uint32_t Plain(uint32_t first, float second) { return first; }
            PPC_NATIVE_OVERRIDE(Test::Plain, Plain, uint32_t, (uint32_t first, float second), (first, second));
            """);

        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeDirectory(fixture.Directory);
        var contract = effects["Test::Plain"].Contract;
        Assert.Equal(1u << 3, contract.GprReadBeforeWriteMask);
        Assert.Equal(1u << 1, contract.FprReadBeforeWriteMask);
        Assert.Equal(1u << 3, contract.GprPossibleWriteMask);
        Assert.False(contract.HasFullSynchronizationFence);
        Assert.False(contract.HasNativeGprSignature);
        Assert.True(effects["Test::Plain"].IsPrecise);
    }

    [Fact]
    public void OnlyUnambiguousTypedGprSignaturesCanPassResidentArguments()
    {
        using var fixture = new SourceFixture("""
            extern "C" int32_t Restore(int32_t level) { return level; }
            PPC_NATIVE_OVERRIDE(OS::Restore, Restore, int32_t, (int32_t level), (level));
            extern "C" void Set(uint32_t x, uint32_t y) {}
            PPC_NATIVE_OVERRIDE_VOID(OS::Set, Set, (uint32_t x, uint32_t y), (x, y));
            PPC_NATIVE_OVERRIDE_VOID(OS::Conflict, Set, (uint32_t x, uint32_t y), (x, y));
            PPC_NATIVE_OVERRIDE(OS::Conflict, Restore, int32_t, (int32_t level), (level));
            """);

        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeDirectory(fixture.Directory);
        Assert.True(effects["OS::Restore"].Contract.HasNativeGprSignature);
        Assert.True(effects["OS::Set"].Contract.HasNativeGprSignature);
        Assert.False(effects["OS::Conflict"].Contract.HasNativeGprSignature);
    }

    [Fact]
    public void DirectContextNativeDerivesConstantRegisterReadsAndWrites()
    {
        using var fixture = new SourceFixture("""
            extern "C" void Matrix(CpuContext* ctx) {
                const auto a = ctx->gpr[3];
                const auto b = ctx->gpr[4];
                ctx->gpr[6] = a + b;
            }
            REGISTER_NATIVE_FUNCTION(Test::Matrix, Matrix);
            """);

        var contract = RuntimeNativeGuestEffectAnalyzer.AnalyzeDirectory(fixture.Directory)["Test::Matrix"].Contract;
        Assert.Equal((1u << 3) | (1u << 4), contract.GprReadBeforeWriteMask);
        Assert.Equal(1u << 6, contract.GprPossibleWriteMask);
        Assert.False(contract.HasFullSynchronizationFence);
        Assert.False(contract.HasNativeGprSignature);
    }

    [Fact]
    public void EscapedContextAndSchedulerCallsRemainExplicitFullBoundaries()
    {
        using var fixture = new SourceFixture("""
            extern "C" void Sleep(CpuContext* ctx) {
                Fiber::YieldToScheduler(ctx);
            }
            REGISTER_NATIVE_FUNCTION(OS::Sleep, Sleep);
            """);

        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeDirectory(fixture.Directory);
        var contract = effects["OS::Sleep"].Contract;
        Assert.True(contract.HasFullSynchronizationFence);
        Assert.True((contract.BoundaryFlags & GuestCallBoundaryFlags.CanSuspend) != 0);
        Assert.False(effects["OS::Sleep"].IsPrecise);
    }

    [Fact]
    public void TypedStubReachingForAmbientContextIsAFullFence()
    {
        // the host signature only returns r3, but the body also publishes r4
        using var fixture = new SourceFixture("""
            extern "C" uint32_t GetSystemTime(uint32_t low, uint32_t high) {
                const uint64_t now = ReadSystemTime();
                if (CpuContext* ctx = CurrentCpuContext()) {
                    ctx->gpr[3] = static_cast<uint32_t>(now >> 32);
                    ctx->gpr[4] = static_cast<uint32_t>(now);
                }
                return static_cast<uint32_t>(now >> 32);
            }
            PPC_NATIVE_OVERRIDE(OS::GetSystemTime, GetSystemTime, uint32_t, (uint32_t low, uint32_t high), (low, high));
            """);

        var effects = RuntimeNativeGuestEffectAnalyzer.AnalyzeDirectory(fixture.Directory);
        var contract = effects["OS::GetSystemTime"].Contract;
        Assert.True(contract.HasFullSynchronizationFence);
        Assert.Equal(uint.MaxValue, contract.GprPossibleWriteMask);
        Assert.False(effects["OS::GetSystemTime"].IsPrecise);
    }

    private sealed class SourceFixture : IDisposable
    {
        public SourceFixture(string source)
        {
            Directory = Path.Combine(Path.GetTempPath(), $"mkw-native-effects-{Guid.NewGuid():N}");
            System.IO.Directory.CreateDirectory(Directory);
            File.WriteAllText(Path.Combine(Directory, "fixture.cpp"), source);
        }

        public string Directory { get; }

        public void Dispose() => System.IO.Directory.Delete(Directory, recursive: true);
    }
}
