// both buffered matrix arrays belong to the same model director.
#include "../../hle/gx/gx_internal.h"
#include "abi_bridge.h"
#include "guest_function_imports.h"

#include <aurora/gfx.h>

#include <unordered_map>
#include <utility>

namespace {
// ModelDirector: its two copies.
constexpr uint32_t kCopiesOffset = 0x14;
// A copy: the nw4r::g3d object, and which kind it is.
constexpr uint32_t kObjectOffset = 0x0;
constexpr uint32_t kKindOffset = 0x4;
constexpr uint32_t kSingleShape = 2; // nw4r::g3d::ScnMdl1Mat1Shp; below it ScnMdlSimple and ScnMdl
// ScnMdlSimple: the places for its matrices, how many there are, and the matrices in each.
constexpr uint32_t kPlacesOffset = 0xF4;
constexpr uint32_t kPlaceCountOffset = 0x100;
constexpr uint32_t kMatrixCountOffset = 0x102;
// ScnMdl1Mat1Shp has one matrix, in itself.
constexpr uint32_t kSingleMatrixOffset = 0x6C;
constexpr uint32_t kMatrixSize = 0x30;
// More than there are in any scene: what is left from the scenes before.
constexpr size_t kMostPlaces = 16384;

// keep one older generation when rotating the game-thread cache.
std::unordered_map<uint32_t, uint32_t> g_modelAt;
std::unordered_map<uint32_t, uint32_t> g_olderModelAt;

void NotePlaces(uint32_t director, uint32_t copyNumber) {
    const uint32_t copy = Memory::Read32(director + kCopiesOffset + copyNumber * 4);
    const uint32_t object = copy != 0 ? Memory::Read32(copy + kObjectOffset) : 0;
    if (object == 0) return;
    if (g_modelAt.size() > kMostPlaces) g_olderModelAt = std::exchange(g_modelAt, {});
    const uint32_t kind = Memory::Read32(copy + kKindOffset);
    if (kind == kSingleShape) {
        g_modelAt[object + kSingleMatrixOffset] = director;
    } else if (kind < kSingleShape) {
        const uint32_t size = (Memory::Read16(object + kMatrixCountOffset) * kMatrixSize + 31u) & ~31u;
        const uint32_t count = Memory::Read8(object + kPlaceCountOffset);
        const uint32_t places = Memory::Read32(object + kPlacesOffset);
        for (uint32_t i = 0; places != 0 && i < count; ++i) {
            g_modelAt[places + i * size] = director;
        }
    }
}
} // namespace

uint32_t ModelOfMatrices(uint32_t address) {
    for (const auto* places : {&g_modelAt, &g_olderModelAt}) {
        if (const auto model = places->find(address); model != places->end()) return model->second;
    }
    return 0;
}

// ModelDirector::Update, with the copy that is shown next.
extern "C" void ModelDirector_Update(CpuContext* ctx) {
    if (aurora_get_frame_interpolation_fps() != 0) {
        NotePlaces(ctx->gpr[3], ctx->gpr[4]);
    }
    GUEST_NEXT(ModelDirector::Update)(ctx);
}
REGISTER_NATIVE_WRAPPER_AS(ModelDirector::Update, ModelDirector_Update);
