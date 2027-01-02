#include "exam.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace Exam {

void Digest::Add(const void* data, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (; size >= 8; bytes += 8, size -= 8) {
        uint64_t word;
        std::memcpy(&word, bytes, 8);
        Add(word);
    }
    if (size != 0) {
        uint64_t word = 0;
        std::memcpy(&word, bytes, size);
        Add(word);
    }
}

uint64_t Random(uint64_t seed, uint64_t a, uint64_t b) {
    uint64_t z = seed + a * 0x9E3779B97F4A7C15ull + b * 0xD1342543DE82EF95ull + 0x2545F4914F6CDD1Dull;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

uint32_t FunctionAddress(uint64_t random) {
    // there are few natives, but a call to one takes another way through the registry
    const uint64_t pick = Random(random, 0x4E4154);
    if (pick % 16 == 0)
        if (const uint32_t native = NativeAddress(pick >> 4)) return native;
    for (uint64_t i = 0; i < exam_function_count; ++i)
        if (const uint64_t address = exam_functions[(random % exam_function_count + i) % exam_function_count].address)
            return static_cast<uint32_t>(address);
    return 0;
}

// values a game would have: pointers, counts, floats and a lot of zeros, so that loops and lists end
uint32_t GuestWord(uint64_t random, unsigned profile) {
    const uint32_t value = static_cast<uint32_t>(random >> 24);
    const unsigned pick = random & 15;
    if (profile == 4) return 1 + (value & 15);          // every loop that counts ends
    if (profile == 5) return FunctionAddress(random >> 8); // every pointer can be called
    // random numbers would never be equal to a big constant. the top byte isn't used for anything else
    if (g_trial.wordCount != 0 && random >> 61 == 0) return g_trial.words[(random >> 56) % g_trial.wordCount];
    if (profile == 2 && (random & 0x30) != 0) return 0;
    if (profile == 3 && (random & 0x10) != 0 && exam_function_count != 0)
        return static_cast<uint32_t>(exam_functions[value % exam_function_count].address);
    if (profile == 1 && (random & 0x30) != 0) return pick < 12 ? value & 15 : 0u - (value & 7);
    switch (pick) {
    case 0: case 1: case 2: return 0x80000000u | (value & 0x017FFFFCu);
    case 3: return 0x90000000u | (value & 0x03FFFFFCu);
    case 4: case 5: return value & 0xFF;
    case 6: return 0u - (value & 0x3F);
    case 7: case 8: return value;
    case 9: {
        const float number = static_cast<float>(static_cast<int32_t>(value % 2000) - 1000) / 16;
        uint32_t bits;
        std::memcpy(&bits, &number, 4);
        return bits;
    }
    case 10: {
        static constexpr uint32_t edges[] = {1, 0x7F800000, 0xFF800000, 0x7FC00001, 0x7F800001, 0x00800000, 0x80000000,
                                             0x007FFFFF, 0x3F800000, 0xBF800000, 0x80800000, 0x7FFFFFFF, 0xFFFFFFFF,
                                             0x00000001, 0x80000001, 0xFFC00000};
        return edges[value % std::size(edges)];
    }
    case 11: {
        const uint64_t address = exam_function_count ? exam_functions[value % exam_function_count].address : 0;
        return static_cast<uint32_t>(address);
    }
    default: return 0;
    }
}

uint64_t GuestDouble(uint64_t random) {
    const uint64_t more = Random(random, 7);
    const auto bits = [](double value) {
        uint64_t result;
        std::memcpy(&result, &value, 8);
        return result;
    };
    switch (random & 7) {
    case 0: case 1: case 2: {
        const uint32_t word = GuestWord(more, 0);
        float number;
        std::memcpy(&number, &word, 4);
        // widened by hand, a host conversion would quiet a signaling nan
        if ((word & 0x7F800000u) != 0x7F800000u) return bits(static_cast<double>(number));
        return uint64_t{word & 0x80000000u} << 32 | 0x7FF0000000000000ull | uint64_t{word & 0x007FFFFFu} << 29;
    }
    case 3: return bits(static_cast<double>(static_cast<int64_t>(more) >> 20) / 1024.0);
    case 4: return uint64_t{GuestWord(more, 0)} << 32 | GuestWord(Random(more, 1), 0); // a pair
    case 5: return more;
    case 6: {
        static constexpr uint64_t edges[] = {0, 1ull << 63, 0x0010000000000000, 0x7FF0000000000000, 0x7FF8000000000001,
                                             0x7FF0000000000001, 0x36A0000000000000, 0x3810000000000000,
                                             0x380FFFFFFFFFFFFF, 0x3E112E0BE826D695, 0x41DFFFFFFFC00000,
                                             0xC1E0000000000000, 0x0000000000000001, 0x47EFFFFFF0000000};
        return edges[more % std::size(edges)];
    }
    default: return bits(static_cast<double>(more % 300) * 0.5);
    }
}

namespace Memory {
namespace {
constexpr uint64_t kBase = GuestFlat::kFixedFlatGuestBase;
constexpr uint64_t kSize = GuestFlat::kGuestSpaceSize;
constexpr uint64_t kEdge = GuestFlat::kFlatWrapGuardSize;
constexpr uint32_t kPageBytes = 4096;
constexpr uint32_t kPages = static_cast<uint32_t>(kSize / kPageBytes);
constexpr uint32_t kMaxTouched = 2048; // times patience, to a point
constexpr uint32_t kOwnPages = 512;    // for what our own answers write, so the limit only counts guest accesses
// the first block is there again after the end, and where displacements are folded the last one again before the start,
// as in the runtime. any other address that isn't wrapped must be caught
constexpr uint64_t kAbove = GuestFlat::kFlatWrapsAccess ? kEdge : 0;
constexpr uint64_t kBelow = GuestFlat::kFlatFoldsDisplacement ? kEdge : 0;

using Unaligned __attribute__((aligned(1))) = uint64_t;

uint64_t g_seed;
unsigned g_profile;
size_t g_most; // room in g_first
std::vector<uint32_t> g_touched;
std::unique_ptr<uint8_t[]> g_first; // the first contents of every touched page
std::unique_ptr<bool[]> g_present;

size_t Limit() { return size_t{kMaxTouched} * std::min(g_patience, 8u); }

uint8_t* Host(uint32_t page) { return reinterpret_cast<uint8_t*>(kBase + uint64_t{page} * kPageBytes); }

[[noreturn]] void Fail(const char* what) {
    std::fprintf(stderr, "exam: %s\n", what);
    Traps::Unwatch();
    std::_Exit(4);
}

// the second view of a page, or null
uint8_t* Alias(uint32_t page) {
    if (page < kAbove / kPageBytes) return Host(page) + kSize;
    if (page >= kPages - kBelow / kPageBytes) return Host(page) - kSize;
    return nullptr;
}

bool InGuest(uint64_t address) { return address >= kBase - kBelow && address < kBase + kSize + kAbove; }
uint32_t PageOf(uint64_t address) { return static_cast<uint32_t>((address - kBase) / kPageBytes) & (kPages - 1); }

#if defined(_WIN32)
void MapTwice(uint64_t first, uint64_t second) {
    const HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kEdge, nullptr);
    for (const uint64_t at : {first, second}) {
        DWORD old;
        void* const view = section ? MapViewOfFileEx(section, FILE_MAP_ALL_ACCESS, 0, 0, kEdge, reinterpret_cast<void*>(at))
                                   : nullptr;
        if (!view || !VirtualProtect(view, kEdge, PAGE_NOACCESS, &old)) Fail("cannot map the edges of guest memory");
    }
}
void SetPresent(uint32_t page, bool present) {
    DWORD old;
    bool ok;
    if (uint8_t* const alias = Alias(page)) {
        const DWORD protection = present ? PAGE_READWRITE : PAGE_NOACCESS;
        ok = VirtualProtect(Host(page), kPageBytes, protection, &old) && VirtualProtect(alias, kPageBytes, protection, &old);
    } else {
        ok = present ? VirtualAlloc(Host(page), kPageBytes, MEM_COMMIT, PAGE_READWRITE) != nullptr
                     : VirtualFree(Host(page), kPageBytes, MEM_DECOMMIT) != 0;
    }
    if (!ok) Fail("cannot change a guest page");
}
#else
void MapTwice(uint64_t first, uint64_t second) {
    const int section = memfd_create("exam", MFD_CLOEXEC);
    bool ok = section >= 0 && ftruncate(section, kEdge) == 0;
    for (const uint64_t at : {first, second}) {
        void* const wanted = reinterpret_cast<void*>(at);
        ok = ok && mmap(wanted, kEdge, PROT_NONE, MAP_SHARED | MAP_FIXED, section, 0) == wanted;
    }
    if (!ok) Fail("cannot map the edges of guest memory");
    close(section);
}
void SetPresent(uint32_t page, bool present) {
    const int protection = present ? PROT_READ | PROT_WRITE : PROT_NONE;
    bool ok = mprotect(Host(page), kPageBytes, protection) == 0;
    // a shared page keeps its contents, but Fill writes all of it before anyone can look
    if (uint8_t* const alias = Alias(page)) ok = mprotect(alias, kPageBytes, protection) == 0 && ok;
    else if (!present) ok = madvise(Host(page), kPageBytes, MADV_DONTNEED) == 0 && ok;
    if (!ok) Fail("cannot change a guest page");
}
#endif

void Fill(uint32_t page) {
    const PlainFloat plain;
    uint8_t* const first = &g_first[g_touched.size() * kPageBytes];
    for (uint32_t at = 0; at < kPageBytes; at += 4) {
        const uint32_t word = __builtin_bswap32(GuestWord(Random(g_seed, page, at), g_profile));
        std::memcpy(first + at, &word, 4);
    }
    SetPresent(page, true);
    std::memcpy(Host(page), first, kPageBytes);
    g_present[page] = true;
    g_touched.push_back(page);
}

// an access over the end has to reach the first bytes, and nothing further out may count as guest memory
void CheckEdges() {
    bool ok = Touch(kBase - kBelow - 1) == Fault::Outside && Touch(kBase + kSize + kAbove) == Fault::Outside;
    if (kAbove != 0) {
        const uint64_t end = kBase + kSize, written = 0x0123456789ABCDEF;
        ok = ok && Touch(end - 4) == Fault::Filled && Touch(end) == Fault::Filled && g_present[kPages - 1] && g_present[0];
        if (!ok) Fail("the edges of guest memory are wrong");
        // volatile, the compiler takes the two views for different memory
        *reinterpret_cast<volatile Unaligned*>(end - 4) = written;
        ok = *reinterpret_cast<volatile uint32_t*>(kBase) == written >> 32 &&
             *reinterpret_cast<volatile uint32_t*>(end - 4) == static_cast<uint32_t>(written);
        Begin(0, 0);
    }
    if (!ok) Fail("the edges of guest memory are wrong");
}
} // namespace

void Reserve() {
#if defined(_WIN32)
    MapTwice(kBase, kBase + kSize);
    MapTwice(kBase + kSize - kEdge, kBase - kEdge);
    if (!VirtualAlloc(reinterpret_cast<void*>(kBase + kEdge), kSize - 2 * kEdge, MEM_RESERVE, PAGE_READWRITE))
        Fail("cannot reserve guest memory");
#else
    // both sides belong to it, so a wrong address there can't hit something else
    void* const wanted = reinterpret_cast<void*>(kBase - kEdge);
    if (mmap(wanted, kSize + 2 * kEdge, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0) != wanted)
        Fail("cannot reserve guest memory");
    if (kAbove != 0) MapTwice(kBase, kBase + kSize);
#endif
    g_most = Limit() + kOwnPages;
    g_first = std::make_unique_for_overwrite<uint8_t[]>(g_most * kPageBytes);
    g_present = std::make_unique<bool[]>(kPages);
    g_touched.reserve(g_most);
    CheckEdges();
}

void Begin(uint64_t seed, unsigned profile) {
    for (const uint32_t page : g_touched) {
        SetPresent(page, false);
        g_present[page] = false;
    }
    g_touched.clear();
    g_seed = seed;
    g_profile = profile;
}

Fault Touch(uint64_t address) {
    if (!InGuest(address)) return Fault::Outside;
    const uint32_t page = PageOf(address);
    // a page that is there can't fault
    if (g_present[page]) return Fault::Outside;
    if (g_touched.size() >= Limit()) return Fault::TooMany;
    Fill(page);
    return Fault::Filled;
}

void Write(uint32_t address, uint32_t value) {
    const uint32_t page = address / kPageBytes;
    if (!g_present[page]) {
        if (g_touched.size() == g_most) return;
        Fill(page);
    }
    value = __builtin_bswap32(value);
    std::memcpy(reinterpret_cast<void*>(kBase + (address & ~3u)), &value, 4);
}

// a sum, so it doesn't matter in which order pages were touched, or whether one was only read
uint64_t Changes() {
    uint64_t sum = 0;
    for (size_t i = 0; i < g_touched.size(); ++i) {
        const uint8_t* const host = Host(g_touched[i]);
        if (std::memcmp(host, &g_first[i * kPageBytes], kPageBytes) == 0) continue;
        Digest digest;
        digest.Add(g_touched[i]);
        digest.Add(host, kPageBytes);
        sum += digest.value;
    }
    return sum;
}

void PrintChanges() {
    std::vector<size_t> order(g_touched.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [](size_t a, size_t b) { return g_touched[a] < g_touched[b]; });
    for (const size_t i : order) {
        const uint8_t* const host = Host(g_touched[i]);
        for (uint32_t at = 0; at < kPageBytes; at += 4) {
            uint32_t now, before;
            std::memcpy(&now, host + at, 4);
            std::memcpy(&before, &g_first[i * kPageBytes + at], 4);
            if (now != before)
                std::printf("  memory %08X %08X (first %08X)\n", g_touched[i] * kPageBytes + at, __builtin_bswap32(now),
                            __builtin_bswap32(before));
        }
    }
}

void PrintNewChanges() {
    static std::vector<uint8_t> shown;
    for (size_t i = 0; i < g_touched.size(); ++i) {
        const size_t start = i * kPageBytes;
        if (shown.size() == start) shown.insert(shown.end(), &g_first[start], &g_first[start] + kPageBytes);
        for (uint32_t at = 0; at < kPageBytes; at += 4) {
            uint32_t now, before;
            std::memcpy(&now, Host(g_touched[i]) + at, 4);
            std::memcpy(&before, &shown[start + at], 4);
            if (now == before) continue;
            std::memcpy(&shown[start + at], &now, 4);
            std::printf("   @%08X %08X (was %08X)\n", g_touched[i] * kPageBytes + at, __builtin_bswap32(now),
                        __builtin_bswap32(before));
        }
    }
}

uint32_t Touched() { return static_cast<uint32_t>(g_touched.size()); }

} // namespace Memory
} // namespace Exam
