#include "ableton_core/audio_buffer.h"
#include "ableton_core/win32_raii.h"
#include "viewer/waveform_window.h"

#include <windows.h>
#include <commdlg.h>
#include <ole2.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <string_view>

namespace {

constexpr wchar_t kSandboxClassName[] = L"DOpusAbletonSandboxHostClass";
constexpr wchar_t kBaseTitle[] = L"DOpus Ableton Waveform Sandbox (Ctrl+O to Open, Drag & Drop Audio, Space = Play/Pause)";

struct SandboxState {
    HWND hostHwnd = nullptr;
    HWND viewerHwnd = nullptr;
};

void LoadAudioIntoSandbox(SandboxState& state, std::wstring_view path) {
    if (state.viewerHwnd == nullptr || path.empty()) {
        return;
    }
    auto* view = reinterpret_cast<viewer::WaveformWindow*>(::GetWindowLongPtrW(state.viewerHwnd, GWLP_USERDATA));
    if (view != nullptr) {
        view->LoadFileAsync(path);
        const std::wstring title = std::wstring(path) + L" - DOpus Ableton Waveform Sandbox";
        ::SetWindowTextW(state.hostHwnd, title.c_str());
    }
}

void PromptOpenAudioFile(SandboxState& state) {
    std::array<wchar_t, 4096> fileBuffer{};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = state.hostHwnd;
    ofn.lpstrFilter = L"Audio & Ableton Sets (*.wav;*.flac;*.aiff;*.mp3;*.als)\0*.wav;*.wave;*.flac;*.aiff;*.aif;*.aifc;*.mp3;*.als\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = fileBuffer.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuffer.size());
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;

    if (::GetOpenFileNameW(&ofn)) {
        LoadAudioIntoSandbox(state, fileBuffer.data());
    }
}

LRESULT CALLBACK SandboxWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    SandboxState* state = nullptr;

    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        state = static_cast<SandboxState*>(cs->lpCreateParams);
        state->hostHwnd = hwnd;
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    } else {
        state = reinterpret_cast<SandboxState*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (state == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_CREATE: {
            ::DragAcceptFiles(hwnd, TRUE);
            RECT rc{};
            ::GetClientRect(hwnd, &rc);
            state->viewerHwnd = viewer::WaveformWindow::Create(
                ::GetModuleHandleW(nullptr),
                hwnd,
                rc,
                false);
            return 0;
        }

        case WM_SIZE: {
            if (state->viewerHwnd != nullptr) {
                const int w = std::max<int>(1, LOWORD(lParam));
                const int h = std::max<int>(1, HIWORD(lParam));
                ::MoveWindow(state->viewerHwnd, 0, 0, w, h, TRUE);
            }
            return 0;
        }

        case WM_SETFOCUS: {
            if (state->viewerHwnd != nullptr) {
                ::SetFocus(state->viewerHwnd);
            }
            return 0;
        }

        case WM_DROPFILES: {
            auto hDrop = reinterpret_cast<HDROP>(wParam);
            const UINT len = ::DragQueryFileW(hDrop, 0, nullptr, 0);
            if (len > 0) {
                std::wstring path(len, L'\0');
                ::DragQueryFileW(hDrop, 0, path.data(), len + 1);
                LoadAudioIntoSandbox(*state, path);
            }
            ::DragFinish(hDrop);
            return 0;
        }

        case WM_KEYDOWN: {
            if (wParam == 'O' && (::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                PromptOpenAudioFile(*state);
                return 0;
            }
            break;
        }

        case WM_DESTROY: {
            ::PostQuitMessage(0);
            return 0;
        }

        default:
            break;
    }

    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
    ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    const HRESULT oleHr = ::OleInitialize(nullptr);
    const bool oleInitialized = (oleHr == S_OK || oleHr == S_FALSE);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &SandboxWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSandboxClassName;

    if (::RegisterClassExW(&wc) == 0) {
        return 1;
    }

    auto state = std::make_unique<SandboxState>();

    HWND hwnd = ::CreateWindowExW(
        0,
        kSandboxClassName,
        kBaseTitle,
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        960,
        420,
        nullptr,
        nullptr,
        hInstance,
        state.get());

    if (hwnd == nullptr) {
        return 1;
    }

    ::ShowWindow(hwnd, nCmdShow);
    ::UpdateWindow(hwnd);

    // Optional command-line file path support.
    if (lpCmdLine != nullptr && *lpCmdLine != L'\0') {
        std::wstring arg(lpCmdLine);
        if (arg.size() >= 2 && arg.front() == L'"' && arg.back() == L'"') {
            arg = arg.substr(1, arg.size() - 2);
        }
        LoadAudioIntoSandbox(*state, arg);
    }

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == 'O' && (::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            PromptOpenAudioFile(*state);
            continue;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    viewer::WaveformWindow::UnregisterWindowClass(hInstance);
    if (oleInitialized) {
        ::OleUninitialize();
    }
    return static_cast<int>(msg.wParam);
}
