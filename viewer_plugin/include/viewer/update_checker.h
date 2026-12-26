#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace viewer {

// Thread-safe WinHTTP session cancellation controller so closing the viewer
// aborts any in-flight GitHub request immediately without double-closing handles.
struct CancelableWinHttp {
    std::atomic<bool> cancelled{false};
    std::mutex mtx;
    void* session = nullptr;

    void SetSession(void* h) noexcept;
    void ClearAndCloseSession() noexcept;
    void Cancel() noexcept;
};

struct UpdateCheckResult {
    bool ok = false;
    bool cancelled = false;
    bool updateAvailable = false;
    bool manual = false;
    std::wstring latestVersion;
    std::wstring downloadUrl;
    std::wstring statusMessage;
};

[[nodiscard]] uint64_t CurrentUnixTimeSeconds() noexcept;

[[nodiscard]] bool ParseSemVer(std::wstring_view text, int& major, int& minor, int& patch) noexcept;

[[nodiscard]] bool IsRemoteVersionNewer(
    std::wstring_view remoteVersion,
    uint16_t curMajor,
    uint16_t curMinor,
    uint16_t curPatch) noexcept;

// Checks GitHub Releases API (releases/latest) and version.json on main branch
// for a newer version of DOpus Sound Editor for Ableton.
[[nodiscard]] UpdateCheckResult CheckGitHubForUpdates(
    const std::shared_ptr<CancelableWinHttp>& cancelCtrl);

} // namespace viewer
