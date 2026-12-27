#include "rel_modules.h"

#include <iterator>

#define RSO_MODULE(size, id, home, bss, end, data) REL_MODULE(id, home, bss, end, data)
#define REL_MODULE(id, home, bss, end, data) extern "C" const uint8_t data[];
#include "generated/rel_modules.inc"
#undef REL_MODULE
#undef RSO_MODULE

std::span<const RelModule> RelModules() {
    static constexpr RelModule modules[] = {
#define RSO_MODULE(size, id, home, bss, end, data) {id, home, bss, end, data, size},
#define REL_MODULE(id, home, bss, end, data) {id, home, bss, end, data},
#include "generated/rel_modules.inc"
#undef REL_MODULE
#undef RSO_MODULE
        {},
    };
    return std::span(modules).first(std::size(modules) - 1);
}
