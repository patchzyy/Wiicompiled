#include "rel_modules.h"

#include <iterator>

#define REL_MODULE(id, home, bss, end, data) extern "C" const uint8_t data[];
#include "generated/rel_modules.inc"
#undef REL_MODULE

std::span<const RelModule> RelModules() {
    static constexpr RelModule modules[] = {
#define REL_MODULE(id, home, bss, end, data) {id, home, bss, end, data},
#include "generated/rel_modules.inc"
#undef REL_MODULE
        {},
    };
    return std::span(modules).first(std::size(modules) - 1);
}
