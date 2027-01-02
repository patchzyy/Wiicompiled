#include "runtime_product.h"

#include <vector>

#include "game_data.h"

namespace RuntimeProduct {

const Descriptor& Active() noexcept {
    static const std::vector<std::string_view> requiredDiscFiles = [] {
        std::vector<std::string_view> files;
        if (HasModData()) {
            for (const auto file : kModData.requiredDiscFiles.In(&kModData)) {
                files.emplace_back(file.In(&kModData));
            }
        }
        return files;
    }();
    static const Descriptor descriptor = [] {
        if (!HasModData()) {
            return Descriptor{Kind::BaseGame, "WiiCompiled"};
        }
        return Descriptor{static_cast<Kind>(kModData.product), kModData.displayName.In(&kModData), requiredDiscFiles};
    }();
    return descriptor;
}

} // namespace RuntimeProduct
