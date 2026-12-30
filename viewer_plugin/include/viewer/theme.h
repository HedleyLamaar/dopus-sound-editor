#pragma once

#include <windows.h>
#include <d2d1.h>

#include <cstdint>

namespace viewer {

struct ViewerTheme {
    bool isDark = true;

    D2D1_COLOR_F background{};
    D2D1_COLOR_F toolbarBg{};
    D2D1_COLOR_F dspBarBg{};
    D2D1_COLOR_F canvasBg{};
    D2D1_COLOR_F rulerBg{};
    D2D1_COLOR_F border{};
    D2D1_COLOR_F gridLine{};
    D2D1_COLOR_F centerLine{};
    D2D1_COLOR_F textPrimary{};
    D2D1_COLOR_F textSecondary{};
    D2D1_COLOR_F textDisabled{};
    D2D1_COLOR_F wavePeak{};
    D2D1_COLOR_F waveRms{};
    D2D1_COLOR_F wavePeakOutline{};
    D2D1_COLOR_F waveRmsOutline{};
    D2D1_COLOR_F selectionFill{};
    D2D1_COLOR_F selectionBorder{};
    D2D1_COLOR_F playhead{};
    D2D1_COLOR_F accent{};
    D2D1_COLOR_F dragPillBg{};
    D2D1_COLOR_F dragPillHover{};
    D2D1_COLOR_F buttonBg{};
    D2D1_COLOR_F buttonHover{};
    D2D1_COLOR_F buttonActive{};
    D2D1_COLOR_F buttonDisabled{};
    D2D1_COLOR_F clipWarning{};
    D2D1_COLOR_F successText{};
    D2D1_COLOR_F marker{};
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
        .dspBarBg = RgbHex(0x212124),
        .canvasBg = RgbHex(0x18181A),
        .rulerBg = RgbHex(0x202022),
        .border = RgbHex(0x3A3A3D),
        .gridLine = RgbHex(0x2C2C30),
        .centerLine = RgbHex(0x3D3D42),
        .textPrimary = RgbHex(0xE8E8EC),
        .textSecondary = RgbHex(0x9A9AA3),
        .textDisabled = RgbHex(0x5E5E66),
        .wavePeak = RgbHex(0x4EA1D3, 0.85f),
        .waveRms = RgbHex(0x88CCF1, 0.95f),
        .wavePeakOutline = RgbHex(0x7CC8F8, 0.98f),
        .waveRmsOutline = RgbHex(0xFFE082, 0.95f),
        .selectionFill = RgbHex(0xFF764D, 0.22f),
        .selectionBorder = RgbHex(0xFF764D, 0.95f),
        .playhead = RgbHex(0xFF764D),
        .accent = RgbHex(0xFF764D),
        .dragPillBg = RgbHex(0x2B5B7E),
        .dragPillHover = RgbHex(0x36739E),
        .buttonBg = RgbHex(0x323236),
        .buttonHover = RgbHex(0x424249),
        .buttonActive = RgbHex(0xFF764D),
        .buttonDisabled = RgbHex(0x27272B),
        .clipWarning = RgbHex(0xF14C4C),
        .successText = RgbHex(0x6BD968),
        .marker = RgbHex(0xE6C245)
    };
}

inline ViewerTheme MakeLightTheme() noexcept {
    return ViewerTheme{
        .isDark = false,
        .background = RgbHex(0xF3F3F5),
        .toolbarBg = RgbHex(0xEAEAEF),
        .dspBarBg = RgbHex(0xEFEFF4),
        .canvasBg = RgbHex(0xFFFFFF),
        .rulerBg = RgbHex(0xF5F5F7),
        .border = RgbHex(0xCFCFD6),
        .gridLine = RgbHex(0xE6E6EC),
        .centerLine = RgbHex(0xD0D0D8),
        .textPrimary = RgbHex(0x1B1B1F),
        .textSecondary = RgbHex(0x5A5A64),
        .textDisabled = RgbHex(0xA4A4AE),
        .wavePeak = RgbHex(0x2B7BB9, 0.78f),
        .waveRms = RgbHex(0x165383, 0.92f),
        .wavePeakOutline = RgbHex(0x155A92, 0.98f),
        .waveRmsOutline = RgbHex(0xC26A00, 0.95f),
        .selectionFill = RgbHex(0xE04F26, 0.18f),
        .selectionBorder = RgbHex(0xE04F26, 0.92f),
        .playhead = RgbHex(0xE04F26),
        .accent = RgbHex(0xE04F26),
        .dragPillBg = RgbHex(0x2B7BB9),
        .dragPillHover = RgbHex(0x216396),
        .buttonBg = RgbHex(0xDFDFE6),
        .buttonHover = RgbHex(0xCFCFD9),
        .buttonActive = RgbHex(0xE04F26),
        .buttonDisabled = RgbHex(0xE8E8EE),
        .clipWarning = RgbHex(0xD1242F),
        .successText = RgbHex(0x1F7A2E),
        .marker = RgbHex(0xB88200)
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
    const COLORREF bg = ::GetSysColor(COLOR_WINDOW);
    const int luma = (GetRValue(bg) * 299 + GetGValue(bg) * 587 + GetBValue(bg) * 114) / 1000;
    return luma < 128;
}

inline ViewerTheme DetectSystemTheme() noexcept {
    return IsSystemDarkModeEnabled() ? MakeDarkTheme() : MakeLightTheme();
}

inline void ApplyCustomWaveformColors(
    ViewerTheme& theme,
    uint32_t primaryRgb,
    uint32_t secondaryRgb,
    uint32_t peakOutlineRgb = 0,
    uint32_t rmsOutlineRgb = 0,
    uint32_t playheadRgb = 0,
    uint32_t selectionEdgeRgb = 0,
    uint32_t selectionFillRgb = 0) noexcept {
    if (primaryRgb != 0) {
        theme.wavePeak = RgbHex(primaryRgb, theme.isDark ? 0.88f : 0.80f);
    }
    if (secondaryRgb != 0) {
        theme.waveRms = RgbHex(secondaryRgb, 0.95f);
    }
    if (peakOutlineRgb != 0) {
        theme.wavePeakOutline = RgbHex(peakOutlineRgb, 0.98f);
    }
    if (rmsOutlineRgb != 0) {
        theme.waveRmsOutline = RgbHex(rmsOutlineRgb, 0.95f);
    }
    if (playheadRgb != 0) {
        theme.playhead = RgbHex(playheadRgb, 1.0f);
    }
    if (selectionEdgeRgb != 0) {
        theme.selectionBorder = RgbHex(selectionEdgeRgb, theme.isDark ? 0.95f : 0.92f);
    }
    if (selectionFillRgb != 0) {
        theme.selectionFill = RgbHex(selectionFillRgb, theme.isDark ? 0.22f : 0.18f);
    }
}

// themeMode: 0 = Auto (follow system/DOpus), 1 = Dark, 2 = Light
inline ViewerTheme ResolveTheme(
    int themeMode,
    bool hostDarkHint,
    uint32_t primaryRgb,
    uint32_t secondaryRgb,
    uint32_t peakOutlineRgb = 0,
    uint32_t rmsOutlineRgb = 0,
    uint32_t playheadRgb = 0,
    uint32_t selectionEdgeRgb = 0,
    uint32_t selectionFillRgb = 0) noexcept {
    ViewerTheme t = (themeMode == 1)
        ? MakeDarkTheme()
        : (themeMode == 2 ? MakeLightTheme() : (hostDarkHint ? MakeDarkTheme() : MakeLightTheme()));
    ApplyCustomWaveformColors(
        t, primaryRgb, secondaryRgb, peakOutlineRgb, rmsOutlineRgb, playheadRgb, selectionEdgeRgb, selectionFillRgb);
    return t;
}

} // namespace viewer
