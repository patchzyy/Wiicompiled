// the console keeps its two system fonts in the boot ROM. the runtime ships free
// replacements in the same format and serves them from the same place.

#include "recomp_mod_loader.h"
#include "guest_abi/memory.h"
#include "hle_stubs.h"
#include "nand_path.h"
#include "runtime_log.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

struct RomFont {
    uint32_t romOffset;
    std::vector<char> data;
};

std::vector<char> ReadFontFile(const char* name) {
    const auto payload = RuntimeNandPath::BootstrapPayloadPath();
    std::ifstream file;
    if (payload) {
        file.open(*payload / "fonts" / name, std::ios::binary);
    }
    if (!file.is_open()) {
        RT_LOGF(RT_TAG_OS, "could not read the system font %s\n", name);
        return {};
    }
    return {std::istreambuf_iterator<char>(file), {}};
}

const std::vector<RomFont>& RomFonts() {
    static const std::vector<RomFont> fonts = {
        {0x1AFF00u, ReadFontFile("font_japanese.bin")},
        {0x1FCF00u, ReadFontFile("font_western.bin")},
    };
    return fonts;
}

} // namespace

// __OSReadROM(buffer, length, offset)
extern "C" int32_t OS____ReadROM_HLE(uint32_t buffer, uint32_t length, uint32_t offset) {
    // the sdk shifts the offset left six bits into a 32-bit exi command.
    offset &= 0x03FFFFFFu;
    auto* out = Memory::GetPointer(buffer, length);
    std::memset(out, 0, length);
    for (const RomFont& font : RomFonts()) {
        const uint32_t fontEnd = font.romOffset + static_cast<uint32_t>(font.data.size());
        const uint32_t begin = std::max(offset, font.romOffset);
        const uint32_t end = std::min(offset + length, fontEnd);
        if (begin < end) {
            std::memcpy(out + (begin - offset), font.data.data() + (begin - font.romOffset), end - begin);
        }
    }
    RecompMod::ValidateExecutableRange(buffer, length);
    return 1;
}

PPC_NATIVE_OVERRIDE(__OSReadROM, OS____ReadROM_HLE, int32_t,
                    (uint32_t buffer, uint32_t length, uint32_t offset),
                    (buffer, length, offset));
