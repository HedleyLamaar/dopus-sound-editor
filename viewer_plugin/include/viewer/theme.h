#pragma once

#include <windows.h>
#include <d2d1.h>

#include <cstdint>

namespace viewer {

struct ViewerTheme {
    bool isDark = true;

    D2D1_COLOR_F background{};
    D2D1_COLOR_F toolbarBg{};
    D2D1_COLOR_F canvasBg{};
    D2D1_COLOR_F rulerBg{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F gridLine{};
    D2D1_COLOR_F centerLine{};
    D2D1_COLOR_F textPrimary{};
    D2D1_COLOR_F textSecondary{};
    D2D1_COLOR_F wavePeak{};
    D2D1_COLOR_F waveRms{};
    D2D1_COLOR_F playhead{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F buttonBg{};
    D2D1_COLOR_F buttonHover{};
    D2D1_COLOR_F buttonActive{};
    D2D1_COLOR_F clipWarning{};
};

inline D2D1_COLOR_F RgbHex(uint32_t rgb, float alpha = 1.0f) noexcept {
    const float r = static_cast<float>((rgb >> 16) & 0xFF) / 255.0f;
    const float g = static_cast<float>((rgb >> 8) & 0xFF) / 255.0f;
    const float b = static_cast<float>(rgb & 0xFF) / 255.0f;
    return D2D1::ColorF(r, g, b, alpha);
}

inline ViewerTheme MakeDarkTheme() noexcept {
    return ViewerTheme{
        .isDark = true,
        .background = RgbHex(0x1E1E1E),
        .toolbarBg = RgbHex(0x252526),
        .canvasBg = RgbHex(0x18181A),
        .rulerBg = RgbHex(0x202022),
        .border = RgbHex(0x3A3A3D),
        .gridLine = RgbHex(0x2C2C30),
        .centerLine = RgbHex(0x3D3D42),
        .textPrimary = RgbHex(0xE8E8EC),
        .textSecondary = RgbHex(0x9A9AA3),
        .wavePeak = RgbHex(0x4EA1D3, 0.85f),
        .waveRms = RgbHex(0x88CCF1, 0.95f),
        .playhead = RgbHex(0xFF764D),       // Ableton-inspired playhead orange
        .accent = RgbHex(0xFF764D),
        .buttonBg = RgbHex(0x323236),
        .buttonHover = RgbHex(0x404046),
        .buttonActive = RgbHex(0xFF764D),
        .clipWarning = RgbHex(0xF14C4C)
    };
}

inline ViewerTheme MakeLightTheme() noexcept {
    return ViewerTheme{
        .isDark = false,
        .background = RgbHex(0xF3F3F5),
        .toolbarBg = RgbHex(0xEAEAEF),
        .canvasBg = RgbHex(0xFFFFFF),
        .rulerBg = RgbHex(0xF5F5F7),
        .border = RgbHex(0xCFCFD6),
        .gridLine = RgbHex(0xE6E6EC),
        .centerLine = RgbHex(0xD0D0D8),
        .textPrimary = RgbHex(0x1B1B1F),
        .textSecondary = RgbHex(0x5A5A64),
        .wavePeak = RgbHex(0x2B7BB9, 0.78f),
        .waveRms = RgbHex(0x165383, 0.92f),
        .playhead = RgbHex(0xE04F26),
        .accent = RgbHex(0xE04F26),
        .buttonBg = RgbHex(0xDFDFE6),
        .buttonHover = RgbHex(0xCFCFD9),
        .buttonActive = RgbHex(0xE04F26),
        .clipWarning = RgbHex(0xD1242F)
    };
}

// Queries Windows 11's current App Theme preference (AppsUseLightTheme).
inline bool IsSystemDarkModeEnabled() noexcept {
    DWORD value = 1;
    DWORD valueSize = sizeof(value);
    const LSTATUS status = ::RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"AppsUseLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &valueSize);
    if (status == ERROR_SUCCESS) {
        return value == 0;
    }
    // Fallback: inspect standard window background luminance.
    const COLORREF bg = ::GetSysColor(COLOR_WINDOW);
    const int luma = (GetRValue(bg) * 299 + GetGValue(bg) * 587 + GetBValue(bg) * 114) / 1000;
    return luma < 128;
}

inline ViewerTheme DetectSystemTheme() noexcept {
    return IsSystemDarkModeEnabled() ? MakeDarkTheme() : MakeLightTheme();
}

} // namespace viewer
