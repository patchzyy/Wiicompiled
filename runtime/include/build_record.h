#pragma once

#include "json_document.h"

#include <optional>
#include <string>
#include <string_view>

// build.json, which the build tool writes next to the executable.
struct BuildRecord {
    std::string modCode; // the code hash of the mod it was built with

    // empty when the record is missing or can't be read.
    static BuildRecord Parse(const std::optional<std::string>& text) {
        BuildRecord record;
        const auto json = text ? Json::Parse(*text) : std::nullopt;
        if (!json) return record;
        const auto* schema = json->Find("schema");
        if (!schema || schema->Integer() != 1) return record;
        if (const auto* mod = json->Find("mod")) {
            if (const auto* code = mod->Find("code"); code && code->Text()) record.modCode = *code->Text();
        }
        return record;
    }
};

namespace RuntimeBuild {

inline constexpr std::string_view kFileName = "build.json";

// the record of this executable, read once
const BuildRecord& Current();

} // namespace RuntimeBuild
