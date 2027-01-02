// the function test's program with a log of guest memory. "run" takes the same and writes the same as there, and the log
// to <result>.order. half of the trials give the function pointers that overlap, main.cpp's rarely do.
#include "order.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>

namespace Exam::Traps {
Outcome WatchedRun(uint32_t function, uint64_t address, bool win64, CpuContext* context);
}
#define Run WatchedRun
#define main ExamMain
#include "main.cpp"
#undef main
#undef Run

namespace {
bool g_overlap = false;

// a plain access may run over the end of the address space and go on at 0. without that it would crash here, and end all
// trials of its function
static_assert(GuestFlat::kFlatWrapsAccess);

void Overlap(CpuContext& context) {
    static constexpr int32_t distances[] = {0, 0, 0, 0, 1, 2, 3, 4, 4, 8, 8, 12, 16, 24, 32, -1, -2, -4, -4, -8, -16, -32};
    const auto random = [](uint64_t index) { return Random(g_trial.seed, 0x4F5645524C4150, index); };
    const uint64_t pick = random(0);
    const uint32_t page = 0x80600000u | (static_cast<uint32_t>(pick >> 16) & 0x007FF000u);
    uint32_t base;
    switch (pick % 5) {
    case 0: base = page + 0x800; break;
    case 1: base = page + 0x1000; break;       // where two pages meet
    case 2: base = context.gpr[1]; break;      // the function's own stack
    case 3: base = page + 0x10000000u + 0x404; break;
    default: base = 0; break;                  // where the address space ends
    }
    for (unsigned i = 3; i < 32; ++i) {
        const uint64_t own = random(i);
        if (i == 13) continue;
        // the others stay numbers, or nothing would count. half of them are as long as a short copy
        if (own % 4 != 0) context.gpr[i] = base + distances[(own >> 8) % std::size(distances)];
        else if (own % 8 == 0) context.gpr[i] = 8 + static_cast<uint32_t>(own >> 8) % 48;
    }
}

void WriteLog(std::FILE* file, char kind, uint64_t index, unsigned trial) {
    const Order::Log log = Order::Take();
    const uint32_t header[] = {0x3144524F, static_cast<uint32_t>(kind), static_cast<uint32_t>(index), trial,
                               log.count, log.cut, log.freshCount, g_trial.stores};
    const bool written = std::fwrite(header, sizeof(header), 1, file) == 1 &&
                         std::fwrite(log.fresh, sizeof(*log.fresh), log.freshCount, file) == log.freshCount &&
                         std::fwrite(log.entries, sizeof(*log.entries), log.count, file) == log.count;
    if (!written) std::_Exit(4);
}
} // namespace

namespace Exam::Traps {
Outcome WatchedRun(uint32_t function, uint64_t address, bool win64, CpuContext* context) {
    if (g_overlap) Overlap(*context);
    Order::Start();
    const Outcome outcome = Run(function, address, win64, context);
    Order::Stop();
    return outcome;
}
} // namespace Exam::Traps

int main(int argc, char** argv) {
    if (argc != 8 || std::strcmp(argv[1], "run") != 0) return ExamMain(argc, argv);
    std::FILE* const list = std::fopen(argv[2], "rb");
    std::FILE* const result = std::fopen(argv[3], "wb");
    std::FILE* const log = std::fopen((std::string(argv[3]) + ".order").c_str(), "wb");
    if (!list || !result || !log) return 4;
    const unsigned trials = static_cast<unsigned>(Number(argv[4]));
    const bool published = Flavour(argv[5]);
    Start(published, static_cast<unsigned>(Number(argv[6])), static_cast<uint32_t>(Number(argv[7])));
    Order::Install();
    Digest digest;
    char kind;
    unsigned long long index;
    while (std::fscanf(list, " %c%llu", &kind, &index) == 2) {
        const Item item = Parse(kind, index);
        std::fprintf(result, "> %c%llu\n", kind, index);
        std::fflush(result);
        Traps::NewItem();
        for (unsigned trial = 0; trial < trials; ++trial) {
            g_overlap = trial / 4 % 2 == 1; // every way in gets both
            const Outcome outcome = RunTrial(item.function, item.entry, item.id, trial, published, digest);
            std::fprintf(result, "%u %s %u %016llx\n", trial, kOutcomes[static_cast<size_t>(outcome)], g_trial.events,
                         static_cast<unsigned long long>(digest.value));
            WriteLog(log, kind, index, trial);
            if (Traps::Broken()) {
                std::fclose(result);
                std::fclose(log);
                std::_Exit(5);
            }
        }
    }
    const bool complete = std::feof(list) && std::fputs("end\n", result) >= 0 && std::fclose(result) == 0 && std::fclose(log) == 0;
    std::_Exit(complete ? 0 : 4);
}
