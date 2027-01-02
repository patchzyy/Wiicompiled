// stands in for the rest of the runtime. whatever guest code can do to it is recorded, whatever it asks is
// answered from the seed. built with -fno-access-control, the published dispatch tables are private.
#include "exam.h"

#include "direct_indirect_dispatch.h"
#include "recomp_mod_loader.h"
#include "guest_flat_memory.h"
#include "isa/ppc_isa_context.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace Exam {
Trial g_trial;
bool g_dump = false;
uint32_t g_patience = 1;
void ResetHelpers(uint64_t seed);

namespace {
constexpr const char* kEventNames[] = {"call", "lookup", "native", "store", "fifo", "service", "mark", "jump", "option", "fatal"};
static_assert(std::size(kEventNames) == static_cast<size_t>(Event::Count));

// what a stand-in of a game function without a name does
void Unknown(CpuContext* context) {
    const After after =
        Record(Event::Registry, RecompMod::g_currentTranslatedExecutionAddress, nullptr, 0, context);
    Answer(context);
    Leave(after);
}

std::vector<const StaticIndirectDispatchTable*>& Tables() {
    static std::vector<const StaticIndirectDispatchTable*> tables;
    return tables;
}
std::vector<std::pair<const BulkTranslatedFunctionRecord*, size_t>>& Bulk() {
    static std::vector<std::pair<const BulkTranslatedFunctionRecord*, size_t>> records;
    return records;
}

// what the runtime puts in front of the game's functions
std::vector<TranslatedFunctionInfo>& Registered() {
    static std::vector<TranslatedFunctionInfo> infos;
    return infos;
}

// the registry's choice for every address once the game starts
const std::unordered_map<uint32_t, TranslatedFunctionInfo>& Winners() {
    static const auto winners = [] {
        std::unordered_map<uint32_t, TranslatedFunctionInfo> result;
        const auto rank = [](const TranslatedFunctionInfo& info) {
            const uint32_t usual = info.kind == FunctionKind::Native          ? kNativeFunctionPriority
                                   : info.kind == FunctionKind::ModTranslated ? kModTranslatedFunctionPriorityBase
                                                                              : kBaseTranslatedFunctionPriority;
            return std::tuple(info.priority != 0 ? info.priority : usual, info.kind, info.moduleId);
        };
        const auto add = [&](const TranslatedFunctionInfo& info) {
            const auto [found, added] = result.try_emplace(info.address, info);
            if (!added && rank(info) > rank(found->second)) found->second = info;
        };
        for (const auto& info : Registered()) add(info);
        for (const auto& [records, count] : Bulk()) {
            for (size_t i = 0; i < count; ++i) {
                const auto& record = records[i];
                TranslatedFunctionInfo info;
                info.address = record.address;
                info.name = record.name ? record.name : "";
                info.moduleId = record.moduleId;
                info.priority = record.priority;
                info.nonvolatileFprWriteMask =
                    record.preservesNonvolatileFprs ? 0 : record.nonvolatileFprWriteMask & kPpcAllNonvolatileFprMask;
                info.entryPoint = record.body ? reinterpret_cast<void*>(record.body) : reinterpret_cast<void*>(record.entry);
                info.rawCpuInvoker = record.entry;
                info.mustRemainDynamicallyDispatchable = record.mustRemainDynamicallyDispatchable;
                info.kind = record.kind;
                add(info);
            }
        }
        return result;
    }();
    return winners;
}

std::unordered_map<uint32_t, std::unique_ptr<TranslatedFunctionInfo>> g_infos;
const std::unordered_map<uint32_t, uint32_t>& ByAddress() {
    static const auto map = [] {
        std::unordered_map<uint32_t, uint32_t> result;
        for (uint32_t i = 0; i < exam_function_count; ++i)
            if (exam_functions[i].address) result.emplace(static_cast<uint32_t>(exam_functions[i].address), i);
        return result;
    }();
    return map;
}

// before the registry is published every trial may see another winner
std::unique_ptr<TranslatedFunctionInfo> Invent(uint32_t address) {
    const uint64_t random = Random(g_trial.seed, 0x52454749, address);
    if (g_trial.strange && (random & 3) == 0) return nullptr;
    auto info = std::make_unique<TranslatedFunctionInfo>();
    info->address = address;
    info->name = "exam";
    const auto found = ByAddress().find(address);
    if (found != ByAddress().end() && exam_functions[found->second].publicEntry)
        info->rawCpuInvoker = reinterpret_cast<void (*)(CpuContext*)>(exam_functions[found->second].publicEntry);
    else
        info->rawCpuInvoker = Unknown;
    info->entryPoint = reinterpret_cast<void*>(info->rawCpuInvoker);
    const unsigned kind = random >> 4 & 7;
    info->kind = kind < 6 ? FunctionKind::BaseTranslated : kind == 6 ? FunctionKind::ModTranslated : FunctionKind::Native;
    const unsigned mask = random >> 7 & 3;
    info->nonvolatileFprWriteMask = mask == 0 ? 0 : mask == 1 ? kPpcAllNonvolatileFprMask : static_cast<uint32_t>(random >> 32);
    return info;
}
} // namespace

uint32_t NativeAddress(uint64_t random) {
    static const auto addresses = [] {
        std::vector<uint32_t> result;
        for (const auto& [address, info] : Winners())
            if (info.kind == FunctionKind::Native) result.push_back(address);
        std::sort(result.begin(), result.end());
        return result;
    }();
    return addresses.empty() ? 0 : addresses[random % addresses.size()];
}

After Record(Event kind, uint64_t id, const void* data, size_t size, const CpuContext* context) {
    const Traps::Busy busy;
    const PlainFloat plain;
    Trial& trial = g_trial;
    const bool store = kind == Event::Store || kind == Event::Fifo;
    trial.digest.Add(static_cast<uint64_t>(kind));
    trial.digest.Add(id);
    trial.digest.Add(data, size);
    if (context) trial.digest.Add(context, sizeof(*context));
    // a store doesn't let anyone look at memory, every other event does
    if (!store) trial.digest.Add(Memory::Changes());

    if (g_dump) {
        std::printf("  %s %llx", kEventNames[static_cast<size_t>(kind)], static_cast<unsigned long long>(id));
        for (size_t i = 0; i < size; ++i) std::printf("%s%02x", i % 8 ? "" : " ", static_cast<const uint8_t*>(data)[i]);
        std::printf(" -> %016llx\n", static_cast<unsigned long long>(trial.digest.value));
        if (context) {
            const auto* words = reinterpret_cast<const uint32_t*>(context);
            for (size_t i = 0; i < sizeof(*context) / 4; ++i) std::printf("%s%08x", i % 12 ? " " : "\n    ", words[i]);
            std::printf("\n");
        }
        if (!store) Memory::PrintNewChanges();
        std::fflush(stdout);
    }
    if (store) {
        if (++trial.stores < kMaxStores) return After::Return;
        trial.outcome = Outcome::Limit;
        return After::Stop;
    }
    const uint32_t number = trial.events++;
    if (number == trial.throwAt) return After::Throw;
    if (trial.events < kMaxEvents) return After::Return;
    if (trial.unwindAtLimit) return After::Throw;
    trial.outcome = Outcome::Limit;
    return After::Stop;
}

void Answer(CpuContext* context) {
    const Traps::Busy busy;
    const PlainFloat plain;
    const uint64_t random = Random(g_trial.seed, 0x414E53574552, g_trial.events);
    const auto word = [&](unsigned index) { return GuestWord(Random(random, index), g_trial.profile); };
    const uint64_t arguments[] = {context->gpr[3], context->gpr[4], context->gpr[5], context->gpr[6]};
    AnswerMemory(arguments, std::size(arguments));
    context->gpr[0] = word(0);
    for (unsigned i = 3; i <= 12; ++i) context->gpr[i] = word(i);
    if (random & 1) context->gpr[3] = random >> 8 & 1; // most results are tested for zero
    for (unsigned i = 0; i < 14; ++i) context->fpr[i].raw = GuestDouble(Random(random, 64 + i));
    context->cr = static_cast<uint32_t>(Random(random, 32));
    // a function returns to lr, so most leave it as it was
    if ((random & 0x60) == 0) context->lr = word(33);
    context->ctr = word(34);
    context->xer = static_cast<uint32_t>(Random(random, 35)) & 0x2000007F;
    // r1, r2 and r13 always survive. what a guard has to restore doesn't
    for (unsigned i = 14; i < 32; ++i) {
        if ((random & 6) == 2 && (random >> i & 1)) context->gpr[i] = word(i);
        if ((random & 24) == 8 || (random >> i & 1)) context->fpr[i].raw = GuestDouble(Random(random, 64 + i));
    }
}

void AnswerMemory(const uint64_t* words, size_t count) {
    const Traps::Busy busy;
    const PlainFloat plain;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t address = static_cast<uint32_t>(words[i]) & ~3u;
        const uint64_t random = Random(g_trial.seed, 0x4D454D4F + i, g_trial.events);
        // results through a pointer go to ordinary memory
        if (words[i] >> 32 || (address >> 28 != 8 && address >> 28 != 9) || (random & 1)) continue;
        for (uint32_t at = 0; at < 16; at += 4) Memory::Write(address + at, GuestWord(Random(random, at), g_trial.profile));
    }
}

void Throw() {
    GuestJumpFrame* const frame = g_trial.frame;
    // at the limit another landing would only start the function over
    if (frame && g_trial.events < kMaxEvents && (g_trial.seed >> 13 & 1)) {
        CpuContext landing = g_trial.frameContext;
        landing.gpr[3] = 1;
        throw GuestJump{frame, landing};
    }
    throw Stop{};
}

void Leave(After after) {
    if (after == After::Throw) Throw();
    if (after == After::Stop) Finish(g_trial.outcome);
    // what the host's calling convention lets a callee lose
    __asm__ volatile("pcmpeqd %%xmm0, %%xmm0\n\tmovdqa %%xmm0, %%xmm1\n\tmovdqa %%xmm0, %%xmm2\n\t"
                     "movdqa %%xmm0, %%xmm3\n\tmovdqa %%xmm0, %%xmm4\n\tmovdqa %%xmm0, %%xmm5\n\t"
                     "movq %%xmm0, %%r8\n\tmovq %%r8, %%r9\n\tmovq %%r8, %%r10\n\tmovq %%r8, %%r11"
                     : : : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "r8", "r9", "r10", "r11", "cc");
}

void NativeContext(const char* name, CpuContext* context) {
    const After after = Record(Event::Native, NameHash(name), nullptr, 0, context);
    if (context) Answer(context);
    Leave(after);
}

namespace {
bool PumpNothing() { return false; }

// some code is never allowed to change, as in a game with a mod
bool IsCode(uint32_t page) { return page >> 16 == 8 && Random(0x434F4445, page >> 4) % 8 == 0; }

void StoreEvent(uint32_t address, uint64_t value, uint32_t size) {
    const uint64_t words[] = {value, size};
    const bool fifo = MemoryInline::IsGpuFifoAddress(address);
    // all ways into the fifo are the same to the game
    Leave(Record(fifo ? Event::Fifo : Event::Store, fifo ? 0 : address, words, sizeof(words), nullptr));
}

template <typename T>
T Load(uint32_t address) {
    T value;
    std::memcpy(&value, MKW_FLAT_GUEST_BASE + address, sizeof(T));
    if constexpr (sizeof(T) == 2) return __builtin_bswap16(value);
    else if constexpr (sizeof(T) == 4) return __builtin_bswap32(value);
    else if constexpr (sizeof(T) == 8) return __builtin_bswap64(value);
    else return value;
}
template <typename T>
void Store(uint32_t address, T value) {
    if (MemoryInline::IsMmioAddress(address)) return StoreEvent(address, value, sizeof(T));
    if constexpr (sizeof(T) == 2) value = __builtin_bswap16(value);
    else if constexpr (sizeof(T) == 4) value = __builtin_bswap32(value);
    else if constexpr (sizeof(T) == 8) value = __builtin_bswap64(value);
    std::memcpy(MKW_FLAT_GUEST_BASE + address, &value, sizeof(T));
}
double LoadSingle(uint32_t address) { return PpcWidenSingleBitsInline(Load<uint32_t>(address)); }
double LoadDouble(uint32_t address) { return PpcBitCastToDoubleInline(Load<uint64_t>(address)); }
void StoreSingle(uint32_t address, double value) { Store(address, MemoryInline::ConvertPpcDoubleToSingleBits(value)); }
void StoreDouble(uint32_t address, double value) { Store(address, PpcBitCastToU64Inline(value)); }
} // namespace

void ResetStandIns() {
    g_infos.clear();
    ResetHelpers(g_trial.seed);
    RecompMod::g_currentTranslatedExecutionAddress = 0;
    GuestCallbacks::nandDraining = false;
    const unsigned pick = g_trial.seed >> 29 & 7;
    GuestCallbacks::completionPump = pick == 0 ? PumpNothing : nullptr;
    GuestCallbacks::interruptEnables = pick == 1 ? GuestCallbacks::kInterruptEnablesPerService : 0;

    static const bool once = [] {
        const uint64_t bias = GuestFlat::kFixedFlatGuestBase + 1;
        for (uint32_t page = 0; page < MemoryInline::kPageCount; ++page) {
            const uint32_t region = page >> 8;
            const bool memory = region == 8 || region == 9 || region == 13 || page >> 4 == 0xC0;
            // the rest goes through the slow paths
            if (!memory || page % 7 == 3) continue;
            MemoryInline::g_pageTable[page] = {MKW_FLAT_GUEST_BASE + (uint64_t{page} << 20), MemoryInline::kPageSize};
            MemoryInline::g_fullPageBias[page] = MemoryInline::g_fullReadablePageBias[page] = bias;
            MemoryInline::g_fullWritablePageBias[page] = bias;
        }
        for (uint32_t page = 0; page < RecompMod::kExecutableWriteGuardPageCount; ++page) {
            if (!IsCode(page)) continue;
            RecompMod::g_executableWriteGuardPages[page] = 1;
            RecompMod::g_executableWriteGuardMidPages[page >> 4] = 1;
            RecompMod::g_executableWriteGuardCoarsePages[page >> 8] = 1;
            MemoryInline::g_fullWritablePageBias[page >> 8] = 0;
        }
        RecompMod::g_executableWriteGuardEnabled = true;
        return true;
    }();
    (void)once;
}

uint32_t FunctionAt(uint64_t address) {
    static const auto map = [] {
        std::unordered_map<uint64_t, uint32_t> result;
        for (uint32_t i = 0; i < exam_function_count; ++i) {
            const ExamFunction& function = exam_functions[i];
            for (const uint64_t entry : {function.publicEntry, function.body, function.fast})
                if (entry) result.emplace(entry, static_cast<uint32_t>(function.owner));
        }
        return result;
    }();
    const auto found = map.find(address);
    return found == map.end() ? Traps::kNoFunction : found->second;
}

// the real registry does the same at the end of startup
void Publish() {
    static std::vector<RawDispatchRecord> natives;
    for (const auto& [address, info] : Winners()) {
        if (info.kind != FunctionKind::Native || !info.rawCpuInvoker || !info.mustRemainDynamicallyDispatchable) continue;
        natives.push_back({.address = address,
                           .entry = info.rawCpuInvoker,
                           .nonvolatileFprWriteMask = NonvolatileFprGuardMaskFor(&info),
                           .preserveNonvolatileGprs = ShouldPreserveNonvolatileGprsForRawCpuCall(&info)});
    }
    std::sort(natives.begin(), natives.end(), [](const auto& a, const auto& b) { return a.address < b.address; });
    // the generated table comes first, it wins where both have an address
    std::vector<const RawDispatchRecord*> records;
    for (const auto* dispatch : Tables())
        for (size_t i = 0; i < dispatch->entryCount; ++i) records.push_back(&dispatch->entries[i]);
    for (const auto& record : natives) records.push_back(&record);

    static std::vector<RawDispatchHashSlot> hash;
    static RawDispatchHashTable table;
    unsigned bits = 10;
    while ((size_t{1} << bits) < records.size() * 2) ++bits;
    hash.assign(size_t{1} << bits, {0, nullptr});
    table = {hash.data(), (1u << bits) - 1, 32 - bits};
    std::vector<const RawDispatchRecord*> winners;
    for (const auto* record : records) {
        if (HasRuntimeCallOptions(record->address)) continue;
        uint32_t index = RawDispatchHashIndex(table, record->address);
        while (hash[index].record && hash[index].address != record->address) index = (index + 1) & table.mask;
        if (hash[index].record) continue;
        hash[index] = {record->address, record};
        winners.push_back(record);
    }
    using Registry = TranslatedFunctionRegistry;
    static DirectIndirectDispatchStorage direct;
    direct = BuildDirectIndirectDispatchTable(winners.data(), winners.size());
    Registry::rawDispatchTable_ = &table;
    Registry::directBase_ = direct.table.base;
    Registry::directSlots_ = direct.table.slots;
    Registry::directAnchor_ = direct.table.anchor;
    Registry::directSpan_ = direct.table.span;
    Registry::lookupPublished_ = true;
}

const Guarded* GuardedEntries(size_t& count) {
    static const auto entries = [] {
        std::map<uint32_t, uint64_t> sorted;
        for (const auto* table : Tables())
            for (size_t i = 0; i < table->entryCount; ++i)
                if (table->entries[i].guardedBody)
                    sorted[table->entries[i].address] = reinterpret_cast<uint64_t>(table->entries[i].guardedBody);
        std::vector<Guarded> result;
        for (const auto& [address, entry] : sorted) result.push_back({address, entry});
        return result;
    }();
    count = entries.size();
    return entries.data();
}

// both tables with every pointer replaced by what it points at
bool PrintTables(const char* path) {
    std::FILE* const file = std::fopen(path, "wb");
    if (!file) return false;
    bool ok = true;
    const auto name = [&](auto pointer) -> std::string {
        const uint64_t address = reinterpret_cast<uint64_t>(pointer);
        if (!address) return "-";
        const uint32_t function = FunctionAt(address);
        if (function != Traps::kNoFunction) return "#" + std::to_string(function);
        for (size_t i = 0; i < g_examNativeCount; ++i)
            if (reinterpret_cast<uint64_t>(g_examNatives[i].entry) == address) return g_examNatives[i].name;
        ok = false;
        return "unknown";
    };
    std::vector<std::string> lines;
    char text[512];
    const auto add = [&](int length) {
        if (length <= 0 || static_cast<size_t>(length) >= sizeof(text)) ok = false;
        else lines.emplace_back(text, static_cast<size_t>(length));
    };
    for (const auto& [records, count] : Bulk()) {
        for (size_t i = 0; i < count; ++i) {
            const auto& r = records[i];
            add(std::snprintf(text, sizeof(text), "function\t%08X\t%s\t%s\t%s\t%d\t%d\t%08X\t%u\t%016llX\t%d\n", r.address,
                              r.name ? r.name : "-", name(r.entry).c_str(), name(r.body).c_str(), static_cast<int>(r.kind),
                              r.preservesNonvolatileFprs, r.nonvolatileFprWriteMask, r.priority,
                              static_cast<unsigned long long>(r.moduleId), r.mustRemainDynamicallyDispatchable));
        }
    }
    for (const auto* table : Tables()) {
        add(std::snprintf(text, sizeof(text), "table\t%s\t%zu\t%d\n", table->profileName ? table->profileName : "-",
                          table->entryCount, table->summaryOverflowClear));
        for (size_t i = 0; i < table->entryCount; ++i) {
            const auto& r = table->entries[i];
            // the search the runtime does must lead back to the same record
            const bool found = FindStaticIndirectDispatchEntry(table, r.address) == &r;
            add(std::snprintf(text, sizeof(text), "dispatch\t%08X\t%s\t%s\t%08X\t%d\t%d\t%d\n", r.address,
                              name(r.entry).c_str(), name(r.body).c_str(), r.nonvolatileFprWriteMask,
                              r.preserveNonvolatileGprs, r.guardedBody != nullptr, found));
            ok = ok && found;
        }
    }
    std::sort(lines.begin(), lines.end());
    for (const auto& line : lines) ok = std::fwrite(line.data(), 1, line.size(), file) == line.size() && ok;
    return std::fclose(file) == 0 && ok && !lines.empty();
}
} // namespace Exam

using Exam::After;
using Exam::Event;
using Exam::NameHash;

void RegisterStaticIndirectDispatchTable(const StaticIndirectDispatchTable* table) { Exam::Tables().push_back(table); }
void RegisterBulkTranslatedFunctions(const BulkTranslatedFunctionRecord* records, size_t count) {
    Exam::Bulk().emplace_back(records, count);
}

void TranslatedFunctionRegistry::RegisterSymbol(TranslatedFunctionInfo info) {
    if (!IsGuestSymbolKnown(info.address)) return;
    const auto add = [&](uint32_t address) {
        if (IsNativeDisabled(address)) return;
        Exam::Registered().push_back(info);
        Exam::Registered().back().address = address;
    };
    for (const GuestSymbolCopy& copy : GuestSymbolCopies())
        if (std::string_view(copy.name) == info.name) add(copy.address);
    add(info.address);
}

const TranslatedFunctionInfo* TranslatedFunctionRegistry::FindByAddressPtrSlow(uint32_t address) {
    const Exam::Traps::Busy busy;
    if (!IsLookupPublished()) {
        auto [found, added] = Exam::g_infos.try_emplace(address);
        if (added) found->second = Exam::Invent(address);
        return found->second.get();
    }
    const auto found = Exam::Winners().find(address);
    return found == Exam::Winners().end() ? nullptr : &found->second;
}

CpuContext& GetPersistentCpuContext() {
    static CpuContext context{};
    return context;
}

uint32_t FilterScnRendererPathMaskOption(uint32_t pathMask) noexcept {
    const uint64_t word = pathMask;
    // can't be left by an exception
    if (Exam::Record(Event::Option, 0, &word, 8, nullptr) == After::Stop) Exam::Finish(Exam::g_trial.outcome);
    return pathMask ^ static_cast<uint32_t>(Exam::g_trial.seed >> 32);
}

namespace {
[[noreturn]] void Fatal(const char* what, uint64_t a, uint64_t b, const CpuContext* context) {
    const uint64_t words[] = {a, b};
    Exam::Record(Event::Fatal, NameHash(what), words, sizeof(words), context);
    Exam::Finish(Exam::Outcome::Fatal);
}
} // namespace

namespace RuntimeCrash {
void FatalMissingGuestTarget(uint32_t target, CpuContext* cpu) noexcept { Fatal("missing function", target, 0, cpu); }
} // namespace RuntimeCrash
void ReportMissingIndirectJumpTarget(uint32_t target, CpuContext* cpu) { Fatal("missing jump target", target, 0, cpu); }
void PPC_Undefined(uint32_t pc, uint32_t word, const char* details) {
    Fatal(details ? details : "", pc, word, TryGetCpuContext());
}
void ShowRuntimeFatalPopup(std::string_view, std::string_view) noexcept { Fatal("popup", 0, 0, nullptr); }
void MarkFatalErrorReported() {}
extern "C" void DumpHostStackTraceForRuntimeHelper() {}
extern "C" void PPC_CheckSummaryOverflow(uint32_t xer) {
    if (xer >> 31) Fatal("summary overflow", xer, 0, nullptr);
}
extern "C" void PPC_ReturnFromInterrupt() { Exam::NativeContext("PPC_ReturnFromInterrupt", TryGetCpuContext()); }

void GuestCallbacks::ServiceEnabledInterrupts() {
    interruptEnables = 0;
    const After after = Exam::Record(Event::Service, 0, nullptr, 0, nullptr);
    Exam::Leave(after);
}

// jumps. a frame that called setjmp can be entered again by any later call
bool GuestJumpFrame::TakeLanding(const CpuContext*, uint32_t owner) noexcept {
    owner_ = owner;
    // the runtime finds landings by it. not an event of its own, nothing may be thrown from here
    Exam::Digest& digest = Exam::g_trial.digest;
    digest.Add(owner);
    if (Exam::g_dump) std::printf("  mark 2 %08x -> %016llx\n", owner, static_cast<unsigned long long>(digest.value));
    return std::exchange(landed_, false);
}
void GuestJumpFrame::Mark(const CpuContext* cpu) {
    marked_ = true;
    Exam::g_trial.frame = this;
    Exam::g_trial.frameContext = *cpu;
    Exam::Leave(Exam::Record(Event::Mark, 0, nullptr, 0, cpu));
}
void GuestJumpFrame::MarkContext(const CpuContext* cpu) {
    marked_ = true;
    Exam::g_trial.frame = this;
    Exam::g_trial.frameContext = *cpu;
    Exam::Leave(Exam::Record(Event::Mark, 1, nullptr, 0, cpu));
}
void GuestJumpFrame::Forget() noexcept {
    if (Exam::g_trial.frame == this) Exam::g_trial.frame = nullptr;
}
void GuestJumpFrame::Land(const GuestJump& jump, CpuContext* cpu) {
    if (jump.frame != this) throw;
    *cpu = jump.cpu;
    MkwApplyHostNiMode(cpu->fpscr);
    landed_ = true;
}
void ResumeGuestJump(CpuContext* cpu, uint32_t buffer, GuestJumpFrame* frame) {
    const uint64_t words[] = {buffer, frame != nullptr};
    Exam::Leave(Exam::Record(Event::Jump, 0, words, sizeof(words), cpu));
    CpuContext landing = Exam::g_trial.frame ? Exam::g_trial.frameContext : *cpu;
    landing.gpr[3] = 1;
    if (!frame || frame != Exam::g_trial.frame) throw GuestJump{Exam::g_trial.frame, landing};
    *cpu = landing;
    frame->landed_ = true;
}
void ResumeGuestContext(CpuContext* cpu, uint32_t context) {
    const uint64_t word = context;
    Exam::Leave(Exam::Record(Event::Jump, 1, &word, 8, cpu));
}

namespace GuestFlat {
uint8_t* HostPointer(uint32_t address) { return MKW_FLAT_GUEST_BASE + address; }
void DropGamePages(uint32_t) {}
void DropAllGamePages() {}
} // namespace GuestFlat

namespace RecompMod {
std::atomic<bool> g_executableWriteGuardEnabled;
std::atomic<uint8_t> g_executableWriteGuardPages[kExecutableWriteGuardPageCount];
std::atomic<uint8_t> g_executableWriteGuardCoarsePages[kExecutableWriteGuardCoarsePageCount];
std::atomic<uint8_t> g_executableWriteGuardMidPages[kExecutableWriteGuardMidPageCount];
void CheckExecutableWrite(uint32_t address, size_t length, uint64_t value) { Exam::StoreEvent(address, value, static_cast<uint32_t>(length) | 0x100); }
} // namespace RecompMod

// the graphics fifo. a write is the same whichever way it gets there
extern "C" {
void GX_HLE_FIFO_Write32(uint32_t value) { Exam::StoreEvent(0xCC008000u, value, 4); }
void GX_HLE_FIFO_Write16(uint16_t value) { Exam::StoreEvent(0xCC008000u, value, 2); }
void GX_HLE_FIFO_Write8(uint8_t value) { Exam::StoreEvent(0xCC008000u, value, 1); }
void GX_HLE_FIFO_WriteFloat(float value) {
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    Exam::StoreEvent(0xCC008000u, bits, 4);
}
void GX_HLE_FIFO_WriteCommand(uint8_t command, uint32_t first, uint32_t second) {
    Exam::StoreEvent(0xCC008000u, command, 1);
    Exam::StoreEvent(0xCC008000u, first, 4);
    Exam::StoreEvent(0xCC008000u, second, 4);
}
void GX_HLE_FIFO_WriteBurst(const uint8_t* data, uint32_t size) {
    Exam::Leave(Exam::Record(Event::Fifo, size, data, size, nullptr));
}
}

namespace MemoryInline {
PageEntry g_pageTable[kPageCount];
uintptr_t g_fullPageBias[kPageCount];
uintptr_t g_fullReadablePageBias[kPageCount];
uintptr_t g_fullWritablePageBias[kPageCount];
const SparseWritablePageTable* g_sparseWritablePageTables[kPageCount];
uint8_t g_heldPages[kPageCount * kWritableSubPagesPerPage];
uint8_t g_heldCoarsePages[kPageCount];

uint8_t Read8Slow(uint32_t a) { return Exam::Load<uint8_t>(a); }
uint16_t Read16Slow(uint32_t a) { return Exam::Load<uint16_t>(a); }
uint32_t Read32Slow(uint32_t a) { return Exam::Load<uint32_t>(a); }
uint64_t Read64Slow(uint32_t a) { return Exam::Load<uint64_t>(a); }
float ReadFloat32Slow(uint32_t a) {
    const uint32_t bits = Exam::Load<uint32_t>(a);
    float value;
    std::memcpy(&value, &bits, 4);
    return value;
}
double ReadFloat64Slow(uint32_t a) { return Exam::LoadDouble(a); }
void Write8Slow(uint32_t a, uint8_t v) { Exam::Store(a, v); }
void Write16Slow(uint32_t a, uint16_t v) { Exam::Store(a, v); }
void Write32Slow(uint32_t a, uint32_t v) { Exam::Store(a, v); }
void Write64Slow(uint32_t a, uint64_t v) { Exam::Store(a, v); }
void WriteFloat32Slow(uint32_t a, double v) { Exam::StoreSingle(a, v); }
void WriteFloat64Slow(uint32_t a, double v) { Exam::StoreDouble(a, v); }
template <typename T> T ReadResolvedFallback(uint32_t a) { return Exam::Load<T>(a); }
template <typename T> void WriteResolvedFallback(uint32_t a, T v) { Exam::Store(a, v); }
#define BOTH(T) template T ReadResolvedFallback<T>(uint32_t); template void WriteResolvedFallback<T>(uint32_t, T);
BOTH(uint8_t) BOTH(uint16_t) BOTH(uint32_t) BOTH(uint64_t)
#undef BOTH
double ReadResolvedFallbackFloat32(uint32_t a) { return Exam::LoadSingle(a); }
double ReadResolvedFallbackFloat64(uint32_t a) { return Exam::LoadDouble(a); }
void WriteResolvedFallbackFloat32(uint32_t a, double v) { Exam::StoreSingle(a, v); }
void WriteResolvedFallbackFloat64(uint32_t a, double v) { Exam::StoreDouble(a, v); }
void OpenHeldPages(uint32_t, size_t, bool) {}
} // namespace MemoryInline

uint8_t* Memory::GetPointer(uint32_t a) { return MKW_FLAT_GUEST_BASE + a; }
uint8_t* Memory::GetPointer(uint32_t a, size_t) { return MKW_FLAT_GUEST_BASE + a; }
bool Memory::Contains(uint32_t a, size_t length) { return length <= 0x100000000ull - a; }
Memory::AccessViolation::AccessViolation(uint32_t address, size_t length, std::string_view reason)
    : std::runtime_error("unmapped guest address"), address_(address), length_(length), reason_(reason) {}
