#pragma once

// set once before any shard workers start
inline bool g_windows = true;
inline bool g_v3 = true;
inline bool g_arm64 = false; // without g_windows, g_v3 has no meaning there
inline bool g_macos = false; // only with g_arm64

// pages of the host can be larger than those of the wii, so guest memory goes through the runtime's page tables
inline bool checkedMemory() { return g_arm64; }
