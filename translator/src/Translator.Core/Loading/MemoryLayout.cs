namespace Translator.Core.Loading;

public static class MemoryLayout
{
    public const uint RamBase = 0x80000000;
    public const int RamSize = 24 * 1024 * 1024; // 24 MiB MEM1
    // the runtime maps whole 1 MiB pages plus a guard before mem2.
    public const uint RelHomesEnd = 0x8FF00000;
    public const uint RelHomes = 0x81A00000; // After MEM1 and the mod overlay, still in branch reach of the dol
}
