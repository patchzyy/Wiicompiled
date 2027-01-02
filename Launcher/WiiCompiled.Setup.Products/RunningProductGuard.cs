using System.Diagnostics;
using WiiCompiled.Setup.Common;

namespace WiiCompiled.Setup.Products;

/// <summary>an installed game can't be replaced or checked while it runs.</summary>
public static class RunningProductGuard
{
    /// <summary>WheelWizard recognizes the start of this message.</summary>
    public static void EnsureProductsNotRunning(ProductFolders folders)
    {
        var running = FindProcessesUnder(folders.Base, folders.RetroRewind);
        if (running.Count > 0)
            throw new InvalidOperationException(
                $"Mario Kart Wii is still running ({string.Join(", ", running)}). Close the game, then retry the update.");
    }

    private static IReadOnlyCollection<string> FindProcessesUnder(params string[] roots)
    {
        var names = new SortedSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var process in Process.GetProcesses())
        {
            using (process)
            {
                try
                {
                    if (process.Id == Environment.ProcessId || ProgramOf(process) is not { } path) continue;
                    if (roots.Any(root => FileSystemUtilities.PathContains(root, path))) names.Add(Path.GetFileName(path));
                }
                catch
                {
                    // a process this user can't look into is not one of these games
                }
            }
        }
        return names;
    }

    // the full module list takes long on linux
    private static string? ProgramOf(Process process) => OperatingSystem.IsLinux()
        ? new FileInfo($"/proc/{process.Id}/exe").LinkTarget
        : process.MainModule?.FileName;
}
