// Audio output for the Wii U build. The PC build queues samples on an SDL audio stream; this
// one accepts and drops them until an AX voice backend exists, so the game runs silent.
#include "audio_backend.h"

AudioBackend& AudioBackend::Instance() {
    static AudioBackend instance;
    return instance;
}

bool AudioBackend::Init(uint32_t sampleRate, uint32_t channels) {
    std::lock_guard lock(m_mutex);
    m_sampleRate = sampleRate;
    m_channels = channels;
    m_initialized = true;
    return true;
}

void AudioBackend::Shutdown() {
    std::lock_guard lock(m_mutex);
    m_initialized = false;
}

bool AudioBackend::PushWiiAiSamplesBE16(const uint8_t*, size_t) { return true; }
bool AudioBackend::PushSamplesLE16(const int16_t*, size_t) { return true; }

void AudioBackend::SetMasterVolume(float volume) {
    std::lock_guard lock(m_mutex);
    m_masterVolume = volume;
}

void AudioBackend::SetMuted(bool muted) {
    std::lock_guard lock(m_mutex);
    m_muted = muted;
}

void AudioBackend::SetSilenced(bool silenced) {
    std::lock_guard lock(m_mutex);
    m_silenced = silenced;
}
