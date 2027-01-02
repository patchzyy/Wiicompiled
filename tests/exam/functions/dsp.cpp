// the sound programs of a game: every instruction of every program, on random states of the sound chip
#include "exam.h"

#include "dsp/core.h"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace Exam {
namespace {
using namespace WiiDsp;

struct Recorder final : Host {
    Digest digest;
    u8 Read(u32 address) override {
        digest.Add(address);
        return static_cast<u8>(Random(digest.value, address));
    }
    void Write(u32 address, u8 value) override { digest.Add(uint64_t{address} << 8 | value); }
    void Fault(const char* message) override { digest.Add(NameHash(message)); }
    void Ifx(bool write, u16 address, u16 value) override { digest.Add(uint64_t{write} << 32 | uint32_t{address} << 16 | value); }
    void Dma(u16 control, u32 address, u16 dsp, u16 size, const u16*) override {
        digest.Add(uint64_t{control} << 32 | address);
        digest.Add(uint32_t{dsp} << 16 | size);
    }
    void Interrupt() override { digest.Add(0x495251); }
    void Program(u32 id, bool native) override { digest.Add(uint64_t{id} << 1 | native); }
    void Memory(bool write, u32 address, u8 value) override { digest.Add(uint64_t{write} << 40 | uint64_t{address} << 8 | value); }
};

template <typename Words>
void Randomize(Words& words, uint64_t seed) {
    for (size_t i = 0; i < words.size(); ++i) {
        const uint64_t random = Random(seed, i);
        static constexpr u16 edges[] = {0, 1, 0x7FFF, 0x8000, 0xFFFF, 0x00FF, 0xFF80, 0x0FFF};
        words[i] = static_cast<typename Words::value_type>(random & 0x300 ? random >> 16 : edges[random & 7]);
    }
}
} // namespace

// programs: image id and 4096 words each, as image.py takes them from the translator's output
bool RunDsp(const char* programs, const char* output, uint64_t trials) {
    std::FILE* const input = std::fopen(programs, "rb");
    std::FILE* const result = std::fopen(output, "wb");
    if (!input || !result) return false;
    struct Image {
        u32 id;
        std::array<u16, 4096> words;
    };
    std::vector<Image> images;
    for (Image image; std::fread(&image.id, 4, 1, input) == 1;) {
        if (std::fread(image.words.data(), 2, image.words.size(), input) != image.words.size()) return false;
        images.push_back(image);
    }
    std::fclose(input);

    const auto core = std::make_unique<Core>();
    for (size_t index = 0; index < images.size(); ++index) {
        for (u32 pc = 0; pc < 4096; ++pc) {
            Digest all;
            uint64_t executed = 0;
            unsigned first = 0;
            for (uint64_t trial = 0; trial < trials; ++trial) {
                const uint64_t seed = Random(0x445350 + index, pc, trial);
                // padding included, so the two images start from the same bytes
                std::memset(static_cast<void*>(core.get()), 0, sizeof(Core));
                Randomize(core->r, seed);
                Randomize(core->dram, seed + 1);
                Randomize(core->irom, seed + 2);
                Randomize(core->coef, seed + 3);
                Randomize(core->ifx, seed + 4);
                for (size_t i = 0; i < 4; ++i) {
                    Randomize(core->stacks[i], seed + 5 + i);
                    core->sp[i] = static_cast<u8>(Random(seed, 100 + i) & 31);
                    // the address registers mostly point into data memory
                    if (trial & 1) core->r[i] &= 0xFFF;
                    core->r[8 + i] = trial & 2 ? 0xFFFF : core->r[8 + i] & 0xFF;
                }
                core->iram = images[index].words;
                core->pc = static_cast<u16>(pc);
                core->control = static_cast<u16>(Random(seed, 110) & 0xFFF8);
                core->r[14] = trial % 8 == 5 ? static_cast<u16>(pc) : core->r[14];
                core->imageId = trial % 16 == 15 ? images[index].id ^ 1 : images[index].id;
                core->cpuMail = static_cast<u32>(Random(seed, 111));
                core->dspMail = static_cast<u32>(Random(seed, 112));
                // code that was loaded over the program must not run the old instruction
                if (trial % 16 == 7) core->iram[(pc + Random(seed, 113) % 4) & 0xFFF] ^= 1;
                Recorder host;
                core->host = &host;
                const unsigned count = RunCompiled(*core, trial % 4 == 0 ? 1 : 1 + Random(seed, 114) % 40);
                core->host = nullptr;
                executed += count;
                if (trial == 0) first = count; // one instruction was asked for
                all.Add(count);
                all.Add(host.digest.value);
                all.Add(core.get(), sizeof(Core));
            }
            std::fprintf(result, "%zu %u %u %llu %016llx\n", index, pc, first, static_cast<unsigned long long>(executed),
                         static_cast<unsigned long long>(all.value));
        }
    }
    return std::fputs("end\n", result) >= 0 && std::fclose(result) == 0;
}
} // namespace Exam
