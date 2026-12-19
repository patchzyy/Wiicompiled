// Linked only into MKW_TRANSLATED_PGO=GENERATE builds. Training runs are stopped by killing the
// process, so the profile runtime's exit hook never writes the counters. With MKW_PGO_OUT set,
// this writes them every MKW_PGO_DUMP_MS (default 4000) to MKW_PGO_OUT.a.profraw and .b.profraw in
// turn, each followed by a .done marker, so a kill during one write still leaves the other whole.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_set_filename(const char*);

namespace {
struct TranslatedPgoDumper {
    TranslatedPgoDumper() {
        const char* out = std::getenv("MKW_PGO_OUT");
        if (out == nullptr || *out == '\0') return;
        int ms = 4000;
        if (const char* e = std::getenv("MKW_PGO_DUMP_MS")) ms = std::atoi(e);
        if (ms < 500) ms = 500;
        std::thread([base = std::string(out), ms] {
            for (unsigned n = 0;; ++n) {
                std::this_thread::sleep_for(std::chrono::milliseconds(ms));
                const std::string file = base + ((n & 1) ? ".b.profraw" : ".a.profraw");
                const std::string done = file + ".done";
                std::remove(done.c_str());
                __llvm_profile_set_filename(file.c_str());
                if (__llvm_profile_write_file() != 0) continue;
                if (FILE* d = std::fopen(done.c_str(), "w")) {
                    std::fprintf(d, "%u\n", n);
                    std::fclose(d);
                }
            }
        }).detach();
    }
} g_translatedPgoDumper;
} // namespace
