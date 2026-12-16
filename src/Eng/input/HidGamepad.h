#pragma once

#include <memory>

namespace Eng {
class ILog;
class InputManager;

// Hand-rolled Windows HID backend for Sony DualSense-class pads (USB input
// reports only — Windows-only draft). Enumeration filters Sony VID 054C, so
// there is no dedupe collision with the XInput backend. Feeds the same
// canonical GamepadState diff/event path as XInput; consumers are unaware.
// No-op stubs on other platforms.
class HidGamepads {
    struct Imp;
    std::unique_ptr<Imp> imp_;

  public:
    HidGamepads();
    ~HidGamepads();
    HidGamepads(const HidGamepads &) = delete;
    HidGamepads &operator=(const HidGamepads &) = delete;

    void Init(ILog *log, bool dump);
    void Shutdown();

    // Producer thread: throttled hot-plug rescan, drain report rings, parse,
    // diff and emit events. Returns true when any pad is connected.
    bool Poll(InputManager *input_manager, ILog *log, uint64_t hw_time_us);

    void SetDump(bool on);

#if defined(_WIN32)
  private:
    void Rescan(InputManager *input_manager, ILog *log);
#endif
};

#if defined(_WIN32)
// Standalone report-identification probe (DummyApp --hid-probe): opens the
// first Sony pad and logs raw input reports on every control-byte change.
void HidProbeRun(uint32_t duration_s);
#endif
} // namespace Eng
