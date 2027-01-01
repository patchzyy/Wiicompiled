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

            var missing = RuntimeConfigGenerator.WriteGuestSymbols(output, index, map);
            Assert.Equal(new[] { "OS::Missing", "OS::Other" }, missing);
            var text = File.ReadAllText(output);
            Assert.Contains("GUEST_SYMBOL(OS::Data, 0x80003000u)", text);
            Assert.Contains("GUEST_SYMBOL(OS::Run, 0x80001000u)", text);
            Assert.Contains("GUEST_SYMBOL_COPY(OS::Run, 0x80002000u)", text);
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

    [Fact]
    public void DataSectionGeneratorEmbedsDolAndRelSections()
    {
        var dol = SyntheticDolFactory.Create(
            0x80004000,
            bssAddress: 0x80009000,
            bssSize: 0x40,
            sections:
            [
                SyntheticDolFactory.Text(0, 0x80004000, 0x60000000),
                SyntheticDolFactory.Data(5, 0x80008000, 0xAA, 0xBB, 0xCC)
            ]);

        var rels = RelLinker.Link(
        [
            (SyntheticRelFactory.Load(3, [0x4E800020], [0], bssSize: 0x20, name: "d-module"), 0x80510000),
            (SyntheticRelFactory.Load(4, [0x4E800020], [0], name: "D-module"), null)
        ]);
        var tempDir = Path.Combine(Path.GetTempPath(), "mkw_data_section_tests");
        Directory.CreateDirectory(tempDir);
        var output = Path.Combine(tempDir, "data_sections_init_test.cpp");

        DataSectionGenerator.Generate(dol, rels, output);
        var text = File.ReadAllText(output);

        Assert.Contains("kData__data", text);
        Assert.Contains("kData_d_module", text);
        Assert.Contains("InitializeDataSections", text);
        Assert.Contains("g_dataInitialized", text);
        Assert.Contains("0x80008000", text);
        Assert.Contains("0x80510000", text);

        var modules = File.ReadAllText(Path.Combine(tempDir, "rel_modules.inc"));
        Assert.Contains("REL_MODULE(3u, 0x80510000u, 0x805100A0u, 0x805100C0u, kData_d_module)", modules);
        Assert.Contains("REL_MODULE(4u, 0x81A00000u, 0x81A000A0u, 0x81A000A0u, kData_D_module_4)", modules);
    }

    [Fact]
    public void DataSectionGeneratorDoesNotEmitRuntimeBssClearAfterInitializedSections()
    {
        var dol = SyntheticDolFactory.Create(
            0x80004000,
            bssAddress: 0x80008000,
            bssSize: 0x100,
            sections:
            [
                SyntheticDolFactory.Data(5, 0x80008020, 0x41, 0x20, 0x00, 0x00)
            ]);

        var tempDir = Path.Combine(Path.GetTempPath(), "mkw_data_section_bss_overlap_tests");
        Directory.CreateDirectory(tempDir);
        var output = Path.Combine(tempDir, "data_sections_init_overlap_test.cpp");

        DataSectionGenerator.Generate(dol, rels: [], output);
        var text = File.ReadAllText(output);

        Assert.Contains("0x80008020", text);
        Assert.Contains("BSS section @ 0x80008000 (256 bytes) - memory already zero-initialized", text);
        Assert.DoesNotContain("std::memset", text);
    }

    [Fact]
    public void DataSectionGeneratorCanWriteStagedBlobsWithFinalIncbinReferences()
    {
        var dol = SyntheticDolFactory.Create(
            0x80004000,
            sections:
            [
                SyntheticDolFactory.Data(5, 0x80008000, 0xAA, 0xBB, 0xCC)
            ]);
        var tempDir = Path.Combine(Path.GetTempPath(), $"mkw_data_section_staging_{Guid.NewGuid():N}");
        try
        {
            var stagedDirectory = Path.Combine(tempDir, "staging");
            var finalBlobDirectory = Path.Combine(tempDir, "published", "data_sections_init_blobs");
            var output = Path.Combine(stagedDirectory, "data_sections_init.cpp");

            DataSectionGenerator.Generate(
                dol,
                rels: [],
                output,
                blobReferenceDirectory: finalBlobDirectory);

            var assembly = File.ReadAllText(Path.Combine(stagedDirectory, "data_sections_init_blobs.S"));
            var expectedReference = Path.GetFullPath(Path.Combine(finalBlobDirectory, "_data.bin")).Replace('\\', '/');
            Assert.Contains($".incbin \"{expectedReference}\"", assembly, StringComparison.Ordinal);
            Assert.True(File.Exists(Path.Combine(stagedDirectory, "data_sections_init_blobs", "_data.bin")));
            Assert.False(File.Exists(Path.Combine(finalBlobDirectory, "_data.bin")));
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }

    [Fact]
    public void DataSectionGeneratorChangesAssemblyWhenSameSizeBlobContentChanges()
    {
        var tempDir = Path.Combine(Path.GetTempPath(), $"mkw_data_section_hash_{Guid.NewGuid():N}");
        try
        {
            var output = Path.Combine(tempDir, "data_sections_init.cpp");
            var first = SyntheticDolFactory.Create(
                0x80004000,
                sections: [SyntheticDolFactory.Data(5, 0x80008000, 1, 2, 3, 4)]);
            DataSectionGenerator.Generate(first, rels: [], output);
            var assemblyPath = Path.Combine(tempDir, "data_sections_init_blobs.S");
            var before = File.ReadAllText(assemblyPath);

            var second = SyntheticDolFactory.Create(
                0x80004000,
                sections: [SyntheticDolFactory.Data(5, 0x80008000, 1, 2, 3, 5)]);
            DataSectionGenerator.Generate(second, rels: [], output);
            var after = File.ReadAllText(assemblyPath);

            Assert.NotEqual(before, after);
            Assert.Contains("sha256=", after, StringComparison.Ordinal);
        }
        finally
        {
            if (Directory.Exists(tempDir))
            {
                Directory.Delete(tempDir, recursive: true);
            }
        }
    }
}
