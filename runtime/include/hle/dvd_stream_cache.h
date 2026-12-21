#pragma once

#ifdef _WIN32
#include "host_file.h"

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>

namespace DvdReadContract {

// Disc streams are immutable while open. A view keeps its section alive even
// after eviction, so DMA never needs to hold the cache lock.
class StreamCache {
    using View = std::shared_ptr<const uint8_t>;
    struct Entry {
        std::filesystem::path path;
        uint32_t size = 0;
        View data;
    };

    std::mutex mutex;
    std::array<Entry, 8> entries{};

    static View Map(const std::filesystem::path& path, uint32_t size) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return {};
        LARGE_INTEGER actual{};
        HANDLE section = nullptr;
        if (GetFileSizeEx(file, &actual) && actual.QuadPart == size) {
            section = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        }
        if (!section) {
            CloseHandle(file);
            return {};
        }
        auto* data = static_cast<const uint8_t*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, size));
        CloseHandle(section);
        if (!data) {
            CloseHandle(file);
            return {};
        }
        return View(data, [file](const uint8_t* view) {
            UnmapViewOfFile(view);
            CloseHandle(file);
        });
    }

public:
    View Read(const std::filesystem::path& path, uint32_t size, uint32_t offset, uint32_t length) {
        if (offset >= size || length > size - offset) return {};
        std::lock_guard lock(mutex);
        auto it = std::find_if(entries.begin(), entries.end(), [&](const Entry& entry) {
            return entry.size == size && entry.path == path;
        });
        if (it == entries.end()) {
            auto view = Map(path, size);
            if (!view) return {};
            *--it = {path, size, std::move(view)};
        }
        std::rotate(entries.begin(), it, it + 1);
        const auto& data = entries.front().data;
        return View(data, data.get() + offset);
    }
};

} // namespace DvdReadContract
#endif
