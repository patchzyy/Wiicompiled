using System.Buffers.Binary;
using System.Security.Cryptography;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Windows;

internal static partial class SelfTests
{
    public static int Run()
    {
        var failures = new List<string>();
        Test("ISO extension", () => TestAcceptedExtension(".iso"), failures);
        Test("GCM extension", () => TestAcceptedExtension(".gcm"), failures);
        Test("GCZ extension", () => TestAcceptedExtension(".gcz"), failures);
        Test("CISO extension", () => TestAcceptedExtension(".ciso"), failures);
        Test("WBFS extension", () => TestAcceptedExtension(".wbfs"), failures);
        Test("WIA extension", () => TestAcceptedExtension(".wia"), failures);
        Test("RVZ extension", () => TestAcceptedExtension(".RVZ"), failures);
        Test("Unsupported extension", () =>
        {
            var path = Path.Combine(Path.GetTempPath(), Guid.NewGuid() + ".nfs");
            File.WriteAllBytes(path, [0]);
            try
            {
                try { InputValidation.ValidateExtension(path); throw new Exception("NFS was accepted."); }
                catch (InvalidDataException) { }
            }
            finally { File.Delete(path); }
        }, failures);
        Test("Disc compatibility", TestDiscCompatibility, failures);
        Test("Payload manifest releases", TestPayloadManifestReleases, failures);
        Test("Extracted game release validation", TestExtractedGameRelease, failures);
        Test("Retro-WFC payload validation", TestRetroWfcPayloadValidation, failures);
        Test("Retro-WFC transient retry policy", TestRetroWfcTransientRetryPolicy, failures);
        Test("Host CPU requirement", TestHostCpuRequirement, failures);
        Test("Shared runtime configuration", () => TestPathSettingRoundTrip("dvd_root",
            RuntimeConfiguration.SetDvdRoot, RuntimeConfiguration.RemoveDvdRootIfOwned), failures);
        Test("Canonical Retro Rewind configuration", () => TestPathSettingRoundTrip("retro_rewind_root",
            RuntimeConfiguration.SetRetroRewindRoot, RuntimeConfiguration.RemoveRetroRewindRootIfOwned),
            failures);
        Test("Runtime configuration key matching", TestRuntimeConfigurationKeyMatching, failures);
        Test("Unreadable runtime configuration", TestUnreadableRuntimeConfiguration, failures);
        Test("Damaged disc image failure", TestDamagedDiscImageFailure, failures);
        Test("Cancel kills orphaned descendants", TestCancelKillsOrphanedDescendants, failures);
        Test("Runtime configuration quoted keys", TestRuntimeConfigurationQuotedKeys, failures);
        Test("Install location validation", TestInstallLocationValidation, failures);
        Test("Command line contract", TestCommandLineContract, failures);
        Test("Version probe on an unsupported host", TestVersionProbeOnUnsupportedHost, failures);
        Test("Portable root discovery", TestPortableRootDiscovery, failures);
        Test("Portable install validation failure leaves no marker",
            TestPortableValidationFailureLeavesNoMarker, failures);
        Test("Portable configuration path resolution", TestPortableConfigPathResolution, failures);
        Test("Missing disc path at launch", TestMissingLaunchPath, failures);
        Test("Portable relative path settings", TestPortableRelativePathSettings, failures);
        Test("Portable move healing", TestPortableMoveHealing, failures);
        Test("Install transaction rollback", TestInstallTransactionRollback, failures);
        Test("Install move transient-lock policy", TestInstallMoveTransientLockPolicy, failures);
        Test("App Control block detection", TestAppControlBlockDetection, failures);
        Test("Install scratch recovery", TestInstallScratchRecovery, failures);
        Test("Locked scratch cleanup is deferred", TestLockedScratchRecovery, failures);
        Test("Shortcut cleanup is best effort", TestShortcutCleanupIsBestEffort, failures);
        Test("Canonical Retro Rewind resolution", TestCanonicalRetroRewindResolution, failures);
        RegisterPayloadTests(failures);
        RegisterInstallTests(failures);
        RegisterTransactionTests(failures);
        foreach (var failure in failures) Console.Error.WriteLine("FAILED " + failure);
        return failures.Count == 0 ? 0 : 1;
    }

    private static PayloadManifest MultiReleaseManifest() => new()
    {
        SchemaVersion = PayloadManifest.CurrentSchemaVersion,
        SupportedReleases =
        [
            new GameRelease { GameId = "RMCP01", DolSha256 = new string('1', 64), RelSha256 = new string('2', 64) },
            new GameRelease { GameId = "RMCE01", DolSha256 = new string('3', 64), RelSha256 = new string('4', 64) },
            new GameRelease { GameId = "RMCJ01", DolSha256 = new string('5', 64), RelSha256 = new string('6', 64) }
        ]
    };

    private static void TestDiscCompatibility()
    {
        var manifest = MultiReleaseManifest();
        foreach (var release in manifest.SupportedReleases)
        {
            var selected = InputValidation.EnsureCompatibleDisc(
                new DiscHeader { GameId = release.GameId.ToLowerInvariant() }, manifest);
            if (!ReferenceEquals(selected, release))
                throw new Exception($"{release.GameId} did not select its own release.");
        }

        foreach (var unsupported in new[] { "RMCK01", "RMCP02", "RSBE01" })
        {
            try
            {
                InputValidation.EnsureCompatibleDisc(new DiscHeader { GameId = unsupported }, manifest);
                throw new Exception($"{unsupported} was accepted.");
            }
            catch (InvalidDataException ex) when (ex.Message.Contains("NTSC-U (RMCE01)", StringComparison.Ordinal) &&
                                                  ex.Message.Contains(unsupported, StringComparison.Ordinal)) { }
        }
    }

    private static void TestPayloadManifestReleases()
    {
        PayloadArchive.ValidateManifest(MultiReleaseManifest());

        // The shape Build-Installer.ps1 writes (PowerShell's ConvertTo-Json of the ordered manifest).
        var dol = new string('a', 64);
        var rel = new string('b', 64);
        var json = $$"""
            {
                "SchemaVersion":  4,
                "ProductVersion":  "1.0.0",
                "SupportedReleases":  [
                    { "GameId":  "RMCP01", "DolSha256":  "{{dol}}", "RelSha256":  "{{rel}}" },
                    { "GameId":  "RMCE01", "DolSha256":  "{{rel}}", "RelSha256":  "{{dol}}" }
                ],
                "ToolkitReleaseTag":  ""
            }
            """;
        using (var stream = new MemoryStream(System.Text.Encoding.UTF8.GetBytes(json)))
        {
            var parsed = PayloadArchive.ParseManifest(stream);
            if (parsed.SupportedReleases.Count != 2 || parsed.SupportedReleases[1].GameId != "RMCE01" ||
                parsed.SupportedReleases[1].DolSha256 != rel)
                throw new Exception("The packaged release list was not read back exactly.");
        }

        void Reject(string description, Action<PayloadManifest> corrupt)
        {
            var manifest = MultiReleaseManifest();
            corrupt(manifest);
            try
            {
                PayloadArchive.ValidateManifest(manifest);
                throw new Exception($"A manifest with {description} was accepted.");
            }
            catch (InvalidDataException) { }
        }

        Reject("the previous schema", manifest => manifest.SchemaVersion = 3);
        Reject("no releases", manifest => manifest.SupportedReleases.Clear());
        Reject("an unsupported release", manifest => manifest.SupportedReleases[0].GameId = "RMCK01");
        Reject("a missing input digest", manifest => manifest.SupportedReleases[1].RelSha256 = "");
        Reject("a duplicated release", manifest =>
            manifest.SupportedReleases.Add(new GameRelease
            {
                GameId = "RMCE01", DolSha256 = new string('7', 64), RelSha256 = new string('8', 64)
            }));
    }

    private static void TestExtractedGameRelease()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-release-" + Guid.NewGuid().ToString("N"));
        try
        {
            var data = Path.Combine(root, "GameAssets", "DATA");
            Directory.CreateDirectory(Path.Combine(data, "sys"));
            Directory.CreateDirectory(Path.Combine(data, "files", "rel"));
            File.WriteAllText(Path.Combine(data, "sys", "main.dol"), "ntsc-u dol");
            File.WriteAllText(Path.Combine(data, "sys", "fst.bin"), "fst");
            File.WriteAllText(Path.Combine(data, "files", "rel", "StaticR.rel"), "ntsc-u rel");
            File.WriteAllText(Path.Combine(data, "sys", "boot.bin"), "RMCE01" + new string('\0', 26));
            var release = new GameRelease
            {
                GameId = "RMCE01",
                DolSha256 = InputValidation.Sha256File(Path.Combine(data, "sys", "main.dol")),
                RelSha256 = InputValidation.Sha256File(Path.Combine(data, "files", "rel", "StaticR.rel"))
            };

            InstallerEngine.ValidateExtractedGame(data, release);
            if (Installation.ReadDiscGameId(data) != "RMCE01")
                throw new Exception("The installed game id was not read from the extracted disc header.");

            void Reject(string description, GameRelease expected)
            {
                try
                {
                    InstallerEngine.ValidateExtractedGame(data, expected);
                    throw new Exception($"{description} was accepted.");
                }
                catch (InvalidDataException) { }
            }

            Reject("Another release's digests", new GameRelease
            {
                GameId = "RMCE01", DolSha256 = new string('1', 64), RelSha256 = release.RelSha256
            });
            Reject("A disc header of another region", new GameRelease
            {
                GameId = "RMCJ01", DolSha256 = release.DolSha256, RelSha256 = release.RelSha256
            });
            File.Delete(Path.Combine(data, "sys", "boot.bin"));
            Reject("An extraction without a disc header", release);
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestAcceptedExtension(string extension)
    {
        var path = Path.Combine(Path.GetTempPath(), Guid.NewGuid() + extension);
        File.WriteAllBytes(path, [0]);
        try { InputValidation.ValidateExtension(path); } finally { File.Delete(path); }
    }

    /// <summary>
    /// Every <c>[paths]</c> key follows the same contract: writing preserves other settings, reads
    /// back resolved, and uninstall removes it only while it still points at the recorded location.
    /// </summary>
    private static void TestPathSettingRoundTrip(string key, Action<string, string> set,
        Action<string, string> removeIfOwned)
    {
        var root = Path.Combine(Path.GetTempPath(), $"mkwc-{key}-" + Guid.NewGuid().ToString("N"));
        var config = Path.Combine(root, "Config.toml");
        var owned = Path.Combine(root, "Owned Location");
        try
        {
            Directory.CreateDirectory(owned);
            File.WriteAllText(config,
                "[video]\nwidescreen = true\n\n[paths]\nunrelated_root = \"D:\\\\Elsewhere\"\n");
            set(config, owned);
            var updated = File.ReadAllText(config);
            if (!updated.Contains("widescreen = true", StringComparison.Ordinal) ||
                !updated.Contains("unrelated_root = \"D:\\\\Elsewhere\"", StringComparison.Ordinal) ||
                !updated.Contains(key + " = ", StringComparison.Ordinal))
                throw new Exception($"Writing {key} discarded existing runtime settings.");

            var read = RuntimeConfiguration.GetResolvedPath(config, key);
            if (read is null || !read.Equals(Path.GetFullPath(owned), StringComparison.OrdinalIgnoreCase))
                throw new Exception($"The configured {key} did not round-trip.");

            removeIfOwned(config, Path.Combine(root, "Someone Else"));
            if (RuntimeConfiguration.GetPath(config, key) is null)
                throw new Exception($"A {key} owned by someone else was removed.");
            removeIfOwned(config, owned);
            if (RuntimeConfiguration.GetPath(config, key) is not null)
                throw new Exception($"Uninstall did not remove its owned {key} setting.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// TOML keys are case-sensitive and the runtime compares them exactly, so the host must match
    /// case too, or it silently writes a key the runtime never reads.
    /// </summary>
    private static void TestUnreadableRuntimeConfiguration()
    {
        var directory = Path.Combine(Path.GetTempPath(), "mkwc-config-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        try
        {
            var config = Path.Combine(directory, RuntimeConfiguration.ConfigFileName);
            foreach (var invalid in new[] { "[paths]\ndvd_root = \"D:\\Games\\DATA\"\n",
                         "[paths]\nretro_rewind_root = 123\n", "[paths]\nnand_root = true\n",
                         "[paths]\nnand_root = \"D:\\nand\"\n",
                         "# settings\npaths = { retro_rewind_root = 123 }\n",
                         "# settings\n[paths.retro_rewind_root]\n",
                         "[paths]\nretro_rewind_root.dir = 'a'\n",
                         "# settings\npaths = false\n", "# settings\n[[paths]]\n",
                         "paths.dvd_root = 'a'\npaths.dvd_root = 'b'\n" })
            {
                File.WriteAllText(config, invalid);
                var error = RuntimeConfiguration.GetParseError(config);
                if (error is null || !error.Contains(config) || !error.Contains("line 2") ||
                    !error.Contains("column "))
                    throw new Exception($"Missing or incorrect config diagnostic: {error}");
                try
                {
                    RuntimeConfiguration.SetRetroRewindRoot(config, directory);
                    throw new Exception("Repair accepted a malformed config.");
                }
                catch (InvalidDataException ex) when (ex.Message == error) { }
                if (File.ReadAllText(config) != invalid || File.Exists(config + ".corrupt"))
                    throw new Exception("Repair replaced a malformed config.");
            }
            File.WriteAllText(config, "[paths]\n");
            if (RuntimeConfiguration.GetParseError(config) is not null)
                throw new Exception("A missing path was reported as malformed TOML.");
            var zeros = new byte[64];
            File.WriteAllBytes(config, zeros);
            var dvdRoot = Path.Combine(directory, "DATA");
            RuntimeConfiguration.SetDvdRoot(config, dvdRoot);
            if (RuntimeConfiguration.GetPath(config, "dvd_root") != Path.GetFullPath(dvdRoot))
                throw new Exception("A zero-filled configuration was not replaced.");
            if (!File.ReadAllBytes(config + ".corrupt").SequenceEqual(zeros))
                throw new Exception("The unreadable configuration was not kept aside.");
        }
        finally
        {
            Directory.Delete(directory, recursive: true);
        }
    }

    private static void TestDamagedDiscImageFailure()
    {
        var image = Path.Combine(Path.GetTempPath(), "games", "Mario Kart Wii.rvz");
        const string esc = "\u001b";
        var damaged = NodToolFailure.Create("nodtool could not read this disc image.",
            $"{esc}[32m INFO{esc}[0m Loading {image}\n" +
            "Failed: Reading partition header 0:2: Invalid Zstandard frame header\n" +
            "Caused by: Invalid Zstandard frame header", image);
        if (damaged.Message != NodToolFailure.DamagedImageMessage ||
            InstallFailureCodes.For(damaged) != InstallFailureCodes.DamagedDiscImage)
            throw new Exception("A decompression failure was not reported as a damaged image: " + damaged.Message);
        var detail = damaged.InnerException?.Message ?? "";
        if (!detail.Contains("Invalid Zstandard frame header", StringComparison.Ordinal) ||
            detail.Contains(esc, StringComparison.Ordinal) || detail.Contains(Path.GetTempPath(), StringComparison.OrdinalIgnoreCase))
            throw new Exception("The damaged-image detail is wrong: " + detail);

        var truncated = NodToolFailure.Create("Game extraction failed.",
            "Failed: Reading block for sector 4096: failed to fill whole buffer", image);
        if (!NodToolFailure.IsDamagedImage(truncated))
            throw new Exception("A truncated image was not reported as damaged.");

        var unsupported = NodToolFailure.Create("nodtool could not read this disc image.",
            $"{esc}[32m INFO{esc}[0m Loading {image}\nFailed: disc format error: Unknown disc format", image);
        if (NodToolFailure.IsDamagedImage(unsupported) || InstallFailureCodes.For(unsupported) is not null ||
            unsupported.Message != "nodtool could not read this disc image. Failed: disc format error: Unknown disc format")
            throw new Exception("An unknown format was misreported: " + unsupported.Message);

        var compressedName = Path.Combine(Path.GetTempPath(), "games", "Mario Kart Wii (compressed).rvz");
        var denied = NodToolFailure.Create("nodtool could not read this disc image.",
            $"Failed: Opening {compressedName}\nCaused by: Access is denied. (os error 5)", compressedName);
        if (NodToolFailure.IsDamagedImage(denied))
            throw new Exception("A file name was taken for damage: " + denied.Message);

        var relative = Path.Combine("compressed", "game.rvz");
        var relativeDenied = NodToolFailure.Create("nodtool could not read this disc image.",
            $"Failed: Opening {relative}\nCaused by: Access is denied. (os error 5)", relative);
        if (NodToolFailure.IsDamagedImage(relativeDenied))
            throw new Exception("A relative path was taken for damage: " + relativeDenied.Message);

        var hashMismatch = NodToolFailure.Create("nodtool could not read this disc image.",
            "Failed: disc format error: WIA/RVZ hash mismatch: expected abc, got def", image);
        if (!NodToolFailure.IsDamagedImage(hashMismatch))
            throw new Exception("An RVZ hash mismatch was not reported as damaged.");
    }

    /// <summary>
    /// cmd exits at once and leaves ping holding the output pipe, out of reach of a process-tree
    /// kill. Cancelling must still end the run instead of waiting for the orphan forever.
    /// </summary>
    private static void TestCancelKillsOrphanedDescendants()
    {
        using var cancel = new CancellationTokenSource(TimeSpan.FromSeconds(2));
        // The first ping holds cmd for a second, so the orphan starts after cmd is in its job.
        var ping = Path.Combine(Environment.SystemDirectory, "PING.EXE");
        var run = ProcessRunner.RunAsync(Path.Combine(Environment.SystemDirectory, "cmd.exe"),
            ["/c", ping, "-n", "2", "127.0.0.1", ">nul", "&", "start", "/b", ping, "-n", "20", "127.0.0.1"],
            null, cancel.Token);
        if (!run.ContinueWith(_ => { }).Wait(TimeSpan.FromSeconds(12)))
            throw new Exception("Cancelling left an orphaned child holding the run open.");
        if (!run.IsCanceled)
            throw new Exception("The orphaned child was not cancelled: " + run.Status);
    }

    private static void TestRuntimeConfigurationKeyMatching()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-tomlcase-" + Guid.NewGuid().ToString("N"));
        var config = Path.Combine(root, RuntimeConfiguration.ConfigFileName);
        var owned = Path.Combine(root, "Owned Location");
        try
        {
            Directory.CreateDirectory(owned);
            File.WriteAllText(config, "[Paths]\r\nDvd_Root = \"D:\\\\Wrong\"\r\n");
            RuntimeConfiguration.SetDvdRoot(config, owned);
            if (!File.ReadAllText(config).Contains("Dvd_Root = \"D:\\\\Wrong\"", StringComparison.Ordinal))
                throw new Exception("A differently-cased key the runtime ignores was rewritten.");
            var written = RuntimeConfiguration.GetResolvedPath(config, "dvd_root");
            if (written is null || !written.Equals(Path.GetFullPath(owned), StringComparison.OrdinalIgnoreCase))
                throw new Exception("dvd_root was not written as the exactly-cased key the runtime reads.");

            // An escaped quote does not end the value, so the '#' after it is data rather than the
            // start of a comment - exactly what RemoveComment in runtime_config.h decides.
            File.WriteAllText(config, "[paths]\r\ndvd_root = \"a\\\"#b\"\r\n");
            if (RuntimeConfiguration.GetPath(config, "dvd_root") != "a\"#b")
                throw new Exception("A '#' inside an escaped quoted value was treated as a comment.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// Quoted and bare spellings of a key or table are the same TOML key, so rewriting replaces the
    /// entry in place, keeps everything else byte-identical, and never touches an unparseable file.
    /// </summary>
    private static void TestRuntimeConfigurationQuotedKeys()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-tomlquoted-" + Guid.NewGuid().ToString("N"));
        var config = Path.Combine(root, RuntimeConfiguration.ConfigFileName);
        var owned = Path.Combine(root, "Owned Location");
        var fullOwned = Path.GetFullPath(owned);
        try
        {
            Directory.CreateDirectory(owned);
            foreach (var header in new[] { "[\"paths\"]", "[ 'paths' ]", "[paths]" })
            foreach (var key in new[] { "\"dvd_root\"", "'dvd_root'", "\"dvd\\u005Froot\"", "dvd_root" })
            {
                File.WriteAllText(config,
                    $"# top\r\n[video]\r\nwidescreen = true # keep\r\n\r\n{header}\r\n  {key}=\"D:\\\\Old\" # note\r\nother = 1\r\n");
                RuntimeConfiguration.SetDvdRoot(config, owned);
                var text = File.ReadAllText(config);
                var expected = $"# top\r\n[video]\r\nwidescreen = true # keep\r\n\r\n{header}\r\n  {key}=" +
                               $"\"{fullOwned.Replace("\\", "\\\\")}\" # note\r\nother = 1\r\n";
                if (text != expected)
                    throw new Exception($"{header} {key} was not replaced in place:\r\n{text}");
                if (RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != fullOwned)
                    throw new Exception($"The replaced {key} could not be read back.");
            }

            File.WriteAllText(config, "[paths]\r\nother = 1\r\n\r\n# next\r\n[video]\r\nx = 2");
            RuntimeConfiguration.SetDvdRoot(config, owned);
            var appended = File.ReadAllText(config);
            if (!appended.StartsWith("[paths]\r\nother = 1\r\ndvd_root = ", StringComparison.Ordinal) ||
                !appended.EndsWith("\r\n\r\n# next\r\n[video]\r\nx = 2", StringComparison.Ordinal))
                throw new Exception("A missing key was not appended to its section:\r\n" + appended);

            File.WriteAllText(config, "dvd_root = \"D:\\\\Root\"\r\n[video]\r\nx = 2\r\n");
            RuntimeConfiguration.SetDvdRoot(config, owned);
            var created = File.ReadAllText(config);
            if (!created.StartsWith("dvd_root = \"D:\\\\Root\"\r\n[video]\r\nx = 2\r\n\r\n[paths]\r\n", StringComparison.Ordinal) ||
                RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != fullOwned)
                throw new Exception("A missing section was not created without touching a same-named root key:\r\n" + created);

            File.Delete(config);
            RuntimeConfiguration.SetDvdRoot(config, owned);
            if (RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != fullOwned)
                throw new Exception("A missing config file was not created.");

            const string broken = "[paths]\r\ndvd_root = 1\r\ndvd_root = 2\r\n";
            File.WriteAllText(config, broken);
            RuntimeConfiguration.SetDvdRoot(config, owned);
            if (RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != fullOwned)
                throw new Exception("An unparseable config was not replaced.");
            if (File.ReadAllText(config + ".corrupt") != broken)
                throw new Exception("An unparseable config was not kept aside unchanged.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// One location rule set covers both an installation directory and a portable root, so the
    /// rejections a portable install performs are the ones an ordinary install performs too.
    /// </summary>
    private static void TestInstallLocationValidation()
    {
        void Rejects(string description, string path)
        {
            try
            {
                FileSystemUtilities.EnsureUsableLocation(path, "The installation folder");
                throw new Exception(description + " was accepted as an install location.");
            }
            catch (InvalidOperationException) { }
        }

        FileSystemUtilities.EnsureUsableLocation("C:\\Games\\WiiCompiled\\Install", "The installation folder");
        Rejects("A network path", "\\\\server\\share\\WiiCompiled");
        Rejects("An over-long path", "C:\\" + new string('w', 200));
        Rejects("A drive root", "C:\\");
        Rejects("A folder inside Windows",
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "WiiCompiled"));
        Rejects("The user profile itself",
            Environment.GetFolderPath(Environment.SpecialFolder.UserProfile));
        // The two entry points must not have separate opinions about any of the above.
        foreach (var rejected in new[] { "\\\\server\\share\\WiiCompiled", "C:\\" })
        {
            try
            {
                PortableRoot.EnsureUsableRoot(rejected);
                throw new Exception($"{rejected} was accepted as a portable root.");
            }
            catch (InvalidOperationException) { }
        }
    }

    private static void TestCommandLineContract()
    {
        void Rejects(string description, params string[] args)
        {
            try
            {
                CommandLine.Parse(args);
                throw new Exception(description + " was accepted.");
            }
            catch (ArgumentException) { }
        }

        var version = CommandLine.Parse(["--version"]);
        if (version.Mode != AppMode.Version) throw new Exception("--version was not recognised.");

        var silent = CommandLine.Parse([
            "--silent", "--game", "game.iso", "--install-dir", "C:\\Games\\MKW",
            "--progress-json", "--retro-dir", "D:\\RetroRewind", "--skip-retro-wfc-payload"
        ]);

        if (silent.Mode != AppMode.SilentInstall || !silent.ProgressJson ||
            silent.RetroDirectoryPath != "D:\\RetroRewind" ||
            silent.RetroWfcPayloadMode != RetroWfcPayloadMode.Skipped)
            throw new Exception("The silent install contract did not parse.");

        var launch = CommandLine.Parse(["--launch-base"]);
        if (launch.Mode != AppMode.LaunchBase)
            throw new Exception("The launch contract did not parse.");
        Rejects("runtime argument forwarding", "--launch-base", "--", "--windowed");

        if (CommandLine.Parse(["--launch-retro"]).Mode != AppMode.LaunchRetro)
            throw new Exception("--launch-retro was not recognised.");

        var check = CommandLine.Parse([
            "--check-products", "--install-dir", "C:\\Games\\MKW", "--retro-dir", "D:\\RetroRewind",
            "--progress-json"
        ]);
        if (check.Mode != AppMode.CheckProducts || check.RetroDirectoryPath != "D:\\RetroRewind" ||
            check.RetroWfcPayloadMode != RetroWfcPayloadMode.NotApplicable)
            throw new Exception("The product check contract did not parse.");

        var retroRepair = CommandLine.Parse([
            "--repair-products", "--install-dir", "C:\\Games\\MKW", "--retro-dir", "D:\\RetroRewind",
            "--download-retro-wfc-payload", "--progress-json"
        ]);
        if (retroRepair.Mode != AppMode.RepairProducts ||
            retroRepair.RetroDirectoryPath != "D:\\RetroRewind" ||
            retroRepair.RetroWfcPayloadMode != RetroWfcPayloadMode.Online)
            throw new Exception("The Retro Rewind repair contract did not parse.");

        var restore = CommandLine.Parse(["--rollback", "--install-dir", "C:\\Games\\MKW", "--progress-json"]);
        if (restore.Mode != AppMode.Rollback || !restore.ProgressJson)
            throw new Exception("The restore contract did not parse.");
        Rejects("Going back without an installation", "--rollback");

        Rejects("An unknown Retro Rewind source flag", "--silent", "--game", "g.iso", "--retro-zip",
            "a.zip", "--skip-retro-wfc-payload");
        Rejects("--progress-json outside an install", "--launch-base", "--progress-json");
        // The NAND flag is gone: Wheel Wizard writes paths.nand_root into Config.toml itself.
        Rejects("The removed NAND flag", "--silent", "--game", "g.iso", "--nand-dir", "D:\\Wii");
        Rejects("A payload option without the canonical Retro Rewind folder", "--silent", "--game",
            "g.iso", "--skip-retro-wfc-payload");
        Rejects("A Retro Rewind folder without a payload decision", "--silent", "--game", "g.iso",
            "--retro-dir", "b");
        Rejects("Repair without an installation", "--repair-products", "--retro-dir", "rr",
            "--skip-retro-wfc-payload", "--progress-json");
        Rejects("Repair without the canonical Retro Rewind folder", "--repair-products",
            "--install-dir", "fixed", "--progress-json");
        Rejects("Retro Rewind repair without a payload decision", "--repair-products", "--install-dir", "fixed",
            "--retro-dir", "rr", "--progress-json");
        Rejects("A repair payload option without the canonical folder", "--repair-products",
            "--install-dir", "fixed", "--skip-retro-wfc-payload", "--progress-json");

        var portable = CommandLine.Parse([
            "--silent", "--game", "game.iso", "--install-dir", "D:\\Games\\Recomp\\Install",
            "--portable", "--progress-json"
        ]);
        if (portable.Mode != AppMode.SilentInstall || !portable.Portable)
            throw new Exception("The portable install contract did not parse.");

        Rejects("--portable without an install directory", "--silent", "--game", "g.iso", "--portable");
        Rejects("--portable outside an install", "--check-products", "--install-dir", "fixed", "--portable");
        // The config verbs are gone: WheelWizard reads and writes Config.toml directly now.
        Rejects("The removed configuration read verb", "--get-config");
        Rejects("The removed configuration write verb", "--set-config", "--install-dir", "fixed");
        // Only the removed clang toolchain needed these.
        Rejects("The removed payload identity command", "--emit-payload-identities", "--payload-root", "fixed");
        Rejects("A bare setting assignment", "--check-products", "video.show_fps=true");
    }

    /// <summary>
    /// Wheel Wizard probes --version before it trusts a downloaded setup, so the probe must answer
    /// even where the setup itself refuses to run.
    /// </summary>
    private static void TestVersionProbeOnUnsupportedHost()
    {
        var hostChecks = 0;
        void Unsupported()
        {
            hostChecks++;
            throw new PlatformNotSupportedException("unsupported host");
        }

        (int Code, string Out, string Error) Invoke(params string[] args)
        {
            var (originalOut, originalError) = (Console.Out, Console.Error);
            var (output, error) = (new StringWriter(), new StringWriter());
            Console.SetOut(output);
            Console.SetError(error);
            try { return (Program.Run(args, Unsupported), output.ToString(), error.ToString()); }
            finally
            {
                Console.SetOut(originalOut);
                Console.SetError(originalError);
            }
        }

        var version = Invoke("--version");
        if (version.Code != 0 || version.Out.Trim() != ProductInfo.Version)
            throw new Exception($"--version failed on an unsupported host: {version.Code} {version.Error.Trim()}");

        var install = Invoke("--silent", "--game", "g.iso", "--install-dir",
            Path.Combine(Path.GetTempPath(), "mkwc-unsupported-" + Guid.NewGuid().ToString("N")));
        if (install.Code == 0 || hostChecks == 0 || !install.Error.Contains("unsupported host"))
            throw new Exception("An install ran on an unsupported host.");
    }

    /// <summary>
    /// The marker walk-up is the one thing both languages must agree on. The depth bound keeps an
    /// unrelated marker high up a drive from capturing an ordinary installation.
    /// </summary>
    private static void TestPortableRootDiscovery()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-portable-" + Guid.NewGuid().ToString("N"));
        try
        {
            var install = Path.Combine(root, "Install");
            var deep = Path.Combine(install, "Base", "config", "a", "b", "c");
            Directory.CreateDirectory(deep);

            if (PortableRoot.TryFind(install) is not null)
                throw new Exception("A directory without the marker was treated as portable.");

            File.WriteAllText(Path.Combine(root, PortableRoot.MarkerFileName), "portable");
            if (PortableRoot.TryFind(root) != root)
                throw new Exception("The marker directory itself was not recognised as the root.");
            if (PortableRoot.TryFind(install) != root)
                throw new Exception("The install directory did not resolve to its portable root.");
            if (PortableRoot.TryFind(Path.Combine(install, "Base", "config", "a")) != root)
                throw new Exception("A path within the depth bound did not resolve to its portable root.");
            if (PortableRoot.TryFind(deep) is not null)
                throw new Exception("The portable search walked further up than its depth bound.");

            if (!PortableRoot.Contains(root, Path.Combine(install, "GameAssets", "DATA")) ||
                PortableRoot.Contains(root, Path.Combine(Path.GetTempPath(), "elsewhere")))
                throw new Exception("Portable containment did not classify paths correctly.");

            try
            {
                PortableRoot.EnsureUsableRoot(Path.GetPathRoot(root)!);
                throw new Exception("A drive root was accepted as a portable root.");
            }
            catch (InvalidOperationException) { }
            try
            {
                PortableRoot.EnsureUsableRoot(
                    Environment.GetFolderPath(Environment.SpecialFolder.UserProfile));
                throw new Exception("A well-known system folder was accepted as a portable root.");
            }
            catch (InvalidOperationException) { }
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// A rejected game image must not turn the destination's parent into a portable root. Otherwise
    /// the marker walk-up would redirect unrelated later installs into this root's UserData.
    /// </summary>
    private static void TestPortableValidationFailureLeavesNoMarker()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-portable-rejected-" + Guid.NewGuid().ToString("N"));
        var game = Path.Combine(root, "not-a-disc-image.wad");
        try
        {
            Directory.CreateDirectory(root);
            File.WriteAllBytes(game, [0]);
            var options = new InstallOptions
            {
                GamePath = game,
                InstallDirectory = Path.Combine(root, PortableRoot.InstallDirectoryName),
                Portable = true
            };

            try
            {
                new InstallerEngine(new DelegatingInstallReporter(_ => { }))
                    .InstallAsync(options).GetAwaiter().GetResult();
                throw new Exception("An unsupported game image was accepted.");
            }
            catch (InvalidDataException) { }

            if (File.Exists(Path.Combine(root, PortableRoot.MarkerFileName)))
                throw new Exception("A failed portable install left its marker behind.");
            if (Directory.Exists(PortableRoot.UserDataDirectory(root)))
                throw new Exception("A failed portable install left its UserData directory behind.");
            if (PortableRoot.TryFind(options.InstallDirectory) is not null)
                throw new Exception("A failed portable install captured later installs under its parent.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestShortcutCleanupIsBestEffort()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-shortcuts-" + Guid.NewGuid().ToString("N"));
        try
        {
            Directory.CreateDirectory(root);
            // File.Delete cannot delete a directory. This deterministically forces the first cleanup
            // to fail while the remaining independently guarded targets must still be attempted.
            var firstShortcut = Path.Combine(root, "first.lnk");
            Directory.CreateDirectory(firstShortcut);
            var secondShortcut = Path.Combine(root, "second.lnk");
            File.WriteAllText(secondShortcut, "shortcut");

            try
            {
                ShellIntegration.RemoveShortcuts([firstShortcut, secondShortcut]);
                throw new Exception("A shortcut deletion failure was not reported.");
            }
            catch (AggregateException) { }

            if (File.Exists(secondShortcut))
                throw new Exception("One failed shortcut deletion prevented the next file deletion.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestMissingLaunchPath()
    {
        var root = Directory.CreateTempSubdirectory("mkwc-launch-");
        try
        {
            PortableRoot.Create(root.FullName);
            var install = new Installation(Path.Combine(root.FullName, "Install"));
            var config = install.ConfigPath;
            const string original = "[video]\nwidescreen = true\n[paths]\nretro_rewind_root = '../RetroRewind6'\n";
            File.WriteAllText(config, original);
            try
            {
                GameLaunchService.PrepareGameData(install);
                throw new Exception("Missing game data was accepted.");
            }
            catch (InvalidDataException) { }
            if (File.ReadAllText(config) != original)
                throw new Exception("A missing installation changed the configuration.");

            var sys = Directory.CreateDirectory(Path.Combine(install.GameDataDirectory, "sys"));
            File.WriteAllBytes(Path.Combine(sys.FullName, "fst.bin"), [1]);
            GameLaunchService.PrepareGameData(install);
            if (RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != install.GameDataDirectory ||
                !File.ReadAllText(config).StartsWith(original, StringComparison.Ordinal))
                throw new Exception("The installed game data path was not restored alongside existing settings.");

            var custom = original + "dvd_root = '../custom' # intentional\n";
            File.WriteAllText(config, custom);
            GameLaunchService.PrepareGameData(install);
            if (File.ReadAllText(config) != custom)
                throw new Exception("Launch overwrote an explicit disc path.");

            foreach (var paths in new[] { "paths.nand_root = '../NAND'", "paths = { nand_root = '../NAND' }" })
            {
                File.WriteAllText(config, paths + "\n[video]\nwidescreen = true\n");
                GameLaunchService.PrepareGameData(install);
                var repaired = File.ReadAllText(config);
                if (RuntimeConfiguration.GetResolvedPath(config, "dvd_root") != install.GameDataDirectory ||
                    RuntimeConfiguration.GetPath(config, "nand_root") != "../NAND" ||
                    !repaired.Contains("widescreen = true", StringComparison.Ordinal))
                    throw new Exception("Launch failed to repair the disc path alongside " + paths);
                GameLaunchService.PrepareGameData(install);
                if (File.ReadAllText(config) != repaired)
                    throw new Exception("A second launch changed the repaired configuration.");
                RuntimeConfiguration.RemoveDvdRootIfOwned(config, install.GameDataDirectory);
                if (RuntimeConfiguration.GetPath(config, "dvd_root") != null ||
                    RuntimeConfiguration.GetPath(config, "nand_root") != "../NAND")
                    throw new Exception("Removing the repaired disc path changed other settings.");
            }

            const string damaged = "[paths]\ndvd_root = \"unfinished\n";
            File.WriteAllText(config, damaged);
            try
            {
                GameLaunchService.PrepareGameData(install);
                throw new Exception("Launch accepted a malformed configuration.");
            }
            catch (InvalidDataException) { }
            if (File.ReadAllText(config) != damaged || File.Exists(config + ".corrupt"))
                throw new Exception("Launch replaced a malformed configuration.");
        }
        finally { root.Delete(recursive: true); }
    }

    /// <summary>
    /// The configuration location is a property of the installation, not of this process: an install
    /// under a portable root uses that root's UserData, everything else the shared per-user file.
    /// </summary>
    private static void TestPortableConfigPathResolution()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-portable-config-" + Guid.NewGuid().ToString("N"));
        try
        {
            var install = Path.Combine(root, "Install");
            Directory.CreateDirectory(install);
            if (!RuntimeConfiguration.ResolveConfigPath(install)
                    .Equals(RuntimeConfiguration.ApplicationDataConfigPath, StringComparison.OrdinalIgnoreCase))
                throw new Exception("A non-portable installation did not use per-user application data.");

            var created = PortableRoot.Create(root);
            if (!Directory.Exists(PortableRoot.UserDataDirectory(created)) ||
                !File.Exists(Path.Combine(created, PortableRoot.MarkerFileName)))
                throw new Exception("Creating a portable root did not produce its marker and user data.");

            var expected = Path.Combine(root, PortableRoot.UserDataDirectoryName, "Config.toml");
            if (!RuntimeConfiguration.ResolveConfigPath(install)
                    .Equals(expected, StringComparison.OrdinalIgnoreCase))
                throw new Exception("A portable installation did not use its own UserData configuration.");
            if (!new Installation(install).ConfigPath.Equals(expected, StringComparison.OrdinalIgnoreCase))
                throw new Exception("The installation did not report its portable configuration path.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// A portable installation stores every path inside its root relative to the configuration
    /// directory, so the whole tree survives being moved. Ownership decisions must therefore compare
    /// resolved paths, not stored text.
    /// </summary>
    private static void TestPortableRelativePathSettings()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-portable-paths-" + Guid.NewGuid().ToString("N"));
        try
        {
            PortableRoot.Create(root);
            var install = Path.Combine(root, "Install");
            var config = Path.Combine(root, PortableRoot.UserDataDirectoryName, "Config.toml");
            var dvdRoot = Path.Combine(install, "GameAssets", "DATA");
            var outsideRetro = Path.Combine(Path.GetTempPath(), "mkwc-outside-" + Guid.NewGuid().ToString("N"));
            var insideRetro = Path.Combine(root, "RetroRewind6");

            RuntimeConfiguration.SetDvdRoot(config, dvdRoot);
            var stored = RuntimeConfiguration.GetPath(config, "dvd_root");
            if (stored is null || Path.IsPathRooted(stored))
                throw new Exception("A path inside the portable root was stored absolute.");
            if (stored.Contains('\\', StringComparison.Ordinal))
                throw new Exception("A relative path was not stored with the canonical forward slashes.");
            if (!RuntimeConfiguration.GetResolvedPath(config, "dvd_root")!
                    .Equals(Path.GetFullPath(dvdRoot), StringComparison.OrdinalIgnoreCase))
                throw new Exception("A relative dvd_root did not resolve against the configuration directory.");

            RuntimeConfiguration.SetRetroRewindRoot(config, insideRetro);
            if (Path.IsPathRooted(RuntimeConfiguration.GetPath(config, "retro_rewind_root")!))
                throw new Exception("A Retro Rewind root inside the portable root was stored absolute.");
            RuntimeConfiguration.SetRetroRewindRoot(config, outsideRetro);
            if (!Path.IsPathRooted(RuntimeConfiguration.GetPath(config, "retro_rewind_root")!))
                throw new Exception("A Retro Rewind root outside the portable root was stored relative.");

            RuntimeConfiguration.RemoveDvdRootIfOwned(config, Path.Combine(install, "Elsewhere"));
            if (RuntimeConfiguration.GetPath(config, "dvd_root") is null)
                throw new Exception("A relative dvd_root owned by someone else was removed.");
            RuntimeConfiguration.RemoveDvdRootIfOwned(config, dvdRoot);
            if (RuntimeConfiguration.GetPath(config, "dvd_root") is not null)
                throw new Exception("A relative dvd_root this installation owns was not removed.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    /// <summary>
    /// A portable root can be moved. Healing adopts the directory the installation was actually found
    /// in and discards the location-bound native build cache - and must never touch a non-portable
    /// installation, where the same disagreement is a real problem to report.
    /// </summary>
    private static void TestPortableMoveHealing()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-move-" + Guid.NewGuid().ToString("N"));
        try
        {
            var install = Path.Combine(root, "Install");
            var statePath = Path.Combine(install, "install-state.json");
            JsonState.Write(statePath, new InstallState { InstallDir = "D:\\Old\\Install" });

            var plain = new Installation(install);
            if (PortableInstallHealing.HealMovedInstall(plain))
                throw new Exception("A non-portable installation was healed.");

            PortableRoot.Create(root);
            var portable = new Installation(install);
            if (!PortableInstallHealing.HealMovedInstall(portable))
                throw new Exception("A moved portable installation was not healed.");
            var healed = portable.ReadInstallState();
            if (healed is null || !healed.InstallDir.Equals(portable.Root, StringComparison.OrdinalIgnoreCase))
                throw new Exception("Healing did not adopt the actual installation directory.");

            if (PortableInstallHealing.HealMovedInstall(portable))
                throw new Exception("An installation already at its recorded location was healed again.");
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestCanonicalRetroRewindResolution()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-retro-" + Guid.NewGuid().ToString("N"));
        try
        {
            var package = Path.Combine(root, "wrapper", "RetroRewind6");
            Directory.CreateDirectory(Path.Combine(package, "Binaries"));
            File.WriteAllText(Path.Combine(package, "Binaries", "Code.pul"), "pretend-kamek");
            File.WriteAllText(Path.Combine(package, "version.txt"), "1.2.3");

            // The canonical folder may be named directly, or reached through the one permitted
            // wrapper level; all three selections resolve to exactly the same installation.
            foreach (var selection in new[] { package, Path.Combine(root, "wrapper"), root })
            {
                var resolved = RetroRewindSource.ResolveRetroRewind6(selection);
                if (!resolved.Equals(Path.GetFullPath(package), StringComparison.OrdinalIgnoreCase))
                    throw new Exception($"Selecting {selection} resolved to {resolved}.");
            }

            try
            {
                _ = RetroRewindSource.ResolveRetroRewind6(Path.Combine(package, "Binaries"));
                throw new Exception("A folder without Code.pul was accepted.");
            }
            catch (InvalidDataException) { }
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestRetroWfcPayloadValidation()
    {
        var root = Path.Combine(Path.GetTempPath(), "mkwc-wfc-snapshot-" + Guid.NewGuid().ToString("N"));
        try
        {
            using var signingRsa = RSA.Create(2048);
            var signingKey = signingRsa.ExportParameters(includePrivateParameters: false);
            byte[] SignedPayload(string payloadGame)
            {
                var image = new byte[0x150];
                "WWFC/Payload"u8.CopyTo(image);
                BinaryPrimitives.WriteUInt32BigEndian(image.AsSpan(0x0C), (uint)image.Length);
                System.Text.Encoding.ASCII.GetBytes(payloadGame).CopyTo(image, 0x138);
                image[^1] = 0x5A;
                signingRsa.SignData(image.AsSpan(0x110), HashAlgorithmName.SHA256,
                    RSASignaturePadding.Pkcs1).CopyTo(image.AsSpan(0x10));
                return image;
            }

            // Every supported release has its own endpoint and staged file, and a payload staged for
            // one region never validates as another region's.
            var endpoints = new HashSet<string>(StringComparer.Ordinal);
            foreach (var gameId in RetroWfcPayload.SupportedGameIds)
            {
                var endpoint = RetroWfcPayload.PayloadUri(gameId);
                InputValidation.ValidateRetroWfcPayloadUri(endpoint);
                if (!endpoints.Add(endpoint))
                    throw new Exception($"{gameId} shares another release's Retro-WFC endpoint.");
                try
                {
                    InputValidation.ValidateRetroWfcPayloadUri(endpoint + "&extra=1");
                    throw new Exception("A non-canonical Retro-WFC endpoint was accepted.");
                }
                catch (InvalidDataException) { }

                var regionalRoot = Path.Combine(root, "regional-" + gameId);
                var regionalPath = Path.Combine(regionalRoot, RetroWfcPayload.PayloadRelativePath(gameId));
                Directory.CreateDirectory(Path.GetDirectoryName(regionalPath)!);
                File.WriteAllBytes(regionalPath, SignedPayload(RetroWfcPayload.PayloadGame(gameId)));
                if (InputValidation.ResolveRetroWfcPayloadFile(regionalRoot, gameId, signingKey) != regionalPath)
                    throw new Exception($"{gameId} did not resolve its own staged payload file.");
                foreach (var otherGameId in RetroWfcPayload.SupportedGameIds.Where(other => other != gameId))
                {
                    var foreignRoot = Path.Combine(root, $"foreign-{gameId}-{otherGameId}");
                    var foreignPath = Path.Combine(foreignRoot, RetroWfcPayload.PayloadRelativePath(otherGameId));
                    Directory.CreateDirectory(Path.GetDirectoryName(foreignPath)!);
                    File.WriteAllBytes(foreignPath, SignedPayload(RetroWfcPayload.PayloadGame(gameId)));
                    try
                    {
                        _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(foreignRoot, otherGameId,
                            signingKey);
                        throw new Exception($"A {gameId} payload was accepted for {otherGameId}.");
                    }
                    catch (InvalidDataException) { }
                    try
                    {
                        _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(regionalRoot, otherGameId,
                            signingKey);
                        throw new Exception($"{otherGameId} accepted a directory staged only for {gameId}.");
                    }
                    catch (InvalidDataException) { }
                }
            }
            try
            {
                _ = RetroWfcPayload.PayloadUri("RMCK01");
                throw new Exception("An unsupported release has a Retro-WFC endpoint.");
            }
            catch (InvalidDataException) { }

            const string gameUnderTest = "RMCE01";
            var payloadRoot = Path.Combine(root, "download");
            var payloadPath = Path.Combine(payloadRoot, RetroWfcPayload.PayloadRelativePath(gameUnderTest));
            Directory.CreateDirectory(Path.GetDirectoryName(payloadPath)!);
            var bytes = SignedPayload(RetroWfcPayload.PayloadGame(gameUnderTest));
            File.WriteAllBytes(payloadPath, bytes);
            _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(payloadRoot, gameUnderTest, signingKey);
            try
            {
                _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(payloadRoot, gameUnderTest);
                throw new Exception("A payload signed by a foreign key passed the pinned production key.");
            }
            catch (InvalidDataException) { }
            bytes[0x0F]++;
            File.WriteAllBytes(payloadPath, bytes);
            try
            {
                _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(payloadRoot, gameUnderTest, signingKey);
                throw new Exception("A payload with a malformed declared length was accepted.");
            }
            catch (InvalidDataException) { }

            bytes[0x0F]--;
            bytes[^1] ^= 1;
            File.WriteAllBytes(payloadPath, bytes);
            try
            {
                _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(payloadRoot, gameUnderTest, signingKey);
                throw new Exception("A payload with tampered signed content was accepted.");
            }
            catch (InvalidDataException) { }

            bytes[^1] ^= 1;
            bytes[0] = 0;
            File.WriteAllBytes(payloadPath, bytes);
            try
            {
                _ = InputValidation.ValidateStagedRetroWfcPayloadDirectory(payloadRoot, gameUnderTest, signingKey);
                throw new Exception("A payload with a malformed header was accepted.");
            }
            catch (InvalidDataException) { }
        }
        finally
        {
            if (Directory.Exists(root)) Directory.Delete(root, recursive: true);
        }
    }

    private static void TestAppControlBlockDetection()
    {
        foreach (var code in new[] { 4551, 1260 })
        {
            var block = new System.ComponentModel.Win32Exception(code);
            if (InstallFailureCodes.For(block) != "app-control-blocked" ||
                InstallFailureCodes.For(new AppControlBlockedException("blocked", block)) != "app-control-blocked")
                throw new Exception($"App Control failure {code} was not reported to the launcher.");
        }
        if (InstallFailureCodes.For(new IOException("full", unchecked((int)0x80070070))) != "disk-full" ||
            InstallFailureCodes.For(new IOException("locked", unchecked((int)0x80070020))) != null)
            throw new Exception("Disk-full errors must be distinguished from file locks.");
        var full = NodToolFailure.Create("extract", "Failed: writing output (os error 112)", "game.rvz");
        if (InstallFailureCodes.For(full) != "disk-full" || NodToolFailure.IsDamagedImage(full))
            throw new Exception("A full extraction volume was not recognized.");
        // Malicious/unwanted verdicts and reputation-service outages must not advise turning protection off.
        foreach (var code in new[] { 2, 5, 193, 4550, 4552, 4556, 4557, 4559, 4560, 4580, 4581, 4582, 4583 })
            if (AppControlBlockedException.IsPolicyBlock(new System.ComponentModel.Win32Exception(code)))
                throw new Exception($"Start failure {code} was taken for an App Control refusal.");
        if (AppControlBlockedException.IsPolicyBlock(new InvalidOperationException("4551")))
            throw new Exception("A non-Win32 failure was taken for an App Control refusal.");
    }

    private static void TestInstallMoveTransientLockPolicy()
    {
        if (!InstallTransaction.IsTransientLock(new IOException("in use", unchecked((int)0x80070020))))
            throw new Exception("A sharing violation would not be retried.");
        if (!InstallTransaction.IsTransientLock(new IOException("locked", unchecked((int)0x80070021))))
            throw new Exception("A lock violation would not be retried.");
        if (!InstallTransaction.IsTransientLock(new UnauthorizedAccessException("denied")))
            throw new Exception("A transient access-denied would not be retried.");
        if (InstallTransaction.IsTransientLock(new IOException("disk full", unchecked((int)0x80070070))))
            throw new Exception("A permanent I/O failure would be retried.");
        if (InstallTransaction.IsTransientLock(new InvalidDataException("bad")))
            throw new Exception("A non-I/O failure would be retried.");
    }

    private static void TestHostCpuRequirement()
    {
        // Leaf 1 ecx, leaf 7 ebx, leaf 0x80000001 ecx of a v2-only and a v3 processor.
        const uint v2Leaf1 = (1u << 0) | (1u << 9) | (1u << 13) | (1u << 19) | (1u << 20) | (1u << 23);
        const uint v3Leaf1 = v2Leaf1 | (1u << 12) | (1u << 22) | (1u << 27) | (1u << 28) | (1u << 29);
        const uint v3Leaf7 = (1u << 3) | (1u << 5) | (1u << 8);
        Func<uint, uint[]> Cpu(uint maxBasic, uint leaf1, uint leaf7, uint extended) => leaf => leaf switch
        {
            0 => [maxBasic, 0, 0, 0],
            1 => [0, 0, leaf1, 0],
            7 => [0, leaf7, 0, 0],
            0x80000000u => [0x80000001u, 0, 0, 0],
            0x80000001u => [0, 0, extended, 0],
            _ => [0, 0, 0, 0]
        };
        var nehalem = Cpu(11, v2Leaf1, 0, 1u);
        var haswell = Cpu(13, v3Leaf1, v3Leaf7, 1u | (1u << 5));

        void Expect(IReadOnlyList<string> actual, string expected, string what)
        {
            if (string.Join(", ", actual) != expected)
                throw new Exception($"{what}: expected [{expected}], got [{string.Join(", ", actual)}].");
        }

        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V2, nehalem, false), "",
            "A v2 processor was rejected for the v2 build");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V3, nehalem, false),
            "FMA, MOVBE, OSXSAVE, AVX, F16C, BMI1, AVX2, BMI2, LZCNT", "A v2 processor for the v3 build");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V3, haswell, true), "",
            "A v3 processor was rejected");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V2, haswell, false), "",
            "A v3 processor was rejected for the v2 build");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V3, haswell, false),
            "operating system support for AVX register state (XCR0 YMM bits)", "Disabled AVX state");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V3, Cpu(6, v3Leaf1, v3Leaf7, 1u | (1u << 5)), true),
            "BMI1, AVX2, BMI2", "Unavailable leaf 7");
        Expect(HostCpuRequirement.FindMissingFeatures(X86CpuProfile.V2, Cpu(11, v2Leaf1, 0, 0), false),
            "LAHF-SAHF", "Missing LAHF/SAHF");

        if (HostCpuRequirement.SelectBuildProfile(nehalem, false) != X86CpuProfile.V2)
            throw new Exception("A v2 processor was not given the v2 build.");
        if (HostCpuRequirement.SelectBuildProfile(haswell, true) != X86CpuProfile.V3)
            throw new Exception("A v3 processor was not given the v3 build.");
        if (HostCpuRequirement.SelectBuildProfile(haswell, false) != X86CpuProfile.V2)
            throw new Exception("A v3 processor without AVX state was given the v3 build.");

        var message = HostCpuRequirement.Describe(X86CpuProfile.V3, ["AVX2"]);
        if (!message.Contains("x86-64-v3") || !message.Contains("Missing on this machine: AVX2"))
            throw new Exception("The unsupported-processor message lost its detail.");
    }

    private static void TestRetroWfcTransientRetryPolicy()
    {
        if (!InputValidation.IsTransientRetroWfcDownloadFailure(
                new HttpRequestException("Connection reset"), CancellationToken.None))
            throw new Exception("A transport failure would not receive its one retry.");
        if (!InputValidation.IsTransientRetroWfcDownloadFailure(
                new HttpRequestException("Service unavailable", null,
                    System.Net.HttpStatusCode.ServiceUnavailable), CancellationToken.None))
            throw new Exception("An HTTP 5xx response would not receive its one retry.");
        if (!InputValidation.IsTransientRetroWfcDownloadFailure(
                new TimeoutException("Timed out"), CancellationToken.None))
            throw new Exception("A download timeout would not receive its one retry.");
        if (InputValidation.IsTransientRetroWfcDownloadFailure(
                new HttpRequestException("Not found", null, System.Net.HttpStatusCode.NotFound),
                CancellationToken.None))
            throw new Exception("A permanent HTTP 4xx response would be retried.");
        if (InputValidation.IsTransientRetroWfcDownloadFailure(
                new InvalidDataException("Malformed payload"), CancellationToken.None))
            throw new Exception("A malformed payload would be retried.");

        using var cancelled = new CancellationTokenSource();
        cancelled.Cancel();
        if (InputValidation.IsTransientRetroWfcDownloadFailure(
                new TimeoutException("Cancelled"), cancelled.Token))
            throw new Exception("Caller cancellation would be retried.");
    }

    private static void TestInstallTransactionRollback()
    {
        var parent = Path.Combine(Path.GetTempPath(),
            "mkwc-transaction-self-test-" + Guid.NewGuid().ToString("N"));
        var installRoot = Path.Combine(parent, "install");
        var liveComponent = Path.Combine(installRoot, "Component");
        var preparedComponent = Path.Combine(parent, "prepared-component");
        var preparedFile = Path.Combine(parent, "prepared-added.json");
        var addedFile = Path.Combine(installRoot, "added.json");
        try
        {
            Directory.CreateDirectory(Path.Combine(liveComponent, "nested"));
            File.WriteAllText(Path.Combine(liveComponent, "nested", "original.txt"), "original-bytes");
            File.WriteAllText(Path.Combine(installRoot, "untouched.txt"), "untouched-bytes");
            Directory.CreateDirectory(preparedComponent);
            File.WriteAllText(Path.Combine(preparedComponent, "replacement.txt"), "replacement-bytes");
            File.WriteAllText(preparedFile, "new-live-file");

            using (var transaction = InstallTransaction.Begin(installRoot, null,
                       InstallTransactionEntry.Directory(preparedComponent, liveComponent),
                       InstallTransactionEntry.File(preparedFile, addedFile)))
            {
                transaction.Publish();
                if (!File.Exists(Path.Combine(liveComponent, "replacement.txt")) ||
                    File.Exists(Path.Combine(liveComponent, "nested", "original.txt")) ||
                    File.ReadAllText(addedFile) != "new-live-file")
                    throw new Exception("The transaction did not publish its prepared replacements.");
                // Deliberately omit Commit. Dispose must restore the exact pre-transaction tree.
            }

            var original = Path.Combine(liveComponent, "nested", "original.txt");
            if (!File.Exists(original) || File.ReadAllText(original) != "original-bytes" ||
                File.Exists(Path.Combine(liveComponent, "replacement.txt")) || File.Exists(addedFile) ||
                Directory.Exists(preparedComponent) || File.Exists(preparedFile) ||
                File.ReadAllText(Path.Combine(installRoot, "untouched.txt")) != "untouched-bytes")
                throw new Exception("Disposing an uncommitted transaction did not restore the exact original tree.");
            if (File.Exists(InstallOperationPaths.GetJournalPath(installRoot)))
                throw new Exception("A rolled-back transaction left its journal behind.");
        }
        finally
        {
            if (Directory.Exists(parent)) Directory.Delete(parent, recursive: true);
        }
    }

    private static void TestInstallScratchRecovery()
    {
        var parent = Path.Combine(Path.GetTempPath(),
            "mkwc-scratch-self-test-" + Guid.NewGuid().ToString("N"));
        var installRoot = Path.Combine(parent, "install");
        var otherInstallRoot = Path.Combine(parent, "other-install");
        InstallScratchSpace? scratch = null;
        InstallScratchSpace? otherScratch = null;
        try
        {
            Directory.CreateDirectory(installRoot);
            Directory.CreateDirectory(otherInstallRoot);
            scratch = InstallScratchSpace.CreateSibling(installRoot);
            File.WriteAllText(Path.Combine(scratch.Root, "owned.txt"), "owned");

            // Scratch is keyed by the installation's scope id, so a neighbouring installation's
            // scratch lives beside it under a different prefix and must survive this recovery.
            otherScratch = InstallScratchSpace.CreateSibling(otherInstallRoot);
            var sentinel = Path.Combine(otherScratch.Root, "preserve.txt");
            File.WriteAllText(sentinel, "preserve");

            using (InstallOperationLock.Acquire(installRoot))
            {
                if (Directory.Exists(scratch.Root))
                    throw new Exception("Lock acquisition did not recover this installation's scratch space.");
                if (!File.Exists(sentinel) || File.ReadAllText(sentinel) != "preserve")
                    throw new Exception("Scratch recovery removed another installation's scratch space.");
            }
        }
        finally
        {
            scratch?.Dispose();
            otherScratch?.Dispose();
            if (Directory.Exists(parent)) Directory.Delete(parent, recursive: true);
        }
    }

    private static void TestLockedScratchRecovery() => WithTempDirectory("locked-scratch", parent =>
    {
        var install = Directory.CreateDirectory(Path.Combine(parent, "install")).FullName;
        using var abandoned = InstallScratchSpace.CreateSibling(install);
        using var removable = InstallScratchSpace.CreateInsideInstall(install);
        var held = Path.Combine(abandoned.Root, "held.txt");
        File.WriteAllText(held, "old build");
        var diagnostics = new List<string>();
        using (File.OpenRead(held))
        using (InstallOperationLock.Acquire(install, new DelegatingInstallReporter(diagnostics.Add)))
        {
            if (!File.Exists(held) || !diagnostics.Any(line =>
                    line.StartsWith("Scratch cleanup is pending", StringComparison.Ordinal)))
                throw new Exception("A locked scratch directory was not reported for later cleanup.");
            if (Directory.Exists(removable.Root))
                throw new Exception("A locked scratch directory prevented cleanup of another directory.");
        }

        using var operation = InstallOperationLock.Acquire(install);
        if (Directory.Exists(abandoned.Root))
            throw new Exception("The next operation did not clean up the released scratch directory.");
    });

    private static void Test(string name, Action action, List<string> failures)
    {
        try { action(); }
        catch (Exception ex) { failures.Add($"{name}: {ex.Message}"); }
    }
}
