#pragma once

#include <cstdint>
#include <vector>

#include <Gui/Input.h>

namespace Eng {
// Gamepad button codes in input_event_t::code are offset by this value so they
// never collide with HID key codes (which stay below 256).
constexpr uint32_t GAMEPAD_CODE_OFFSET = 512;

using Gui::eInputEvent;
using Gui::input_event_t;

enum class eActionId : int16_t {
    None = -1,
    MoveForward,
    MoveBackward,
    MoveLeft,
    MoveRight,
    LookX,
    LookY,
    ToggleCmdline,
    Quit,
    _Count
};

// Named actions bound to physical inputs (keys, mouse buttons, gamepad
// buttons/axes). OnEvent tracks held state from the input stream; Update
// computes per-frame edges and analog values; EndFrame clears the edges.
class ActionMap {
  public:
    void BindKey(eActionId action, uint32_t keycode);
    void BindMouseButton(eActionId action, uint32_t button);
    void BindGamepadButton(eActionId action, uint32_t code);
    void BindGamepadAxis(eActionId action, uint32_t axis, float scale);

    void OnEvent(const input_event_t &evt);
    void Update();
    void EndFrame();


    bool IsDown(eActionId action) const;
    bool JustPressed(eActionId action) const;
    bool JustReleased(eActionId action) const;
    // Analog value in [-1, 1] when a gamepad axis is bound, else IsDown ? 1 : 0
    // (digital bindings and axis bindings sum, clamped).
    float Value(eActionId action) const;
    // Analog axis contribution only (gamepad sticks), independent of digital bindings.
    float AxisValue(eActionId action) const;

  private:
    enum class eSource : uint32_t {
        Key = 0,
        MouseButton = 1,
        GamepadButton = 2,
        GamepadAxis = 3,
    };

    struct Binding {
        eActionId action;
        uint32_t code;
        eSource source;
        float scale;
    };

    struct Live {
        bool down = false;
        float value = 0;
    };

    struct ActionState {
        bool down = false;
        float axis = 0;
        bool just_pressed = false;
        bool just_released = false;
        float value = 0;
    };

    void AddBinding(eActionId action, uint32_t code, eSource source, float scale);

    std::vector<Binding> bindings_;
    std::vector<Live> live_;
    std::vector<ActionState> states_;
};
} // namespace Eng
