#pragma once

#include <memory>

#include "InputManager.h"

namespace Eng {
class ILog;

enum class eGamepadButton : uint32_t {
    DpadUp = 0,
    DpadDown = 1,
    DpadLeft = 2,
    DpadRight = 3,
    Start = 4,
    Back = 5,
    L3 = 6,
    R3 = 7,
    LeftShoulder = 8,
    RightShoulder = 9,
    Guide = 10,
    A = 11,
    B = 12,
    X = 13,
    Y = 14,
    _Count = 15,
};

enum class eGamepadAxis : uint32_t {
    LeftStickX = 0,
    LeftStickY = 1,
    RightStickX = 2,
    RightStickY = 3,
    LeftTrigger = 4,
    RightTrigger = 5,
    _Count = 6,
};

constexpr int GAMEPAD_SLOT_COUNT = 4;

struct GamepadState {
    bool connected = false;
    uint32_t buttons_down = 0; // bitmask of eGamepadButton
    float axes[uint32_t(eGamepadAxis::_Count)] = {}; // sticks [-1, 1], triggers [0, 1]
};

// Stick deadzone with rescale so the full range stays usable; shared by the
// XInput and HID backends.
float GamepadDeadzone(float v);

// Internal (shared by the XInput and HID backends): diff a backend snapshot
// against the previous one and emit connect/disconnect, button and axis
// events. The caller fills cur.buttons_down before calling; axes holds the
// new normalized axis values; prev_axes is updated in place.
void PushGamepadEvents(InputManager *input_manager, ILog *log, uint32_t device_id, const char *label, bool connected,
                       GamepadState &prev, GamepadState &cur, float *prev_axes,
                       const float axes[uint32_t(eGamepadAxis::_Count)], uint64_t hw_time_us, uint64_t arrival_us);

// Polls XInput-style gamepads once per frame on the producer thread and pushes
// diff events (button down/up, axis changes, connect/disconnect) into the
// InputManager. Gamepads are polled-state devices: there is no OS callback per
// button, events are synthesized here with poll-time timestamps. On Windows a
// hand-rolled HID backend (HidGamepads) adds Sony DualSense-class pads.
class GamepadManager {
    struct Imp;
    std::unique_ptr<Imp> imp_;

  public:
    GamepadManager();
    ~GamepadManager();
    GamepadManager(const GamepadManager &) = delete;
    GamepadManager &operator=(const GamepadManager &) = delete;

    void Init(InputManager *input_manager, ILog *log);
    void Shutdown();

    // Producer thread. Diffs all slots against the previous poll and pushes
    // events stamped with hw_time_us.
    void Poll(uint64_t hw_time_us);

    const GamepadState &state(int slot) const;

    void SetRumble(int slot, float left_motor, float right_motor);

    // Raw HID report logging for controller-layout validation (console
    // command `gamepad_dump`, or DUMMY_GAMEPAD_DUMP=1 at startup)
    void SetDump(bool on);
    bool dump_enabled() const;
};
} // namespace Eng
