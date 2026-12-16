#include "HidGamepad.h"

#if defined(_WIN32)

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "../Log.h"
#include <Sys/Time_.h>

#include "Gamepad.h"
#include "InputManager.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>

namespace Eng {
namespace {
constexpr uint16_t SONY_VID = 0x054C;
// XInput pads use device_id 1..4; HID pads get their own range
constexpr uint32_t HID_DEVICE_ID_BASE = 128;
constexpr size_t REPORT_SIZE = 64;
constexpr size_t REPORT_RING_CAPACITY = 256; // power of two
constexpr int MAX_HID_PADS = 4;
constexpr uint64_t RESCAN_INTERVAL_US = 500000;

// GUID_DEVINTERFACE_HID, defined locally to avoid a uuid.lib dependency
const GUID HID_INTERFACE_GUID = {0x4d1e55b2, 0xf16f, 0x11cf, {0x88, 0xcb, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30}};

struct HidReport {
    uint64_t time_us = 0;
    uint32_t size = 0;
    uint8_t bytes[REPORT_SIZE] = {};
};

struct HidPad {
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::thread reader;
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> rep_head{0}; // producer: reader thread
    std::atomic<uint32_t> rep_tail{0}; // consumer: Poll
    std::vector<HidReport> reports = std::vector<HidReport>(REPORT_RING_CAPACITY);
    wchar_t path[512] = {};
    uint16_t vid = 0;
    uint16_t pid = 0;
    GamepadState prev = {};
    GamepadState cur = {};
    float prev_axes[uint32_t(eGamepadAxis::_Count)] = {};
    uint64_t last_dump_us = 0;
};

std::wstring ToLower(std::wstring s) {
    for (wchar_t &c : s) {
        if (c >= L'A' && c <= L'Z') {
            c = wchar_t(c - L'A' + L'a');
        }
    }
    return s;
}

void EnumerateSonyDevices(std::vector<std::wstring> &out) {
    out.clear();
    // Explicit W variants: the project does not define UNICODE globally
    HDEVINFO set = SetupDiGetClassDevsW(&HID_INTERFACE_GUID, nullptr, nullptr, DIGCF_PRESENT | DIGCF_INTERFACEDEVICE);
    if (set == INVALID_HANDLE_VALUE) {
        return;
    }
    SP_DEVICE_INTERFACE_DATA if_data = {};
    if_data.cbSize = sizeof(if_data);
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &HID_INTERFACE_GUID, i, &if_data); ++i) {
        DWORD detail_len = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &if_data, nullptr, 0, &detail_len, nullptr);
        if (detail_len == 0) {
            continue;
        }
        std::vector<uint8_t> buf(detail_len);
        auto *detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &if_data, detail, detail_len, nullptr, nullptr)) {
            continue;
        }
        // Device paths look like \\?\hid#vid_054c&pid_0ce6#...
        if (ToLower(std::wstring(detail->DevicePath)).find(L"vid_054c") != std::wstring::npos) {
            out.emplace_back(detail->DevicePath);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
}

void ReaderLoop(HidPad *pad) {
    std::vector<uint8_t> buf(REPORT_SIZE);
    while (!pad->stop.load(std::memory_order_relaxed)) {
        DWORD got = 0;
        if (!ReadFile(pad->handle, buf.data(), DWORD(buf.size()), &got, nullptr) || got == 0) {
            break;
        }
        const uint32_t t = pad->rep_head.load(std::memory_order_relaxed);
        if (t - pad->rep_tail.load(std::memory_order_acquire) < REPORT_RING_CAPACITY) {
            HidReport &r = pad->reports[t & (REPORT_RING_CAPACITY - 1)];
            r.time_us = Sys::GetTimeUs();
            r.size = got;
            memcpy(r.bytes, buf.data(), got);
            pad->rep_head.store(t + 1, std::memory_order_release);
        }
    }
}

HidPad *OpenPad(const std::wstring &path, ILog *log) {
    // Ownership transfers to the caller (HidGamepads::Imp::pads; ClosePad deletes)
    HidPad *pad = new HidPad();
    pad->handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (pad->handle == INVALID_HANDLE_VALUE) {
        if (log) {
            log->Warning("Gamepad: HID open failed (%lu) for %ls", GetLastError(), path.c_str());
        }
        delete pad;
        return nullptr;
    }

    HIDD_ATTRIBUTES attr = {};
    if (HidD_GetAttributes(pad->handle, &attr)) {
        pad->vid = attr.VendorID;
        pad->pid = attr.ProductID;
    }
    if (pad->vid != SONY_VID) {
        CloseHandle(pad->handle);
        delete pad;
        return nullptr;
    }
    wcscpy_s(pad->path, path.c_str());

    if (log) {
        log->Info("Gamepad: HID pad opened (vid %04x pid %04x)", pad->vid, pad->pid);
    }

    // The reader thread references pad for its lifetime; ClosePad stops and joins it
    pad->reader = std::thread(ReaderLoop, pad);
    return pad;
}

void ClosePad(HidPad *pad) {
    pad->stop.store(true, std::memory_order_relaxed);
    if (pad->handle != INVALID_HANDLE_VALUE) {
        CancelIoEx(pad->handle, nullptr);
        CloseHandle(pad->handle);
        pad->handle = INVALID_HANDLE_VALUE;
    }
    if (pad->reader.joinable()) {
        pad->reader.join();
    }
    delete pad;
}

// DualSense USB input report 0x01 map — validated against --hid-probe capture
// 2026-12-16 (button sequence + stick sweep):
//   [0] report id 0x01, [1..4] left stick X/Y + right stick X/Y (u8, center
//       0x80; Y: 0x00 = up), [5..6] L2/R2 analog triggers (0..255)
//   [7] report counter, [8] hi nibble face buttons (0x10 square, 0x20 cross,
//       0x40 circle, 0x80 triangle) | lo nibble dpad hat (0..7 CW from up,
//       8 = released), [9] digital: 0x01 L1, 0x02 R1, 0x04 L2d, 0x08 R2d,
//       0x10 share, 0x20 options, 0x40 L3, 0x80 R3
//   [12] counter, [16..48] gyro/accel/touchpad noise, rest: sensors/timestamps
// TODO: PS (Guide) button and touchpad produced no reliable episode in the
// capture - validate with a dedicated probe hold before mapping them
void ParseReport(const HidReport &rep, GamepadState &out) {
    const uint8_t *b = rep.bytes;
    out = GamepadState{};
    out.connected = true;

    const auto set_btn = [&out](const eGamepadButton button) { out.buttons_down |= 1u << uint32_t(button); };

    const uint8_t face = b[8] & 0xf0;
    if (face & 0x10) {
        set_btn(eGamepadButton::X);
    }
    if (face & 0x20) {
        set_btn(eGamepadButton::A);
    }
    if (face & 0x40) {
        set_btn(eGamepadButton::B);
    }
    if (face & 0x80) {
        set_btn(eGamepadButton::Y);
    }

    // hat: 0=up 1=up-right 2=right 3=down-right 4=down 5=down-left 6=left
    // 7=up-left, 8=released (if-chain: diagonals set two bits)
    const uint8_t hat = b[8] & 0x0f;
    if (hat <= 7) {
        if (hat == 0 || hat == 1 || hat == 7) {
            set_btn(eGamepadButton::DpadUp);
        }
        if (hat == 1 || hat == 2 || hat == 3) {
            set_btn(eGamepadButton::DpadRight);
        }
        if (hat == 3 || hat == 4 || hat == 5) {
            set_btn(eGamepadButton::DpadDown);
        }
        if (hat == 5 || hat == 6 || hat == 7) {
            set_btn(eGamepadButton::DpadLeft);
        }
    }

    const uint8_t digital = b[9];
    if (digital & 0x01) {
        set_btn(eGamepadButton::LeftShoulder);
    }
    if (digital & 0x02) {
        set_btn(eGamepadButton::RightShoulder);
    }
    if (digital & 0x10) {
        set_btn(eGamepadButton::Back);
    }
    if (digital & 0x20) {
        set_btn(eGamepadButton::Start);
    }
    if (digital & 0x40) {
        set_btn(eGamepadButton::L3);
    }
    if (digital & 0x80) {
        set_btn(eGamepadButton::R3);
    }

    // Sticks: X right-positive, Y up-positive; right stick X drifts ~10 counts
    // at rest on this unit - the deadzone absorbs it
    auto axis_x = [](const uint8_t raw) {
        return GamepadDeadzone(std::clamp((float(raw) - 128.0f) / 127.0f, -1.0f, 1.0f));
    };
    auto axis_y = [](const uint8_t raw) {
        return GamepadDeadzone(std::clamp((128.0f - float(raw)) / 127.0f, -1.0f, 1.0f));
    };
    out.axes[uint32_t(eGamepadAxis::LeftStickX)] = axis_x(b[1]);
    out.axes[uint32_t(eGamepadAxis::LeftStickY)] = axis_y(b[2]);
    out.axes[uint32_t(eGamepadAxis::RightStickX)] = axis_x(b[3]);
    out.axes[uint32_t(eGamepadAxis::RightStickY)] = axis_y(b[4]);
    out.axes[uint32_t(eGamepadAxis::LeftTrigger)] = float(b[5]) / 255.0f;
    out.axes[uint32_t(eGamepadAxis::RightTrigger)] = float(b[6]) / 255.0f;
}

void DumpPad(HidPad *pad, const HidReport &rep, ILog *log) {
    const uint64_t now = Sys::GetTimeUs();
    if (now - pad->last_dump_us < 250000) {
        return; // 4 Hz
    }
    pad->last_dump_us = now;

    char hex[128] = {};
    int off = 0;
    for (uint32_t i = 0; i < 16 && i < rep.size; ++i) {
        off += snprintf(hex + off, sizeof(hex) - size_t(off), "%02x ", rep.bytes[i]);
    }
    log->Info("Gamepad: HID dump pid=%04x raw[%s]| lo=%02x hi=%02x hat=%u lx=%u ly=%u rx=%u ry=%u lt=%u rt=%u", pad->pid,
              hex, rep.bytes[4], rep.bytes[5], rep.bytes[6], rep.bytes[7], rep.bytes[8], rep.bytes[9], rep.bytes[10],
              rep.bytes[11], rep.bytes[12]);
}
} // namespace

struct HidGamepads::Imp {
    std::vector<HidPad *> pads;
    ILog *log = nullptr;
    bool dump = false;
    uint64_t last_scan_us = 0;
};
} // namespace Eng

#else // !_WIN32

namespace Eng {
struct HidGamepads::Imp {};
} // namespace Eng

#endif

namespace Eng {
HidGamepads::HidGamepads() { imp_ = std::make_unique<Imp>(); }

HidGamepads::~HidGamepads() { Shutdown(); }

void HidGamepads::Init(ILog *log, bool dump) {
#if defined(_WIN32)
    imp_->log = log;
    imp_->dump = dump;
    Rescan(nullptr, log);
#else
    (void)log;
    (void)dump;
#endif
}

void HidGamepads::Shutdown() {
    if (!imp_) {
        return;
    }
#if defined(_WIN32)
    for (HidPad *pad : imp_->pads) {
        ClosePad(pad);
    }
    imp_->pads.clear();
    imp_->log = nullptr;
#endif
}

void HidGamepads::SetDump(bool on) {
#if defined(_WIN32)
    imp_->dump = on;
#else
    (void)on;
#endif
}

#if defined(_WIN32)
void HidGamepads::Rescan(InputManager *input_manager, ILog *log) {
    std::vector<std::wstring> found;
    EnumerateSonyDevices(found);

    for (auto it = imp_->pads.begin(); it != imp_->pads.end();) {
        HidPad *pad = *it;
        bool still_present = false;
        for (const std::wstring &p : found) {
            if (wcscmp(pad->path, p.c_str()) == 0) {
                still_present = true;
                break;
            }
        }
        if (!still_present) {
            char label[64];
            snprintf(label, sizeof(label), "HID pad (pid %04x)", pad->pid);
            if (input_manager && log) {
                PushGamepadEvents(input_manager, log, HID_DEVICE_ID_BASE + uint32_t(it - imp_->pads.begin()), label,
                                  false, pad->prev, pad->prev, pad->prev_axes, pad->prev.axes, Sys::GetTimeUs(),
                                  Sys::GetTimeUs());
            }
            ClosePad(pad);
            it = imp_->pads.erase(it);
        } else {
            ++it;
        }
    }

    for (const std::wstring &p : found) {
        bool known = false;
        for (HidPad *pad : imp_->pads) {
            if (wcscmp(pad->path, p.c_str()) == 0) {
                known = true;
                break;
            }
        }
        if (!known && imp_->pads.size() < size_t(MAX_HID_PADS)) {
            if (HidPad *pad = OpenPad(p, log)) {
                imp_->pads.push_back(pad);
            }
        }
    }
}
#endif

bool HidGamepads::Poll(InputManager *input_manager, ILog *log, uint64_t hw_time_us) {
#if defined(_WIN32)
    if (!input_manager) {
        return false;
    }

    const uint64_t now = Sys::GetTimeUs();
    if (now - imp_->last_scan_us >= RESCAN_INTERVAL_US) {
        imp_->last_scan_us = now;
        Rescan(input_manager, log);
    }

    bool any_connected = false;
    for (size_t i = 0; i < imp_->pads.size(); ++i) {
        HidPad *pad = imp_->pads[i];
        any_connected = true;

        // Drain the ring, keep the newest report (state-diff semantics)
        HidReport latest = {};
        bool have_report = false;
        for (;;) {
            const uint32_t t = pad->rep_tail.load(std::memory_order_relaxed);
            if (t == pad->rep_head.load(std::memory_order_acquire)) {
                break;
            }
            latest = pad->reports[t & (REPORT_RING_CAPACITY - 1)];
            pad->rep_tail.store(t + 1, std::memory_order_release);
            have_report = true;
        }

        if (have_report) {
            if (latest.bytes[0] == 0x01) {
                ParseReport(latest, pad->cur);
            } else if (imp_->dump && log) {
                const uint64_t dump_now = Sys::GetTimeUs();
                if (dump_now - pad->last_dump_us >= 250000) {
                    pad->last_dump_us = dump_now;
                    log->Info("Gamepad: HID unknown report id %02x (size %u)", latest.bytes[0], latest.size);
                }
            }
            if (imp_->dump && log && latest.bytes[0] == 0x01) {
                DumpPad(pad, latest, log);
            }
        }

        char label[64];
        snprintf(label, sizeof(label), "HID pad %d (pid %04x)", int(i), pad->pid);
        PushGamepadEvents(input_manager, log, HID_DEVICE_ID_BASE + uint32_t(i), label, true, pad->prev, pad->cur,
                          pad->prev_axes, pad->cur.axes, hw_time_us, Sys::GetTimeUs());
    }
    return any_connected;
#else
    (void)input_manager;
    (void)log;
    (void)hw_time_us;
    return false;
#endif
}
} // namespace Eng

#if defined(_WIN32)
namespace Eng {
void HidProbeRun(const uint32_t duration_s) {
    setvbuf(stdout, nullptr, _IONBF, 0);

    printf("PROBE: enumerating Sony (vid_054c) HID devices...\n");
    std::vector<std::wstring> devices;
    EnumerateSonyDevices(devices);
    if (devices.empty()) {
        printf("PROBE: no Sony HID devices found (is the pad connected via USB?)\n");
        return;
    }
    for (const std::wstring &p : devices) {
        printf("PROBE: found %ls\n", p.c_str());
    }

    HANDLE h = CreateFileW(devices[0].c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        printf("PROBE: CreateFile failed (%lu)\n", GetLastError());
        return;
    }
    HIDD_ATTRIBUTES attr = {};
    if (HidD_GetAttributes(h, &attr)) {
        printf("PROBE: vid=%04x pid=%04x\n", attr.VendorID, attr.ProductID);
    }
    printf("PROBE: recording %u s - perform the instructed button sequence\n", duration_s);

    // Log every frame at ~8 Hz: offline analysis diffs the timeline against
    // the instructed sequence (change-detection is unreliable before the
    // layout is known - sequence/sensor bytes move on their own)
    const uint64_t deadline = Sys::GetTimeUs() + uint64_t(duration_s) * 1000000ull;
    const uint64_t log_interval_us = 125000;
    uint64_t last_log_us = 0;
    std::vector<uint8_t> buf(REPORT_SIZE);

    while (Sys::GetTimeUs() < deadline) {
        DWORD got = 0;
        if (!ReadFile(h, buf.data(), DWORD(buf.size()), &got, nullptr) || got == 0) {
            printf("PROBE: read failed (%lu) - stopping\n", GetLastError());
            break;
        }

        const uint64_t now = Sys::GetTimeUs();
        if (now - last_log_us >= log_interval_us) {
            last_log_us = now;
            printf("PROBE t=%llu id=%02x sz=%u", (unsigned long long)now, got > 0 ? buf[0] : 0, got);
            for (DWORD i = 0; i < got && i < REPORT_SIZE; ++i) {
                printf(" %02x", buf[i]);
            }
            printf("\n");
        }
    }

    CloseHandle(h);
    printf("PROBE: done\n");
}
} // namespace Eng
#endif
