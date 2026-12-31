#pragma once

#include "runtime_config.h"

#include <chrono>
#include <future>

// only the overlay owns this state. the writer gets a snapshot, never the live config.
class VolumePersistence {
public:
    explicit VolumePersistence(std::filesystem::path path) : m_path(std::move(path)) {}
    ~VolumePersistence() { Flush(true); }

    void Set(float volume) { m_pending = std::clamp(volume, 0.0f, 1.0f); }

    void Flush(bool exiting = false) noexcept {
        if (!m_pending && !m_write.valid()) return;
        try {
            if (m_write.valid()) {
                if (!exiting && m_write.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
                m_write.get();
            }
            if (!m_pending) return;
            auto save = [path = m_path, volume = *m_pending] {
                std::ostringstream formatted;
                formatted << volume;
                if (!RuntimeConfigFile::WriteSettingFile(path, "audio", "volume", formatted.str())) {
                    std::cerr << "[runtime-config] Could not save master volume\n";
                }
            };
            if (exiting) save();
            else m_write = std::async(std::launch::async, std::move(save));
            m_pending.reset();
        } catch (const std::exception& e) {
            std::cerr << "[runtime-config] Could not save master volume: " << e.what() << '\n';
        }
    }

private:
    std::filesystem::path m_path;
    std::optional<float> m_pending;
    std::future<void> m_write;
};

inline VolumePersistence& MasterVolumeSave() {
    static VolumePersistence volume(RuntimeConfigFile::ResolveConfigPath());
    return volume;
}
