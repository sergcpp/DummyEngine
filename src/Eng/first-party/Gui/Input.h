#pragma once

#include <cstdint>

#include "Keycode.h"
#include "MVec.h"

namespace Gui {
enum class eInputEvent : int16_t {
    None = -1,
    KeyDown,
    KeyUp,
    MouseButtonDown,
    MouseButtonUp,
    MouseMove,
    MouseWheel,
    TouchDown,
    TouchUp,
    TouchMove,
    TextInput,
    Resize,
    GamepadConnected,
    GamepadDisconnected,
    GamepadButtonDown,
    GamepadButtonUp,
    GamepadAxis,
    _Count
};

// Mouse button codes: input_event_t::code of MouseButtonDown / MouseButtonUp
enum class eMouseButton : uint32_t {
    Left = 0,
    Right = 1,
    Middle = 2,
    X1 = 3,
    X2 = 4,
};

enum class eInputEventFlags : uint32_t {
    None = 0,
    Repeat = 1u << 0, // OS auto-repeat of KeyDown
};

struct input_event_t {
    eInputEvent type = eInputEvent::None;
    uint32_t code = 0;       // key / mouse button / touch pointer / gamepad axis id
    Vec2f point;             // absolute device position (px)
    Vec2f move;              // relative delta (px) or analog axis value
    uint32_t device_id = 0;  // 0 = keyboard/mouse; gamepad slot + 1
    uint32_t flags = 0;      // eInputEventFlags
    uint64_t time_stamp = 0; // arrival at the engine clock (us)
    uint64_t hw_time_us = 0; // OS capture time, engine clock domain (us)
};

// Bounds-safe held-key bitset (256 HID key codes); owned by the input consumer thread
class KeyState {
    uint64_t words_[4] = {};

  public:
    bool IsDown(const uint32_t code) const {
        return code < 256 && ((words_[code >> 6] >> (code & 63)) & 1) != 0;
    }

    void Set(const uint32_t code, const bool down) {
        if (code >= 256) {
            return;
        }
        const uint64_t mask = uint64_t(1) << (code & 63);
        if (down) {
            words_[code >> 6] |= mask;
        } else {
            words_[code >> 6] &= ~mask;
        }
    }

    void Clear() {
        words_[0] = words_[1] = words_[2] = words_[3] = 0;
    }
};

char CharFromKeycode(uint32_t key_code);
} // namespace Gui
