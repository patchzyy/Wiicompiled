#pragma once

#include <string_view>

void SetRuntimeExitCode(int code);
void MarkFatalErrorReported();
void ShowRuntimeFatalPopup(std::string_view category, std::string_view details) noexcept;

namespace RuntimeCrash {
void WriteCrashArtifacts(std::string_view reason, std::string_view details) noexcept;
}
