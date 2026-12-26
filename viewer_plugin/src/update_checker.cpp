#include <windows.h>
#include <winhttp.h>

#include "viewer/app_info.h"
#include "viewer/update_checker.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <memory>
#include <string>
#include <string_view>

namespace viewer {

namespace {

struct WinHttpHandleDeleter {
    void operator()(void* h) const noexcept {
        if (h != nullptr) {
            ::WinHttpCloseHandle(static_cast<HINTERNET>(h));
        }
    }
};

using UniqueWinHttpHandle = std::unique_ptr<void, WinHttpHandleDeleter>;

std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int len = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(len), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

std::wstring NormalizeVersionString(std::wstring_view raw) {
    while (!raw.empty() && (raw.front() == L' ' || raw.front() == L'\t' || raw.front() == L'\r' || raw.front() == L'\n')) {
        raw.remove_prefix(1);
    }
    if (!raw.empty() && (raw.front() == L'v' || raw.front() == L'V')) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == L' ' || raw.back() == L'\t' || raw.back() == L'\r' || raw.back() == L'\n')) {
        raw.remove_suffix(1);
    }
    return std::wstring(raw);
}

std::wstring ExtractJsonStringField(std::string_view json, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    size_t pos = json.find(needle);
    while (pos != std::string_view::npos) {
        size_t i = pos + needle.size();
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) {
            ++i;
        }
        if (i < json.size() && json[i] == ':') {
            ++i;
            while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) {
                ++i;
            }
            if (i < json.size() && json[i] == '"') {
                ++i;
                std::string value;
                while (i < json.size()) {
                    const char ch = json[i++];
                    if (ch == '\\' && i < json.size()) {
                        const char esc = json[i++];
                        if (esc == '"' || esc == '\\' || esc == '/') {
                            value.push_back(esc);
                        } else if (esc == 'n') {
                            value.push_back('\n');
                        } else if (esc == 'r') {
                            value.push_back('\r');
                        } else if (esc == 't') {
                            value.push_back('\t');
                        } else {
                            value.push_back(esc);
                        }
                    } else if (ch == '"') {
                        return Utf8ToWide(value);
                    } else {
                        value.push_back(ch);
                    }
                }
            }
            return {};
        }
        pos = json.find(needle, pos + needle.size());
    }
    return {};
}

std::wstring ValidateGitHubUrl(std::wstring_view url, std::wstring_view fallback) {
    if (url == kGitHubRepoUrl ||
        (url.starts_with(kGitHubRepoUrl) && url.size() > kGitHubRepoUrl.size() && url[kGitHubRepoUrl.size()] == L'/')) {
        return std::wstring(url);
    }
    return std::wstring(fallback);
}

bool HttpGetUtf8(
    const std::shared_ptr<CancelableWinHttp>& cancelCtrl,
    const wchar_t* host,
    const wchar_t* path,
    const wchar_t* acceptHeader,
    DWORD& outStatusCode,
    std::string& outBody) {
    outStatusCode = 0;
    outBody.clear();

    if (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire)) {
        return false;
    }

    const std::wstring userAgent = std::format(L"DOpus-Sound-Editor-for-Ableton/{}", kAppVersionString);
    HINTERNET hSession = ::WinHttpOpen(
        userAgent.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (hSession == nullptr) {
        return false;
    }

    ::WinHttpSetTimeouts(hSession, 4000, 4000, 4000, 5000);

    if (cancelCtrl) {
        cancelCtrl->SetSession(hSession);
        if (cancelCtrl->cancelled.load(std::memory_order_acquire)) {
            cancelCtrl->ClearAndCloseSession();
            return false;
        }
    }

    auto cleanupSession = [&]() noexcept {
        if (cancelCtrl) {
            cancelCtrl->ClearAndCloseSession();
        } else {
            ::WinHttpCloseHandle(hSession);
        }
    };

    UniqueWinHttpHandle hConnect(::WinHttpConnect(
        hSession,
        host,
        INTERNET_DEFAULT_HTTPS_PORT,
        0));
    if (!hConnect) {
        cleanupSession();
        return false;
    }

    const wchar_t* acceptTypes[2] = {acceptHeader, nullptr};
    UniqueWinHttpHandle hRequest(::WinHttpOpenRequest(
        hConnect.get(),
        L"GET",
        path,
        nullptr,
        WINHTTP_NO_REFERER,
        acceptTypes,
        WINHTTP_FLAG_SECURE));
    if (!hRequest) {
        cleanupSession();
        return false;
    }

    const BOOL sent = ::WinHttpSendRequest(
        hRequest.get(),
        WINHTTP_NO_ADDITIONAL_HEADERS,
        0,
        WINHTTP_NO_REQUEST_DATA,
        0,
        0,
        0);
    if (!sent || (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire))) {
        hRequest.reset();
        hConnect.reset();
        cleanupSession();
        return false;
    }

    if (!::WinHttpReceiveResponse(hRequest.get(), nullptr) ||
        (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire))) {
        hRequest.reset();
        hConnect.reset();
        cleanupSession();
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    if (::WinHttpQueryHeaders(
            hRequest.get(),
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &statusCode,
            &statusSize,
            WINHTTP_NO_HEADER_INDEX)) {
        outStatusCode = statusCode;
    }

    constexpr size_t kMaxResponseBytes = 256ULL * 1024ULL;
    while (outBody.size() < kMaxResponseBytes) {
        if (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire)) {
            outBody.clear();
            hRequest.reset();
            hConnect.reset();
            cleanupSession();
            return false;
        }

        DWORD avail = 0;
        if (!::WinHttpQueryDataAvailable(hRequest.get(), &avail)) {
            break;
        }
        if (avail == 0) {
            break;
        }

        const size_t chunk = std::min<size_t>(avail, kMaxResponseBytes - outBody.size());
        const size_t prevSize = outBody.size();
        outBody.resize(prevSize + chunk);

        DWORD readBytes = 0;
        if (!::WinHttpReadData(hRequest.get(), outBody.data() + prevSize, static_cast<DWORD>(chunk), &readBytes)) {
            outBody.resize(prevSize);
            break;
        }
        outBody.resize(prevSize + readBytes);
        if (readBytes == 0) {
            break;
        }
    }

    hRequest.reset();
    hConnect.reset();
    cleanupSession();
    return (outStatusCode != 0);
}

} // namespace

void CancelableWinHttp::SetSession(void* h) noexcept {
    void* closeImmediately = nullptr;
    {
        std::scoped_lock lock(mtx);
        if (cancelled.load(std::memory_order_acquire)) {
            closeImmediately = h;
        } else {
            session = h;
        }
    }
    if (closeImmediately != nullptr) {
        ::WinHttpCloseHandle(static_cast<HINTERNET>(closeImmediately));
    }
}

void CancelableWinHttp::ClearAndCloseSession() noexcept {
    void* toClose = nullptr;
    {
        std::scoped_lock lock(mtx);
        toClose = session;
        session = nullptr;
    }
    if (toClose != nullptr) {
        ::WinHttpCloseHandle(static_cast<HINTERNET>(toClose));
    }
}

void CancelableWinHttp::Cancel() noexcept {
    cancelled.store(true, std::memory_order_release);
    ClearAndCloseSession();
}

uint64_t CurrentUnixTimeSeconds() noexcept {
    const auto now = std::chrono::system_clock::now().time_since_epoch();
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now).count();
    return secs > 0 ? static_cast<uint64_t>(secs) : 0ULL;
}

bool ParseSemVer(std::wstring_view text, int& major, int& minor, int& patch) noexcept {
    major = 0;
    minor = 0;
    patch = 0;

    const std::wstring clean = NormalizeVersionString(text);
    if (clean.empty()) {
        return false;
    }

    size_t idx = 0;
    auto parsePart = [&](int& outVal) -> bool {
        if (idx >= clean.size() || clean[idx] < L'0' || clean[idx] > L'9') {
            return false;
        }
        int val = 0;
        while (idx < clean.size() && clean[idx] >= L'0' && clean[idx] <= L'9') {
            const int digit = static_cast<int>(clean[idx] - L'0');
            if (val > 99999) {
                return false;
            }
            val = val * 10 + digit;
            ++idx;
        }
        outVal = val;
        return true;
    };

    if (!parsePart(major)) {
        return false;
    }
    if (idx < clean.size() && clean[idx] == L'.') {
        ++idx;
        if (!parsePart(minor)) {
            return false;
        }
        if (idx < clean.size() && clean[idx] == L'.') {
            ++idx;
            if (!parsePart(patch)) {
                return false;
            }
        }
    }
    return true;
}

bool IsRemoteVersionNewer(
    std::wstring_view remoteVersion,
    uint16_t curMajor,
    uint16_t curMinor,
    uint16_t curPatch) noexcept {
    int rMaj = 0, rMin = 0, rPat = 0;
    if (!ParseSemVer(remoteVersion, rMaj, rMin, rPat)) {
        return false;
    }
    if (rMaj != static_cast<int>(curMajor)) return rMaj > static_cast<int>(curMajor);
    if (rMin != static_cast<int>(curMinor)) return rMin > static_cast<int>(curMinor);
    return rPat > static_cast<int>(curPatch);
}

UpdateCheckResult CheckGitHubForUpdates(const std::shared_ptr<CancelableWinHttp>& cancelCtrl) {
    UpdateCheckResult result{};
    result.downloadUrl = std::wstring(kGitHubReleasesUrl);

    if (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire)) {
        result.cancelled = true;
        return result;
    }

    // 1. Check GitHub Releases API (releases/latest)
    DWORD relStatus = 0;
    std::string relBody;
    bool relParsedOk = false;
    std::wstring releaseVer;
    std::wstring releaseUrl(kGitHubReleasesUrl);

    if (HttpGetUtf8(
            cancelCtrl,
            L"api.github.com",
            L"/repos/HedleyLamaar/dopus-ableton-suite/releases/latest",
            L"application/vnd.github+json",
            relStatus,
            relBody)) {
        if (relStatus == 200) {
            const std::wstring rawTag = ExtractJsonStringField(relBody, "tag_name");
            int maj = 0, min = 0, pat = 0;
            if (ParseSemVer(rawTag, maj, min, pat)) {
                releaseVer = NormalizeVersionString(rawTag);
                releaseUrl = ValidateGitHubUrl(
                    ExtractJsonStringField(relBody, "html_url"),
                    kGitHubReleasesUrl);
                relParsedOk = true;
                if (IsRemoteVersionNewer(releaseVer, kAppVersionMajor, kAppVersionMinor, kAppVersionPatch)) {
                    result.ok = true;
                    result.updateAvailable = true;
                    result.latestVersion = releaseVer;
                    result.downloadUrl = releaseUrl;
                    result.statusMessage = std::format(L"Update available: v{}", releaseVer);
                    return result;
                }
            }
        }
    }

    if (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire)) {
        result.cancelled = true;
        return result;
    }

    // 2. Fallback / secondary check: raw version.json on main branch
    DWORD rawStatus = 0;
    std::string rawBody;
    if (HttpGetUtf8(
            cancelCtrl,
            L"raw.githubusercontent.com",
            L"/HedleyLamaar/dopus-ableton-suite/main/version.json",
            L"application/json",
            rawStatus,
            rawBody)) {
        if (rawStatus == 200) {
            const std::wstring rawVer = ExtractJsonStringField(rawBody, "version");
            int maj = 0, min = 0, pat = 0;
            if (ParseSemVer(rawVer, maj, min, pat)) {
                const std::wstring cleanVer = NormalizeVersionString(rawVer);
                const std::wstring rawDl = ValidateGitHubUrl(
                    ExtractJsonStringField(rawBody, "download_url"),
                    kGitHubRepoUrl);
                result.ok = true;
                result.latestVersion = cleanVer;
                result.downloadUrl = rawDl;
                if (IsRemoteVersionNewer(cleanVer, kAppVersionMajor, kAppVersionMinor, kAppVersionPatch)) {
                    result.updateAvailable = true;
                    result.statusMessage = std::format(L"Update available: v{}", cleanVer);
                } else {
                    result.updateAvailable = false;
                    result.statusMessage = std::format(L"Up to date (v{})", kAppVersionString);
                }
                return result;
            }
        }
    }

    if (cancelCtrl && cancelCtrl->cancelled.load(std::memory_order_acquire)) {
        result.cancelled = true;
        return result;
    }

    if (relParsedOk) {
        result.ok = true;
        result.updateAvailable = false;
        result.latestVersion = releaseVer;
        result.downloadUrl = releaseUrl;
        result.statusMessage = std::format(L"Up to date (v{})", kAppVersionString);
        return result;
    }

    result.ok = false;
    result.statusMessage = L"Could not reach GitHub (offline?)";
    return result;
}

} // namespace viewer
