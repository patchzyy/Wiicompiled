// The PC build draws its settings menu, startup screen and friend code keyboard with Dear
// ImGui, which the Wii U build does not carry. Until a GX2-side overlay exists, these keep
// the hooks the rest of the runtime calls and draw nothing.
#include "abi_bridge.h"
#include "friend_code_keyboard.h"
#include "guest_abi/guest_region.h"
#include "guest_function_imports.h"
#include "settings_overlay.h"

namespace settings_overlay {

void InitializeRuntimeSettings() noexcept {}
void HandleEvents(const AuroraEvent*) noexcept {}
void Draw() noexcept {}
bool StartupScreenVisible() noexcept { return false; }
void NotifyStrapInputAccepted() noexcept {}
void AdvancePresentedFrame() noexcept {}
void ReleaseControllers() noexcept {}

} // namespace settings_overlay

namespace FriendCodeKeyboard {

void HandleEvents(const AuroraEvent*) noexcept {}

} // namespace FriendCodeKeyboard

// Page::CheckActions. The PC build types friend codes into the topmost page from here; the
// override must still exist, because the generated dispatch tables route the address to it.
extern "C" void Page_CheckActions_80601c64(CpuContext* ctx) {
    MKW_GUEST_FUNC(80601C64)(ctx);
}

REGISTER_NATIVE_FUNCTION_AS(0x80601C64, Page_CheckActions_80601c64, "Page_CheckActions_80601c64");
