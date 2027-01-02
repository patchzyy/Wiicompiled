#pragma once

#include "json_document.h"

#include <optional>
#include <string>
#include <string_view>

// build.json, which the build tool writes next to the executable.
struct BuildRecord {
    // every kind of generated code in this build was compared with the reference compiler
    bool proven = false;
    std::string modCode; // the code hash of the mod it was built with

    // a record that is missing or can't be read proves nothing.
    static BuildRecord Parse(const std::optional<std::string>& text) {
        BuildRecord record;
        const auto json = text ? Json::Parse(*text) : std::nullopt;
        if (!json) return record;
        const auto* schema = json->Find("schema");
        if (!schema || schema->Integer() != 1) return record;
        if (const auto* mod = json->Find("mod")) {
            if (const auto* code = mod->Find("code"); code && code->Text()) record.modCode = *code->Text();
        }
        const auto* unproven = json->Find("unprovenKinds");
        record.proven = unproven && unproven->List() && unproven->List()->empty();
        return record;
    }
};

namespace RuntimeBuild {

inline constexpr std::string_view kFileName = "build.json";

// the record of this executable, read once
const BuildRecord& Current();

} // namespace RuntimeBuild
