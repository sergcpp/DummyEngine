#include "Win32Input.h"

#if defined(_WIN32)

#include <Sys/Time_.h>

#include "DummyApp.h"

namespace {
Eng::InputManager *g_wi_input_manager = nullptr;
DummyApp *g_wi_app = nullptr;
HWND g_wi_hwnd = nullptr;

// QPC -> engine clock (Sys::GetTimeUs domain) calibration, set once at Init.
// On MSVC steady_clock is QPC-based, so this offset is exact.
LARGE_INTEGER g_qpc_start = {};
LARGE_INTEGER g_qpc_freq = {};
uint64_t g_engine_start_us = 0;

// Producer-side held-key tracking (scan codes) for repeat detection and
// focus-loss key release; the consumer-side held state lives in InputManager.
bool g_key_held[256] = {};
uint32_t g_pending_high_surrogate = 0;
// Bitmask of eMouseButton codes currently held: drives capture release and
// the synthesized releases on focus loss.
uint32_t g_wi_mouse_held = 0;
float g_wi_last_pos[2] = {0.0f, 0.0f};
bool g_wi_have_last_pos = false;

// eMouseButton::Left is 0, so 0 cannot serve as the "unknown button" sentinel
constexpr uint32_t NO_MOUSE_BUTTON = 0xFFFFFFFFu;

uint64_t NowUs() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const uint64_t elapsed_us =
        uint64_t(uint64_t(now.QuadPart - g_qpc_start.QuadPart) * 1000000 / uint64_t(g_qpc_freq.QuadPart));
    return g_engine_start_us + elapsed_us;
}

const unsigned char ScancodeToHID_table[256] = {
    0,  41,  30,  31,  32,  33, 34, 35, 36, 37, 38, 39,  45,  46, 42, 43, 20,  26, 8,  21, 23, 28, 24, 12, 18, 19,
    47, 48,  158, 224, 4,   22, 7,  9,  10, 11, 13, 14,  15,  51, 52, 53, 225, 49, 29, 27, 6,  25, 5,  17, 16, 54,
    55, 56,  229, 0,   226, 44, 57, 58, 59, 60, 61, 62,  63,  64, 65, 66, 67,  72, 71, 0,  0,  0,  0,  0,  0,  0,
    0,  0,   0,   0,   0,   0,  0,  0,  0,  68, 69, 0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,   0,   0,   0,   0,  0,  0,  0,  0,  0,  0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,   0,   0,   0,   0,  0,  0,  0,  0,  0,  0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  228, 0,   0,   0,   0,  0,  0,  0,  0,  0,  0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  70,  230, 0,   0,   0,  0,  0,  0,  0,  0,  0,   0,   0,  0,  0,  0,   74, 82, 75, 0,  80, 0,  79, 0,  77,
    81, 78,  73,  76,  0,   0,  0,  0,  0,  0,  0,  227, 231, 0,  0,  0,  0,   0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,   0,   0,   0,   0,  0,   0,  0,  0,  0,  0,   0,   0,  0,  0,  0,   0,  0,  0,  0};

uint32_t ScancodeToHID(const uint32_t scancode) {
    if (scancode >= 256) {
        return 0;
    }
    return uint32_t(ScancodeToHID_table[scancode]);
}

void HandleRawKeyboard(const RAWKEYBOARD *rk, const uint64_t hw_us) {
    uint32_t scan = uint32_t(rk->MakeCode) & 0xff;
    if (rk->Flags & RI_KEY_E0) {
        scan |= 0x80;
    }
    if (scan >= 256) {
        return;
    }

    const bool is_break = (rk->Flags & RI_KEY_BREAK) != 0;
    const bool repeat = !is_break && g_key_held[scan];
    g_key_held[scan] = !is_break;

    const uint32_t hid_code = ScancodeToHID(scan);
    if (!g_wi_app || !hid_code) {
        return;
    }

    Eng::input_event_t evt;
    evt.type = is_break ? Eng::eInputEvent::KeyUp : Eng::eInputEvent::KeyDown;
    evt.code = hid_code;
    evt.flags = repeat ? uint32_t(Gui::eInputEventFlags::Repeat) : uint32_t(Gui::eInputEventFlags::None);
    evt.time_stamp = Sys::GetTimeUs();
    evt.hw_time_us = hw_us;
    g_wi_input_manager->Push(evt);
}

// The mouse deliberately uses legacy window messages instead of Raw Input:
// message routing provides the correct client-area semantics for free (a
// taskbar click that activates the window never produces button messages),
// and move deltas match the pointer speed the OS applies to the cursor,
// which is the feel the app is tuned around. SetCapture during a held button
// keeps moves/releases flowing when the cursor leaves the window.
void PushMouseButton(const Eng::eInputEvent type, const uint32_t code, const LPARAM lparam) {
    if (!g_wi_app || code == NO_MOUSE_BUTTON) {
        return;
    }
    if (type == Eng::eInputEvent::MouseButtonDown) {
        g_wi_mouse_held |= 1u << code;
    } else {
        g_wi_mouse_held &= ~(1u << code);
    }
    g_wi_app->AddEvent(type, code, float(LOWORD(lparam)), float(HIWORD(lparam)), 0, 0, NowUs());
}

void PushMouseMove(const LPARAM lparam) {
    if (!g_wi_app) {
        return;
    }
    const float px = float(LOWORD(lparam)), py = float(HIWORD(lparam));
    float dx = 0.0f, dy = 0.0f;
    if (g_wi_have_last_pos) {
        dx = px - g_wi_last_pos[0];
        dy = py - g_wi_last_pos[1];
    }
    g_wi_last_pos[0] = px;
    g_wi_last_pos[1] = py;
    g_wi_have_last_pos = true;
    g_wi_app->AddEvent(Eng::eInputEvent::MouseMove, 0, px, py, dx, dy, NowUs());
}

void PushMouseWheel(const WPARAM wparam) {
    if (!g_wi_app) {
        return;
    }
    const float notches = float(short(HIWORD(wparam))) / float(WHEEL_DELTA);
    const float px = g_wi_have_last_pos ? g_wi_last_pos[0] : 0.0f;
    const float py = g_wi_have_last_pos ? g_wi_last_pos[1] : 0.0f;
    g_wi_app->AddEvent(Eng::eInputEvent::MouseWheel, 0, px, py, notches, 0, NowUs());
}

uint32_t MouseButtonFromMessage(const UINT msg, const WPARAM wparam) {
    switch (msg) {
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
        return uint32_t(Eng::eMouseButton::Left);
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
        return uint32_t(Eng::eMouseButton::Right);
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        return uint32_t(Eng::eMouseButton::Middle);
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
        return         GET_XBUTTON_WPARAM(wparam) == XBUTTON2 ? uint32_t(Eng::eMouseButton::X2) : uint32_t(Eng::eMouseButton::X1);
    default:
        return NO_MOUSE_BUTTON;
    }
}

void ReleaseHeldKeys() {
    if (!g_wi_app || !g_wi_input_manager) {
        return;
    }
    for (uint32_t scan = 0; scan < 256; ++scan) {
        if (g_key_held[scan]) {
            g_key_held[scan] = false;
            const uint32_t hid_code = ScancodeToHID(scan);
            if (hid_code) {
                g_wi_app->AddEvent(Eng::eInputEvent::KeyUp, hid_code, 0, 0, 0, 0, NowUs());
            }
        }
    }
}

void ReleaseHeldButtons() {
    if (!g_wi_app) {
        return;
    }
    for (uint32_t button = 0; button < 5; ++button) {
        if (g_wi_mouse_held & (1u << button)) {
            g_wi_mouse_held &= ~(1u << button);
            g_wi_app->AddEvent(Eng::eInputEvent::MouseButtonUp, button, 0, 0, 0, 0, NowUs());
        }
    }
}

void HandleChar(const WPARAM wparam, const uint64_t hw_us) {
    if (!g_wi_app) {
        return;
    }

    uint32_t ch = uint32_t(wparam) & 0xffff;
    if (ch >= 0xD800 && ch <= 0xDBFF) {
        g_pending_high_surrogate = ch;
        return;
    }

    uint32_t codepoint = ch;
    if (g_pending_high_surrogate != 0) {
        if (ch >= 0xDC00 && ch <= 0xDFFF) {
            codepoint = 0x10000 + ((g_pending_high_surrogate - 0xD800) << 10) + (ch - 0xDC00);
        } else {
            codepoint = g_pending_high_surrogate; // unpaired surrogate: emit as-is
        }
        g_pending_high_surrogate = 0;
    }

    // Control characters (Enter, Backspace, Tab) stay key events; only printable
    // text becomes TextInput events.
    if (codepoint < 0x20 || codepoint == 0x7F) {
        return;
    }

    g_wi_app->AddEvent(Eng::eInputEvent::TextInput, codepoint, 0, 0, 0, 0, hw_us);
}
} // namespace

void Win32Input::Init(DummyApp *app, Eng::InputManager *input_manager, HWND hwnd) {
    g_wi_app = app;
    g_wi_input_manager = input_manager;
    g_wi_hwnd = hwnd;
    g_wi_mouse_held = 0;
    g_wi_have_last_pos = false;

    QueryPerformanceFrequency(&g_qpc_freq);
    QueryPerformanceCounter(&g_qpc_start);
    g_engine_start_us = Sys::GetTimeUs();

    // Keyboard only: Raw Input gives uncoalesced transitions, repeat flags and
    // QPC-captured stamps. The mouse stays on legacy messages (see above).
    RAWINPUTDEVICE device = {0x01, 0x06, 0, hwnd}; // UsagePage=Generic, Usage=Keyboard
    RegisterRawInputDevices(&device, 1, sizeof(RAWINPUTDEVICE));
}

void Win32Input::Shutdown() {
    RAWINPUTDEVICE device = {0x01, 0x06, 0, nullptr};
    RegisterRawInputDevices(&device, 1, sizeof(RAWINPUTDEVICE));
    g_wi_app = nullptr;
    g_wi_input_manager = nullptr;
    g_wi_hwnd = nullptr;
    g_wi_mouse_held = 0;
}

bool Win32Input::HandleMessage(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
    case WM_INPUT: {
        RAWINPUT raw = {};
        UINT size = sizeof(raw);
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == 0) {
            return true;
        }
        if (raw.header.dwType == RIM_TYPEKEYBOARD) {
            HandleRawKeyboard(&raw.data.keyboard, NowUs());
        }
        return true;
    }
    case WM_CHAR: {
        HandleChar(wparam, NowUs());
        return true;
    }
    case WM_KILLFOCUS: {
        ReleaseHeldKeys();
        ReleaseHeldButtons();
        return false; // let DefWindowProc handle it
    }
    // Legacy mouse: processed here (capture during drags), then let
    // DefWindowProc run, exactly like the pre-rebuild backends.
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_XBUTTONDOWN: {
        PushMouseButton(Eng::eInputEvent::MouseButtonDown, MouseButtonFromMessage(msg, wparam), lparam);
        if (g_wi_hwnd) {
            SetCapture(g_wi_hwnd);
        }
        return false;
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
    case WM_XBUTTONUP: {
        PushMouseButton(Eng::eInputEvent::MouseButtonUp, MouseButtonFromMessage(msg, wparam), lparam);
        if (g_wi_mouse_held == 0 && g_wi_hwnd) {
            ReleaseCapture();
        }
        return false;
    }
    case WM_MOUSEMOVE: {
        PushMouseMove(lparam);
        return false;
    }
    case WM_MOUSEWHEEL: {
        PushMouseWheel(wparam);
        return false;
    }
    // Legacy keyboard messages: superseded by Raw Input, swallow to avoid doubles.
    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        return true;
    default:
        return false;
    }
}

#endif
