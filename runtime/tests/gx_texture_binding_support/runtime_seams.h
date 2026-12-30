#pragma once

#include "guest_memory.h"

#include <deque>

namespace TextureBindingTest {
struct Command {
    std::unique_ptr<std::byte[]> storage;
    void (*run)(void*);
};
std::deque<Command> commands;
} // namespace TextureBindingTest

namespace GxWorker {
namespace detail {
constinit thread_local bool t_onWorker = false;
constinit thread_local int t_inlineDepth = 0;

void* Reserve(size_t size, void (*run)(void*)) {
    auto storage = std::make_unique<std::byte[]>(size);
    void* result = storage.get();
    TextureBindingTest::commands.push_back({std::move(storage), run});
    return result;
}
void Commit() {}
} // namespace detail

void Sync(PerfStats::WaitSite) {
    const bool wasWorker = detail::t_onWorker;
    detail::t_onWorker = true;
    while (!TextureBindingTest::commands.empty()) {
        auto command = std::move(TextureBindingTest::commands.front());
        TextureBindingTest::commands.pop_front();
        command.run(command.storage.get());
    }
    detail::t_onWorker = wasWorker;
}
void BeginInline(PerfStats::WaitSite site) { Sync(site); ++detail::t_inlineDepth; }
void EndInline() { --detail::t_inlineDepth; }
} // namespace GxWorker

void GxCopyReadback::Overwritten(uint32_t, uint32_t) {}
std::vector<uint32_t> GxCopyReadback::CacheOp(uint32_t, uint32_t, bool) { return {}; }
void InvalidateEfbCopyDestinationsForRange(uint32_t address, uint32_t size, std::span<const uint32_t>) {
    TextureBindingTest::retiredRanges.emplace_back(address, size);
}
extern "C" void GxNotifyDisplayListMemoryWrite(uint32_t, uint32_t) {}
