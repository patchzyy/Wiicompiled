#include "sc_language_contract.h"

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

static void Require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

int main() {
    try {
        // Exhaustive check of all supported Wii SDK IPL.LNG values.
        const std::array<std::pair<const char*, uint32_t>, 7> expected{{
            {"ja", RuntimeScLanguage::kJapanese},
            {"en", RuntimeScLanguage::kEnglish},
            {"de", RuntimeScLanguage::kGerman},
            {"fr", RuntimeScLanguage::kFrench},
            {"es", RuntimeScLanguage::kSpanish},
            {"it", RuntimeScLanguage::kItalian},
            {"nl", RuntimeScLanguage::kDutch},
        }};
        for (const auto& [code, value] : expected) {
            Require(RuntimeScLanguage::IsSupported(code), "Supported code rejected");
            Require(RuntimeScLanguage::Parse(code) == value, "Unexpected language code value");
            Require(RuntimeScLanguage::Resolve(code, 0u) == value, "Override failed for JPN area");
            Require(RuntimeScLanguage::Resolve(code, 1u) == value, "Override failed for non-JPN area");
        }

        // Case-insensitivity and surrounding whitespace.
        Require(RuntimeScLanguage::Parse("  IT \t") == RuntimeScLanguage::kItalian, "Trim/case fold failed for IT");
        Require(RuntimeScLanguage::Parse("Fr") == RuntimeScLanguage::kFrench, "Case fold failed for Fr");
        Require(RuntimeScLanguage::IsSupported(" AUTO "), "Trim/case fold failed for auto");
        Require(!RuntimeScLanguage::Parse("auto").has_value(), "auto must fall back to hardware default");

        // Hardware fallback across product areas.
        for (uint32_t area = 0; area <= 15; ++area) {
            const uint32_t expectedDefault = area == 0u ? RuntimeScLanguage::kJapanese : RuntimeScLanguage::kEnglish;
            Require(RuntimeScLanguage::Resolve("", area) == expectedDefault, "Empty string fallback mismatch");
            Require(RuntimeScLanguage::Resolve("auto", area) == expectedDefault, "auto fallback mismatch");
            Require(RuntimeScLanguage::Resolve("unknown", area) == expectedDefault, "Invalid string fallback mismatch");
        }

        // Deterministic property test (1000 pseudo-random strings + edge cases).
        uint32_t state = 0x51a7c0deu;
        auto nextU32 = [&]() -> uint32_t {
            state = state * 1664525u + 1013904223u;
            return state;
        };
        static constexpr const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 _-";
        for (int i = 0; i < 1000; ++i) {
            const size_t len = nextU32() % 10;
            std::string candidate;
            candidate.reserve(len);
            for (size_t j = 0; j < len; ++j) {
                candidate.push_back(kAlphabet[nextU32() % (sizeof(kAlphabet) - 1)]);
            }
            const uint32_t area = nextU32() % 16u;
            const uint32_t resolved = RuntimeScLanguage::Resolve(candidate, area);
            Require(resolved <= RuntimeScLanguage::kMaxLanguageCode, "Resolved language out of Wii SDK range [0, 6]");
            if (!RuntimeScLanguage::Parse(candidate).has_value()) {
                Require(resolved == RuntimeScLanguage::DefaultForProductArea(area),
                        "Unsupported input must preserve hardware default");
            }
        }

        std::cout << "SC language contract and property tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
