using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using Translator.Core;
using Translator.Core.Analysis.Representation;
using Translator.Core.Analysis.Ssa;
using Translator.Core.Build;
using Translator.Core.CodeGen;
using Translator.Core.Ir;
using Translator.Core.Loading;
using Translator.Core.Mods;
using Translator.Core.Representation;
using Xunit;

namespace Translator.Tests;

/// <summary>
/// Every translated body is defined under MKW_TRANSLATED_BODY (System V on Windows x64) and
/// entered from Win64 through MKW_TRANSLATED_ENTRY. Direct calls and the generated indirect table
/// bind the body; everything else keeps the public Win64 symbol.
/// </summary>
public class TranslatedBodyAbiTests
{
    private static string Emit(IrFunction function, bool emitModRegistration = false) =>
        new CxxLinearCodeGenerator().Emit(
            0x80001000u,
            new SsaTransformer().Convert(function),
            new FunctionAbiClassification(function.Name, ValueRepresentation.Void),
            new RepresentationEnvironment(new Dictionary<string, ValueRepresentation>()),
            emitModRegistration: emitModRegistration);

    private static IrFunction DirectCaller(string name) => new(name, "entry", new[]
    {
        new IrBasicBlock("entry", new IrInstruction[]
        {
            new IrCall(string.Empty, "0x80002000", Array.Empty<IrValue>()),
            new IrReturn(null)
        })
    });

    [Fact]
    public void BodyIsDefinedUnderTheBodyNameAfterItsPublicEntry()
    {
        var code = Emit(DirectCaller("named_body"));

        var entry = code.IndexOf("MKW_TRANSLATED_ENTRY(named_body)\n", StringComparison.Ordinal) is var lf and >= 0
            ? lf
            : code.IndexOf("MKW_TRANSLATED_ENTRY(named_body)\r\n", StringComparison.Ordinal);
        var body = code.IndexOf(
            "extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(named_body)(CpuContext* MKW_RESTRICT ctx)",
            StringComparison.Ordinal);
        Assert.True(entry >= 0, code);
        // The public entry comes first so a host address inside the body resolves to this
        // function's registered entry point, not the previous function's.
        Assert.True(body > entry, code);
        Assert.Equal(1, Count(code, "MKW_TRANSLATED_ENTRY("));
        Assert.DoesNotContain("extern \"C\" void named_body(", code, StringComparison.Ordinal);
        // The direct call stays a target the shard emitter binds per profile.
        Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", code, StringComparison.Ordinal);
    }

    [Fact]
    public void AddressAliasStaysAWin64PublicSymbolThatCallsThePublicName()
    {
        var code = Emit(DirectCaller("named_body"));

        Assert.Contains("extern \"C\" void func_80001000(CpuContext* MKW_RESTRICT ctx)", code, StringComparison.Ordinal);
        Assert.Contains("    named_body(ctx);", code, StringComparison.Ordinal);
        Assert.DoesNotContain("MKW_TRANSLATED_BODY(func_80001000)", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ModTranslationAlsoGetsABodyAndAPublicEntry()
    {
        var code = Emit(DirectCaller("rr_80001000"), emitModRegistration: true);

        Assert.Contains("MKW_TRANSLATED_ENTRY(rr_80001000)", code, StringComparison.Ordinal);
        Assert.Contains(
            "extern \"C\" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(rr_80001000)(CpuContext* MKW_RESTRICT ctx)",
            code,
            StringComparison.Ordinal);
        Assert.Contains("RECOMP_REGISTRATION mod 0x80001000 rr_80001000", code, StringComparison.Ordinal);
    }

    [Fact]
    public void ShardsBindTranslatedBodiesAndKeepPublicSymbolsForEverythingElse()
    {
        var root = Path.Combine(Path.GetTempPath(), $"translator-body-abi-{Guid.NewGuid():N}");
        var functions = Path.Combine(root, "functions");
        var native = Path.Combine(root, "runtime", "src");
        var mod = Path.Combine(root, "mod", "cpp");
        var output = Path.Combine(root, "out");
        Directory.CreateDirectory(functions);
        Directory.CreateDirectory(native);
        Directory.CreateDirectory(mod);
        try
        {
            const string caller = """
                #include "guest_abi/guest_abi.h"
                MKW_TRANSLATED_ENTRY(func_80001000)
                extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80001000)(CpuContext* MKW_RESTRICT ctx) {
                    InvokeDirectCpu<0x80002000u>(ctx);
                    InvokeDirectCpu<0x80003000u>(ctx);
                    InvokeDirectCpu<0x80005000u>(ctx);
                }
                // RECOMP_REGISTRATION base 0x80001000 func_80001000 preserves=true fpr_mask=0x00000000
                """;
            const string target = """
                #include "guest_abi/guest_abi.h"
                MKW_TRANSLATED_ENTRY(func_80002000)
                extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80002000)(CpuContext* MKW_RESTRICT ctx) {}
                // RECOMP_REGISTRATION base 0x80002000 func_80002000 preserves=true fpr_mask=0x00000000
                """;
            const string runtimeOverridden = """
                #include "guest_abi/guest_abi.h"
                MKW_TRANSLATED_ENTRY(func_80003000)
                extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80003000)(CpuContext* MKW_RESTRICT ctx) {}
                // RECOMP_REGISTRATION base 0x80003000 func_80003000 preserves=true fpr_mask=0x00000000
                """;
            // A source from before translated bodies existed keeps its public symbol.
            const string legacyTarget = """
                #include "guest_abi/guest_abi.h"
                extern "C" void func_80005000(CpuContext*) {}
                // RECOMP_REGISTRATION base 0x80005000 func_80005000 preserves=true fpr_mask=0x00000000
                """;
            Write(Path.Combine(functions, "func_80001000.cpp"), caller);
            Write(Path.Combine(functions, "func_80002000.cpp"), target);
            Write(Path.Combine(functions, "func_80003000.cpp"), runtimeOverridden);
            Write(Path.Combine(functions, "func_80005000.cpp"), legacyTarget);
            Write(Path.Combine(native, "override.cpp"),
                "REGISTER_TRANSLATED_FUNCTION(Overridden, RuntimeOverride_80003000);\n");
            const string modSource = """
                #include "guest_abi/guest_abi.h"
                MKW_TRANSLATED_ENTRY(rr_80002000)
                extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(rr_80002000)(CpuContext* MKW_RESTRICT ctx) {}
                // RECOMP_REGISTRATION mod 0x80002000 rr_80002000 "rr_80002000" preserves=true fpr_mask=0x00000000 priority=100 module_id=7
                """;
            Write(Path.Combine(mod, "rr_80002000.cpp"), modSource);

            var metadataPath = Path.Combine(root, "base_output.json");
            BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadataPath,
                BaseTranslationOutputMetadata.Create([
                    Metadata("func_80001000.cpp", 0x80001000u, caller),
                    Metadata("func_80002000.cpp", 0x80002000u, target),
                    Metadata("func_80003000.cpp", 0x80003000u, runtimeOverridden),
                    Metadata("func_80005000.cpp", 0x80005000u, legacyTarget)
                ], TranslationQualityMetadata.Clean, "identity"));
            var resolvedPath = Path.Combine(root, "mod", "resolved_dispatch_profile.json");
            Write(resolvedPath, """
                {"Entries":[
                  {"Address":2147491840,"Symbol":"rr_80002000","Name":"rr_80002000","Kind":"rr","Priority":100,"DirectCallAvailable":true,"PreservesNonvolatileFprs":true,"NonvolatileFprWriteMask":0,"MustRemainDynamicallyDispatchable":true}
                ]}
                """);

            var options = new TranslatedBuildShardOptions(
                metadataPath, functions, output, native,
                resolvedPath, mod, BaseShardCount: 1, ModShardCount: 1, RegistrationShardCount: 1,
                NativeIndex: RuntimeNativeIndexBuilder.Build(native).Bind(FunctionMap.Parse(["80003000 Overridden"], "test")));
            TranslatedBuildShardEmitter.Emit(options);

            // The caller binds a different 0x80002000 winner per profile.
            var baseShard = ReadSingle(output, "base_portable_sensitive", "*.cpp", exclude: "_traits.h");
            Assert.Contains("MKW_STATIC_TRANSLATED_CALL(0x80002000u, MKW_TRANSLATED_BODY(func_80002000), ctx);", baseShard);
            Assert.Contains("MKW_STATIC_TRANSLATED_CALL(0x80005000u, func_80005000, ctx);", baseShard);
            // A hand-written runtime override has only its Win64 symbol (and may write any FPR,
            // so it keeps the guarded generic call).
            Assert.Contains("InvokeDirectCpu<0x80003000u>(ctx);", baseShard);
            var retroShard = ReadSingle(output, "retro_portable_sensitive", "*.cpp", exclude: "_traits.h");
            // A dynamically dispatchable winner keeps InvokeDirectCpu, which binds the body
            // through MKW_TRANSLATED_BODY_TRAIT below.
            Assert.Contains("InvokeDirectCpu<0x80002000u>(ctx);", retroShard);

            var baseTraits = ReadSingle(output, "base_portable_sensitive", "*_traits.h");
            Assert.Contains("MKW_TRANSLATED_BODY_TRAIT(80002000, func_80002000, 0x00000000u);", baseTraits);
            Assert.Contains("MKW_TRANSLATED_TRAIT(80003000, RuntimeOverride_80003000, 0xFFFFFFFFu);", baseTraits);
            Assert.Contains("MKW_TRANSLATED_TRAIT(80005000, func_80005000, 0x00000000u);", baseTraits);
            var retroTraits = ReadSingle(output, "retro_portable_sensitive", "*_traits.h");
            Assert.Contains("MKW_TRANSLATED_BODY_TRAIT(80002000, rr_80002000, 0x00000000u);", retroTraits);

            // Registration calls the public Win64 symbols; the body only names the host address.
            var baseRegistration = ReadSingle(output, "base_registration", "*.cpp");
            Assert.Contains("MKW_DECLARE_TRANSLATED_BODY(func_80001000);", baseRegistration);
            Assert.Contains(
                "\"func_80001000\", &func_80001000, FunctionKind::BaseTranslated, true, 0x00000000u, 0u, 0ull, false, MKW_TRANSLATED_BODY_POINTER(func_80001000)}",
                baseRegistration);
            Assert.Contains(
                "\"func_80005000\", &func_80005000, FunctionKind::BaseTranslated, true, 0x00000000u, 0u, 0ull, false}",
                baseRegistration);

            var baseDispatch = ReadSingle(output, "base_dispatch", "*.cpp");
            Assert.Contains("MKW_DECLARE_TRANSLATED_BODY(func_80001000);", baseDispatch);
            Assert.Contains(
                "{0x80001000u, &func_80001000, 0x00000000u, false, MKW_TRANSLATED_BODY_POINTER(func_80001000)}",
                baseDispatch);
            Assert.Contains("{0x80003000u, &RuntimeOverride_80003000, 0xFFFFC000u, false}", baseDispatch);
            Assert.Contains("{0x80005000u, &func_80005000, 0x00000000u, false}", baseDispatch);
            Assert.DoesNotContain("MKW_DECLARE_TRANSLATED_BODY(RuntimeOverride_80003000)", baseDispatch);
            var retroDispatch = ReadSingle(output, "retro_rewind_dispatch", "*.cpp");
            Assert.Contains(
                "{0x80002000u, &rr_80002000, 0x00000000u, false, MKW_TRANSLATED_BODY_POINTER(rr_80002000)}",
                retroDispatch);
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void BuildMetadataWithoutASourceBundleBindsABodyOnlyWhenItRecordsOne()
    {
        // Metadata with build facts but no bundle never hands the emitter the source text, so the
        // body cannot be inferred from it. A legacy source has only its public symbol.
        var root = Path.Combine(Path.GetTempPath(), $"translator-body-meta-{Guid.NewGuid():N}");
        var functions = Path.Combine(root, "functions");
        var native = Path.Combine(root, "runtime", "src");
        var output = Path.Combine(root, "out");
        Directory.CreateDirectory(functions);
        Directory.CreateDirectory(native);
        try
        {
            const string caller = """
                #include "guest_abi/guest_abi.h"
                MKW_TRANSLATED_ENTRY(func_80001000)
                extern "C" void MKW_TRANSLATED_BODY_CALL MKW_TRANSLATED_BODY(func_80001000)(CpuContext* MKW_RESTRICT ctx) {
                    InvokeDirectCpu<0x80005000u>(ctx);
                }
                """;
            const string legacyTarget = """
                #include "guest_abi/guest_abi.h"
                extern "C" void func_80005000(CpuContext*) {}
                """;
            Write(Path.Combine(functions, "func_80001000.cpp"), caller);
            Write(Path.Combine(functions, "func_80005000.cpp"), legacyTarget);
            static BaseTranslationFunctionMetadata WithBuild(BaseTranslationFunctionMetadata metadata, string symbol,
                uint[] calls, bool? hasBody) =>
                metadata with
                {
                    Build = hasBody is { } body
                        ? new BaseTranslationFunctionBuildMetadata(symbol, true, 0, calls, null, 4, body)
                        : new BaseTranslationFunctionBuildMetadata(symbol, true, 0, calls, null, 4)
                };

            var metadataPath = Path.Combine(root, "base_output.json");
            BaseTranslationOutputMetadataFile.WriteIfChangedAtomic(metadataPath,
                BaseTranslationOutputMetadata.Create([
                    WithBuild(Metadata("func_80001000.cpp", 0x80001000u, caller), "func_80001000", [0x80005000u], true),
                    WithBuild(Metadata("func_80005000.cpp", 0x80005000u, legacyTarget), "func_80005000", [], null)
                ], TranslationQualityMetadata.Clean, "identity"));

            TranslatedBuildShardEmitter.Emit(new TranslatedBuildShardOptions(
                metadataPath, functions, output, native, BaseShardCount: 1, RegistrationShardCount: 1));

            var registration = ReadSingle(output, "base_registration", "*.cpp");
            Assert.Contains("MKW_TRANSLATED_BODY_POINTER(func_80001000)}", registration);
            Assert.DoesNotContain("MKW_DECLARE_TRANSLATED_BODY(func_80005000)", registration);
            Assert.DoesNotContain("MKW_TRANSLATED_BODY_POINTER(func_80005000)", registration);
            var dispatch = ReadSingle(output, "base_dispatch", "*.cpp");
            Assert.Contains("{0x80005000u, &func_80005000, 0x00000000u, false}", dispatch);
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static int Count(string text, string value)
    {
        var count = 0;
        for (var index = text.IndexOf(value, StringComparison.Ordinal); index >= 0;
             index = text.IndexOf(value, index + value.Length, StringComparison.Ordinal))
        {
            ++count;
        }
        return count;
    }

    private static string ReadSingle(string output, string directory, string pattern, string? exclude = null) =>
        File.ReadAllText(Directory.GetFiles(Path.Combine(output, directory), pattern)
            .Where(path => exclude is null || !path.EndsWith(exclude, StringComparison.Ordinal))
            .Single());

    private static BaseTranslationFunctionMetadata Metadata(string path, uint address, string content)
    {
        var bytes = Encoding.UTF8.GetBytes(content);
        return new BaseTranslationFunctionMetadata(
            path, bytes.Length, Convert.ToHexString(SHA256.HashData(bytes)).ToLowerInvariant(), address, []);
    }

    private static void Write(string path, string content)
    {
        Directory.CreateDirectory(Path.GetDirectoryName(path)!);
        File.WriteAllText(path, content, new UTF8Encoding(false));
    }
}
