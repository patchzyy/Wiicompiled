#include "abi_bridge.h"
#include "guest_function_imports.h"
#include "memory.h"
#include "recomp_mod_loader.h"
#include "rel_modules.h"
#include "translated_code.h"

#include <stdexcept>
#include <unordered_map>

namespace {

std::unordered_map<uint32_t, const RelModule*> g_located;

void CollectFields(const RelModule& module, uint32_t header, bool unlink,
                   std::vector<RecompMod::RsoLinkField>& fields) {
    const auto* raw = module.original;
    const uint32_t table = BigEndian::Read32(raw + 0x38);
    const uint32_t size = BigEndian::Read32(raw + 0x3C);
    if (Memory::Read32(header + 0x38) != header + table || Memory::Read32(header + 0x3C) != size)
        throw std::runtime_error("RSO external relocation table changed.");

    for (uint32_t pos = 0; pos < size; pos += 12) {
        const auto* entry = raw + table + pos;
        const uint32_t offset = BigEndian::Read32(entry);
        const auto* live = Memory::GetPointer(header + table + pos, 12);
        if (BigEndian::Read32(live) != module.home + offset || std::memcmp(live + 4, entry + 4, 8))
            throw std::runtime_error("RSO external relocation changed.");
        const uint8_t type = entry[7];
        if (!type) continue;
        const uint32_t patch = type == 109 ? offset & ~3u : offset;
        const uint32_t address = module.home + patch;
        const bool half = type >= 3 && type <= 6;
        const uint32_t mask = half ? 0u : type == 1 ? UINT32_MAX : type == 109 ? 0x001FFFFFu
            : type == 2 || type == 10 ? 0x03FFFFFCu : 0xFFFCu;
        const auto* translated = module.image + patch;
        if (!unlink) {
            fields.push_back({address, mask, half ? BigEndian::Read16(translated) : BigEndian::Read32(translated)});
        } else {
            // unbinding restores the instruction's operand or points a call at the unresolved entry.
            fields.push_back({address, mask, 0});
            fields.push_back({address, mask, half ? BigEndian::Read16(raw + patch) : BigEndian::Read32(raw + patch)});
            if (type == 10 && raw[0x22]) {
                const auto section = BigEndian::Read32(raw + 0x0C) + raw[0x22] * 8;
                const auto unresolved = module.home + BigEndian::Read32(raw + section) + BigEndian::Read32(raw + 0x2C);
                fields.push_back({address, mask, unresolved - address});
            }
        }
    }
}

void LinkObjects(CpuContext* ctx, GuestFunctions::Entry body, bool unlink) {
    if (!RecompMod::CodeValidationEnabled()) return body(ctx);
    std::vector<RecompMod::RsoLinkField> fields;
    for (const auto header : {ctx->gpr[3], ctx->gpr[4]}) {
        const auto found = g_located.find(header);
        if (found != g_located.end()) CollectFields(*found->second, header, unlink, fields);
    }
    RecompMod::RunRsoLinker(ctx, body, fields);
}

} // namespace

void RecompMod::RegisterRsoObject(uint32_t header, const RelModule& module) {
    if (!g_located.emplace(header, &module).second)
        throw std::runtime_error("RSO allocation reused before unload.");
}

extern "C" void RSOLink_HLE(CpuContext* ctx) {
    LinkObjects(ctx, GUEST_NEXT(RSOLink), false);
}
REGISTER_NATIVE_WRAPPER_AS(RSOLink, RSOLink_HLE);

extern "C" void RSOUnLink_HLE(CpuContext* ctx) {
    LinkObjects(ctx, GUEST_NEXT(RSOUnLink), true);
}
REGISTER_NATIVE_WRAPPER_AS(RSOUnLink, RSOUnLink_HLE);

extern "C" void RSOUnlink_HLE(CpuContext* ctx) {
    LinkObjects(ctx, GUEST_NEXT(RSOUnlink), true);
}
REGISTER_NATIVE_WRAPPER_AS(RSOUnlink, RSOUnlink_HLE);

extern "C" void RSOUnLocateObject_HLE(CpuContext* ctx) {
    const uint32_t header = ctx->gpr[3];
    GUEST_NEXT(RSOUnLocateObject)(ctx);
    if (!RecompMod::CodeValidationEnabled()) return;
    const auto found = g_located.find(header);
    if (found == g_located.end()) throw std::runtime_error("Unknown RSO allocation during unload.");
    // unlinking a pair of objects leaves both resident. unlocating releases one.
    const auto& module = *found->second;
    if (Memory::Read32(header + 0x0C) == BigEndian::Read32(module.original + 0x0C)) {
        RecompMod::UnregisterModuleCode(module.home);
        g_located.erase(found);
    }
}
REGISTER_NATIVE_WRAPPER_AS(RSOUnLocateObject, RSOUnLocateObject_HLE);
