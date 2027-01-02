using WiiCompiled.Setup.Products;

namespace WiiCompiled.Setup.Linux;

/// <summary>freedesktop.org .desktop application-menu entries, the Linux counterpart of Windows' shortcuts.</summary>
internal static class DesktopEntry
{
    private static string PathFor(string applications, string profile) =>
        Path.Combine(applications, $"wiicompiled-{profile}.desktop");

    /// <param name="savedCode">The game runs with the code files it was made from, see <see cref="ProductState.UsesSavedCode"/>.</param>
    public static void Create(string applications, string profile, string displayName, string exePath, string iconPath, bool savedCode)
    {
        // The game itself is started, each product has its own entry. Unquoted: the Desktop Entry
        // spec's Exec grammar doesn't take a bare '"'-wrapped path.
        Directory.CreateDirectory(applications);
        var contents =
            "[Desktop Entry]\n" +
            "Type=Application\n" +
            $"Name={displayName}\n" +
            $"Exec={(savedCode ? $"env {ProductState.SavedCodeVariable}=1 " : "")}{exePath}\n" +
            $"Icon={Path.GetFullPath(iconPath)}\n" +
            $"StartupWMClass=wiicompiled-{profile}\n" +
            "Categories=Game;\n" +
            "Terminal=false\n";
        File.WriteAllText(PathFor(applications, profile), contents);
    }

    public static void Remove(string applications, string profile) => File.Delete(PathFor(applications, profile));
}
