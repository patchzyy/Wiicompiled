using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using Translator.Core;
using Translator.Core.CodeGen;
using Translator.Core.Loading;
using Xunit;

namespace Translator.Tests;

public sealed class RuntimeNativeIndexTests
{
    // The Windows setup self-test and Launcher/build-cache.sh pin the same fixture digest.
    [Fact]
    public void SourceDigestMatchesInstallerImplementations()
    {
        var directory = Path.Combine(Path.GetTempPath(), $"mkw-native-digest-{Guid.NewGuid():N}");
        Directory.CreateDirectory(directory);
        try
        {
            File.WriteAllText(Path.Combine(directory, "main.cpp"), "int main();");
            Assert.Equal("50b9779591f4b205751361c8899accd362f96ea5dfd32febed1bedca534c523a",
                RuntimeNativeIndexFile.ComputeSourceDigest(directory));
        }
        finally
        {
            Directory.Delete(directory, recursive: true);
        }
    }

    [Fact]
    public void BuildCapturesEveryRuntimeRegistrationKind()
    {
        var directory = Path.Combine(Path.GetTempPath(), $"mkw-native-kinds-{Guid.NewGuid():N}");
        Directory.CreateDirectory(directory);
        try
        {
            File.WriteAllText(Path.Combine(directory, "registrations.cpp"), """
                constexpr int kLimit = 60'000;
                constexpr auto kLetter = u8'a';
                REGISTER_NATIVE_FUNCTION(Test::Direct, Direct);
                REGISTER_NATIVE_FUNCTION_AS(Test::Alias, Aliased);
                REGISTER_TRANSLATED_FUNCTION(Test::Translated, Translated);
                PPC_NATIVE_OVERRIDE_VOID(Test::Stub, Stub, (void), ());
                // REGISTER_NATIVE_FUNCTION(Test::Ignored, CommentedOut);
                REGISTER_NATIVE_WRAPPER_AS(Test::Wrapper, Wrapper);
                REGISTER_NATIVE_REPLACEMENT_AS(Test::Replacement, Replacement);
                """);

            var registrations = RuntimeNativeIndexBuilder.Build(directory).Registrations;
            Assert.Equal(6, registrations.Length);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Direct" && entry.ExcludesBaseTranslation &&
                entry.ModOverlay == NativeModOverlay.Unspecified);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Alias" && !entry.ExcludesBaseTranslation &&
                entry.ModOverlay == NativeModOverlay.Unspecified);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Wrapper" && entry.Symbol == "Wrapper" && !entry.ExcludesBaseTranslation &&
                entry.ModOverlay == NativeModOverlay.Wrapper);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Replacement" && entry.Symbol == "Replacement" && !entry.ExcludesBaseTranslation &&
                entry.ModOverlay == NativeModOverlay.Replacement);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Translated" && entry.IsTranslatedOverride);
            Assert.Contains(registrations, static entry =>
                entry.GuestName == "Test::Stub" && entry.Symbol == "Stub");
            Assert.DoesNotContain(registrations, static entry => entry.GuestName == "Test::Ignored");
        }
        finally
        {
            if (Directory.Exists(directory))
                Directory.Delete(directory, recursive: true);
        }
    }

    [Fact]
    public void BindExpandsCopiesAppliesOffsetsAndOmitsUnknownNatives()
    {
        var root = CreateFixture();
        try
        {
            var index = RuntimeNativeIndexBuilder.Build(Path.Combine(root, "src"));
            var map = FunctionMap.Parse(
                ["80003000 Test::Typed", "80002000 Test::Typed", "80001000 Test::Direct"], "test-map");
            var bound = index.Bind(map);

            uint[] addresses = [0x80001004u, 0x80002000u, 0x80003000u];
            Assert.Equal(addresses, bound.Registrations.Select(r => r.Address));
            Assert.Equal(addresses, bound.Effects.Select(e => e.Address));
            Assert.Equal(new[] { 0x80002000u, 0x80003000u }, bound.VoidStubAbis.Select(a => a.Address));
            Assert.Contains("Test::Declared", bound.GuestNames);
            Assert.DoesNotContain(bound.Registrations, r => r.GuestName == "Test::Declared");

            var without = bound.Without(new HashSet<uint> { 0x80002000u });
            Assert.Equal([0x80001004u, 0x80003000u], without.Registrations.Select(r => r.Address));
            Assert.Equal([0x80001004u, 0x80003000u], without.Effects.Select(e => e.Address));
            Assert.Equal(0x80003000u, Assert.Single(without.VoidStubAbis).Address);
            Assert.Equal(bound.GuestNames, without.GuestNames);

            var unbound = index.Bind(null);
            Assert.Empty(unbound.Registrations);
            Assert.Empty(unbound.VoidStubAbis);
            Assert.Empty(unbound.Effects);
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void BuildSharesTypedAbiAndEffectDataWithoutCreatingSidecarFiles()
    {
        var directory = Path.Combine(Path.GetTempPath(), $"mkw-native-index-{Guid.NewGuid():N}");
        Directory.CreateDirectory(directory);
        var sourcePath = Path.Combine(directory, "fixture.cpp");
        try
        {
            File.WriteAllText(sourcePath, """
                extern "C" void Typed(float value, uint32_t count) { (void)value; (void)count; }
                PPC_NATIVE_OVERRIDE_VOID(Test::Typed, Typed, (float value, uint32_t count), (value, count));
                """);

            var map = FunctionMap.Parse(["80001234 Test::Typed"], "test-map");
            var index = RuntimeNativeIndexBuilder.Build(directory).Bind(map);
            Assert.Single(index.Registrations);
            Assert.Single(index.VoidStubAbis);
            Assert.Single(index.Effects);
            Assert.True(index.ToGuestEffectSet().Contracts.ContainsKey(0x80001234u));

            var provider = RuntimeNativeFunctionAbiProvider.FromIndex(
                index, new HashSet<uint> { 0x80001234u });
            Assert.True(provider.TryGetGuestFunctionAbi("func_80001234", out var abi));
            Assert.Contains("f1", abi.ArgumentRegisters);
            Assert.Contains("r3", abi.ArgumentRegisters);
            Assert.Contains("f1", abi.ScalarFloatArgumentRegisters);

            var outOfScope = RuntimeNativeFunctionAbiProvider.FromIndex(index, new HashSet<uint>());
            Assert.False(outOfScope.TryGetGuestFunctionAbi("func_80001234", out _));

            RuntimeNativeIndexBuilder.Resolve(directory, Path.Combine(directory, "missing-index.json"));
            Assert.Equal([sourcePath], Directory.GetFiles(directory));
        }
        finally
        {
            if (Directory.Exists(directory))
                Directory.Delete(directory, recursive: true);
        }
    }

    [Fact]
    public void NativeCallCatalogRequiresAnUnambiguousPureForwarder()
    {
        var root = CreateFixture();
        try
        {
            var sources = Path.Combine(root, "src");
            File.WriteAllText(Path.Combine(sources, "calls.cpp"), """
                extern "C" void Setter(uint32_t a, uint32_t b) { (void)a; (void)b; }
                PPC_NATIVE_OVERRIDE_VOID(Test::Set, Setter, (uint32_t a, uint32_t b), (a, b));
                extern "C" void Escaped(uint32_t a) { CurrentCpuContext()->gpr[6] = a; }
                PPC_NATIVE_OVERRIDE_VOID(Test::Escape, Escaped, (uint32_t a), (a));
                """);
            var index = RuntimeNativeIndexBuilder.Build(sources);
            var path = RuntimeNativeIndex.NativeCallCatalogPath(sources);
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            const string entry = "MKW_KNOWN_PURE_TYPED_NATIVE(Test::Set, Setter, cpu->gpr[3], cpu->gpr[4]);";
            bool Pure(string name) => index.WithNativeCallCatalog(sources)
                .Effects.Single(effect => effect.GuestName == name).Contract.IsCallbackFreeLeaf;
            Assert.False(Pure("Test::Set"));
            File.WriteAllText(path, entry);
            Assert.True(Pure("Test::Set"));
            foreach (var invalid in new[]
            {
                "// " + entry, entry.Replace("PURE_", ""), entry.Replace("Setter", "Other"),
                entry.Replace("TYPED_NATIVE", "TYPED_NATIVE_R3"), entry.Replace("[4]", "[3]"),
                "#if 0\n" + entry + "\n#endif",
                entry + "\nMKW_KNOWN_NATIVE_CPU_CALL(Test::Set, ContextWinner);"
            })
            {
                File.WriteAllText(path, invalid);
                Assert.False(Pure("Test::Set"));
            }
            File.WriteAllText(path, "MKW_KNOWN_PURE_TYPED_NATIVE(Test::Escape, Escaped, cpu->gpr[3]);");
            Assert.False(Pure("Test::Escape"));
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void SerializedRepositoryIndexRoundTripsExactly()
    {
        var sources = Path.Combine(ProjectPathsForTests.FindRepositoryRoot(), "runtime", "src");
        var built = RuntimeNativeIndexBuilder.Build(sources, "RMCP01");
        Assert.NotEmpty(built.Registrations);
        Assert.Contains(built.Registrations, static entry => entry.ModOverlay == NativeModOverlay.Wrapper);
        Assert.Contains(built.Registrations, static entry => entry.ModOverlay == NativeModOverlay.Replacement);
        Assert.NotEmpty(built.VoidStubAbis);
        Assert.NotEmpty(built.Effects);

        var refined = built.WithNativeCallCatalog(sources);
        bool Pure(string name) => refined.Effects.Single(effect => effect.GuestName == name).Contract.IsCallbackFreeLeaf;
        Assert.True(Pure("GXLoadPosMtxIndx"));
        Assert.True(Pure("OSRestoreInterrupts"));
        Assert.False(Pure("GXCallDisplayList"));

        var path = Path.Combine(Path.GetTempPath(), $"mkw-native-index-{Guid.NewGuid():N}.json");
        try
        {
            foreach (var index in new[] { built, refined })
            {
                var bytes = RuntimeNativeIndexFile.Serialize(index, "digest");
                File.WriteAllBytes(path, bytes);
                Assert.True(RuntimeNativeIndexFile.TryLoad(path, "digest", "RMC", out var loaded, out var reason), reason);
                AssertIndexEqual(index, loaded);
                Assert.Equal(bytes, RuntimeNativeIndexFile.Serialize(loaded, "digest"));
            }
        }
        finally
        {
            File.Delete(path);
        }
    }

    // calling the base function directly would skip the mod overlay
    [Fact]
    public void RepositoryWrapperNativesCallThroughToTheNextTranslation()
    {
        var sources = Path.Combine(ProjectPathsForTests.FindRepositoryRoot(), "runtime", "src");
        var wrappers = RuntimeNativeIndexBuilder.Build(sources, "RMCP01").Registrations
            .Where(static entry => entry.ModOverlay == NativeModOverlay.Wrapper)
            .ToArray();
        Assert.NotEmpty(wrappers);
        foreach (var wrapper in wrappers)
        {
            var source = File.ReadAllText(Path.Combine(sources, wrapper.SourceFile));
            var name = Regex.Escape(wrapper.GuestName);
            Assert.True(Regex.IsMatch(source, $@"GUEST_NEXT\(\s*{name}\s*\)"),
                $"{wrapper.Symbol} is a wrapper but never calls GUEST_NEXT({name})");
            Assert.False(Regex.IsMatch(source, $@"GUEST_FUNC\(\s*{name}\s*\)"),
                $"{wrapper.Symbol} is a wrapper but calls GUEST_FUNC({name})");
        }
    }

    [Fact]
    public void PackagedIndexesKeepTranslatedNamesAndSelectOnlyTheMatchingGame()
    {
        var root = CreateFixture();
        try
        {
            var shared = RuntimeNativeIndexBuilder.Build(Path.Combine(root, "src")) with
            {
                TranslatedGuestNames = ["Test::Translated"]
            };
            var game = shared with { GameFolder = "ABC", GuestNames = [.. shared.GuestNames, "GameOnly"] };
            var sdk = Directory.CreateDirectory(Path.Combine(root, "sdk", "src")).FullName;
            var folder = Directory.CreateDirectory(Path.Combine(sdk, "games", "ABC")).FullName;
            var path = Path.Combine(folder, RuntimeNativeIndexFile.SdkFileName);
            RuntimeNativeIndexFile.Write(Path.Combine(sdk, RuntimeNativeIndexFile.SdkFileName), shared, "shared");
            RuntimeNativeIndexFile.Write(path, game, "game");
            AssertIndexEqual(game, RuntimeNativeIndexBuilder.Resolve(sdk, null, gameId: "ABCP01").WithNativeCallCatalog(sdk));
            AssertIndexEqual(shared, RuntimeNativeIndexBuilder.Build(sdk, "DEFE01"));
            Assert.Equal(shared.GuestNames, Core.NewGame.SdkSignature.RuntimeNames(sdk).Shared);
            Assert.Equal(path, Assert.Single(RuntimeNativeIndexBuilder.EnumerateSourceFiles(sdk, "ABCJ01")));
            RuntimeNativeIndexFile.Write(path, shared, "wrong");
            Assert.Throws<InvalidDataException>(() => RuntimeNativeIndexBuilder.Build(sdk, "ABCP01"));
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void ResolveUsesAMatchingIndexAndKeepsWorkingWithoutSources()
    {
        var root = CreateFixture();
        try
        {
            var sources = Path.Combine(root, "src");
            var indexPath = Path.Combine(root, RuntimeNativeIndexFile.DefaultFileName);
            var built = RuntimeNativeIndexBuilder.Build(sources);
            Assert.True(RuntimeNativeIndexFile.Write(
                indexPath, built, RuntimeNativeIndexFile.ComputeSourceDigest(sources)));

            var diagnostics = new StringWriter();
            AssertIndexEqual(built, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics));
            Assert.Equal("", diagnostics.ToString());
            Assert.Contains(built.Registrations, static entry => entry.SourceFile == "hle/gx/stubs.cpp");
            Assert.Contains(built.Effects, static entry => entry.IsPrecise);
            Assert.Contains(built.Effects, static entry => !entry.IsPrecise);

            Directory.Delete(sources, recursive: true);
            AssertIndexEqual(built, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics));
            Assert.Equal("", diagnostics.ToString());
            Assert.Empty(RuntimeNativeIndexBuilder.Build(sources).Registrations);

            File.WriteAllText(indexPath, "{}");
            Assert.Throws<InvalidOperationException>(
                () => RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics));
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void AGameFolderOnlyAppliesToItsGame()
    {
        var root = CreateFixture();
        try
        {
            var sources = Path.Combine(root, "src");
            var folder = Directory.CreateDirectory(Path.Combine(sources, "games", "ABC")).FullName;
            File.WriteAllText(Path.Combine(folder, "hook.cpp"), """
                extern "C" void Hook(uint32_t a) { (void)a; }
                PPC_NATIVE_OVERRIDE_VOID(Engine::Update, Hook, (uint32_t a), (a));
                """);

            var own = RuntimeNativeIndexBuilder.Build(sources, "ABCE01");
            Assert.Contains(own.Registrations, static entry => entry.GuestName == "Engine::Update");
            Assert.Contains(own.VoidStubAbis, static entry => entry.GuestName == "Engine::Update");
            Assert.Contains(own.Effects, static entry => entry.GuestName == "Engine::Update");
            Assert.Contains("Engine::Update", own.GuestNames);

            var other = RuntimeNativeIndexBuilder.Build(sources, "XYZE01");
            Assert.NotEmpty(other.Registrations);
            AssertIndexEqual(RuntimeNativeIndexBuilder.Build(sources), other);
            Assert.DoesNotContain(other.Registrations, static entry => entry.GuestName == "Engine::Update");
            Assert.DoesNotContain(other.VoidStubAbis, static entry => entry.GuestName == "Engine::Update");
            Assert.DoesNotContain(other.Effects, static entry => entry.GuestName == "Engine::Update");
            Assert.DoesNotContain("Engine::Update", other.GuestNames);

            var indexPath = Path.Combine(root, RuntimeNativeIndexFile.DefaultFileName);
            RuntimeNativeIndexFile.Write(indexPath, own, RuntimeNativeIndexFile.ComputeSourceDigest(sources, "ABCE01"));
            var diagnostics = new StringWriter();
            AssertIndexEqual(own, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics, "ABCP01"));
            Assert.Equal("", diagnostics.ToString());
            AssertIndexEqual(other, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics, "XYZE01"));
            Assert.Contains("made for another game", diagnostics.ToString());
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void OnlySourcesOfTheGameItselfAreReadFromGameFolders()
    {
        var root = CreateFixture();
        try
        {
            var sources = Path.Combine(root, "src");
            void WriteHook(string file, string name)
            {
                var path = Path.Combine(sources, "games", file);
                Directory.CreateDirectory(Path.GetDirectoryName(path)!);
                File.WriteAllText(path, $"REGISTER_NATIVE_FUNCTION({name}, Hook);\n");
            }
            string Digest(string? gameId) => RuntimeNativeIndexFile.ComputeSourceDigest(sources, gameId);

            var shared = Digest(null);
            WriteHook("ABC/hook.cpp", "Own::Hook");
            var own = Digest("ABCE01");
            Assert.NotEqual(shared, own);

            foreach (var ignored in new[]
                     {
                         "ABC/tests/test.cpp", "ABC/tools/src/tool.cpp", "ABC/.github/hidden.cpp", "ABC/src/.cache/hidden.cpp",
                         "ABC/.hidden.cpp", "ABC/README.md", "ABC/game.json", "ABC/ABCE01-0/map-fixes.txt", "XYZ/hook.cpp", "stray.cpp"
                     })
                WriteHook(ignored, "Ignored::Hook");
            Assert.Equal(own, Digest("ABCE01"));
            Assert.Equal(own, Digest("ABCP01"));
            Assert.Equal(shared, Digest(null));
            Assert.Equal(shared, Digest("QQQE01"));
            Assert.DoesNotContain("Ignored::Hook", RuntimeNativeIndexBuilder.Build(sources, "ABCE01").GuestNames);

            foreach (var (file, name) in new[]
                     {
                         ("ABC/hook.h", "Own::H"), ("ABC/hook.hpp", "Own::Hpp"), ("ABC/table.inc", "Own::Inc"),
                         ("ABC/src/deep/more.cpp", "Own::Deep")
                     })
            {
                var before = Digest("ABCE01");
                WriteHook(file, name);
                Assert.NotEqual(before, Digest("ABCE01"));
                Assert.Contains(name, RuntimeNativeIndexBuilder.Build(sources, "ABCE01").GuestNames);
            }
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void ResolveRescansWhenTheIndexIsStale()
    {
        var root = CreateFixture();
        try
        {
            var sources = Path.Combine(root, "src");
            var indexPath = Path.Combine(root, RuntimeNativeIndexFile.DefaultFileName);
            RuntimeNativeIndexFile.Write(
                indexPath, RuntimeNativeIndexBuilder.Build(sources), RuntimeNativeIndexFile.ComputeSourceDigest(sources));

            File.AppendAllText(Path.Combine(sources, "natives.cpp"), "\nREGISTER_NATIVE_FUNCTION(Test::Added, Added);\n");
            var diagnostics = new StringWriter();
            var resolved = RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics);
            Assert.Contains(resolved.Registrations, static entry => entry.GuestName == "Test::Added");
            var current = RuntimeNativeIndexBuilder.Build(sources);
            AssertIndexEqual(current, resolved);
            Assert.Contains("native sources changed", diagnostics.ToString());

            var json = Encoding.UTF8.GetString(
                    RuntimeNativeIndexFile.Serialize(current, RuntimeNativeIndexFile.ComputeSourceDigest(sources)))
                .Replace($"\"extractorVersion\": {RuntimeNativeIndexFile.ExtractorVersion}", "\"extractorVersion\": 0");
            File.WriteAllText(indexPath, json);
            diagnostics = new StringWriter();
            AssertIndexEqual(current, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics));
            Assert.Contains("extractor version differs", diagnostics.ToString());

            File.WriteAllText(indexPath, "{ not json");
            diagnostics = new StringWriter();
            AssertIndexEqual(current, RuntimeNativeIndexBuilder.Resolve(sources, indexPath, diagnostics));
            Assert.Contains("unreadable", diagnostics.ToString());
        }
        finally
        {
            Directory.Delete(root, recursive: true);
        }
    }

    [Fact]
    public void SerializationAndDigestAreDeterministicAcrossLocations()
    {
        var first = CreateFixture();
        var second = CreateFixture();
        try
        {
            var firstSources = Path.Combine(first, "src");
            var secondSources = Path.Combine(second, "src");
            var digest = RuntimeNativeIndexFile.ComputeSourceDigest(firstSources);
            Assert.Equal(digest, RuntimeNativeIndexFile.ComputeSourceDigest(secondSources));

            var bytes = RuntimeNativeIndexFile.Serialize(RuntimeNativeIndexBuilder.Build(firstSources), digest);
            Assert.Equal(bytes, RuntimeNativeIndexFile.Serialize(RuntimeNativeIndexBuilder.Build(firstSources), digest));
            Assert.Equal(bytes, RuntimeNativeIndexFile.Serialize(RuntimeNativeIndexBuilder.Build(secondSources), digest));
            Assert.DoesNotContain((byte)'\r', bytes);
            Assert.Equal((byte)'\n', bytes[^1]);

            var expected = new StringBuilder();
            foreach (var relative in new[] { "hle/gx/stubs.cpp", "include/decl.h", "natives.cpp" })
            {
                var fileHash = SHA256.HashData(File.ReadAllBytes(Path.Combine(firstSources, relative)));
                expected.Append(Convert.ToHexString(fileHash).ToLowerInvariant()).Append("  ").Append(relative).Append('\n');
            }
            Assert.Equal(
                Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(expected.ToString()))).ToLowerInvariant(),
                digest);

            File.WriteAllText(Path.Combine(firstSources, "notes.txt"), "not scanned");
            Assert.Equal(digest, RuntimeNativeIndexFile.ComputeSourceDigest(firstSources));
            File.AppendAllText(Path.Combine(firstSources, "include", "decl.h"), "\n");
            Assert.NotEqual(digest, RuntimeNativeIndexFile.ComputeSourceDigest(firstSources));
        }
        finally
        {
            Directory.Delete(first, recursive: true);
            Directory.Delete(second, recursive: true);
        }
    }

    private static string CreateFixture()
    {
        var root = Path.Combine(Path.GetTempPath(), $"mkw-native-fixture-{Guid.NewGuid():N}");
        var sources = Path.Combine(root, "src");
        Directory.CreateDirectory(Path.Combine(sources, "hle", "gx"));
        Directory.CreateDirectory(Path.Combine(sources, "include"));
        File.WriteAllText(Path.Combine(sources, "natives.cpp"), """
            extern "C" void Precise(CpuContext* ctx) { ctx->gpr[3] = ctx->gpr[4]; ctx->lr = 0; }
            extern "C" void Complete(CpuContext* ctx) { Helper(ctx); }
            REGISTER_NATIVE_FUNCTION(Test::Direct+0x4, Precise);
            REGISTER_NATIVE_FUNCTION_AS(Test::Alias, Complete);
            REGISTER_TRANSLATED_FUNCTION(Test::Translated, Translated);
            """);
        File.WriteAllText(Path.Combine(sources, "hle", "gx", "stubs.cpp"), """
            extern "C" void Typed(float value, uint32_t count) { (void)value; (void)count; }
            PPC_NATIVE_OVERRIDE_VOID(Test::Typed, Typed, (float value, uint32_t count), (value, count));
            """);
        File.WriteAllText(Path.Combine(sources, "include", "decl.h"), """
            REGISTER_NATIVE_FUNCTION(Test::Declared, Declared);
            """);
        return root;
    }

    private static void AssertIndexEqual(RuntimeNativeIndex expected, RuntimeNativeIndex actual)
    {
        Assert.Equal(expected.GuestNames, actual.GuestNames);
        Assert.Equal(expected.TranslatedGuestNames, actual.TranslatedGuestNames);
        Assert.Equal(expected.Registrations, actual.Registrations);
        Assert.Equal(expected.Effects, actual.Effects);
        Assert.Equal(expected.VoidStubAbis.Length, actual.VoidStubAbis.Length);
        foreach (var (left, right) in expected.VoidStubAbis.Zip(actual.VoidStubAbis))
        {
            Assert.Equal(left.GuestName, right.GuestName);
            Assert.Equal(left.Address, right.Address);
            Assert.Equal(left.ArgumentRegisters, right.ArgumentRegisters);
            Assert.Equal(left.ScalarFloatArgumentRegisters, right.ScalarFloatArgumentRegisters);
        }
    }
}
