// runs functions of one image on seeded registers and memory and writes what each of them did.
// the same command on the other generator's image has to write the same file.
#include "exam.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace Exam;

namespace {
#if defined(_WIN32)
constexpr bool kWindows = true;
#else
constexpr bool kWindows = false;
#endif
constexpr const char* kOutcomes[] = {"returned", "unwound", "jumped", "trapped", "limit",
                                     "fatal", "timeout", "pages", "crash", "host-state"};

// the first eight trials are all a game gets. after them every way in, a trial's number modulo 4, meets every profile
unsigned ProfileOf(unsigned trial) {
    static constexpr unsigned first[] = {0, 1, 0, 3, 2, 0, 1, 3}, later[] = {5, 4, 2, 0, 1, 3};
    trial %= 32;
    return trial < 8 ? first[trial] : later[trial / 4 - 2];
}

void Fill(CpuContext& context, uint64_t seed, unsigned trial, const ExamHints* hints) {
    const PlainFloat plain;
    const auto random = [&](uint64_t index) { return Random(seed, 0x524547, index); };
    for (unsigned i = 0; i < 32; ++i) {
        context.gpr[i] = GuestWord(random(i), g_trial.profile);
        context.fpr[i].raw = GuestDouble(random(64 + i));
    }
    context.gpr[1] = 0x80500000u | (static_cast<uint32_t>(random(1)) & 0x000FFFF8u);
    context.gpr[2] = 0x80300000u | (static_cast<uint32_t>(random(2)) & 0x0000FFF8u);
    context.gpr[13] = 0x80310000u | (static_cast<uint32_t>(random(13)) & 0x0000FFF8u);
    context.cr = static_cast<uint32_t>(random(128));
    // ctr is a function to call or a number of rounds. each way in gets both
    context.lr = g_trial.strange ? GuestWord(random(129), 3) : FunctionAddress(random(129));
    context.ctr = g_trial.strange ? GuestWord(random(130), 3)
                  : trial & 4     ? static_cast<uint32_t>(random(130) & 31) + 1
                                  : FunctionAddress(random(130));
    context.xer = static_cast<uint32_t>(random(131)) & 0x2000007F;
    context.fpscr = static_cast<uint32_t>(random(132)) & 0x0001F000;
    if (trial & 1) context.fpscr |= 4;
    if (trial % 4 == 2) context.fpscr |= random(133) & 3;
    context.pc = 0;
    static constexpr uint32_t types[] = {0, 4, 5, 6, 7};
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t bits = random(140 + i);
        const uint32_t scale = bits & 0x100 ? static_cast<uint32_t>(bits >> 32) & 0x3F003F00 : 0;
        context.gqr[i] = i == 0 && bits & 0xC000 ? 0 : types[bits % 5] << 16 | types[(bits >> 4) % 5] | scale;
    }
    // a function that was translated for some formats has to run with them, and without
    if (hints && hints->quantized) {
        const unsigned count = __builtin_popcount(hints->quantized);
        const uint32_t* value = hints->data + trial / 4 % 8 * count;
        for (unsigned i = 0; i < 8; ++i)
            if (hints->quantized >> i & 1) context.gqr[i] = *value++;
    }
    context.hid0 = 0x0011C464;
    context.hid1 = 0x30000000;
    context.hid2 = 0xE0000000;
    context.srr0 = GuestWord(random(150), 3);
    context.srr1 = context.msr = 0x00009032;
}

// one run of one function, or of a table entry when function is kNoFunction
Outcome RunTrial(uint32_t function, uint64_t entry, uint64_t id, unsigned trial, bool published, Digest& result) {
    alignas(64) static CpuContext context;
    const uint64_t seed = Random(id, trial, published);
    g_trial = {};
    g_trial.seed = seed;
    g_trial.profile = ProfileOf(trial);
    g_trial.strange = trial % 32 == 7;
    g_trial.function = function;
    g_trial.published = published;
    g_trial.unwindAtLimit = seed >> 11 & 1;
    if (trial % 4 == 1) g_trial.throwAt = seed >> 17 & 7;
    const ExamHints* const hints = function == Traps::kNoFunction ? nullptr : exam_functions[function].hints;
    if (hints) {
        g_trial.words = hints->data + __builtin_popcount(hints->quantized) * 8;
        g_trial.wordCount = hints->wordCount;
    }
    Exam::Memory::Begin(seed, g_trial.profile);
    Fill(context, seed, trial, hints);
    ResetStandIns();

    bool win64 = false;
    if (function != Traps::kNoFunction) {
        const ExamFunction& info = exam_functions[function];
        const bool host = info.body == 0 || trial % 4 == 3;
        entry = host ? info.publicEntry : info.body;
        win64 = kWindows && host;
    }
    g_currentCpuContext = &context;
    MkwApplyHostNiMode(context.fpscr);
    const Outcome outcome = Traps::Run(function, entry, win64, &context);
    const unsigned mode = __builtin_ia32_stmxcsr() & 0xE040; // rounding and both flush bits
    __builtin_ia32_ldmxcsr(0x1F80);
    MkwApplyHostNiMode(0);
    g_currentCpuContext = nullptr;

    result = g_trial.digest;
    result.Add(static_cast<uint64_t>(outcome));
    if (outcome <= Outcome::Trapped) {
        result.Add(&context, sizeof(context));
        result.Add(Exam::Memory::Changes());
        result.Add(RecompMod::g_currentTranslatedExecutionAddress);
        result.Add(GuestCallbacks::interruptEnables);
    }
    if (outcome == Outcome::Returned) result.Add(mode);
    if (g_dump) {
        const auto* words = reinterpret_cast<const uint32_t*>(&context);
        std::printf("end %s, mxcsr %x", kOutcomes[static_cast<size_t>(outcome)], mode);
        for (size_t i = 0; i < sizeof(context) / 4; ++i) std::printf("%s%08x", i % 12 ? " " : "\n    ", words[i]);
        std::printf("\n  state %llx %llx\n", static_cast<unsigned long long>(RecompMod::g_currentTranslatedExecutionAddress),
                    static_cast<unsigned long long>(GuestCallbacks::interruptEnables));
        Exam::Memory::PrintChanges();
        std::fflush(stdout);
    }
    return outcome;
}

[[noreturn]] void Usage() {
    std::fputs("run <list> <result> <trials> cold|published <milliseconds> <patience>\n"
               "dump f|g <index> <trial> cold|published\n"
               "tables <result>\n"
               "dsp <programs> <result> <trials>\n", stderr);
    std::exit(3);
}

uint64_t Number(const char* text) {
    char* end;
    const uint64_t value = std::strtoull(text, &end, 10);
    if (!*text || *end) Usage();
    return value;
}

bool Flavour(const char* text) {
    const bool published = std::strcmp(text, "published") == 0;
    if (!published && std::strcmp(text, "cold") != 0) Usage();
    return published;
}

void Start(bool published, unsigned milliseconds, uint32_t patience) {
    g_patience = patience;
    Exam::Memory::Reserve();
    NativeAddress(0); // a trap handler can't build the list
    Traps::Install();
    if (published) Publish();
    Traps::Watch(milliseconds * patience);
}

// what ran in the trial of the line before
void PrintNumbers(std::FILE* file, const char* kind, const std::vector<uint32_t>& numbers) {
    if (numbers.empty()) return;
    std::fputs(kind, file);
    for (const uint32_t number : numbers) std::fprintf(file, " %u", number);
    std::fputs("\n", file);
}

struct Item {
    uint32_t function;
    uint64_t entry;
    uint64_t id;
};
Item Parse(char kind, uint64_t index) {
    if (kind == 'f' && index < exam_function_count)
        return {static_cast<uint32_t>(index), 0, exam_functions[index].nameHash};
    size_t count;
    const Guarded* const guarded = GuardedEntries(count);
    if (kind == 'g' && index < count) return {Traps::kNoFunction, guarded[index].entry, Random(0x47554152, guarded[index].address)};
    std::fprintf(stderr, "exam: no %c%llu here\n", kind, static_cast<unsigned long long>(index));
    std::exit(3);
}
} // namespace

int main(int argc, char** argv) {
    const std::string mode = argc > 1 ? argv[1] : "";
    if (mode == "tables" && argc == 3) return PrintTables(argv[2]) ? 0 : 4;
    if (mode == "dsp" && argc == 5) return RunDsp(argv[2], argv[3], Number(argv[4])) ? 0 : 4;
    Digest digest;
    if (mode == "dump" && argc == 6 && argv[2][0] && !argv[2][1]) {
        const Item item = Parse(argv[2][0], Number(argv[3]));
        const bool published = Flavour(argv[5]);
        g_dump = true;
        Start(published, 2000, 1);
        RunTrial(item.function, item.entry, item.id, static_cast<unsigned>(Number(argv[4])), published, digest);
        std::printf("%016llx\n", static_cast<unsigned long long>(digest.value));
        std::fflush(stdout);
        std::_Exit(0);
    }
    if (mode != "run" || argc != 8) Usage();

    std::FILE* const list = std::fopen(argv[2], "rb");
    std::FILE* const result = std::fopen(argv[3], "wb");
    if (!list || !result) return 4;
    const unsigned trials = static_cast<unsigned>(Number(argv[4]));
    const bool published = Flavour(argv[5]);
    Start(published, static_cast<unsigned>(Number(argv[6])), static_cast<uint32_t>(Number(argv[7])));
    char kind;
    unsigned long long index;
    while (std::fscanf(list, " %c%llu", &kind, &index) == 2) {
        const Item item = Parse(kind, index);
        // after a crash the last line says whose it was
        std::fprintf(result, "> %c%llu\n", kind, index);
        std::fflush(result);
        Traps::NewItem();
        for (unsigned trial = 0; trial < trials; ++trial) {
            const Outcome outcome = RunTrial(item.function, item.entry, item.id, trial, published, digest);
            std::fprintf(result, "%u %s %u %016llx\n", trial, kOutcomes[static_cast<size_t>(outcome)], g_trial.events,
                         static_cast<unsigned long long>(digest.value));
            if (Traps::Broken()) {
                std::fclose(result);
                std::_Exit(5);
            }
            PrintNumbers(result, "c", Traps::Places());
            PrintNumbers(result, "v", Traps::Variants());
        }
    }
    const bool complete = std::feof(list) && std::fputs("end\n", result) >= 0 && std::fclose(result) == 0;
    // breakpoints are still in the code, so nothing else may run
    std::_Exit(complete ? 0 : 4);
}
