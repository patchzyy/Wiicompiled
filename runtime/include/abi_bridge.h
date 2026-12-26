#pragma once
#include "memory.h"
#include "ppc_runtime.h"
#include "system_bridge.h"
#include "game_graphics_options.h"
#include "runtime_log.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <sstream>
#include <tuple>
#include <type_traits>

#include "guest_abi/dispatch.h"

void InitializePersistentCpuContext();

std::optional<TranslatedFunctionInfo> FindNearestTranslatedFunction(uint32_t address);
// Look up a registered function by host (native) address.
// This enables stack trace symbolication for translated functions.
std::optional<TranslatedFunctionInfo> FindTranslatedFunctionByHostAddress(uintptr_t hostAddr);

template <typename Signature>
class AbiTrampoline;

template <typename Ret, typename... Args>
class AbiTrampoline<Ret(Args...)> {
public:
    using TargetFn = Ret (*)(Args...);

    AbiTrampoline(const char* symbol, uint32_t address, TargetFn target, FunctionKind kind,
                  void (*rawCpuInvoker)(CpuContext*))
    {
        TranslatedFunctionInfo info;
        info.address = address;
        info.name = symbol;
        info.nonvolatileFprWriteMask = kind == FunctionKind::Native ? 0 : kPpcAllNonvolatileFprMask;
        info.entryPoint = reinterpret_cast<void*>(target);
        info.rawCpuInvoker = rawCpuInvoker;
        info.kind = kind;
        TranslatedFunctionRegistry::RegisterSymbol(std::move(info));
    }

    static std::tuple<Args...> BuildArgs(CpuContext* cpu) {
        size_t gprIndex = 0;
        size_t fprIndex = 0;
        return std::tuple<Args...>{LoadArgument<Args>(cpu, gprIndex, fprIndex)...};
    }

    template <typename T>
    static std::remove_reference_t<T> LoadArgument(CpuContext* cpu, size_t& gprIndex, size_t& fprIndex) {
        using CleanT = std::remove_reference_t<T>;
        if constexpr (std::is_floating_point_v<CleanT>) {
            if (fprIndex >= 13) {
                throw std::out_of_range("FPR argument overflow");
            }
            return static_cast<CleanT>(cpu->fpr[1 + fprIndex++].d);
        } else {
            if (gprIndex >= 8) {
                size_t stackArgIndex = gprIndex - 8;
                uint32_t sp = cpu->gpr[1];
                uint32_t argAddr = sp + 8 + static_cast<uint32_t>(stackArgIndex * 4);
                gprIndex++;
                try {
                    return static_cast<CleanT>(Memory::Read32(argAddr));
                } catch (const Memory::AccessViolation&) {
                    RT_LOG(RT_TAG_RUNTIME) << "Stack parameter read failed at 0x" << std::hex << argAddr
                              << " (SP=0x" << sp << ", argIndex=" << std::dec << (gprIndex - 1) << ")" << std::endl;
                    throw;
                }
            }
            return static_cast<CleanT>(cpu->gpr[3 + gprIndex++]);
        }
    }

    static void InvokeCpu(TargetFn target, CpuContext* cpu) {
        auto args = BuildArgs(cpu);
        if constexpr (std::is_void_v<Ret>) {
            std::apply(target, args);
        } else {
            auto result = std::apply(target, args);
            if constexpr (std::is_floating_point_v<Ret>) {
                cpu->fpr[1].d = static_cast<double>(result);
            } else {
                cpu->gpr[3] = static_cast<uint32_t>(result);
            }
        }
    }
};

template <auto Target>
struct AbiRawCpuThunk {
    static void Invoke(CpuContext* cpu) {
        if constexpr (std::is_invocable_v<decltype(Target), CpuContext*>) {
            (void)Target(cpu);
        } else {
            AbiTrampoline<std::remove_pointer_t<decltype(Target)>>::InvokeCpu(Target, cpu);
        }
    }
};

template <typename Ret>
class AbiTrampoline<Ret(CpuContext*)> {
public:
    using TargetFn = Ret (*)(CpuContext*);

    AbiTrampoline(const char* symbol, uint32_t address, TargetFn target, FunctionKind kind,
                  void (*rawCpuInvoker)(CpuContext*))
    {
        TranslatedFunctionInfo info;
        info.address = address;
        info.name = symbol;
        // a CpuContext* native gets the whole register file and may write f14-f31 through it
        info.nonvolatileFprWriteMask = kPpcAllNonvolatileFprMask;
        info.entryPoint = reinterpret_cast<void*>(target);
        info.rawCpuInvoker = rawCpuInvoker;
        info.kind = kind;
        TranslatedFunctionRegistry::RegisterSymbol(std::move(info));
    }
};

#define MKW_DETAIL_CAT(a, b) a##b
#define MKW_DETAIL_MAKE_UNIQUE(a, b) MKW_DETAIL_CAT(a, b)

// hand-written registration macros. each names the guest function by its MAP.txt symbol; when the
// running game's map has no such symbol the native is simply not registered. generated code never
// registers per function; every translated function reaches the registry via the bulk
// BulkTranslatedFunctionRecord tables in the translator's *_registration TUs.
#define MKW_DETAIL_REGISTER(name, fn, kind, invoker) \
    static AbiTrampoline<decltype(fn)> MKW_DETAIL_MAKE_UNIQUE(_abi_trampoline_, __COUNTER__)(name, GUEST_ADDRESS_OF(name), fn, kind, invoker)

// stands in for the translated function itself, so generated dispatch tables point straight at fn.
#define REGISTER_TRANSLATED_FUNCTION(symbol, fn) MKW_DETAIL_REGISTER(#symbol, fn, FunctionKind::BaseTranslated, &fn)

// A native that takes the place of the translated function.
#define REGISTER_NATIVE_FUNCTION(symbol, fn) \
    MKW_DETAIL_REGISTER(#symbol, fn, FunctionKind::Native, &AbiRawCpuThunk<&fn>::Invoke)

// A native that runs in front of the translated function and calls it with GUEST_FUNC.
#define REGISTER_NATIVE_FUNCTION_AS(symbol, fn) REGISTER_NATIVE_FUNCTION(symbol, fn)

// same, but it calls through with GUEST_NEXT, so a mod overlay at its address still runs.
#define REGISTER_NATIVE_WRAPPER_AS(symbol, fn) REGISTER_NATIVE_FUNCTION(symbol, fn)

// A native that deliberately takes over its address from any mod overlay there.
#define REGISTER_NATIVE_REPLACEMENT_AS(symbol, fn) REGISTER_NATIVE_FUNCTION(symbol, fn)
