#include "DummyApp.h"

#include <optick/optick.h>
#include <vtune/ittnotify.h>
__itt_domain *__g_itt_domain = __itt_domain_create("Global");

#ifdef _MSC_VER
#pragma warning(disable : 4996)
#endif

#include <cctype>
#include <cstring>

#include <iostream>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <Eng/Log.h>
#include <Eng/ViewerBase.h>
#include <Eng/input/HidGamepad.h>
#include <Eng/input/InputManager.h>
#include <Sys/DynLib.h>
#include <Sys/ThreadWorker.h>
#include <Sys/Time_.h>

#include "../DummyLib/Viewer.h"
#include "Win32Input.h"
#include "resource.h"

namespace {
DummyApp *g_app = nullptr;

} // namespace

namespace Ren {
extern HWND g_win;
}

extern "C" {
// Enable High Performance Graphics while using Integrated Graphics
DLL_EXPORT int32_t NvOptimusEnablement = 0x00000001;     // Nvidia
DLL_EXPORT int AmdPowerXpressRequestHighPerformance = 1; // AMD
}

DummyApp::DummyApp() { g_app = this; }

DummyApp::~DummyApp() {}

LRESULT CALLBACK WindowProc(const HWND hwnd, const UINT uMsg, const WPARAM wParam, const LPARAM lParam) {
    if (Win32Input::HandleMessage(hwnd, uMsg, wParam, lParam)) {
        return 0;
    }

    switch (uMsg) {
    case WM_CLOSE: {
        PostQuitMessage(0);
        break;
    }
    case WM_SIZE: {
        const int w = LOWORD(lParam), h = HIWORD(lParam);
        g_app->Resize(w, h, g_app->novsync());
        g_app->AddEvent(Eng::eInputEvent::Resize, 0, float(w), float(h), 0, 0);
        break;
    }
    case WM_GETMINMAXINFO: {
        DefWindowProc(hwnd, uMsg, wParam, lParam);
        MINMAXINFO *pmmi = (MINMAXINFO *)lParam;
        pmmi->ptMaxTrackSize.x = 10000;
        pmmi->ptMaxTrackSize.y = 10000;
        return 0;
    }
    default: {
        break;
    }
    }

    return DefWindowProc(hwnd, uMsg, wParam, lParam);
}

int DummyApp::Init(const int w, const int h, const AppParams &app_params) {
    [[maybe_unused]] const BOOL dpi_result = SetProcessDPIAware();

    WNDCLASSEX window_class = {};
    window_class.cbSize = sizeof(WNDCLASSEX);
    window_class.style = CS_OWNDC | CS_VREDRAW | CS_HREDRAW;
    window_class.lpfnWndProc = WindowProc;
    window_class.hInstance = GetModuleHandle(nullptr);
    window_class.lpszClassName = "MainWindowClass";
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    window_class.hIcon = LoadIcon(window_class.hInstance, MAKEINTRESOURCE(IDI_ICON1));
    window_class.hIconSm = window_class.hIcon;
    RegisterClassEx(&window_class);

    RECT rect;
    rect.left = rect.top = 0;
    rect.right = w;
    rect.bottom = h;

    const BOOL ret = ::AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW | WS_VISIBLE, false);
    if (!ret) {
        return -1;
    }

    const int win_pos[] = {CW_USEDEFAULT, CW_USEDEFAULT};

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    if (!app_params.ref_name.empty()) {
        style &= ~WS_THICKFRAME;
        style &= ~WS_MINIMIZEBOX;
        style &= ~WS_MAXIMIZEBOX;
    }
    if (app_params.noshow) {
        style &= ~WS_VISIBLE;
    }

    window_handle_ =
        ::CreateWindowEx(NULL, "MainWindowClass", "View [Vulkan]", style, win_pos[0], win_pos[1], rect.right - rect.left,
                         rect.bottom - rect.top, nullptr, nullptr, GetModuleHandle(nullptr), nullptr);
    device_context_ = GetDC(window_handle_);

    Ren::g_win = window_handle_;

    try {
        Viewer::PrepareAssets("pc");
        log_ = std::make_unique<LogStdout>();
        viewer_ = std::make_unique<Viewer>(w, h, app_params, log_.get());
        input_manager_ = viewer_->input_manager();
        Win32Input::Init(this, input_manager_, window_handle_);
    } catch (std::exception &e) {
        fprintf(stderr, "%s", e.what());
        return -1;
    }

    return 0;
}

void DummyApp::Destroy() {
    OPTICK_SHUTDOWN();
    Win32Input::Shutdown();
    viewer_ = {};

    ReleaseDC(window_handle_, device_context_);
    device_context_ = nullptr;
    DestroyWindow(window_handle_);
    window_handle_ = nullptr;

    UnregisterClass("MainWindowClass", GetModuleHandle(nullptr));
}

int DummyApp::Run(int argc, char *argv[]) {
    // Draft tool: raw HID report dump for controller-layout validation
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--hid-probe") == 0) {
            Eng::HidProbeRun(1800);
            return 0;
        }
    }

    int w = 1920, h = 1080;
    fullscreen_ = false;
    AppParams app_params;
    ParseArgs(argc, argv, w, h, app_params);
    novsync_ = app_params.novsync;

    if (Init(w, h, app_params) < 0) {
        return -1;
    }

    __itt_thread_set_name("Main Thread");

    while (!viewer_->terminated) {
        OPTICK_FRAME("Main Thread");
        __itt_frame_begin_v3(__g_itt_domain, nullptr);

        MSG msg;
        while (PeekMessage(&msg, nullptr, NULL, NULL, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                viewer_->terminated = true;
            } else {
                // WM_CHAR (TextInput events) is only generated from key messages here
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
        }

        this->Frame();

        __itt_frame_end_v3(__g_itt_domain, nullptr);
    }

    const int exit_status = viewer_->exit_status;

    this->Destroy();

    return exit_status;
}

void DummyApp::PollEvents() {}
