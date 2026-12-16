#pragma once

#include <memory>

#include <Gui/Input.h>

namespace Eng {
struct InputManagerImp;

using Gui::eInputEvent;
using Gui::eKey;
using Gui::eMouseButton;
using Gui::eInputEventFlags;
using Gui::KeyState;
using Gui::input_event_t;

using Gui::CharFromKeycode;

// SPSC event queue. Push runs on the window/input thread; PollEvent, keys() and
// PeekPending run on the single fixed-update consumer thread. Discrete events
// (keys, buttons, gamepad, text) and move events live in separate rings, so a
// mouse-move flood can never starve or drop discrete input.
class InputManager {
    std::unique_ptr<InputManagerImp> imp_;

  public:
    InputManager();
    ~InputManager();
    InputManager(const InputManager &) = delete;
    InputManager &operator=(const InputManager &) = delete;

    // Producer thread. Move-type events are dropped when the move ring is full.
    void Push(input_event_t evt);

    // Consumer thread. Pops the oldest event with hw_time_us <= time_us and
    // updates the held-key state.
    bool PollEvent(uint64_t time_us, input_event_t &evt);

    // Consumer thread. Copies pushed-but-not-yet-drained events into out
    // (for lag-reduction previews); returns the number copied.
    size_t PeekPending(input_event_t *out, size_t max_count) const;

    // Consumer thread. Held-key state, updated by PollEvent.
    const KeyState &keys() const;
};
} // namespace Eng
