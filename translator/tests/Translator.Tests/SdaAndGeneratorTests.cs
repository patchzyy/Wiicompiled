using System;
using System.IO;
using Translator.Core;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Translator.Core.Parsing.Dol;
using Translator.Core.Parsing.Rel;
using Xunit;

namespace Translator.Tests;

public class SdaAndGeneratorTests
{
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void ReadsBootRegistersAtEntryOrInACalledInitializer(bool inCallee)
    {
        const uint start = 0x80006000;
        uint[] words =
        [
            0x3C208040, 0x60211234, // lis r1,0x8040; ori r1,r1,0x1234
            0x3C408039, 0x3842E9C8, // lis r2,0x8039; addi r2,r2,-0x1638
            0x3DA08038, 0x61ADF780, // lis r13,0x8038; ori r13,r13,0xf780
            0x4E800020
        ];
        const uint caller = start + 0x20;
        var dol = SyntheticDolFactory.Create(inCallee ? caller : start, sections:
        [
            SyntheticDolFactory.Text(0, start, words),
            SyntheticDolFactory.Text(1, caller, 0x4BFFFFE1, 0x4E800020) // bl -0x20; blr
        ]);

        Assert.Equal(new BootRegisters(0x80401234, 0x8038F780, 0x8038E9C8), BootRegisters.Read(dol));
    }

    [Theory]
    [InlineData(0x9421FFC8u)] // stwu r1,-56(r1)
    [InlineData(0x9401FFC8u)] // stwu r0,-56(r1)
    public void KeepsTheStackTopWhenTheFirstFrameComesBeforeTheDataBases(uint firstFrame)
    {
        const uint entry = 0x80006000;
        var dol = SyntheticDolFactory.Create(entry, sections:
        [
            SyntheticDolFactory.Text(0, entry,
                0x3C208040, 0x60211234, 0x38000000, 0x90010000, firstFrame,
                0x3C408039, 0x3842E9C8, 0x3DA08038, 0x61ADF780, 0x4E800020)
        ]);

        Assert.Equal(new BootRegisters(0x80401234, 0x8038F780, 0x8038E9C8), BootRegisters.Read(dol));
    }

    [Fact]
    public void RejectsIncompleteBootRegisters()
    {
        const uint entry = 0x80006000;
        var dol = SyntheticDolFactory.Create(entry, sections:
        [
            SyntheticDolFactory.Text(0, entry, 0x3C208040, 0x3C408039, 0x4E800020, 0x3DA08038)
        ]);

        Assert.Throws<InvalidDataException>(() => BootRegisters.Read(dol));
    }

    [Fact]
    public void RuntimeConfigGeneratorWritesBootConstantsOnlyWhenChanged()
    {
        var root = Directory.CreateTempSubdirectory();
        try
        {
            var output = Path.Combine(root.FullName, "RuntimeConfig.h");
            var registers = new BootRegisters(0x80401234, 0x8038F780, 0x8038E9C8);
            RuntimeConfigGenerator.WriteConfigHeader(output, "TEST01", 0x80006000, registers);
            var text = File.ReadAllText(output);

            Assert.Contains("GAME_ID[] = \"TEST01\";", text);
            Assert.Contains("ENTRY_POINT = 0x80006000u;", text);
            Assert.Contains("STACK_TOP = 0x80401234u;", text);
            Assert.Contains("SDA_BASE = 0x8038F780u;", text);
            Assert.Contains("SDA2_BASE = 0x8038E9C8u;", text);

            var sentinel = new DateTime(2001, 1, 1, 0, 0, 0, DateTimeKind.Utc);
            File.SetLastWriteTimeUtc(output, sentinel);
            RuntimeConfigGenerator.WriteConfigHeader(output, "TEST01", 0x80006000, registers);
            Assert.Equal(sentinel, File.GetLastWriteTimeUtc(output));
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Theory]
    [InlineData("NANDOpenAsync", false)]
    [InlineData("nandSafeOpenAsync", false)]
    [InlineData("NANDPrivateSafeOpenAsync", true)]
    [InlineData("NANDSafeOpen", true)]
    public void SafeCloseUsesTheSameSaveProtocolAsOpen(string open, bool native)
    {
        var root = Directory.CreateTempSubdirectory();
        try
        {
            File.WriteAllText(Path.Combine(root.FullName, "fixture.cpp"), """
                REGISTER_NATIVE_FUNCTION(NANDSafeCloseAsync, CloseAsync);
                REGISTER_NATIVE_FUNCTION(NANDSafeClose, Close);
                REGISTER_NATIVE_FUNCTION(NANDCloseAsync, PlainClose);
                REGISTER_NATIVE_FUNCTION(NANDPrivateSafeOpenAsync, PrivateOpen);
                REGISTER_NATIVE_FUNCTION(NANDSafeOpen, SafeOpen);
                """);
            var index = RuntimeNativeIndexBuilder.Build(root.FullName);
            var map = FunctionMap.Parse([$"80001000 {open}", "80002000 NANDSafeCloseAsync",
                "80003000 NANDSafeClose", "80004000 NANDCloseAsync"], "test-map");
            var registrations = index.Bind(map).Registrations;
            var output = Path.Combine(root.FullName, "guest_symbols.inc");
            RuntimeConfigGenerator.WriteGuestSymbols(output, index, map);
            var text = File.ReadAllText(output);
            foreach (var address in new uint[] { 0x80002000, 0x80003000 })
            {
                Assert.Equal(native, registrations.Any(r => r.Address == address));
                Assert.Equal(native, text.Contains($"0x{address:X8}u"));
            }
            if (open == "NANDSafeOpen")
            {
                var mixed = FunctionMap.Parse(["80001000 NANDSafeOpen", "80002000 NANDSafeCloseAsync",
                    "80003000 NANDSafeClose", "80005000 nandSafeOpenAsync"], "mixed-map");
                var bindings = index.Bind(mixed).Registrations;
                Assert.DoesNotContain(bindings, r => r.Address == 0x80002000);
                Assert.Contains(bindings, r => r.Address == 0x80003000);
            }
            Assert.Contains(registrations, r => r.Address == 0x80004000);
            Assert.Contains("GUEST_SYMBOL(NANDCloseAsync, 0x80004000u)", text);
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Fact]
    public void WriteGuestSymbolsIncludesKnownDataHookCopiesAndDistinctMissingAddresses()
    {
        var root = Directory.CreateTempSubdirectory();
        try
        {
            File.WriteAllText(Path.Combine(root.FullName, "fixture.cpp"), """
                REGISTER_NATIVE_FUNCTION(OS::Run, Run);
                auto data = GUEST_ADDRESS(OS::Data);
                auto missing = GUEST_ADDRESS(OS::Missing);
                void Call(CpuContext* ctx) { GUEST_FUNC(OS::Other)(ctx); }
                """);
            var index = RuntimeNativeIndexBuilder.Build(root.FullName);
            var map = FunctionMap.Parse(
                ["80002000 OS::Run", "80001000 OS::Run", "80003000 OS::Data"], "test-map");
            var output = Path.Combine(root.FullName, "guest_symbols.inc");

            var bindings = RuntimeConfigGenerator.WriteGuestSymbols(output, index, map);
            Assert.Equal([("OS::Missing", 0xF0000000u), ("OS::Other", 0xF0010000u)], bindings.Missing);
            Assert.Equal([("OS::Run", 0x80002000u)], bindings.Copies);
            var text = File.ReadAllText(output);
            Assert.Contains("GUEST_SYMBOL(OS::Data, 0x80003000u)", text);
            Assert.Contains("GUEST_SYMBOL(OS::Run, 0x80001000u)", text);
            Assert.Contains("GUEST_SYMBOL(OS::Missing, 0xF0000000u)", text);
            Assert.Contains("GUEST_SYMBOL(OS::Other, 0xF0010000u)", text);
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Fact]
    public void TranslatedGuestSymbolsOnlyFollowTheNamesInTheGuestAbiHeaders()
    {
        var root = Directory.CreateTempSubdirectory();
        try
        {
            var sources = Path.Combine(root.FullName, "src");
            var headers = Path.Combine(root.FullName, "include", "guest_abi");
            Directory.CreateDirectory(sources);
            Directory.CreateDirectory(headers);
            File.WriteAllText(Path.Combine(headers, "native_cpu_calls.inc"), "MKW_KNOWN_RAW_NATIVE(GX::Begin, Begin);\n");
            File.WriteAllText(Path.Combine(headers, "dispatch.h"),
                "auto a = GUEST_ADDRESS(OS::Missing); auto b = GUEST_ADDRESS(OS::Other); auto c = GUEST_ADDRESS(OS::Missing);\n");
            var runtime = Path.Combine(sources, "fixture.cpp");
            File.WriteAllText(runtime, "REGISTER_NATIVE_FUNCTION(GX::Begin, Begin);\n");
            var map = FunctionMap.Parse(["80001000 GX::Begin", "80002000 GX::Begin", "80003000 OS::Data"], "test-map");
            var output = Path.Combine(root.FullName, "guest_symbols_translated.inc");
            void Write() => RuntimeConfigGenerator.WriteTranslatedGuestSymbols(
                output, RuntimeNativeIndexBuilder.Build(sources).WithNativeCallCatalog(sources), map);

            Write();
            const string expected = "// generated by the translator from the game's MAP.txt\n" +
                "GUEST_SYMBOL(GX::Begin, 0x80001000u)\n" +
                "GUEST_SYMBOL(OS::Missing, 0xF0000000u)\n" +
                "GUEST_SYMBOL(OS::Other, 0xF0010000u)\n";
            Assert.Equal(expected, File.ReadAllText(output));

            // both a bound name and one that takes the first placeholder in the runtime's own file
            File.AppendAllText(runtime, "auto d = GUEST_ADDRESS(OS::Data); auto e = GUEST_ADDRESS(AA::Missing);\n");
            File.SetLastWriteTimeUtc(output, DateTime.UnixEpoch);
            Write();
            Assert.Equal(expected, File.ReadAllText(output));
            Assert.Equal(DateTime.UnixEpoch, File.GetLastWriteTimeUtc(output));
        }
        finally
        {
            root.Delete(recursive: true);
        }
    }

    [Fact]
    public void WriteGuestSymbolsRejectsAmbiguousData()
    {
        var index = new RuntimeNativeIndex([], [], [], ["OS::Data"]);
        var map = FunctionMap.Parse(["80001000 OS::Data", "80002000 OS::Data"], "test-map");
        var output = Path.Combine(Path.GetTempPath(), "mkw_runtime_config_tests", "guest_symbols.inc");
        var error = Assert.Throws<InvalidDataException>(() => RuntimeConfigGenerator.WriteGuestSymbols(output, index, map));
        Assert.Contains("OS::Data", error.Message);
        Assert.Contains("0x80001000", error.Message);
        Assert.Contains("0x80002000", error.Message);
    }
}
