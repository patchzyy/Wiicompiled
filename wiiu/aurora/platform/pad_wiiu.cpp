// Aurora's PAD API, and the handful of SDL gamepad calls the runtime makes, over the Wii U
// GamePad (VPAD) and Pro Controllers or Classic Controllers (KPAD).
//
// Port 0 is the GamePad, merged with whatever controller sits on Wii Remote channel 0, so a
// player can pick up either. Ports 1-3 are Wii Remote channels 1-3. Each port's hardware
// state is first written as an SDL-style gamepad (positional buttons, Sint16 axes); PADRead
// then maps that to a GameCube status the way Aurora's SDL backend does, so the runtime's
// input bindings and motion code read the same values the PC build reads.
#include <dolphin/pad.h>

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_timer.h>

#include <coreinit/time.h>
#include <padscore/kpad.h>
#include <padscore/wpad.h>
#include <vpad/input.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

struct SDL_Gamepad {
  u32 port = 0;
  bool connected = false;
  bool isGamePad = false; // VPAD data present: gyro and accelerometer are available
  u32 buttons = 0;        // bit per SDL_GamepadButton
  std::array<Sint16, SDL_GAMEPAD_AXIS_COUNT> axes{};
  float gyro[3]{};  // rad/s
  float accel[3]{}; // m/s^2
  bool gyroEnabled = false;
  bool accelEnabled = false;
};

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kGravity = 9.80665f;

std::mutex g_mutex;
std::array<SDL_Gamepad, PAD_CHANMAX> g_pads;
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_blocked{false};
std::array<PADStatus, PAD_CHANMAX> g_virtual{};
std::array<bool, PAD_CHANMAX> g_virtualActive{};
std::array<u32, PAD_CHANMAX> g_motor{};

std::array<PADButtonMapping, PAD_BUTTON_COUNT> g_noMappings{};

inline u32 Bit(SDL_GamepadButton b) { return 1u << static_cast<u32>(b); }

Sint16 ToAxis(float v) {
  v = std::clamp(v, -1.0f, 1.0f);
  return static_cast<Sint16>(std::lround(v * 32767.0f));
}

// Wii U button masks share a layout between the Pro and Classic Controllers.
u32 ButtonsFromWpad(u32 hold) {
  u32 b = 0;
  if (hold & WPAD_PRO_BUTTON_A) b |= Bit(SDL_GAMEPAD_BUTTON_EAST);
  if (hold & WPAD_PRO_BUTTON_B) b |= Bit(SDL_GAMEPAD_BUTTON_SOUTH);
  if (hold & WPAD_PRO_BUTTON_X) b |= Bit(SDL_GAMEPAD_BUTTON_NORTH);
  if (hold & WPAD_PRO_BUTTON_Y) b |= Bit(SDL_GAMEPAD_BUTTON_WEST);
  if (hold & WPAD_PRO_BUTTON_L) b |= Bit(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
  if (hold & WPAD_PRO_BUTTON_R) b |= Bit(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
  if (hold & WPAD_PRO_BUTTON_PLUS) b |= Bit(SDL_GAMEPAD_BUTTON_START);
  if (hold & WPAD_PRO_BUTTON_MINUS) b |= Bit(SDL_GAMEPAD_BUTTON_BACK);
  if (hold & WPAD_PRO_BUTTON_HOME) b |= Bit(SDL_GAMEPAD_BUTTON_GUIDE);
  if (hold & WPAD_PRO_BUTTON_UP) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_UP);
  if (hold & WPAD_PRO_BUTTON_DOWN) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  if (hold & WPAD_PRO_BUTTON_LEFT) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  if (hold & WPAD_PRO_BUTTON_RIGHT) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  if (hold & WPAD_PRO_BUTTON_STICK_L) b |= Bit(SDL_GAMEPAD_BUTTON_LEFT_STICK);
  if (hold & WPAD_PRO_BUTTON_STICK_R) b |= Bit(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
  return b;
}

u32 ButtonsFromVpad(u32 hold) {
  u32 b = 0;
  if (hold & VPAD_BUTTON_A) b |= Bit(SDL_GAMEPAD_BUTTON_EAST);
  if (hold & VPAD_BUTTON_B) b |= Bit(SDL_GAMEPAD_BUTTON_SOUTH);
  if (hold & VPAD_BUTTON_X) b |= Bit(SDL_GAMEPAD_BUTTON_NORTH);
  if (hold & VPAD_BUTTON_Y) b |= Bit(SDL_GAMEPAD_BUTTON_WEST);
  if (hold & VPAD_BUTTON_L) b |= Bit(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
  if (hold & VPAD_BUTTON_R) b |= Bit(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER);
  if (hold & VPAD_BUTTON_PLUS) b |= Bit(SDL_GAMEPAD_BUTTON_START);
  if (hold & VPAD_BUTTON_MINUS) b |= Bit(SDL_GAMEPAD_BUTTON_BACK);
  if (hold & VPAD_BUTTON_HOME) b |= Bit(SDL_GAMEPAD_BUTTON_GUIDE);
  if (hold & VPAD_BUTTON_UP) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_UP);
  if (hold & VPAD_BUTTON_DOWN) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_DOWN);
  if (hold & VPAD_BUTTON_LEFT) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_LEFT);
  if (hold & VPAD_BUTTON_RIGHT) b |= Bit(SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
  if (hold & VPAD_BUTTON_STICK_L) b |= Bit(SDL_GAMEPAD_BUTTON_LEFT_STICK);
  if (hold & VPAD_BUTTON_STICK_R) b |= Bit(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
  return b;
}

// Merges one stick reading into the pad, keeping whichever deflection is larger so the
// GamePad and a controller on channel 0 can both drive port 0.
void MergeAxis(SDL_Gamepad& pad, SDL_GamepadAxis axis, float value) {
  const Sint16 v = ToAxis(value);
  if (std::abs(v) > std::abs(pad.axes[axis])) {
    pad.axes[axis] = v;
  }
}

void MergeWpad(SDL_Gamepad& pad, const KPADStatus& status) {
  u32 hold = 0;
  float lx = 0, ly = 0, rx = 0, ry = 0;
  bool zl = false, zr = false;
  if (status.extensionType == WPAD_EXT_PRO_CONTROLLER) {
    hold = status.pro.hold;
    lx = status.pro.leftStick.x;
    ly = status.pro.leftStick.y;
    rx = status.pro.rightStick.x;
    ry = status.pro.rightStick.y;
    zl = (hold & WPAD_PRO_TRIGGER_ZL) != 0;
    zr = (hold & WPAD_PRO_TRIGGER_ZR) != 0;
  } else if (status.extensionType == WPAD_EXT_CLASSIC) {
    hold = status.classic.hold;
    lx = status.classic.leftStick.x;
    ly = status.classic.leftStick.y;
    rx = status.classic.rightStick.x;
    ry = status.classic.rightStick.y;
    zl = (hold & WPAD_CLASSIC_BUTTON_ZL) != 0;
    zr = (hold & WPAD_CLASSIC_BUTTON_ZR) != 0;
  } else {
    return; // a bare Wii Remote or a Nunchuk has no GameCube layout to offer
  }
  pad.connected = true;
  pad.buttons |= ButtonsFromWpad(hold);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_LEFTX, lx);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_LEFTY, -ly); // SDL: +y is down
  MergeAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX, rx);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY, -ry);
  if (zl) pad.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = 32767;
  if (zr) pad.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = 32767;
}

void MergeVpad(SDL_Gamepad& pad, const VPADStatus& status) {
  pad.connected = true;
  pad.isGamePad = true;
  pad.buttons |= ButtonsFromVpad(status.hold);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_LEFTX, status.leftStick.x);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_LEFTY, -status.leftStick.y);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX, status.rightStick.x);
  MergeAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY, -status.rightStick.y);
  if (status.hold & VPAD_BUTTON_ZL) pad.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = 32767;
  if (status.hold & VPAD_BUTTON_ZR) pad.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = 32767;
  // VPAD reports rotation in turns per second and acceleration in g, with the GamePad lying
  // face up: x right, y towards the top edge, z out of the screen. SDL's frame for a held
  // controller is x right, y up, z towards the player, which is the same frame tilted up.
  pad.gyro[0] = status.gyro.x * 2.0f * kPi;
  pad.gyro[1] = status.gyro.z * 2.0f * kPi;
  pad.gyro[2] = -status.gyro.y * 2.0f * kPi;
  pad.accel[0] = status.accelerometer.acc.x * kGravity;
  pad.accel[1] = status.accelerometer.acc.z * kGravity;
  pad.accel[2] = -status.accelerometer.acc.y * kGravity;
}

// Development aid: autoinput.txt next to the app presses buttons on port 0 at set times, so a
// test run can walk through menus without anyone holding a controller. Each line is
// "<seconds since the first poll> <A|B|X|Y|START|UP|DOWN|LEFT|RIGHT> [hold ms, default 150]".
struct ScriptedPress {
  float at = 0.f;
  float until = 0.f;
  u32 button = 0;
};

const std::vector<ScriptedPress>& Script() {
  static const std::vector<ScriptedPress> script = [] {
    std::vector<ScriptedPress> out;
    std::FILE* file = std::fopen("/vol/external01/wiiu/apps/Wiicompiled/autoinput.txt", "r");
    if (file == nullptr) {
      return out;
    }
    char name[16];
    float at = 0.f;
    char line[128];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
      int holdMs = 150;
      if (std::sscanf(line, "%f %15s %d", &at, name, &holdMs) < 2) {
        continue;
      }
      static const std::pair<const char*, SDL_GamepadButton> names[] = {
          {"A", SDL_GAMEPAD_BUTTON_EAST},          {"B", SDL_GAMEPAD_BUTTON_SOUTH},
          {"X", SDL_GAMEPAD_BUTTON_NORTH},         {"Y", SDL_GAMEPAD_BUTTON_WEST},
          {"START", SDL_GAMEPAD_BUTTON_START},     {"UP", SDL_GAMEPAD_BUTTON_DPAD_UP},
          {"DOWN", SDL_GAMEPAD_BUTTON_DPAD_DOWN},  {"LEFT", SDL_GAMEPAD_BUTTON_DPAD_LEFT},
          {"RIGHT", SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
      };
      for (const auto& [text, button] : names) {
        if (std::strcmp(text, name) == 0) {
          out.push_back({at, at + holdMs / 1000.f, Bit(button)});
        }
      }
    }
    std::fclose(file);
    return out;
  }();
  return script;
}

void ApplyScript(SDL_Gamepad& pad) {
  const auto& script = Script();
  if (script.empty()) {
    return;
  }
  pad.connected = true;
  static const OSTime start = OSGetSystemTime();
  const float now = static_cast<float>(OSTicksToMilliseconds(OSGetSystemTime() - start)) / 1000.f;
  for (const auto& press : script) {
    if (now >= press.at && now < press.until) {
      pad.buttons |= press.button;
      pad.connected = true;
    }
  }
}

void PollLocked() {
  for (u32 port = 0; port < PAD_CHANMAX; ++port) {
    SDL_Gamepad& pad = g_pads[port];
    const bool gyroEnabled = pad.gyroEnabled;
    const bool accelEnabled = pad.accelEnabled;
    pad = SDL_Gamepad{};
    pad.port = port;
    pad.gyroEnabled = gyroEnabled;
    pad.accelEnabled = accelEnabled;
  }

  // A scripted run (autoinput.txt, a development aid) plays the GamePad from the script alone.
  // Cemu's VPADRead can use a host controller that SDL just disconnected and crash, which
  // made unattended test runs fail at random.
  if (Script().empty()) {
    VPADStatus vpad{};
    VPADReadError vpadError = VPAD_READ_NO_SAMPLES;
    if (VPADRead(VPAD_CHAN_0, &vpad, 1, &vpadError) > 0 && vpadError == VPAD_READ_SUCCESS) {
      MergeVpad(g_pads[0], vpad);
    }
  }
  ApplyScript(g_pads[0]);
  for (u32 chan = 0; chan < PAD_CHANMAX; ++chan) {
    KPADStatus kpad{};
    KPADError kpadError = KPAD_ERROR_OK;
    if (KPADReadEx(static_cast<KPADChan>(chan), &kpad, 1, &kpadError) > 0 && kpadError == KPAD_ERROR_OK) {
      MergeWpad(g_pads[chan], kpad);
    }
  }
}

// Aurora's default GameCube layout for a Nintendo-style controller, by printed label: A, B,
// X and Y as labelled, ZL and ZR as the analog triggers, R as Z, Plus as Start.
PADStatus MapToGameCube(const SDL_Gamepad& pad) {
  PADStatus status{};
  if (!pad.connected) {
    status.err = PAD_ERR_NO_CONTROLLER;
    return status;
  }
  const auto held = [&](SDL_GamepadButton b) { return (pad.buttons & Bit(b)) != 0; };
  u16 button = 0;
  if (held(SDL_GAMEPAD_BUTTON_EAST)) button |= PAD_BUTTON_A;
  if (held(SDL_GAMEPAD_BUTTON_SOUTH)) button |= PAD_BUTTON_B;
  if (held(SDL_GAMEPAD_BUTTON_NORTH)) button |= PAD_BUTTON_X;
  if (held(SDL_GAMEPAD_BUTTON_WEST)) button |= PAD_BUTTON_Y;
  if (held(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) button |= PAD_TRIGGER_Z;
  if (held(SDL_GAMEPAD_BUTTON_START)) button |= PAD_BUTTON_START;
  if (held(SDL_GAMEPAD_BUTTON_DPAD_UP)) button |= PAD_BUTTON_UP;
  if (held(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) button |= PAD_BUTTON_DOWN;
  if (held(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) button |= PAD_BUTTON_LEFT;
  if (held(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) button |= PAD_BUTTON_RIGHT;
  const bool l = pad.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] > 16384 || held(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
  const bool r = pad.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] > 16384;
  if (l) button |= PAD_TRIGGER_L;
  if (r) button |= PAD_TRIGGER_R;
  status.button = button;

  const auto stick = [](Sint16 v) { return static_cast<s8>(std::clamp(v / 256, -127, 127)); };
  status.stickX = stick(pad.axes[SDL_GAMEPAD_AXIS_LEFTX]);
  status.stickY = stick(static_cast<Sint16>(-std::max<int>(pad.axes[SDL_GAMEPAD_AXIS_LEFTY], -32767)));
  status.substickX = stick(pad.axes[SDL_GAMEPAD_AXIS_RIGHTX]);
  status.substickY = stick(static_cast<Sint16>(-std::max<int>(pad.axes[SDL_GAMEPAD_AXIS_RIGHTY], -32767)));
  status.triggerL = l ? 255 : 0;
  status.triggerR = r ? 255 : 0;
  status.analogA = (button & PAD_BUTTON_A) ? 255 : 0;
  status.analogB = (button & PAD_BUTTON_B) ? 255 : 0;
  status.err = PAD_ERR_NONE;
  return status;
}

void Rumble(u32 port, bool on) {
  if (port != 0) {
    return; // WPAD rumble would go through WPADControlMotor; the GamePad covers port 0
  }
  if (on) {
    static uint8_t pattern[15];
    std::memset(pattern, 0xFF, sizeof(pattern));
    VPADControlMotor(VPAD_CHAN_0, pattern, sizeof(pattern) * 8);
  } else {
    VPADStopMotor(VPAD_CHAN_0);
  }
}

} // namespace

extern "C" {

BOOL PADInit() {
  if (!g_initialized.exchange(true)) {
    VPADInit();
    WPADInit();
    KPADInit();
    WPADEnableURCC(TRUE);
  }
  return TRUE;
}

u32 PADRead(PADStatus* status) {
  std::lock_guard lock(g_mutex);
  PollLocked();
  u32 rumble = 0;
  for (u32 port = 0; port < PAD_CHANMAX; ++port) {
    if (g_virtualActive[port]) {
      status[port] = g_virtual[port];
    } else if (g_blocked.load(std::memory_order_relaxed)) {
      status[port] = PADStatus{};
      status[port].err = g_pads[port].connected ? PAD_ERR_NONE : PAD_ERR_NO_CONTROLLER;
    } else {
      status[port] = MapToGameCube(g_pads[port]);
    }
    if (g_motor[port] == PAD_MOTOR_RUMBLE) {
      rumble |= PAD_CHAN0_BIT >> port;
    }
  }
  return rumble;
}

BOOL PADReset(u32) { return TRUE; }
BOOL PADRecalibrate(u32) { return TRUE; }
void PADClamp(PADStatus*) {}
void PADClampCircle(PADStatus*) {}

void PADControlMotor(u32 chan, u32 cmd) {
  if (chan >= PAD_CHANMAX || g_motor[chan] == cmd) {
    return;
  }
  g_motor[chan] = cmd;
  Rumble(chan, cmd == PAD_MOTOR_RUMBLE);
}

void PADControlAllMotors(const u32* cmdArr) {
  for (u32 chan = 0; chan < PAD_CHANMAX; ++chan) {
    PADControlMotor(chan, cmdArr[chan]);
  }
}

void PADSetSpec(u32) {}
void PADSetAnalogMode(u32) {}

u32 PADCount() { return PAD_CHANMAX; }
const char* PADGetNameForControllerIndex(u32 idx) { return idx == 0 ? "Wii U GamePad" : "Wii U Controller"; }
const char* PADGetName(u32 port) { return PADGetNameForControllerIndex(port); }
void PADSetPortForIndex(u32, u32) {}
s32 PADGetIndexForPort(u32 port) { return port < PAD_CHANMAX ? static_cast<s32>(port) : -1; }
void PADGetVidPid(u32, u32* vid, u32* pid) {
  if (vid) *vid = 0x057e;
  if (pid) *pid = 0;
}
void PADClearPort(u32) {}

PADButtonMapping* PADGetButtonMappings(u32, u32* buttonCount) {
  if (buttonCount) *buttonCount = 0;
  return g_noMappings.data();
}
PADButtonMapping* PADGetAltButtonMappings(u32, u32* buttonCount) {
  if (buttonCount) *buttonCount = 0;
  return g_noMappings.data();
}
PADKeyButtonBinding* PADGetKeyButtonBindings(u32, u32* buttonCount) {
  if (buttonCount) *buttonCount = 0;
  return nullptr; // no keyboard on this platform
}

SDL_Gamepad* PADGetSDLGamepadForIndex(u32 index) {
  if (index >= PAD_CHANMAX) {
    return nullptr;
  }
  std::lock_guard lock(g_mutex);
  return g_pads[index].connected ? &g_pads[index] : nullptr;
}

void PADBlockInput(bool block) { g_blocked.store(block, std::memory_order_relaxed); }
BOOL PADIsInputBlocked(void) { return g_blocked.load(std::memory_order_relaxed) ? TRUE : FALSE; }

void PADSetVirtualStatus(u32 port, const PADStatus* status) {
  if (port < PAD_CHANMAX && status != nullptr) {
    std::lock_guard lock(g_mutex);
    g_virtual[port] = *status;
    g_virtualActive[port] = true;
  }
}
void PADClearVirtualStatus(u32 port) {
  if (port < PAD_CHANMAX) {
    std::lock_guard lock(g_mutex);
    g_virtualActive[port] = false;
  }
}
void PADClearAllVirtualStatus() {
  std::lock_guard lock(g_mutex);
  g_virtualActive.fill(false);
}
BOOL PADConsumeCancellation(u32) { return FALSE; }
BOOL PADIsInputCaptured(u32) { return FALSE; }

// SDL gamepad calls, answered from the last PADRead.

bool SDL_GetGamepadButton(SDL_Gamepad* gamepad, SDL_GamepadButton button) {
  if (gamepad == nullptr || button < 0 || button >= SDL_GAMEPAD_BUTTON_COUNT) {
    return false;
  }
  return (gamepad->buttons & Bit(button)) != 0;
}

Sint16 SDL_GetGamepadAxis(SDL_Gamepad* gamepad, SDL_GamepadAxis axis) {
  if (gamepad == nullptr || axis < 0 || axis >= SDL_GAMEPAD_AXIS_COUNT) {
    return 0;
  }
  return gamepad->axes[axis];
}

SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad* gamepad) { return gamepad != nullptr ? gamepad->port + 1 : 0; }

SDL_Gamepad* SDL_GetGamepadFromID(SDL_JoystickID id) {
  return id >= 1 && id <= PAD_CHANMAX ? &g_pads[id - 1] : nullptr;
}

bool SDL_GamepadHasSensor(SDL_Gamepad* gamepad, SDL_SensorType type) {
  return gamepad != nullptr && gamepad->isGamePad && (type == SDL_SENSOR_GYRO || type == SDL_SENSOR_ACCEL);
}

bool SDL_SetGamepadSensorEnabled(SDL_Gamepad* gamepad, SDL_SensorType type, bool enabled) {
  if (!SDL_GamepadHasSensor(gamepad, type)) {
    return false;
  }
  (type == SDL_SENSOR_GYRO ? gamepad->gyroEnabled : gamepad->accelEnabled) = enabled;
  return true;
}

bool SDL_GetGamepadSensorData(SDL_Gamepad* gamepad, SDL_SensorType type, float* data, int num_values) {
  if (!SDL_GamepadHasSensor(gamepad, type) || data == nullptr) {
    return false;
  }
  const float* src = type == SDL_SENSOR_GYRO ? gamepad->gyro : gamepad->accel;
  for (int i = 0; i < num_values; ++i) {
    data[i] = i < 3 ? src[i] : 0.0f;
  }
  return true;
}

SDL_Window* SDL_GetKeyboardFocus(void) { return nullptr; }

Uint64 SDL_GetTicksNS(void) { return static_cast<Uint64>(OSTicksToNanoseconds(OSGetSystemTime())); }

} // extern "C"
