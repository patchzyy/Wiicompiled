#include "abi_bridge.h"

extern "C" int32_t NAND_IOS_Open_HLE(uint32_t pathPtr, uint32_t mode);

// Retro Rewind hooks the first instruction of IOS_Open and continues behind it, so this has to
// undo the stack frame that instruction made.
extern "C" void NAND_IOS_OpenBody_HLE(CpuContext* ctx) {
    const int32_t result = NAND_IOS_Open_HLE(ctx->gpr[3], ctx->gpr[4]);
    ctx->gpr[3] = static_cast<uint32_t>(result);
    ctx->gpr[1] = ctx->gpr[1] + 32u;
}
REGISTER_NATIVE_REPLACEMENT_AS(IOS_Open+0x4, NAND_IOS_OpenBody_HLE);
