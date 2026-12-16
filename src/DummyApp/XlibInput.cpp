#include "XlibInput.h"

#if !defined(_WIN32) && !defined(__APPLE__) && !defined(__ANDROID__)

#include <X11/keysym.h>

#include <Sys/Time_.h>

#include "DummyApp.h"

namespace {
DummyApp *g_xi_app = nullptr;
Eng::InputManager *g_xi_input_manager = nullptr;

const int KeycodeOffset = 8;

const unsigned char ScancodeToHID_table[256] = {
    0,   41, 30,  31,  32,  33,  34,  35,  36,  37,  38,  39,  45,  46,  42,  43, 20, 26,
    8,   21, 23,  28,  24,  12,  18,  19,  47,  48,  158, 224, 4,   22,  7,   9,  10, 11,
    13,  14, 15,  51,  52,  53,  225, 49,  29,  27,  6,   25,  5,   17,  16,  54, 55, 56,
    229, 85, 226, 44,  57,  58,  59,  60,  61,  62,  63,  64,  65,  66,  67,  83, 71, 95,
    96,  97, 86,  92,  93,  94,  87,  89,  90,  91,  98,  99,  0,   0,   100, 68, 69, 0,
    0,   0,  0,   0,   0,   0,   88,  228, 84,  154, 230, 0,   74,  82,  75,  80, 79, 77,
    81,  78, 73,  76,  0,   0,   0,   0,   0,   103, 0,   72,  0,   0,   0,   0,  0,  227,
    231, 0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   118, 0,   0,  0,  0,
    0,   0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,
    0,   0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,
    0,   0,  0,   104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115, 0, 0, 0,
    0,   0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,
    0,   0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,
    0,   0,  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,  0,  0,
    0,   0,  0,   0};

uint32_t ScancodeToHID(const uint32_t scancode) {
    if (scancode >= 256) {
        return 0;
    }
    return ScancodeToHID_table[scancode];
}

// X server clock: ms since server start. The offset to the engine clock is
// calibrated on the first event and re-calibrated on wrap-around.
uint64_t g_server_offset_us = 0;
bool g_server_calibrated = false;
unsigned long g_last_server_ms = 0;
float g_last_motion[2] = {0, 0};
bool g_have_last_motion = false;
bool g_key_held[256] = {};

uint64_t ServerTimeUs(const unsigned long server_ms) {
    const uint64_t server_us = uint64_t(server_ms) * 1000;
    if (!g_server_calibrated || server_ms < g_last_server_ms) {
        g_server_offset_us = Sys::GetTimeUs() > server_us ? Sys::GetTimeUs() - server_us : 0;
        g_server_calibrated = true;
    }
    g_last_server_ms = server_ms;
    return server_us + g_server_offset_us;
}

void PushSimple(const Eng::eInputEvent type, const uint32_t code, const uint64_t hw_us) {
    if (!g_xi_app) {
        return;
    }
    g_xi_app->AddEvent(type, code, 0, 0, 0, 0, hw_us);
}

void ReleaseHeldKeys() {
    if (!g_xi_app) {
        return;
    }
    for (uint32_t scan = 0; scan < 256; ++scan) {
        if (g_key_held[scan]) {
            g_key_held[scan] = false;
            const uint32_t hid_code = ScancodeToHID(scan);
            if (hid_code) {
                PushSimple(Eng::eInputEvent::KeyUp, hid_code, Sys::GetTimeUs());
            }
        }
    }
}

// eMouseButton::Left is 0, so 0 cannot serve as the "unknown button" sentinel
constexpr uint32_t XI_NO_MOUSE_BUTTON = 0xFFFFFFFFu;

uint32_t MouseButtonCode(const unsigned int button) {
    switch (button) {
    case Button1:
        return uint32_t(Eng::eMouseButton::Left);
    case Button3:
        return uint32_t(Eng::eMouseButton::Right);
    case Button2:
        return uint32_t(Eng::eMouseButton::Middle);
    default:
        return XI_NO_MOUSE_BUTTON;
    }
}
} // namespace

void XlibInput::Init(DummyApp *app, Eng::InputManager *input_manager) {
    g_xi_app = app;
    g_xi_input_manager = input_manager;
}

bool XlibInput::HandleEvent(const XEvent &xev) {
    switch (xev.type) {
    case KeyPress:
    case KeyRelease: {
        const uint32_t scan = uint32_t(xev.xkey.keycode - KeycodeOffset);
        const uint32_t hid_code = ScancodeToHID(scan);
        g_key_held[scan & 0xff] = xev.type == KeyPress;

        if (xev.type == KeyPress) {
            char buf[32] = {};
            KeySym keysym = 0;
            // XLookupString's prototype is not const-correct
            const int len = XLookupString(const_cast<XKeyEvent *>(&xev.xkey), buf, sizeof(buf) - 1, &keysym, nullptr);
            if (len > 0 && uint8_t(buf[0]) >= 0x20 && g_xi_app) {
                // ASCII/Latin-1 fast path; multi-byte UTF-8 needs XwcLookupString (TODO)
                g_xi_app->AddEvent(Eng::eInputEvent::TextInput, uint8_t(buf[0]), 0, 0, 0, 0,
                                ServerTimeUs(xev.xkey.time));
            }
        }

        if (hid_code) {
            PushSimple(xev.type == KeyPress ? Eng::eInputEvent::KeyDown : Eng::eInputEvent::KeyUp, hid_code,
                       ServerTimeUs(xev.xkey.time));
        }
        return true;
    }
    case ButtonPress:
    case ButtonRelease: {
        if (!g_xi_app || xev.xbutton.button < Button1 || xev.xbutton.button > Button5) {
            return xev.type == ButtonPress || xev.type == ButtonRelease;
        }
        const uint64_t hw_us = ServerTimeUs(xev.xbutton.time);
        if (xev.xbutton.button == Button4 || xev.xbutton.button == Button5) {
            const float notches = xev.xbutton.button == Button4 ? 1.0f : -1.0f;
            g_xi_app->AddEvent(Eng::eInputEvent::MouseWheel, 0, float(xev.xbutton.x), float(xev.xbutton.y), notches, 0,
                            hw_us);
            return true;
        }
        const uint32_t code = MouseButtonCode(xev.xbutton.button);
        if (code == XI_NO_MOUSE_BUTTON) {
            return true;
        }
        g_xi_app->AddEvent(xev.type == ButtonPress ? Eng::eInputEvent::MouseButtonDown : Eng::eInputEvent::MouseButtonUp,
                        code, float(xev.xbutton.x), float(xev.xbutton.y), 0, 0, hw_us);
        return true;
    }
    case MotionNotify: {
        if (!g_xi_app) {
            return true;
        }
        const float x = float(xev.xmotion.x), y = float(xev.xmotion.y);
        float dx = 0, dy = 0;
        if (g_have_last_motion) {
            dx = x - g_last_motion[0];
            dy = y - g_last_motion[1];
        }
        g_last_motion[0] = x;
        g_last_motion[1] = y;
        g_have_last_motion = true;
        g_xi_app->AddEvent(Eng::eInputEvent::MouseMove, 0, x, y, dx, dy, ServerTimeUs(xev.xmotion.time));
        return true;
    }
    case FocusOut: {
        ReleaseHeldKeys();
        return true;
    }
    default:
        return false;
    }
}

#endif
