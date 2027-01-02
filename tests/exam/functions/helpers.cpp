// the runtime's own ppc helpers, compiled here so their private state can start over for every trial
#include "exam.h"

#include "netplay_clock.h"
#include "ppc_runtime.h"

// it ends the process, and a run that does this has to end like any other
#define PPC_GqrInvariantViolated UnusedGqrInvariantViolated
#include "../../../runtime/src/ppc_helpers.cpp"
#undef PPC_GqrInvariantViolated

extern "C" [[noreturn]] void PPC_GqrInvariantViolated(uint32_t index, uint32_t expected, uint32_t value) {
    const uint64_t words[] = {index, expected, value};
    Exam::Record(Exam::Event::Fatal, Exam::NameHash("PPC_GqrInvariantViolated"), words, sizeof(words), nullptr);
    Exam::Finish(Exam::Outcome::Fatal);
}

namespace Exam {
void ResetHelpers(uint64_t seed) {
    static const auto registers = g_sprShadow;
    g_sprShadow = registers;
    for (size_t i = 0; i < g_segments.size(); ++i) g_segments[i] = GuestWord(Random(seed, 0x534547, i), 0);
    g_reservationAddr = 0;
    g_hasReservation = false;
    g_warnedSprRead.set();
    g_warnedSprWrite.set();
    Netplay::Clock::ticks = Netplay::Clock::kEpoch + (seed >> 20);
}
} // namespace Exam
