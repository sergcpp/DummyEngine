#pragma once

#if defined(_WIN32)

#include <cstdint>

#include <windows.h>

#include <Eng/input/InputManager.h>

class DummyApp;

// Shared Win32 input translation for the VK and GL backends. Keyboard comes
// from Raw Input (uncoalesced, repeat-flagged, QPC-captured timestamps
// converted to the engine clock domain); the mouse stays on legacy window
// messages for correct client-area routing and the OS pointer-speed feel,
// with SetCapture during drags. WM_CHAR provides text; focus loss releases
// held keys and buttons. Legacy keyboard messages are swallowed.
class Win32Input {
  public:
    static void Init(DummyApp *app, Eng::InputManager *input_manager, HWND hwnd);
    static void Shutdown();

    // Returns true when the message was consumed as input (caller may return 0).
    static bool HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);
};

#endif
