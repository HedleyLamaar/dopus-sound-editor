#pragma once

#include <windows.h>
#include <combaseapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <format>
#include <iterator>
#include <string>

namespace viewer {

struct ViewerSettings {
    bool showTooltips = true;
    bool showShortcutHints = true;
    bool snapZeroCrossing = true;
    bool microFadesOnDrag = true;
    bool loudnessMatchEnabled = false;
    bool autoPlayOnSelect = false;
    bool followPlayhead = true;
    bool autoSaveBpmKeyMetadata = false;
    bool confirmSliceSaveInPlace = true;    // Confirm popup when left-clicking SLICES to save into source folder
    bool infoBoxOpen = true;                // Info card defaults open when active; collapsible from bottom-right footer
    bool mixerBoxOpen = false;              // Mixer card defaults collapsed on first run; collapsible from bottom-left footer
    float mixerVolume = 1.0f;               // 0.0f .. 1.0f (-inf .. 0.0 dB, quadratic perceptual taper)
    float mixerPan = 0.0f;                  // -1.0f .. +1.0f (50L .. C .. 50R)
    bool convertLoadAfter = false;          // Load converted file in viewer after conversion completes
    float normalizeTargetDbfs = -0.1f;      // -0.1f, -1.0f, -3.0f, or -6.0f
    float stripSilenceThresholdDbfs = -48.0f; // -60, -48, -36, -24
    float stripSilencePadMs = 5.0f;         // 0, 5, 10, 20
    float defaultFadeMs = 3.0f;             // 1, 3, 5, 10
    float markerMinLoopSec = 0.4f;          // 0.0f = disabled (always loop); default 0.4 s (0.0 .. 5.0 s)
    float infoFontSizeDip = 11.0f;          // 8.0f .. 22.0f
    float uiScale = 1.0f;                   // 0.75f .. 2.0f (overall UI zoom)
    int themeMode = 0;                      // 0 = Auto, 1 = Dark, 2 = Light
    int specDisplayMode = 0;                // 0 = Waveform, 1 = Overlay, 2 = Spectrogram
    int waveformStyle = 0;                  // 0 = Filled, 1 = Outline, 2 = Filled + Outline
    bool showWavePeak = true;
    bool showWaveRms = true;

    // 0 = use theme default; otherwise 0x00RRGGBB
    uint32_t wavePrimaryRgb = 0;
    uint32_t waveSecondaryRgb = 0;
    uint32_t wavePeakOutlineRgb = 0;
    uint32_t waveRmsOutlineRgb = 0;
    uint32_t playheadRgb = 0;
    uint32_t selectionEdgeRgb = 0;
    uint32_t selectionFillRgb = 0;

    // Cached GitHub update check metadata ([Update] section)
    uint64_t lastUpdateCheckUnix = 0;
    std::wstring latestKnownVersion;
    std::wstring latestDownloadUrl;

    [[nodiscard]] static std::wstring GetSettingsFilePath() {
        PWSTR localAppData = nullptr;
        std::wstring dir;
        if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData != nullptr) {
            dir = localAppData;
            ::CoTaskMemFree(localAppData);
        } else {
            wchar_t buf[MAX_PATH]{};
            const DWORD len = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                dir.assign(buf, len);
            }
        }
        if (dir.empty()) {
            return {};
        }
        if (dir.back() != L'\\') {
            dir.push_back(L'\\');
        }
        dir += L"DOpusAbletonSuite";
        ::CreateDirectoryW(dir.c_str(), nullptr);
        return dir + L"\\settings.ini";
    }

    void Load() noexcept {
        const std::wstring path = GetSettingsFilePath();
        if (path.empty()) {
            return;
        }
        showTooltips = ::GetPrivateProfileIntW(L"Viewer", L"ShowTooltips", 1, path.c_str()) != 0;
        showShortcutHints = ::GetPrivateProfileIntW(L"Viewer", L"ShowShortcutHints", 1, path.c_str()) != 0;
        snapZeroCrossing = ::GetPrivateProfileIntW(L"Viewer", L"SnapZeroCrossing", 1, path.c_str()) != 0;
        microFadesOnDrag = ::GetPrivateProfileIntW(L"Viewer", L"MicroFadesOnDrag", 1, path.c_str()) != 0;
        loudnessMatchEnabled = ::GetPrivateProfileIntW(L"Viewer", L"LoudnessMatchEnabled", 0, path.c_str()) != 0;
        autoPlayOnSelect = ::GetPrivateProfileIntW(L"Viewer", L"AutoPlayOnSelect", 0, path.c_str()) != 0;
        followPlayhead = ::GetPrivateProfileIntW(L"Viewer", L"FollowPlayhead", 1, path.c_str()) != 0;
        autoSaveBpmKeyMetadata = ::GetPrivateProfileIntW(L"Viewer", L"AutoSaveBpmKeyMetadata", 0, path.c_str()) != 0;
        confirmSliceSaveInPlace = ::GetPrivateProfileIntW(L"Viewer", L"ConfirmSliceSaveInPlace", 1, path.c_str()) != 0;
        infoBoxOpen = ::GetPrivateProfileIntW(L"Viewer", L"InfoBoxOpen", 1, path.c_str()) != 0;
        mixerBoxOpen = ::GetPrivateProfileIntW(L"Viewer", L"MixerBoxOpen", 0, path.c_str()) != 0;
        const int mixerVolPermille = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"MixerVolumePermille", 1000, path.c_str()));
        mixerVolume = std::clamp(static_cast<float>(mixerVolPermille) / 1000.0f, 0.0f, 1.0f);
        const int mixerPanPermille = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"MixerPanPermille", 0, path.c_str()));
        mixerPan = std::clamp(static_cast<float>(mixerPanPermille) / 1000.0f, -1.0f, 1.0f);
        convertLoadAfter = ::GetPrivateProfileIntW(L"Viewer", L"ConvertLoadAfter", 0, path.c_str()) != 0;

        const int normTenths = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"NormalizeTargetTenthsDb", static_cast<UINT>(-1), path.c_str()));
        normalizeTargetDbfs = std::clamp(static_cast<float>(normTenths) / 10.0f, -12.0f, 0.0f);

        const int stripDb = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"StripSilenceThresholdDb", static_cast<UINT>(-48), path.c_str()));
        stripSilenceThresholdDbfs = std::clamp(static_cast<float>(stripDb), -72.0f, -12.0f);

        const int stripPad = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"StripSilencePadMs", 5, path.c_str()));
        stripSilencePadMs = std::clamp(static_cast<float>(stripPad), 0.0f, 50.0f);

        const int fadeTenths = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"DefaultFadeTenthsMs", 30, path.c_str()));
        defaultFadeMs = std::clamp(static_cast<float>(fadeTenths) / 10.0f, 0.5f, 25.0f);

        const int markerMinLoopMs = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"MarkerMinLoopMs", 400, path.c_str()));
        markerMinLoopSec = std::clamp(static_cast<float>(markerMinLoopMs) / 1000.0f, 0.0f, 5.0f);

        const int infoFontTenths = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"InfoFontSizeTenthsDip", 110, path.c_str()));
        infoFontSizeDip = std::clamp(static_cast<float>(infoFontTenths) / 10.0f, 8.0f, 22.0f);

        const int uiScalePct = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"UiScalePercent", 100, path.c_str()));
        uiScale = std::clamp(static_cast<float>(uiScalePct) / 100.0f, 0.75f, 2.0f);

        themeMode = std::clamp(
            static_cast<int>(::GetPrivateProfileIntW(L"Viewer", L"ThemeMode", 0, path.c_str())), 0, 2);
        specDisplayMode = std::clamp(
            static_cast<int>(::GetPrivateProfileIntW(L"Viewer", L"SpecDisplayMode", 0, path.c_str())), 0, 2);
        waveformStyle = std::clamp(
            static_cast<int>(::GetPrivateProfileIntW(L"Viewer", L"WaveformStyle", 0, path.c_str())), 0, 2);
        showWavePeak = ::GetPrivateProfileIntW(L"Viewer", L"ShowWavePeak", 1, path.c_str()) != 0;
        showWaveRms = ::GetPrivateProfileIntW(L"Viewer", L"ShowWaveRms", 1, path.c_str()) != 0;

        wavePrimaryRgb = ::GetPrivateProfileIntW(L"Viewer", L"WavePrimaryRgb", 0, path.c_str()) & 0x00FFFFFFu;
        waveSecondaryRgb = ::GetPrivateProfileIntW(L"Viewer", L"WaveSecondaryRgb", 0, path.c_str()) & 0x00FFFFFFu;
        wavePeakOutlineRgb = ::GetPrivateProfileIntW(L"Viewer", L"WavePeakOutlineRgb", 0, path.c_str()) & 0x00FFFFFFu;
        waveRmsOutlineRgb = ::GetPrivateProfileIntW(L"Viewer", L"WaveRmsOutlineRgb", 0, path.c_str()) & 0x00FFFFFFu;
        playheadRgb = ::GetPrivateProfileIntW(L"Viewer", L"PlayheadRgb", 0, path.c_str()) & 0x00FFFFFFu;
        selectionEdgeRgb = ::GetPrivateProfileIntW(L"Viewer", L"SelectionEdgeRgb", 0, path.c_str()) & 0x00FFFFFFu;
        selectionFillRgb = ::GetPrivateProfileIntW(L"Viewer", L"SelectionFillRgb", 0, path.c_str()) & 0x00FFFFFFu;

        wchar_t buf[512]{};
        ::GetPrivateProfileStringW(L"Update", L"LastCheckUnix", L"0", buf, static_cast<DWORD>(std::size(buf)), path.c_str());
        lastUpdateCheckUnix = std::wcstoull(buf, nullptr, 10);

        buf[0] = L'\0';
        ::GetPrivateProfileStringW(L"Update", L"LatestVersion", L"", buf, static_cast<DWORD>(std::size(buf)), path.c_str());
        latestKnownVersion = buf;

        buf[0] = L'\0';
        ::GetPrivateProfileStringW(L"Update", L"DownloadUrl", L"", buf, static_cast<DWORD>(std::size(buf)), path.c_str());
        latestDownloadUrl = buf;
    }

    void Save() const noexcept {
        const std::wstring path = GetSettingsFilePath();
        if (path.empty()) {
            return;
        }
        auto writeInt = [&](const wchar_t* key, int val) {
            const std::wstring s = std::to_wstring(val);
            ::WritePrivateProfileStringW(L"Viewer", key, s.c_str(), path.c_str());
        };
        auto writeUint = [&](const wchar_t* key, uint32_t val) {
            const std::wstring s = std::to_wstring(val & 0x00FFFFFFu);
            ::WritePrivateProfileStringW(L"Viewer", key, s.c_str(), path.c_str());
        };

        writeInt(L"ShowTooltips", showTooltips ? 1 : 0);
        writeInt(L"ShowShortcutHints", showShortcutHints ? 1 : 0);
        writeInt(L"SnapZeroCrossing", snapZeroCrossing ? 1 : 0);
        writeInt(L"MicroFadesOnDrag", microFadesOnDrag ? 1 : 0);
        writeInt(L"LoudnessMatchEnabled", loudnessMatchEnabled ? 1 : 0);
        writeInt(L"AutoPlayOnSelect", autoPlayOnSelect ? 1 : 0);
        writeInt(L"FollowPlayhead", followPlayhead ? 1 : 0);
        writeInt(L"AutoSaveBpmKeyMetadata", autoSaveBpmKeyMetadata ? 1 : 0);
        writeInt(L"ConfirmSliceSaveInPlace", confirmSliceSaveInPlace ? 1 : 0);
        writeInt(L"InfoBoxOpen", infoBoxOpen ? 1 : 0);
        writeInt(L"MixerBoxOpen", mixerBoxOpen ? 1 : 0);
        writeInt(L"MixerVolumePermille", static_cast<int>(std::lround(std::clamp(mixerVolume, 0.0f, 1.0f) * 1000.0f)));
        writeInt(L"MixerPanPermille", static_cast<int>(std::lround(std::clamp(mixerPan, -1.0f, 1.0f) * 1000.0f)));
        writeInt(L"ConvertLoadAfter", convertLoadAfter ? 1 : 0);
        writeInt(L"NormalizeTargetTenthsDb", static_cast<int>(normalizeTargetDbfs * 10.0f));
        writeInt(L"StripSilenceThresholdDb", static_cast<int>(stripSilenceThresholdDbfs));
        writeInt(L"StripSilencePadMs", static_cast<int>(stripSilencePadMs));
        writeInt(L"DefaultFadeTenthsMs", static_cast<int>(defaultFadeMs * 10.0f));
        writeInt(L"MarkerMinLoopMs", static_cast<int>(std::lround(std::clamp(markerMinLoopSec, 0.0f, 5.0f) * 1000.0f)));
        writeInt(L"InfoFontSizeTenthsDip", static_cast<int>(infoFontSizeDip * 10.0f + 0.5f));
        writeInt(L"UiScalePercent", static_cast<int>(uiScale * 100.0f + 0.5f));
        writeInt(L"ThemeMode", themeMode);
        writeInt(L"SpecDisplayMode", specDisplayMode);
        writeInt(L"WaveformStyle", waveformStyle);
        writeInt(L"ShowWavePeak", showWavePeak ? 1 : 0);
        writeInt(L"ShowWaveRms", showWaveRms ? 1 : 0);
        writeUint(L"WavePrimaryRgb", wavePrimaryRgb);
        writeUint(L"WaveSecondaryRgb", waveSecondaryRgb);
        writeUint(L"WavePeakOutlineRgb", wavePeakOutlineRgb);
        writeUint(L"WaveRmsOutlineRgb", waveRmsOutlineRgb);
        writeUint(L"PlayheadRgb", playheadRgb);
        writeUint(L"SelectionEdgeRgb", selectionEdgeRgb);
        writeUint(L"SelectionFillRgb", selectionFillRgb);

        const std::wstring lastCheckStr = std::to_wstring(lastUpdateCheckUnix);
        ::WritePrivateProfileStringW(L"Update", L"LastCheckUnix", lastCheckStr.c_str(), path.c_str());
        ::WritePrivateProfileStringW(L"Update", L"LatestVersion", latestKnownVersion.c_str(), path.c_str());
        ::WritePrivateProfileStringW(L"Update", L"DownloadUrl", latestDownloadUrl.c_str(), path.c_str());
    }
};

} // namespace viewer
