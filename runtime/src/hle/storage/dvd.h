#pragma once

#include <cstdint>
#include <optional>
#include <string>

struct CpuContext;

namespace Dvd {

bool EnsureDiscIndex();
std::optional<uint32_t> FileOffsetWords(const std::string& path, const CpuContext& ctx);
int32_t Ioctl(uint32_t cmd, uint32_t input, uint32_t inputSize, uint32_t output, uint32_t outputSize);
int32_t Ioctlv(uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectors);

}
