#include "runtime_product.h"

namespace RuntimeProduct {

const Descriptor& Active() noexcept {
    // pulsar loads these from the disc root, with the unsuffixed ui archive as the default.
    static constexpr std::string_view requiredDiscFiles[]{"/ReplacedAssets.szs", "/UIAssets.szs"};
    static constexpr Descriptor descriptor{
        Kind::RetroRewind,
        "Retro Rewind",
        requiredDiscFiles,
    };
    return descriptor;
}

} // namespace RuntimeProduct
