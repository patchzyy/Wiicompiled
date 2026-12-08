#pragma once
// SDL3 gamepad vocabulary for the Wii U build; see ../README.md. The runtime names host
// buttons and axes with SDL's enums (Config.toml uses them), so the Wii U input layer
// reports the GamePad and Pro Controller in these terms. The Wii U platform layer
// (wiiu/aurora/platform/pad_wiiu.cpp) implements the few calls the runtime makes.
#include "SDL_joystick.h"

typedef struct SDL_Gamepad SDL_Gamepad;

typedef enum SDL_GamepadButton {
  SDL_GAMEPAD_BUTTON_INVALID = -1,
  SDL_GAMEPAD_BUTTON_SOUTH,
  SDL_GAMEPAD_BUTTON_EAST,
  SDL_GAMEPAD_BUTTON_WEST,
  SDL_GAMEPAD_BUTTON_NORTH,
  SDL_GAMEPAD_BUTTON_BACK,
  SDL_GAMEPAD_BUTTON_GUIDE,
  SDL_GAMEPAD_BUTTON_START,
  SDL_GAMEPAD_BUTTON_LEFT_STICK,
  SDL_GAMEPAD_BUTTON_RIGHT_STICK,
  SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
  SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
  SDL_GAMEPAD_BUTTON_DPAD_UP,
  SDL_GAMEPAD_BUTTON_DPAD_DOWN,
  SDL_GAMEPAD_BUTTON_DPAD_LEFT,
  SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
  SDL_GAMEPAD_BUTTON_MISC1,
  SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1,
  SDL_GAMEPAD_BUTTON_LEFT_PADDLE1,
  SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2,
  SDL_GAMEPAD_BUTTON_LEFT_PADDLE2,
  SDL_GAMEPAD_BUTTON_TOUCHPAD,
  SDL_GAMEPAD_BUTTON_MISC2,
  SDL_GAMEPAD_BUTTON_MISC3,
  SDL_GAMEPAD_BUTTON_MISC4,
  SDL_GAMEPAD_BUTTON_MISC5,
  SDL_GAMEPAD_BUTTON_MISC6,
  SDL_GAMEPAD_BUTTON_COUNT
} SDL_GamepadButton;

typedef enum SDL_GamepadAxis {
  SDL_GAMEPAD_AXIS_INVALID = -1,
  SDL_GAMEPAD_AXIS_LEFTX,
  SDL_GAMEPAD_AXIS_LEFTY,
  SDL_GAMEPAD_AXIS_RIGHTX,
  SDL_GAMEPAD_AXIS_RIGHTY,
  SDL_GAMEPAD_AXIS_LEFT_TRIGGER,
  SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
  SDL_GAMEPAD_AXIS_COUNT
} SDL_GamepadAxis;

typedef enum SDL_SensorType {
  SDL_SENSOR_INVALID = -1,
  SDL_SENSOR_UNKNOWN,
  SDL_SENSOR_ACCEL,
  SDL_SENSOR_GYRO
} SDL_SensorType;

#ifdef __cplusplus
extern "C" {
#endif
bool SDL_GetGamepadButton(SDL_Gamepad* gamepad, SDL_GamepadButton button);
Sint16 SDL_GetGamepadAxis(SDL_Gamepad* gamepad, SDL_GamepadAxis axis);
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad* gamepad);
SDL_Gamepad* SDL_GetGamepadFromID(SDL_JoystickID id);
bool SDL_GamepadHasSensor(SDL_Gamepad* gamepad, SDL_SensorType type);
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad* gamepad, SDL_SensorType type, bool enabled);
bool SDL_GetGamepadSensorData(SDL_Gamepad* gamepad, SDL_SensorType type, float* data, int num_values);
#ifdef __cplusplus
}
#endif
