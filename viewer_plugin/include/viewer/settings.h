#pragma once

#include <windows.h>
#include <combaseapi.h>
#include <shlobj.h>

#include <algorithm>
#include <format>
#include <string>

namespace viewer {

struct ViewerSettings {
    bool showTooltips = true;
    bool snapZeroCrossing = true;
    bool microFadesOnDrag = true;
    float normalizeTargetDbfs = -0.1f; // -0.1f or -3.0f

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
        snapZeroCrossing = ::GetPrivateProfileIntW(L"Viewer", L"SnapZeroCrossing", 1, path.c_str()) != 0;
        microFadesOnDrag = ::GetPrivateProfileIntW(L"Viewer", L"MicroFadesOnDrag", 1, path.c_str()) != 0;
        const int normTenths = static_cast<int>(
            ::GetPrivateProfileIntW(L"Viewer", L"NormalizeTargetTenthsDb", static_cast<UINT>(-1), path.c_str()));
        if (normTenths <= -30) {
            normalizeTargetDbfs = -3.0f;
        } else {
            normalizeTargetDbfs = -0.1f;
        }
    }

    void Save() const noexcept {
        const std::wstring path = GetSettingsFilePath();
        if (path.empty()) {
            return;
        }
        ::WritePrivateProfileStringW(L"Viewer", L"ShowTooltips", showTooltips ? L"1" : L"0", path.c_str());
        ::WritePrivateProfileStringW(L"Viewer", L"SnapZeroCrossing", snapZeroCrossing ? L"1" : L"0", path.c_str());
        ::WritePrivateProfileStringW(L"Viewer", L"MicroFadesOnDrag", microFadesOnDrag ? L"1" : L"0", path.c_str());
        const std::wstring normStr = (normalizeTargetDbfs <= -2.0f) ? L"-30" : L"-1";
        ::WritePrivateProfileStringW(L"Viewer", L"NormalizeTargetTenthsDb", normStr.c_str(), path.c_str());
    }
};

} // namespace viewer
