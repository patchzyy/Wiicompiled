#include "guest_abi/guest_jump.h"

#include "fiber_manager.h"
#include "hle/os/os_context.h"
#include "memory.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <unordered_map>

namespace {
using Fiber::GuestFiberManager;

// where a buffer keeps its return address and stack pointer, the same in every sdk version
struct SavedLayout {
    uint32_t pc;
    uint32_t sp;
    bool operator==(const SavedLayout&) const = default;
};
constexpr SavedLayout kJumpBuffer{0x0, 0x8};
constexpr SavedLayout kOsContext{0x198, 0x4};

struct JumpPoint {
    GuestJumpFrame* frame;
    void* stack;
    uint32_t pc;
    uint32_t sp;
    SavedLayout layout;
    // kept as host values, the buffer cannot tell a double from a pair
    std::array<PPC_FPR, 18> fpr;
};

// guest calls can also run on a host worker
std::mutex g_mutex;
std::unordered_map<uint32_t, JumpPoint> g_points;
// a setjmp landing is part of its translated body even after the saving frame returns
std::unordered_map<uint32_t, uint32_t> g_landingOwners;

// what the stack being switched to continues with
CpuContext* g_jumpCpu = nullptr;
GuestJumpFrame* g_landing = nullptr;
thread_local uint32_t g_jumpTarget = 0;
thread_local uint32_t g_jumpOwner = 0;

bool Matches(const JumpPoint& point, uint32_t pc, uint32_t sp) {
    return point.pc == pc && point.sp == sp;
}

// a parked stack is dead once the game reused or edited every buffer that leads back to it
bool KeepStack(void* stack) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return std::any_of(g_points.begin(), g_points.end(), [&](const auto& entry) {
        const auto& [buffer, point] = entry;
        return point.stack == stack &&
            Matches(point, Memory::Read32(buffer + point.layout.pc), Memory::Read32(buffer + point.layout.sp));
    });
}

// frames on a retired stack never unwind, so they can't forget their own points
void ForgetStack(void* stack) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::erase_if(g_points, [stack](const auto& entry) { return entry.second.stack == stack; });
}

void RunContext(void*) noexcept {
    // the jump can come from a callback's scratch registers, which this stack outlives
    CpuContext* const cpu = &GetPersistentCpuContext();
    if (g_jumpCpu != cpu) *cpu = *g_jumpCpu;
    g_currentCpuContext = cpu;
    MkwApplyHostNiMode(cpu->fpscr);
    // only the first entry can start at a saved landing. a return branches to lr like any blr
    InvokeIndirectCpu(g_jumpOwner ? g_jumpOwner : g_jumpTarget, cpu);
    g_jumpOwner = 0;
    for (;;) InvokeIndirectCpu(cpu->lr, cpu);
}

void AddPoint(GuestJumpFrame* frame, const CpuContext* cpu, SavedLayout layout, uint32_t owner) {
    GuestFiberManager::OnStackRetired(ForgetStack);
    JumpPoint point{frame, GuestFiberManager::CurrentStack(), cpu->lr, cpu->gpr[1], layout, {}};
    std::copy_n(cpu->fpr + 14, point.fpr.size(), point.fpr.begin());
    std::lock_guard<std::mutex> lock(g_mutex);
    g_points.insert_or_assign(cpu->gpr[3], point);
    if (owner) g_landingOwners.insert_or_assign(point.pc, owner);
}

// the frame to continue in, after switching to its stack
GuestJumpFrame* SwitchToPoint(CpuContext* cpu, uint32_t buffer, uint32_t pc, SavedLayout layout) {
    void* const stack = GuestFiberManager::CurrentStack();
    void* target = nullptr;
    GuestJumpFrame* landing = nullptr;
    uint32_t owner = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto found = g_points.find(buffer);
        if (found != g_points.end() && Matches(found->second, pc, cpu->gpr[1])) {
            landing = found->second.frame;
            target = found->second.stack;
            std::copy(found->second.fpr.begin(), found->second.fpr.end(), cpu->fpr + 14);
        } else if (layout == kJumpBuffer) {
            // the game can replace just the saved sp to bootstrap a coroutine
            const auto body = g_landingOwners.find(pc);
            if (body != g_landingOwners.end()) owner = body->second;
        }
    }
    if (!landing) {
        // the game pointed the saved registers at a new entry and stack, which starts a coroutine
        GuestFiberManager::PruneStacks(KeepStack);
        target = GuestFiberManager::CreateStack(RunContext);
    }

    if (!landing || target != stack) {
        CpuContext* const ambient = g_currentCpuContext;
        CpuContext* const threadFile = &GetPersistentCpuContext();
        const CpuContext interruptedFile = *threadFile;
        g_jumpCpu = cpu;
        g_landing = landing;
        g_jumpTarget = pc;
        g_jumpOwner = owner;
        if (!target || !GuestFiberManager::SwitchStack(target)) ReportMissingCpuTarget(pc, cpu);
        // another jump came back to this stack
        if (g_jumpCpu != cpu) *cpu = *g_jumpCpu;
        // scratch registers do not replace the ones they interrupted
        if (cpu != threadFile) OsHleInternal::RestoreThreadContext(*threadFile, interruptedFile, *threadFile);
        landing = g_landing;
        g_currentCpuContext = ambient;
        MkwApplyHostNiMode(cpu->fpscr);
    }
    return landing;
}
} // namespace

bool GuestJumpFrame::TakeLanding(const CpuContext* cpu, uint32_t owner) noexcept {
    owner_ = owner;
    if (std::exchange(landed_, false)) return true;
    if (!g_jumpOwner || g_jumpOwner != owner || cpu != &GetPersistentCpuContext() || cpu->lr != g_jumpTarget)
        return false;
    g_jumpOwner = 0;
    return true;
}

void GuestJumpFrame::Mark(const CpuContext* cpu) {
    AddPoint(this, cpu, kJumpBuffer, owner_);
    marked_ = true;
}

void GuestJumpFrame::MarkContext(const CpuContext* cpu) {
    AddPoint(this, cpu, kOsContext, 0);
    marked_ = true;
}

void GuestJumpFrame::Forget() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::erase_if(g_points, [this](const auto& entry) { return entry.second.frame == this; });
}

void GuestJumpFrame::Land(const GuestJump& jump, CpuContext* cpu) {
    if (jump.frame != this) throw;
    // unwinding ran the register and context guards of the frames in between
    *cpu = jump.cpu;
    MkwApplyHostNiMode(cpu->fpscr);
    landed_ = true;
}

void ResumeGuestJump(CpuContext* cpu, uint32_t buffer, GuestJumpFrame* frame) {
    GuestJumpFrame* const landing = SwitchToPoint(cpu, buffer, cpu->lr, kJumpBuffer);
    if (landing != frame) throw GuestJump{landing, *cpu};
    frame->landed_ = true;
}

void ResumeGuestContext(CpuContext* cpu, uint32_t context) {
    void* const stack = GuestFiberManager::CurrentStack();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (std::none_of(g_points.begin(), g_points.end(), [&](const auto& entry) {
                return entry.second.layout == kOsContext &&
                    (entry.first == context || entry.second.stack == stack);
            })) {
            return;
        }
    }
    throw GuestJump{SwitchToPoint(cpu, context, cpu->srr0, kOsContext), *cpu};
}
