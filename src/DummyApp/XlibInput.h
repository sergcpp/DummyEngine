#pragma once

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)

#include <cstdint>

#include <X11/Xlib.h>

#include <Eng/input/InputManager.h>

class DummyApp;

// Shared X11 input translation for the GLX and Xlib VK backends: keys via the
// scancode->HID table, text via XLookupString (layout-aware), mouse buttons
// and motion, focus-out key release. Event timestamps come from the X server
// (ms since server start) converted to the engine clock domain.
class XlibInput {
  public:
    static void Init(DummyApp *app, Eng::InputManager *input_manager);

    // Returns true when the event was consumed as input.
    static bool HandleEvent(const XEvent &xev);
};

#endif
