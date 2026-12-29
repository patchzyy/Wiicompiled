#pragma once

#include <filesystem>

namespace RuntimeConfigFile {
inline std::filesystem::path dvdRoot;
inline std::filesystem::path ResolvedDvdRoot() { return dvdRoot; }
}
