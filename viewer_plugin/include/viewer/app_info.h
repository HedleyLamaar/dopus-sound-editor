#pragma once

#include <windows.h>

#include <cstdint>
#include <string_view>

namespace viewer {

inline constexpr uint16_t kAppVersionMajor = 1;
inline constexpr uint16_t kAppVersionMinor = 0;
inline constexpr uint16_t kAppVersionPatch = 0;

inline constexpr DWORD kAppVersionHigh =
    (static_cast<DWORD>(kAppVersionMajor) << 16) | kAppVersionMinor;
inline constexpr DWORD kAppVersionLow =
    (static_cast<DWORD>(kAppVersionPatch) << 16);

inline constexpr std::wstring_view kAppVersionString = L"1.0.0";
inline constexpr std::wstring_view kAppName = L"DOpus Sound Editor for Ableton";
inline constexpr std::wstring_view kSuiteName = L"DOpus Sound Editor for Ableton";
inline constexpr std::wstring_view kAuthorName = L"Berkeley Goodloe";
inline constexpr std::wstring_view kGitHubOwner = L"HedleyLamaar";
inline constexpr std::wstring_view kGitHubRepo = L"dopus-ableton-suite";
inline constexpr std::wstring_view kGitHubRepoUrl =
    L"https://github.com/HedleyLamaar/dopus-ableton-suite";
inline constexpr std::wstring_view kGitHubReleasesUrl =
    L"https://github.com/HedleyLamaar/dopus-ableton-suite/releases/latest";
inline constexpr std::wstring_view kUsePolicyUrl =
    L"https://github.com/HedleyLamaar/dopus-ableton-suite/blob/main/LICENSE.md";

} // namespace viewer
