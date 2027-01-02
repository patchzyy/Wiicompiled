#include "recomp_mod_loader.h"
#include "game_data.h"
#include "rel_modules.h"

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <list>
#include <mutex>
#include <sstream>
#include <unordered_map>

#include "memory.h"
#include "netplay_clock.h"
#include "translated_code.h"
#include "runtime_log.h"
#include "system_bridge.h"

namespace {

using RecompMod::TranslatedCode;

std::atomic<bool> g_codeValidation{false};
thread_local std::span<const RecompMod::RsoLinkField> g_linkFields;

std::string& PackName() {
    static std::string name;
    return name;
}

std::vector<RecompMod::InitializerFn>& MemoryInitializers() {
    static std::vector<RecompMod::InitializerFn> initializers;
    return initializers;
}

std::vector<RecompMod::InitializerFn>& PostRelInitializers() {
    static std::vector<RecompMod::InitializerFn> initializers;
    return initializers;
}

std::vector<RecompMod::MemoryReservation>& Reservations() {
    static std::vector<RecompMod::MemoryReservation> reservations;
    return reservations;
}

std::mutex& ModMutex() {
    static std::mutex mutex;
    return mutex;
}

bool& MemoryInitializersRan() {
    static bool ran = false;
    return ran;
}

bool& PostRelInitializersRan() {
    static bool ran = false;
    return ran;
}

std::list<TranslatedCode>& ExecutableRanges() {
    static std::list<TranslatedCode> ranges;
    return ranges;
}

RecompMod::CodeIndex& CodeByAddress() {
    static RecompMod::CodeIndex index;
    return index;
}

template <typename Visit>
void VisitGuestCode(uint32_t address, size_t length, Visit visit) {
    CodeByAddress().Intersections(address, length, visit);
    for (const auto& alias : GuestFlat::ExecutableAliases(address, length))
        CodeByAddress().Intersections(alias.physical, alias.length, visit);
}

void ReserveGuardPages(uint32_t start, uint32_t end) {
    if (end <= start) throw std::runtime_error("Invalid translated code range.");
    TranslatedCode::ForAliases(start, end, [](uint32_t first, uint32_t last) {
        using namespace RecompMod;
        for (uint32_t page = first >> kExecutableWriteGuardCoarsePageShift;
             page <= (last - 1) >> kExecutableWriteGuardCoarsePageShift; ++page)
            g_executableWriteGuardCoarsePages[page].store(1, std::memory_order_relaxed);
        for (uint32_t page = first >> kExecutableWriteGuardMidPageShift;
             page <= (last - 1) >> kExecutableWriteGuardMidPageShift; ++page)
            g_executableWriteGuardMidPages[page].store(1, std::memory_order_relaxed);
    });
}

void MarkExecutableGuardPages(uint32_t start, uint32_t end, bool active = true) {
    // neighbors may share a partial page. publish only the first and last change.
    static std::unordered_map<uint32_t, size_t> refs;
    const uint32_t firstPage = start >> RecompMod::kExecutableWriteGuardPageShift;
    const uint32_t lastPage = (end - 1) >> RecompMod::kExecutableWriteGuardPageShift;
    for (uint32_t page = firstPage; page <= lastPage; ++page) {
        if (active) {
            if (refs[page]++) continue;
        } else {
            if (--refs.at(page)) continue;
            refs.erase(page);
        }
        RecompMod::g_executableWriteGuardPages[page].store(active, std::memory_order_release);
    }
}

[[noreturn]] void CodeFailure(const TranslatedCode& code, uint32_t address, const char* reason) {
    std::ostringstream message;
    message << "The game stopped because " << reason << " at 0x"
            << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << address
            << " in " << code.name << " (" << PackName() << ")."
            << " Runtime executable patches are unsupported.";
    std::cerr << message.str() << std::endl;
    ShowRuntimeFatalPopup("Unsupported executable write", message.str());
    std::abort();
}

void Compare(TranslatedCode& code, size_t offset, size_t length) {
    while (const auto changed = code.Difference(offset, length)) {
        const uint32_t at = code.start + *changed;
        const bool accepted = std::any_of(g_linkFields.begin(), g_linkFields.end(), [&](const auto& field) {
            if (at < field.address || at - field.address >= field.Width() || field.address < code.start ||
                field.address + field.Width() > code.end) return false;
            const auto pos = field.address - code.start;
            return field.Accept(code.expected.data() + pos, code.live + pos);
        });
        if (!accepted) CodeFailure(code, at, "translated code changed");
    }
}

} // namespace

namespace RecompMod {

std::atomic<bool> g_executableWriteGuardEnabled{false};
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount]{};
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount]{};
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount]{};

void RegisterMemoryInitializer(InitializerFn fn) {
    if (!fn) {
        return;
    }

    std::lock_guard<std::mutex> lock(ModMutex());
    MemoryInitializers().push_back(fn);
}

void RunMemoryInitializers() {
    std::vector<InitializerFn> pending;
    {
        std::lock_guard<std::mutex> lock(ModMutex());
        if (MemoryInitializersRan()) {
            return;
        }
        MemoryInitializersRan() = true;
        pending = MemoryInitializers();
    }

    if (!pending.empty()) {
        // a delayed pack can patch a module that OSLink already guarded.
        ValidateAllExecutableCode();
        for (auto* fn : pending) fn();
        if (CodeValidationEnabled()) {
            std::lock_guard lock(ModMutex());
            const auto commit = [](uint32_t address, size_t length) {
                CodeByAddress().Intersections(address, length, [](TranslatedCode& code, uint32_t, size_t offset, size_t size) {
                    std::copy_n(code.live + offset, size, code.expected.data() + offset);
                });
            };
            for (const auto& write : kModData.writes.In(&kModData))
                commit(write.address, write.bytes.size);
            for (const auto& zero : kModData.zeros.In(&kModData))
                commit(zero.start, zero.end - zero.start);
            for (const auto& patch : kModData.patches.In(&kModData))
                commit(patch.address, patch.width);
            for (auto& code : ExecutableRanges()) Compare(code, 0, code.expected.size());
        }
        RT_LOG(RT_TAG_MOD) << "Ran " << pending.size() << " recomp mod memory initializer(s)" << std::endl;
    }
}

void RegisterPostRelInitializer(InitializerFn fn) {
    if (!fn) {
        return;
    }

    std::lock_guard<std::mutex> lock(ModMutex());
    PostRelInitializers().push_back(fn);
}

void RunPostRelInitializers() {
    std::vector<InitializerFn> pending;
    {
        std::lock_guard<std::mutex> lock(ModMutex());
        if (PostRelInitializersRan()) {
            return;
        }
        PostRelInitializersRan() = true;
        pending = PostRelInitializers();
    }

    for (auto* fn : pending) {
        fn();
    }

    if (!pending.empty()) {
        RT_LOG(RT_TAG_MOD) << "Ran " << pending.size() << " recomp mod post-REL initializer(s)" << std::endl;
    }
}

void RegisterMemoryReservation(uint32_t start, uint32_t end, std::string name) {
    if (end <= start) {
        return;
    }

    std::lock_guard<std::mutex> lock(ModMutex());
    auto& reservations = Reservations();
    const auto duplicate = std::find_if(reservations.begin(), reservations.end(), [&](const MemoryReservation& reservation) {
        return reservation.start == start && reservation.end == end && reservation.name == name;
    });
    if (duplicate != reservations.end()) {
        return;
    }

    reservations.push_back({start, end, std::move(name)});
}

const std::vector<MemoryReservation>& MemoryReservations() {
    return Reservations();
}

// ScopedTranslatedExecutionAddress and its thread-local backing variable live
// in the header: the indirect-dispatch path constructs one per call and cannot
// afford a cross-TU call pair (no LTO in this build).

uint32_t CurrentTranslatedExecutionAddress() noexcept {
    return g_currentTranslatedExecutionAddress;
}

void EnableCodeValidation(std::string name) {
    std::lock_guard lock(ModMutex());
    PackName() = name.empty() ? "Riivolution" : std::move(name);
    g_codeValidation.store(true, std::memory_order_release);
}

bool CodeValidationEnabled() noexcept {
    return g_codeValidation.load(std::memory_order_acquire);
}

std::string_view CodeValidationName() noexcept {
    return PackName();
}

void PrepareCodeValidation() {
    if (!CodeValidationEnabled()) return;
    // set up the writable fast paths once, before workers can see the tables.
    // loading and unloading then change only the exact atomic guard bits.
    for (const auto& module : RelModules()) {
        if (!module.original || !module.originalSize)
            throw std::runtime_error("Missing original module bytes for " + PackName());
        for (const auto& code : std::span(module.code, module.codeCount))
            ReserveGuardPages(code.start, code.end);
    }

    const auto sections = kGameData.sections.In(&kGameData);
    for (const auto& code : kModData.executableRanges.In(&kModData)) {
        ReserveGuardPages(code.start, code.end);
        if (!kModData.afterModules) continue;
        // a delayed pack still needs guards on the sections present at boot.
        if (std::any_of(sections.begin(), sections.end(), [&](const auto& section) {
                return code.start >= section.address && code.end - section.address <= section.bytes.size;
            }))
            RegisterExecutableRange(code.start, code.end, code.name.In(&kModData));
    }
    Memory::RefreshWritableFastPathsForExecutableRanges();
}

void RegisterExecutableRange(uint32_t start, uint32_t end, std::string name, uint32_t owner) {
    if (end <= start) throw std::runtime_error("Invalid executable range.");
    auto* live = Memory::GetPointer(start, end - start);
    std::lock_guard lock(ModMutex());
    // delayed startup visits the dol twice: once before boot, once with the patches.
    if (const auto* code = CodeByAddress().At(start);
        !owner && code && !code->owner && code->start == start && code->end == end && code->name == name)
        return;
    CodeByAddress().Intersections(start, end - start, [&](const TranslatedCode& code, uint32_t at, size_t, size_t) {
        std::ostringstream why;
        why << "Overlapping translated code for " << PackName() << " at 0x"
            << std::hex << at << " (" << name << ", " << code.name << ").";
        throw std::runtime_error(why.str());
    });
    auto& code = ExecutableRanges().emplace_back(TranslatedCode{
        start, end, owner, std::move(name), live, {live, live + (end - start)}});
    CodeByAddress().Add(code);
    code.ForAliases([](uint32_t first, uint32_t last) {
        MarkExecutableGuardPages(first, last);
        GuestFlat::RegisterExecutableRange(first, last);
    });
    g_executableWriteGuardEnabled.store(true, std::memory_order_release);
}

void UnregisterModuleCode(uint32_t owner) {
    if (!owner) return;
    std::lock_guard lock(ModMutex());
    auto& ranges = ExecutableRanges();
    std::erase_if(ranges, [&](TranslatedCode& code) {
        if (code.owner != owner) return false;
        Compare(code, 0, code.expected.size());
        code.ForAliases([](uint32_t first, uint32_t last) {
            MarkExecutableGuardPages(first, last, false);
            GuestFlat::UnregisterExecutableRange(first, last);
        });
        CodeByAddress().Remove(code);
        return true;
    });
    g_executableWriteGuardEnabled.store(!ranges.empty(), std::memory_order_release);
}

void CompareExecutableRange(uint32_t address, size_t length) {
    std::lock_guard lock(ModMutex());
    VisitGuestCode(address, length, [](TranslatedCode& code, uint32_t, size_t offset, size_t size) {
        Compare(code, offset, size);
    });
}

void ValidateAllExecutableCode() {
    if (!g_executableWriteGuardEnabled.load(std::memory_order_acquire)) return;
    std::lock_guard lock(ModMutex());
    for (auto& code : ExecutableRanges()) Compare(code, 0, code.expected.size());
}

void ValidateExecutableFrame() {
    if (!g_executableWriteGuardEnabled.load(std::memory_order_acquire)) return;
    std::lock_guard lock(ModMutex());
    static uint32_t slice = 0;
    const auto now = Netplay::Clock::Now();
    static auto previous = now;
    // at least one slice per retrace, catching up after slow frames on either clock.
    const auto elapsed = std::chrono::ceil<std::chrono::milliseconds>(now - previous).count();
    previous = now;
    const auto count = static_cast<uint32_t>(std::clamp<int64_t>((elapsed + 32) / 33, 1, TranslatedCode::kSlices));
    for (auto& code : ExecutableRanges()) {
        code.CheckFrame(slice, count, [&](size_t offset, size_t size) { Compare(code, offset, size); });
    }
    slice = (slice + count) % TranslatedCode::kSlices;
}

void ApplyLinkPatch(uint32_t address, const uint8_t* bytes, size_t length) {
    auto* target = Memory::GetPointer(address, length);
    std::lock_guard lock(ModMutex());
    CodeByAddress().Intersections(address, length, [&](TranslatedCode& code, uint32_t at, size_t offset, size_t size) {
        Compare(code, offset, size);
        std::copy_n(bytes + (at - address), size, code.expected.data() + offset);
    });
    std::memcpy(target, bytes, length);
}

void RunRsoLinker(CpuContext* ctx, void (*body)(CpuContext*), std::span<const RsoLinkField> fields) {
    if (fields.empty()) return body(ctx);
    // guest sdk code retains its own list, callback and symbol resolution semantics.
    // only original relocation fields may change, even if a flush happens inside it.
    struct LinkScope {
        std::span<const RsoLinkField> previous = g_linkFields;
        std::vector<std::pair<uint32_t, uint32_t>> pages;

        ~LinkScope() {
            for (auto [first, last] : pages) GuestFlat::RegisterExecutableRange(first, last);
            g_linkFields = previous;
        }
    } scope;
    {
        std::lock_guard lock(ModMutex());
        for (auto& code : ExecutableRanges()) {
            if (std::none_of(fields.begin(), fields.end(), [&](const auto& field) {
                    return field.address >= code.start && field.address < code.end;
                })) continue;
            Compare(code, 0, code.expected.size());
            code.ForAliases([&](uint32_t first, uint32_t last) {
                scope.pages.emplace_back(first, last);
                GuestFlat::UnregisterExecutableRange(first, last);
            });
        }
    }
    g_linkFields = fields;
    body(ctx);
    ValidateAllExecutableCode();
}

bool HandleExecutableWrite(uint32_t address, size_t length, uint64_t value) {
    CheckExecutableWrite(address, length, value);
    return false;
}

void CheckExecutableWrite(uint32_t address, size_t length, uint64_t) {
    if (!ExecutableWriteGuardMayHit(address, length)) return;
    for (const auto& field : g_linkFields) {
        if (address >= field.address && uint64_t(address) + length <= field.address + field.Width()) return;
    }
    std::lock_guard lock(ModMutex());
    VisitGuestCode(address, length, [](const TranslatedCode& code, uint32_t at, size_t, size_t) {
        CodeFailure(code, at, "the game attempted to overwrite translated code");
    });
}

} // namespace RecompMod

extern "C" void ValidateTranslatedCacheLine(uint32_t address) {
    RecompMod::ValidateExecutableRange(address, 32);
}
