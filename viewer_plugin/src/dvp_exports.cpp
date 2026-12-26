#include "ableton_core/als_parser.h"
#include "ableton_core/audio_buffer.h"
#include "viewer/app_info.h"
#include "viewer/waveform_window.h"

#include <windows.h>

#if __has_include("viewer plugins.h")
#include "viewer plugins.h"
#elif __has_include("viewer_plugins.h")
#include "viewer_plugins.h"
#else
#error "Official Directory Opus Plugin SDK header ('viewer plugins.h') not found. Place it in third_party/dopus_sdk/."
#endif

#include <algorithm>
#include <cwchar>
#include <string_view>

namespace {

HINSTANCE g_dllInstance = nullptr;

// Unique GUID generated for the Ableton Live 12 Waveform Viewer Plugin.
// {6B4C89E1-7A2F-4E3D-9B18-C4F2A7D5E831}
constexpr GUID kPluginGuid = {
    0x6b4c89e1, 0x7a2f, 0x4e3d,
    {0x9b, 0x18, 0xc4, 0xf2, 0xa7, 0xd5, 0xe8, 0x31}
};

constexpr DWORD kPluginVersionHigh = viewer::kAppVersionHigh;
constexpr DWORD kPluginVersionLow  = viewer::kAppVersionLow;

constexpr std::wstring_view kHandledExtensions = L".wav;.wave;.flac;.aiff;.aif;.aifc;.mp3;.ogg;.als";
constexpr std::wstring_view kPluginName        = viewer::kAppName;
constexpr std::wstring_view kPluginDescription = L"Direct2D audio waveform, quick DSP, format converter, drag-to-Ableton, WASAPI audition & .als Project X-Ray viewer (Windows x64).";
constexpr std::wstring_view kPluginCopyright   = viewer::kAuthorName;
constexpr std::wstring_view kPluginUrl         = viewer::kGitHubRepoUrl;

#ifdef DVPMajorType_Sound
constexpr UINT kPluginMajorType = DVPMajorType_Sound;
#else
constexpr UINT kPluginMajorType = DVPMajorType_Other;
#endif

void CopyToSdkBuffer(LPWSTR dst, UINT maxChars, std::wstring_view src) noexcept {
    if (dst == nullptr || maxChars == 0) {
        return;
    }
    const size_t copyLen = std::min<size_t>(src.size(), static_cast<size_t>(maxChars - 1));
    if (copyLen > 0) {
        std::wmemcpy(dst, src.data(), copyLen);
    }
    dst[copyLen] = L'\0';
}

bool HandleDOpusViewerMessage(
    viewer::WaveformWindow& self,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    LRESULT& outResult) {
#ifndef DVPLUGINMSG_SETDARKMODE
    (void)wParam;
#endif
    switch (msg) {
        case DVPLUGINMSG_LOAD: {
            const auto* filePath = reinterpret_cast<LPCWSTR>(lParam);
            if (filePath != nullptr && *filePath != L'\0') {
                self.LoadFileAsync(filePath);
                outResult = TRUE;
            } else {
                self.Clear();
                outResult = FALSE;
            }
            return true;
        }

        case DVPLUGINMSG_CLEAR: {
            self.Clear();
            outResult = 0;
            return true;
        }

#ifdef DVPLUGINMSG_RESIZE
        case DVPLUGINMSG_RESIZE: {
            const auto* rc = reinterpret_cast<const RECT*>(lParam);
            if (rc != nullptr && self.GetHwnd() != nullptr) {
                ::SetWindowPos(
                    self.GetHwnd(),
                    nullptr,
                    rc->left,
                    rc->top,
                    std::max<LONG>(1, rc->right - rc->left),
                    std::max<LONG>(1, rc->bottom - rc->top),
                    SWP_NOZORDER | SWP_NOACTIVATE);
            }
            outResult = 0;
            return true;
        }
#endif

#ifdef DVPLUGINMSG_SETDARKMODE
        case DVPLUGINMSG_SETDARKMODE: {
            self.SetDarkMode(wParam != 0);
            outResult = 0;
            return true;
        }
#endif

        default:
            return false;
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_dllInstance = hinstDLL;
        ::DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

extern "C" {

BOOL DVP_Init(void) {
    return viewer::WaveformWindow::RegisterWindowClass(g_dllInstance) ? TRUE : FALSE;
}

void DVP_Uninit(void) {
    viewer::WaveformWindow::UnregisterWindowClass(g_dllInstance);
}

BOOL DVP_IdentifyW(LPVIEWERPLUGININFOW lpVPInfo) {
    if (lpVPInfo == nullptr) {
        return FALSE;
    }

    lpVPInfo->dwFlags = DVPFIF_ExtensionsOnly;
    lpVPInfo->dwVersionHigh = kPluginVersionHigh;
    lpVPInfo->dwVersionLow = kPluginVersionLow;

    CopyToSdkBuffer(lpVPInfo->lpszHandleExts, lpVPInfo->cchHandleExtsMax, kHandledExtensions);
    CopyToSdkBuffer(lpVPInfo->lpszName, lpVPInfo->cchNameMax, kPluginName);
    CopyToSdkBuffer(lpVPInfo->lpszDescription, lpVPInfo->cchDescriptionMax, kPluginDescription);
    CopyToSdkBuffer(lpVPInfo->lpszCopyright, lpVPInfo->cchCopyrightMax, kPluginCopyright);
    CopyToSdkBuffer(lpVPInfo->lpszURL, lpVPInfo->cchURLMax, kPluginUrl);

    lpVPInfo->dwlMinFileSize = 0;
    lpVPInfo->dwlMaxFileSize = 512ULL * 1024ULL * 1024ULL; // 512 MB max in-memory decode
    lpVPInfo->dwlMinPreviewFileSize = 0;
    lpVPInfo->dwlMaxPreviewFileSize = 512ULL * 1024ULL * 1024ULL;
    lpVPInfo->uiMajorFileType = kPluginMajorType;
    lpVPInfo->idPlugin = kPluginGuid;

    return TRUE;
}

BOOL DVP_IdentifyFileW(
    HWND /*hWnd*/,
    LPWSTR lpszName,
    LPVIEWERPLUGINFILEINFOW lpVPFileInfo,
    HANDLE /*hAbortEvent*/) {
    if (lpszName == nullptr || lpVPFileInfo == nullptr) {
        return FALSE;
    }

    const bool isAudio = ableton_core::IsSupportedAudioExtension(lpszName);
    const bool isAls = !isAudio && ableton_core::IsAlsExtension(lpszName);
    if (!isAudio && !isAls) {
        return FALSE;
    }

    lpVPFileInfo->dwFlags = DVPFIF_CanReturnViewer;
    lpVPFileInfo->wMajorType = static_cast<WORD>(isAls ? DVPMajorType_Other : kPluginMajorType);
    lpVPFileInfo->wMinorType = 0;
    lpVPFileInfo->szImageSize.cx = 0;
    lpVPFileInfo->szImageSize.cy = 0;
    lpVPFileInfo->iNumBits = 0;

    if (lpVPFileInfo->lpszInfo != nullptr && lpVPFileInfo->cchInfoMax > 0) {
        lpVPFileInfo->lpszInfo[0] = L'\0';
    }

    return TRUE;
}

HWND DVP_CreateViewer(HWND hWndParent, LPRECT lpRc, DWORD dwFlags) {
    RECT initialRect{0, 0, 480, 240};
    if (lpRc != nullptr) {
        initialRect = *lpRc;
    }

    const bool isPreviewPane = (dwFlags & DVPCVF_Preview) != 0;
    return viewer::WaveformWindow::Create(
        g_dllInstance,
        hWndParent,
        initialRect,
        isPreviewPane,
        &HandleDOpusViewerMessage);
}

} // extern "C"
