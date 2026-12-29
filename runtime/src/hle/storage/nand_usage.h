#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace NandUsage {

constexpr uint32_t kClusterSize = 0x4000;
constexpr uint32_t kReservedClusters = 0x300;
constexpr uint32_t kUsableClusters = 0x7ec0 - kReservedClusters;
constexpr uint32_t kInodes = 0x17ff;
constexpr size_t kMaxNameLength = 12;

inline bool Visible(std::filesystem::file_status status, size_t nameLength, bool atRoot) {
    if (!nameLength || nameLength > kMaxNameLength) return false;
    return std::filesystem::is_directory(status) || (!atRoot && std::filesystem::is_regular_file(status));
}

inline std::optional<std::vector<std::string>> ReadDirectory(const std::filesystem::path& directory, bool root) {
    std::vector<std::string> names;
    std::error_code ec;
    std::filesystem::directory_iterator it(directory, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) return std::nullopt;
        const auto name = it->path().filename().u8string();
        if (Visible(status, name.size(), root)) names.emplace_back(name.begin(), name.end());
    }
    if (ec) return std::nullopt;
    // entries without fst metadata use descending filename order.
    std::sort(names.rbegin(), names.rend());
    return names;
}

struct Usage {
    uint32_t clusters = 0;
    uint32_t inodes = 1; // include the directory itself

    std::array<uint32_t, 7> Stats() const {
        return {kClusterSize, kUsableClusters - clusters, clusters, 0, kReservedClusters,
                kInodes - inodes, inodes};
    }
};

inline std::optional<Usage> Measure(const std::filesystem::path& directory, bool root,
                                    const std::filesystem::path& sessionTemp = {}) {
    namespace fs = std::filesystem;
    Usage usage;
    std::error_code ec;
    fs::recursive_directory_iterator it(directory, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec) return std::nullopt;
        // exclude host metadata, write shadows and names that cannot appear on nand.
        if (!Visible(status, it->path().filename().u8string().size(), root && it.depth() == 0)) {
            it.disable_recursion_pending();
            continue;
        }
        if (usage.inodes < kInodes) ++usage.inodes;
        if (root && it.depth() == 0 && it->path().filename() == "tmp" && !sessionTemp.empty()) {
            it.disable_recursion_pending();
            const auto temp = Measure(sessionTemp, false);
            if (!temp) return std::nullopt;
            usage.inodes = std::min(kInodes, usage.inodes + temp->inodes - 1);
            usage.clusters = std::min(kUsableClusters, usage.clusters + temp->clusters);
            continue;
        }
        if (fs::is_regular_file(status)) {
            const auto size = it->file_size(ec);
            if (ec) return std::nullopt;
            const auto count = size / kClusterSize + (size % kClusterSize != 0);
            usage.clusters += static_cast<uint32_t>(std::min<uintmax_t>(count, kUsableClusters - usage.clusters));
        }
    }
    if (ec) return std::nullopt;
    return usage;
}

} // namespace NandUsage
