using System.Runtime.InteropServices;
using WiiCompiled.Builder.Objects;

namespace WiiCompiled.Builder;

/// <summary>a kind of computer that has an sdk of its own.</summary>
/// <param name="Target">what the code generator calls its system.</param>
/// <param name="Linker">the name of the linker in the sdk, which also decides how it behaves.</param>
public sealed record SdkPlatform(string Rid, string Target, ObjectTarget Objects, string Linker)
{
    /// <summary>the one this program runs on.</summary>
    public static SdkPlatform Current => Find(
        OperatingSystem.IsWindows() ? OSPlatform.Windows : OperatingSystem.IsMacOS() ? OSPlatform.OSX : OSPlatform.Linux,
        RuntimeInformation.ProcessArchitecture) ??
        throw new BuildException(BuildError.Unsupported, "Games can only be built on 64-bit Windows and Linux PCs and on Macs with Apple Silicon.");

    internal static SdkPlatform? Find(OSPlatform system, Architecture processor)
    {
        if (system == OSPlatform.Windows && processor == Architecture.X64) return new("win-x64", "windows", ObjectTarget.Windows, "ld.lld");
        if (system == OSPlatform.Linux && processor == Architecture.X64) return new("linux-x64", "linux", ObjectTarget.Linux, "ld.lld");
        if (system == OSPlatform.Linux && processor == Architecture.Arm64) return new("linux-arm64", "linux", ObjectTarget.LinuxArm64, "ld.lld");
        if (system == OSPlatform.OSX && processor == Architecture.Arm64) return new("osx-arm64", "macos", ObjectTarget.MacOSArm64, "ld64.lld");
        return null;
    }
}
