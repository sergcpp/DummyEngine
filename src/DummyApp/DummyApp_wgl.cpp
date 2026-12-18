#include "DummyApp.h"

#include <vtune/ittnotify.h>
__itt_domain *__g_itt_domain = __itt_domain_create("Global");

#include <Ren/Gl/GL.h>

#ifdef _MSC_VER
#pragma warning(disable : 4996)
#endif

#include <cctype>

#include <iostream>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include <Eng/ViewerBase.h>
#include <Eng/input/InputManager.h>
#include <Sys/DynLib.h>
#include <Sys/ThreadWorker.h>
#include <Sys/Time_.h>

#include "../DummyLib/Viewer.h"
#include "Win32Input.h"
#include "resource.h"

namespace {
DummyApp *g_app = nullptr;

class AuxGfxThread : public Sys::ThreadWorker {
    HDC device_ctx_;
    HGLRC gl_ctx_;

  public:
    AuxGfxThread(HDC device_ctx, HGLRC gl_ctx) : device_ctx_(device_ctx), gl_ctx_(gl_ctx) {
        AddTask([this]() {
            __itt_thread_set_name("AuxGfxThread");
            ::wglMakeCurrent(device_ctx_, gl_ctx_);
        });
    }

    ~AuxGfxThread() override { AddTask(::wglMakeCurrent, nullptr, nullptr); }
};
} // namespace

extern "C" {
// Enable High Performance Graphics while using Integrated Graphics
DLL_EXPORT int32_t NvOptimusEnablement = 0x00000001;     // Nvidia
DLL_EXPORT int AmdPowerXpressRequestHighPerformance = 1; // AMD
}

typedef BOOL(WINAPI *PFNWGLCHOOSEPIXELFORMATARBPROC)(HDC hdc, const int *piAttribIList, const FLOAT *pfAttribFList,
                                                     UINT nMaxFormats, int *piFormats, UINT *nNumFormats);
typedef HGLRC(WINAPI *PFNWGLCREATECONTEXTATTRIBSARBPROC)(HDC hDC, HGLRC hShareContext, const int *attribList);
typedef BOOL(WINAPI *PFNWGLSWAPINTERVALEXTPROC)(int interval);

#define WGL_DRAW_TO_WINDOW_ARB 0x2001
#define WGL_ACCELERATION_ARB 0x2003
#define WGL_SUPPORT_OPENGL_ARB 0x2010
#define WGL_DOUBLE_BUFFER_ARB 0x2011
#define WGL_PIXEL_TYPE_ARB 0x2013
#define WGL_COLOR_BITS_ARB 0x2014
#define WGL_ALPHA_BITS_ARB 0x201B
#define WGL_DEPTH_BITS_ARB 0x2022
#define WGL_STENCIL_BITS_ARB 0x2023
#define WGL_FULL_ACCELERATION_ARB 0x2027
#define WGL_TYPE_RGBA_ARB 0x202B

#define WGL_CONTEXT_MAJOR_VERSION_ARB 0x2091
#define WGL_CONTEXT_MINOR_VERSION_ARB 0x2092

#define WGL_CONTEXT_PROFILE_MASK_ARB 0x9126
#define WGL_CONTEXT_CORE_PROFILE_BIT_ARB 0x00000001

#define WGL_CONTEXT_FLAGS_ARB 0x2094
#define WGL_CONTEXT_DEBUG_BIT_ARB 0x0001

DummyApp::DummyApp() { g_app = this; }

DummyApp::~DummyApp() {}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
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
    BOOL ret = ::AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW | WS_VISIBLE, false);
    if (!ret) {
        return -1;
    }

    HWND fake_window = ::CreateWindowEx(NULL, "MainWindowClass", "View", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                        CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                        GetModuleHandle(nullptr), nullptr);

    HDC fake_dc = GetDC(fake_window);

    PIXELFORMATDESCRIPTOR pixel_format = {};
    pixel_format.nSize = sizeof(pixel_format);
    pixel_format.nVersion = 1;
    pixel_format.dwFlags = PFD_SUPPORT_OPENGL;
    pixel_format.iPixelType = PFD_TYPE_RGBA;
    pixel_format.cColorBits = 24;
    pixel_format.cAlphaBits = 8;
    pixel_format.cDepthBits = 0;

    int pix_format_id = ChoosePixelFormat(fake_dc, &pixel_format);
    if (pix_format_id == 0) {
        std::cerr << "ChoosePixelFormat() failed\n";
        return -1;
    }

    if (!SetPixelFormat(fake_dc, pix_format_id, &pixel_format)) {
        std::cerr << "SetPixelFormat() failed\n";
        return -1;
    }

    HGLRC fake_rc = wglCreateContext(fake_dc);

    if (!fake_rc) {
        std::cerr << "wglCreateContext() failed\n";
        return -1;
    }

    if (!wglMakeCurrent(fake_dc, fake_rc)) {
        std::cerr << "wglMakeCurrent() failed\n";
        return -1;
    }

    PFNWGLCHOOSEPIXELFORMATARBPROC wglChoosePixelFormatARB = nullptr;
    wglChoosePixelFormatARB =
        reinterpret_cast<PFNWGLCHOOSEPIXELFORMATARBPROC>(wglGetProcAddress("wglChoosePixelFormatARB"));
    if (wglChoosePixelFormatARB == nullptr) {
        std::cerr << "wglGetProcAddress() failed\n";
        return -1;
    }

    PFNWGLCREATECONTEXTATTRIBSARBPROC wglCreateContextAttribsARB = nullptr;
    wglCreateContextAttribsARB =
        reinterpret_cast<PFNWGLCREATECONTEXTATTRIBSARBPROC>(wglGetProcAddress("wglCreateContextAttribsARB"));
    if (wglCreateContextAttribsARB == nullptr) {
        std::cerr << "wglGetProcAddress() failed\n";
        return -1;
    }

    PFNWGLSWAPINTERVALEXTPROC wglSwapIntervalEXT = nullptr;
    wglSwapIntervalEXT = reinterpret_cast<PFNWGLSWAPINTERVALEXTPROC>(wglGetProcAddress("wglSwapIntervalEXT"));

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    if (!app_params.ref_name.empty()) {
        style &= ~WS_THICKFRAME;
        style &= ~WS_MINIMIZEBOX;
        style &= ~WS_MAXIMIZEBOX;
    }
    if (app_params.noshow) {
        style &= ~WS_VISIBLE;
    }

    window_handle_ = ::CreateWindowEx(NULL, "MainWindowClass", "View [OpenGL]", style, CW_USEDEFAULT, CW_USEDEFAULT,
                                      rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
                                      GetModuleHandle(nullptr), nullptr);
    device_context_ = GetDC(window_handle_);

    static const int pixel_attribs[] = {WGL_DRAW_TO_WINDOW_ARB,
                                        GL_TRUE,
                                        WGL_SUPPORT_OPENGL_ARB,
                                        GL_TRUE,
                                        WGL_DOUBLE_BUFFER_ARB,
                                        GL_TRUE,
                                        WGL_PIXEL_TYPE_ARB,
                                        WGL_TYPE_RGBA_ARB,
                                        WGL_ACCELERATION_ARB,
                                        WGL_FULL_ACCELERATION_ARB,
                                        WGL_COLOR_BITS_ARB,
                                        24,
                                        WGL_DEPTH_BITS_ARB,
                                        0,
                                        0};

    UINT format_count;
    BOOL status = wglChoosePixelFormatARB(device_context_, pixel_attribs, nullptr, 1, &pix_format_id, &format_count);

    if (!status || format_count == 0) {
        std::cerr << "wglChoosePixelFormatARB() failed\n";
        return -1;
    }

    PIXELFORMATDESCRIPTOR PFD;
    const int res = DescribePixelFormat(device_context_, pix_format_id, sizeof(PFD), &PFD);
    if (!res) {
        std::cerr << "DescribePixelFormat() failed\n";
        return -1;
    }
    ret = SetPixelFormat(device_context_, pix_format_id, &PFD);
    if (!ret) {
        std::cerr << "SetPixelFormat() failed\n";
        return -1;
    }

    int context_attribs[] = {WGL_CONTEXT_MAJOR_VERSION_ARB, 4,
                             WGL_CONTEXT_MINOR_VERSION_ARB, 3,
                             WGL_CONTEXT_PROFILE_MASK_ARB,  WGL_CONTEXT_CORE_PROFILE_BIT_ARB,
                             WGL_CONTEXT_FLAGS_ARB,         0, 0};
    if (app_params.validation_level > 0) {
        context_attribs[std::size(context_attribs) - 2] |= WGL_CONTEXT_DEBUG_BIT_ARB;
    }

    gl_ctx_main_ = wglCreateContextAttribsARB(device_context_, 0, context_attribs);
    if (!gl_ctx_main_) {
        std::cerr << "wglCreateContextAttribsARB() failed (gl_ctx_main_)\n";
        return -1;
    }
    gl_ctx_aux_ = wglCreateContextAttribsARB(device_context_, gl_ctx_main_, context_attribs);
    if (!gl_ctx_aux_) {
        std::cerr << "wglCreateContextAttribsARB() failed (gl_ctx_aux_)\n";
        return -1;
    }

    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(fake_rc);
    ReleaseDC(fake_window, fake_dc);
    DestroyWindow(fake_window);
    if (!wglMakeCurrent(device_context_, gl_ctx_main_)) {
        std::cerr << "wglMakeCurrent() failed\n";
        return -1;
    }

    if (wglSwapIntervalEXT) {
        wglSwapIntervalEXT(0);
    }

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
    Win32Input::Shutdown();
    viewer_ = {};

    wglMakeCurrent(nullptr, nullptr);
    if (wglDeleteContext(gl_ctx_aux_) != TRUE) {
        std::cerr << "wglDeleteContext failed\n";
    }
    gl_ctx_aux_ = nullptr;
    if (wglDeleteContext(gl_ctx_main_) != TRUE) {
        std::cerr << "wglDeleteContext failed\n";
    }
    gl_ctx_main_ = nullptr;

    ReleaseDC(window_handle_, device_context_);
    device_context_ = nullptr;
    DestroyWindow(window_handle_);
    window_handle_ = nullptr;

    UnregisterClass("MainWindowClass", GetModuleHandle(nullptr));
}

int DummyApp::Run(int argc, char *argv[]) {
    int w = 1920, h = 1080;
    fullscreen_ = false;
    AppParams app_params;
    ParseArgs(argc, argv, w, h, app_params);

    if (Init(w, h, app_params) < 0) {
        return -1;
    }

    __itt_thread_set_name("Main Thread");

    while (!viewer_->terminated) {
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

        SwapBuffers(device_context_);

        __itt_frame_end_v3(__g_itt_domain, nullptr);
    }

    const int exit_status = viewer_->exit_status;

    this->Destroy();

    return exit_status;
}

void DummyApp::PollEvents() {}
