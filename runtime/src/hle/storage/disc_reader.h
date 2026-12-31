#pragma once

#include <SDL3/SDL_endian.h>
#include <SDL3/SDL_process.h>
#include <SDL3/SDL_timer.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace Dvd {

class DiscReader {
public:
    bool Open(const char* root) {
        const char* reader = SDL_getenv("WIICOMPILED_DISC_READER_V1");
        if (!reader || !*reader) return false;
        const char* args[] = {reader, "--read-disc", root, nullptr};
        // it would hold on to our log, which the game waits for when it closes
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, args);
        SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_APP);
        SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
        SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_NULL);
        process = SDL_CreateProcessWithProperties(props);
        SDL_DestroyProperties(props);
        if (!process) return false;
        input = SDL_GetProcessInput(process);
        output = SDL_GetProcessOutput(process);
        uint8_t ready[4];
        return input && output && Receive(ready, sizeof ready) && std::memcmp(ready, "DVD1", 4) == 0;
    }

    bool Read(uint64_t offset, std::vector<uint8_t>& bytes) {
        std::lock_guard lock(mutex);
        if (!input) return false;

        // requests are little-endian partition byte offsets and lengths
        std::array<uint8_t, 12> request;
        const uint64_t position = SDL_Swap64LE(offset);
        const uint32_t length = SDL_Swap32LE(static_cast<uint32_t>(bytes.size()));
        std::memcpy(request.data(), &position, sizeof position);
        std::memcpy(request.data() + 8, &length, sizeof length);
        if (SDL_WriteIO(input, request.data(), request.size()) == request.size() &&
            Receive(bytes.data(), bytes.size())) return true;

        // never mistake the tail of an interrupted response for a new read
        input = nullptr;
        return false;
    }

    ~DiscReader() {
        if (process) SDL_DestroyProcess(process);
    }

private:
    bool Receive(uint8_t* dest, size_t remaining) {
        auto last = SDL_GetTicks();
        while (remaining) {
            if (const auto count = SDL_ReadIO(output, dest, remaining)) {
                dest += count;
                remaining -= count;
                last = SDL_GetTicks();
            } else {
                if (SDL_GetIOStatus(output) != SDL_IO_STATUS_NOT_READY || SDL_GetTicks() - last > 30000)
                    return false;
                if (SDL_GetTicks() == last) std::this_thread::yield();
                else SDL_Delay(1);
            }
        }
        return true;
    }

    std::mutex mutex;
    SDL_Process* process = nullptr;
    SDL_IOStream* input = nullptr;
    SDL_IOStream* output = nullptr;
};

} // namespace Dvd
