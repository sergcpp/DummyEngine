#include "Gamepad.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "../Log.h"
#include <Sys/DynLib.h>
#include <Sys/Time_.h>

#include "Actions.h"

#if defined(_WIN32)
#include <windows.h>

#include "HidGamepad.h"
#endif

namespace Eng {
float GamepadDeadzone(float v) {
    // Per-axis deadzone with rescale so the full range stays usable
    constexpr float DEADZONE = 0.2f;
    const float a = std::fabs(v);
    if (a < DEADZONE) {
        return 0.0f;
    }
    const float s = (a - DEADZONE) / (1.0f - DEADZONE);
    return v < 0.0f ? -s : s;
}

void PushGamepadEvents(InputManager *input_manager, ILog *log, uint32_t device_id, const char *label, bool connected,
                       GamepadState &prev, GamepadState &cur, float *prev_axes, const float axes[uint32_t(eGamepadAxis::_Count)],
                       uint64_t hw_time_us, uint64_t arrival_us) {
    auto push = [&](const eInputEvent type, const uint32_t code, const float value) {
        input_event_t evt;
        evt.type = type;
        evt.code = code;
        evt.move[0] = value;
        evt.device_id = device_id;
        evt.time_stamp = arrival_us;
        evt.hw_time_us = hw_time_us;
        input_manager->Push(evt);
    };

    if (connected && !prev.connected) {
        if (log) {
            log->Info("Gamepad: controller connected (%s)", label);
        }
        push(eInputEvent::GamepadConnected, device_id, 0.0f);
    } else if (!connected && prev.connected) {
        if (log) {
            log->Info("Gamepad: controller disconnected (%s)", label);
        }
        push(eInputEvent::GamepadDisconnected, device_id, 0.0f);
        // zero held analog values so consumers do not keep drifting
        for (uint32_t a = 0; a < uint32_t(eGamepadAxis::_Count); ++a) {
            if (prev_axes[a] != 0.0f) {
                prev_axes[a] = 0.0f;
                push(eInputEvent::GamepadAxis, a, 0.0f);
            }
        }
    }

    cur.connected = connected;
    if (connected) {
        for (uint32_t i = 0; i < uint32_t(eGamepadButton::_Count); ++i) {
            const uint32_t bit = 1u << i;
            if ((cur.buttons_down & bit) && !(prev.buttons_down & bit)) {
                push(eInputEvent::GamepadButtonDown, GAMEPAD_CODE_OFFSET + i, 0.0f);
            }
            if (!(cur.buttons_down & bit) && (prev.buttons_down & bit)) {
                push(eInputEvent::GamepadButtonUp, GAMEPAD_CODE_OFFSET + i, 0.0f);
            }
        }
        for (uint32_t a = 0; a < uint32_t(eGamepadAxis::_Count); ++a) {
            if (std::fabs(axes[a] - prev_axes[a]) > 0.015f) {
                push(eInputEvent::GamepadAxis, a, axes[a]);
                prev_axes[a] = axes[a];
            }
            cur.axes[a] = axes[a];
        }
    } else {
        cur.buttons_down = 0;
        for (float &x : cur.axes) {
            x = 0.0f;
        }
        prev.buttons_down = 0;
        for (uint32_t a = 0; a < uint32_t(eGamepadAxis::_Count); ++a) {
            prev_axes[a] = 0.0f;
        }
    }

    prev = cur;
}
} // namespace Eng

#if defined(_WIN32)
namespace Eng {
namespace {
// XInput ABI definitions; the DLL is loaded dynamically, never linked.
typedef struct XINPUT_GAMEPAD_LOCAL {
    unsigned short wButtons;
    unsigned char bLeftTrigger;
    unsigned char bRightTrigger;
    short sThumbLX;
    short sThumbLY;
    short sThumbRX;
    short sThumbRY;
} XINPUT_GAMEPAD_LOCAL;

typedef struct XINPUT_STATE_LOCAL {
    unsigned int dwPacketNumber;
    XINPUT_GAMEPAD_LOCAL Gamepad;
} XINPUT_STATE_LOCAL;

typedef struct XINPUT_VIBRATION_LOCAL {
    unsigned short wLeftMotorSpeed;
    unsigned short wRightMotorSpeed;
} XINPUT_VIBRATION_LOCAL;

typedef unsigned int (*PFN_XInputGetState)(unsigned int, XINPUT_STATE_LOCAL *);
typedef unsigned int (*PFN_XInputSetState)(unsigned int, XINPUT_VIBRATION_LOCAL *);

constexpr unsigned int XINPUT_ERROR_SUCCESS = 0;

struct XInputButtonBit {
    unsigned short mask;
    eGamepadButton button;
};

const XInputButtonBit XINPUT_BUTTONS[] = {
    {0x0001, eGamepadButton::DpadUp},       {0x0002, eGamepadButton::DpadDown},
    {0x0004, eGamepadButton::DpadLeft},     {0x0008, eGamepadButton::DpadRight},
    {0x0010, eGamepadButton::Start},        {0x0020, eGamepadButton::Back},
    {0x0040, eGamepadButton::L3},           {0x0080, eGamepadButton::R3},
    {0x0100, eGamepadButton::LeftShoulder}, {0x0200, eGamepadButton::RightShoulder},
    {0x0800, eGamepadButton::Guide},        {0x1000, eGamepadButton::A},
    {0x2000, eGamepadButton::B},            {0x4000, eGamepadButton::X},
    {0x8000, eGamepadButton::Y},
};

float StickAxis(const short raw) { return GamepadDeadzone(float(raw) / 32767.0f); }

float TriggerAxis(const unsigned char raw) { return float(raw) / 255.0f; }
} // namespace
} // namespace Eng
#endif // _WIN32

namespace Eng {
struct GamepadManager::Imp {
#if defined(_WIN32)
    Sys::DynLib xinput;
    PFN_XInputGetState get_state = nullptr;
    PFN_XInputSetState set_state = nullptr;
    GamepadState prev[GAMEPAD_SLOT_COUNT];
    float prev_axes[GAMEPAD_SLOT_COUNT][uint32_t(eGamepadAxis::_Count)] = {};
    std::unique_ptr<HidGamepads> hid;
#endif
    InputManager *input_manager = nullptr;
    ILog *log = nullptr;
    bool no_ctrl_logged = false;
    bool dump = false;
    GamepadState states[GAMEPAD_SLOT_COUNT];
};
} // namespace Eng

Eng::GamepadManager::GamepadManager() { imp_ = std::make_unique<Imp>(); }

Eng::GamepadManager::~GamepadManager() { Shutdown(); }

void Eng::GamepadManager::Init(InputManager *input_manager, ILog *log) {
    imp_->input_manager = input_manager;
    imp_->log = log;
#if defined(_WIN32)
    char dump_env = 0;
    imp_->dump = GetEnvironmentVariableA("DUMMY_GAMEPAD_DUMP", &dump_env, 1) != 0;
#else
    imp_->dump = std::getenv("DUMMY_GAMEPAD_DUMP") != nullptr;
#endif
#if defined(_WIN32)
    static const char *dll_names[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
    for (const char *name : dll_names) {
        imp_->xinput = Sys::DynLib{name};
        if (!imp_->xinput) {
            continue;
        }
        imp_->get_state = reinterpret_cast<PFN_XInputGetState>(imp_->xinput.GetProcAddress("XInputGetState"));
        imp_->set_state = reinterpret_cast<PFN_XInputSetState>(imp_->xinput.GetProcAddress("XInputSetState"));
        if (imp_->get_state) {
            if (imp_->log) {
                imp_->log->Info("Gamepad: XInput loaded (%s)", name);
            }
            break;
        }
    }
    if (!imp_->get_state && imp_->log) {
        imp_->log->Error("Gamepad: no XInput DLL providing XInputGetState found");
    }

    imp_->hid = std::make_unique<HidGamepads>();
    imp_->hid->Init(log, imp_->dump);
#endif
}

void Eng::GamepadManager::Shutdown() {
    if (!imp_) {
        return;
    }
#if defined(_WIN32)
    if (imp_->hid) {
        imp_->hid->Shutdown();
        imp_->hid.reset();
    }
    imp_->get_state = nullptr;
    imp_->set_state = nullptr;
    imp_->xinput = Sys::DynLib{};
#endif
    imp_->input_manager = nullptr;
}

void Eng::GamepadManager::Poll(const uint64_t hw_time_us) {
#if defined(_WIN32)
    if (!imp_->input_manager) {
        return;
    }

    const uint64_t arrival_us = Sys::GetTimeUs();
    bool any_connected = false;

    if (imp_->get_state) {
        for (int slot = 0; slot < GAMEPAD_SLOT_COUNT; ++slot) {
            XINPUT_STATE_LOCAL state = {};
            const bool connected = imp_->get_state(unsigned(slot), &state) == XINPUT_ERROR_SUCCESS;
            any_connected = any_connected || connected;

            uint32_t buttons = 0;
            for (const XInputButtonBit &b : XINPUT_BUTTONS) {
                if (state.Gamepad.wButtons & b.mask) {
                    buttons |= 1u << uint32_t(b.button);
                }
            }

            float axes[uint32_t(eGamepadAxis::_Count)] = {StickAxis(state.Gamepad.sThumbLX), StickAxis(state.Gamepad.sThumbLY),
                                              StickAxis(state.Gamepad.sThumbRX), StickAxis(state.Gamepad.sThumbRY),
                                              TriggerAxis(state.Gamepad.bLeftTrigger),
                                              TriggerAxis(state.Gamepad.bRightTrigger)};

            char label[32];
            snprintf(label, sizeof(label), "XInput slot %d", slot);
            imp_->states[slot].buttons_down = buttons;
            PushGamepadEvents(imp_->input_manager, imp_->log, unsigned(slot) + 1, label, connected, imp_->prev[slot],
                              imp_->states[slot], imp_->prev_axes[slot], axes, hw_time_us, arrival_us);
        }
    }

    if (imp_->hid) {
        any_connected = imp_->hid->Poll(imp_->input_manager, imp_->log, hw_time_us) || any_connected;
    }

    if (!any_connected && !imp_->no_ctrl_logged) {
        imp_->no_ctrl_logged = true;
        if (imp_->log) {
            imp_->log->Info(
                "Gamepad: no controllers detected (XInput: Bluetooth Xbox pads need USB or an Xbox Wireless Adapter)");
        }
    }
#endif
}

const Eng::GamepadState &Eng::GamepadManager::state(int slot) const {
    if (slot < 0 || slot >= GAMEPAD_SLOT_COUNT) {
        static const GamepadState empty;
        return empty;
    }
    return imp_->states[slot];
}

void Eng::GamepadManager::SetRumble(int slot, float left_motor, float right_motor) {
#if defined(_WIN32)
    if (!imp_->set_state || slot < 0 || slot >= GAMEPAD_SLOT_COUNT) {
        return;
    }
    XINPUT_VIBRATION_LOCAL vib;
    vib.wLeftMotorSpeed = unsigned short(left_motor * 65535.0f);
    vib.wRightMotorSpeed = unsigned short(right_motor * 65535.0f);
    imp_->set_state(unsigned(slot), &vib);
#else
    (void)slot;
    (void)left_motor;
    (void)right_motor;
#endif
}

void Eng::GamepadManager::SetDump(bool on) {
    imp_->dump = on;
#if defined(_WIN32)
    if (imp_->hid) {
        imp_->hid->SetDump(on);
    }
#endif
}

bool Eng::GamepadManager::dump_enabled() const { return imp_->dump; }
