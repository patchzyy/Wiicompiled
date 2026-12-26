#pragma once

#include <cstdint>

namespace Dvd {

void EnsureDiscIndex();
int32_t Ioctl(uint32_t cmd, uint32_t input, uint32_t inputSize, uint32_t output, uint32_t outputSize);
int32_t Ioctlv(uint32_t cmd, uint32_t numIn, uint32_t numOut, uint32_t vectors);

}
