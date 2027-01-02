#pragma once
// the memory order test: the same programs as the function test, with guest memory that is closed between two accesses.
// every one of them faults, runs alone with its page open and ends up in a log. see order.py
#include "exam.h"

#include <cstddef>
#include <cstdint>

namespace Exam::Order {

enum Flags : uint32_t {
    kWrite = 1,
    kSized = 2, // what is a number of bytes, otherwise the number of the instruction
    kWhole = 4, // a whole copy or fill by one call, in any steps
};
// order.py reads these as they are
struct Entry {
    uint32_t address;
    uint32_t what;
    uint32_t position; // events and device stores before it
    uint32_t flags;
    uint8_t data[32];  // what a write left there, as far as it can be one access
};
struct Instruction {
    uint8_t bytes[16]; // 15 are the most an instruction can have
};
struct Log {
    const Entry* entries;
    uint32_t count;
    uint32_t cut;             // there were more
    const Instruction* fresh; // seen for the first time since the last log
    uint32_t freshCount;
};

void Install(); // after Traps::Install, its handlers get what isn't ours
void Start();
void Stop();
Log Take();

} // namespace Exam::Order
