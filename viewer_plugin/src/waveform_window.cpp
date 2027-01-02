#include "viewer/waveform_window.h"
#include "viewer/ole_drag_drop.h"
#include "ableton_core/audio_analysis.h"
#include "ableton_core/audio_metadata.h"
#include "ableton_core/cache_db.h"

#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <format>
#include <initializer_list>
#include <iterator>
#include <numbers>
#include <utility>

namespace viewer {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kWindowClassName[] = L"DOpusAbletonWaveformViewClass";
constexpr wchar_t kRenamePropSelf[] = L"DOpusAbletonSelfPtr";
constexpr wchar_t kRenamePropOldProc[] = L"DOpusAbletonOldEditProc";
constexpr float kEdgeHitDip = 6.0f;
constexpr float kMarkerHitDip = 5.0f;
constexpr float kBottomFooterHeightDip = 24.0f;
constexpr float kMarkerBarHeightDip = 22.0f;
constexpr size_t kMaxUndoDepth = 16;

std::wstring FormatMixerVolumeDb(float volNorm) {
    const float v = std::clamp(volNorm, 0.0f, 1.0f);
    if (v <= 0.001f) {
        return L"-∞ dB";
    }
    const double gain = static_cast<double>(v) * static_cast<double>(v);
    const double db = 20.0 * std::log10(gain);
    if (db > -0.05) {
        return L"0.0 dB";
    }
    return std::format(L"{:.1f} dB", db);
}

std::wstring FormatMixerPan(float pan) {
    const float p = std::clamp(pan, -1.0f, 1.0f);
    const int steps = static_cast<int>(std::lround(std::fabs(p) * 50.0f));
    if (steps == 0) {
        return L"C";
    }
    return std::format(L"{}{}", steps, (p < 0.0f) ? L"L" : L"R");
}

void ComputeMixerSliderTracks(
    const D2D1_RECT_F& cardRect,
    D2D1_RECT_F& outVolTrack,
    D2D1_RECT_F& outPanTrack) noexcept {
    constexpr float kPadX = 10.0f;
    constexpr float kLabelW = 32.0f;
    constexpr float kValueW = 50.0f;
    constexpr float kTrackHalfH = 2.5f;
    const float trackLeft = cardRect.left + kPadX + kLabelW;
    const float trackRight = std::max(trackLeft + 24.0f, cardRect.right - kPadX - kValueW - 6.0f);
    const float volCenterY = cardRect.top + 46.0f;
    const float panCenterY = cardRect.top + 74.0f;
    outVolTrack = D2D1::RectF(trackLeft, volCenterY - kTrackHalfH, trackRight, volCenterY + kTrackHalfH);
    outPanTrack = D2D1::RectF(trackLeft, panCenterY - kTrackHalfH, trackRight, panCenterY + kTrackHalfH);
}

void ComputeGainSliderTrack(const D2D1_RECT_F& popRect, D2D1_RECT_F& outTrack) noexcept {
    const float left = popRect.left + 12.0f;
    const float right = std::max(left + 40.0f, popRect.right - 68.0f);
    const float cy = popRect.top + 48.0f;
    constexpr float kTrackHalfH = 2.5f;
    outTrack = D2D1::RectF(left, cy - kTrackHalfH, right, cy + kTrackHalfH);
}

COLORREF RgbHexToColorRef(uint32_t rgb) noexcept {
    return RGB((rgb >> 16) & 0xFFu, (rgb >> 8) & 0xFFu, rgb & 0xFFu);
}

uint32_t ColorRefToRgbHex(COLORREF c) noexcept {
    return (static_cast<uint32_t>(GetRValue(c)) << 16) |
           (static_cast<uint32_t>(GetGValue(c)) << 8) |
           static_cast<uint32_t>(GetBValue(c));
}

std::wstring FormatD2dColorHex(const D2D1_COLOR_F& c) {
    const int r = std::clamp(static_cast<int>(std::lround(c.r * 255.0f)), 0, 255);
    const int g = std::clamp(static_cast<int>(std::lround(c.g * 255.0f)), 0, 255);
    const int b = std::clamp(static_cast<int>(std::lround(c.b * 255.0f)), 0, 255);
    return std::format(L"#{:02X}{:02X}{:02X}", r, g, b);
}

std::wstring FormatTimecode(double seconds) {
    if (seconds < 0.0 || !std::isfinite(seconds)) {
        seconds = 0.0;
    }
    const auto totalHundredths = static_cast<uint64_t>(std::llround(seconds * 100.0));
    const uint64_t mins = totalHundredths / 6000;
    const uint64_t secs = (totalHundredths / 100) % 60;
    const uint64_t hundredths = totalHundredths % 100;
    return std::format(L"{:02}:{:02}.{:02}", mins, secs, hundredths);
}

std::wstring FormatRulerTick(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    if (seconds < 10.0) {
        return std::format(L"{:.2f}s", seconds);
    }
    if (seconds < 60.0) {
        return std::format(L"{:.1f}s", seconds);
    }
    const auto totalSec = static_cast<uint64_t>(seconds);
    return std::format(L"{}:{:02}", totalSec / 60, totalSec % 60);
}

double ChooseRulerIntervalSeconds(double visibleSeconds, float canvasWidthDip) noexcept {
    if (visibleSeconds <= 0.0 || canvasWidthDip <= 1.0f) {
        return 1.0;
    }
    constexpr double kSteps[] = {
        0.005, 0.01, 0.02, 0.05, 0.1, 0.25, 0.5,
        1.0, 2.0, 5.0, 10.0, 15.0, 30.0, 60.0, 120.0, 300.0, 600.0
    };
    const double targetTicks = std::max(2.0, static_cast<double>(canvasWidthDip) / 90.0);
    const double idealStep = visibleSeconds / targetTicks;
    for (double step : kSteps) {
        if (step >= idealStep) {
            return step;
        }
    }
    return 600.0;
}

bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

std::wstring EnsureWavOutputPath(std::wstring_view originalPath) {
    const size_t dot = originalPath.find_last_of(L'.');
    const size_t slash = originalPath.find_last_of(L"\\/");
    if (dot != std::wstring_view::npos && (slash == std::wstring_view::npos || dot > slash)) {
        std::wstring ext(originalPath.substr(dot));
        for (wchar_t& ch : ext) {
            ch = static_cast<wchar_t>(std::towlower(ch));
        }
        if (ext == L".wav" || ext == L".wave") {
            return std::wstring(originalPath);
        }
        return std::wstring(originalPath.substr(0, dot)) + L"_edited.wav";
    }
    return std::wstring(originalPath) + L".wav";
}

std::wstring FormatFileSize(uint64_t bytes) {
    if (bytes >= 1024ULL * 1024ULL) {
        return std::format(L"{:.2f} MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    }
    if (bytes >= 1024ULL) {
        return std::format(L"{:.1f} KB", static_cast<double>(bytes) / 1024.0);
    }
    return std::format(L"{} B", bytes);
}

} // namespace

bool WaveformWindow::RegisterWindowClass(HINSTANCE instance) noexcept {
    WNDCLASSEXW existing{};
    if (::GetClassInfoExW(instance, kWindowClassName, &existing)) {
        return true;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = &WaveformWindow::StaticWndProc;
    wc.hInstance = instance;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kWindowClassName;

    return ::RegisterClassExW(&wc) != 0;
}

void WaveformWindow::UnregisterWindowClass(HINSTANCE instance) noexcept {
    ::UnregisterClassW(kWindowClassName, instance);
}

HWND WaveformWindow::Create(
    HINSTANCE instance,
    HWND parentWindow,
    const RECT& initialRect,
    bool compactPreviewMode,
    CustomMessageHook customHook) {
    if (!RegisterWindowClass(instance)) {
        return nullptr;
    }

    auto controller = std::make_unique<WaveformWindow>(
        CreateKey{},
        compactPreviewMode,
        std::move(customHook));

    const int width = std::max<int>(1, initialRect.right - initialRect.left);
    const int height = std::max<int>(1, initialRect.bottom - initialRect.top);

    HWND hwnd = ::CreateWindowExW(
        0,
        kWindowClassName,
        L"",
        WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | WS_TABSTOP,
        initialRect.left,
        initialRect.top,
        width,
        height,
        parentWindow,
        nullptr,
        instance,
        controller.get());

    if (hwnd == nullptr) {
        return nullptr;
    }

    controller.release();
    return hwnd;
}

WaveformWindow::WaveformWindow(CreateKey, bool compactPreviewMode, CustomMessageHook customHook)
    : compactPreviewMode_(compactPreviewMode),
      customHook_(std::move(customHook)),
      hostDarkHint_(IsSystemDarkModeEnabled()) {
    settings_.Load();
    snapToZeroCrossing_ = settings_.snapZeroCrossing;
    mixerPopupOpen_ = settings_.mixerBoxOpen;
    infoPopupOpen_ = settings_.infoBoxOpen;
    SyncAuditionGain();
    if (!settings_.latestKnownVersion.empty() &&
        IsRemoteVersionNewer(
            settings_.latestKnownVersion,
            kAppVersionMajor,
            kAppVersionMinor,
            kAppVersionPatch)) {
        updateAvailable_ = true;
        updateLatestVersion_ = settings_.latestKnownVersion;
        const std::wstring repoPrefix = std::wstring(kGitHubRepoUrl) + L"/";
        if (settings_.latestDownloadUrl == kGitHubRepoUrl ||
            settings_.latestDownloadUrl.starts_with(repoPrefix)) {
            updateDownloadUrl_ = settings_.latestDownloadUrl;
        } else {
            updateDownloadUrl_ = std::wstring(kGitHubReleasesUrl);
        }
        updateStatusText_ = std::format(L"Update available: v{}", updateLatestVersion_);
    } else {
        updateAvailable_ = false;
        updateDownloadUrl_ = std::wstring(kGitHubReleasesUrl);
        updateStatusText_ = std::format(L"Up to date (v{})", kAppVersionString);
    }
    customPalette_.fill(RGB(128, 128, 128));
    ApplyCurrentTheme();
}

WaveformWindow::~WaveformWindow() {
    CommitInlineMarkerRename(true);
    CancelActiveUpdateCheck();
    CancelActiveConvert();
    CancelActiveLoad();
    EndMarkerSegmentHoldLoop();
    player_.Stop();
    DiscardDeviceResources();
}

void WaveformWindow::ApplyCurrentTheme() noexcept {
    theme_ = ResolveTheme(
        settings_.themeMode,
        hostDarkHint_,
        settings_.wavePrimaryRgb,
        settings_.waveSecondaryRgb,
        settings_.wavePeakOutlineRgb,
        settings_.waveRmsOutlineRgb,
        settings_.playheadRgb,
        settings_.selectionEdgeRgb,
        settings_.selectionFillRgb);
}

void WaveformWindow::ApplyEffectiveDpi() noexcept {
    if (renderTarget_) {
        const float eff = EffectiveDpi();
        renderTarget_->SetDpi(eff, eff);
    }
}

void WaveformWindow::AdjustUiScale(int direction, bool reset) {
    constexpr std::array<float, 8> kScales = {0.80f, 0.90f, 1.00f, 1.15f, 1.25f, 1.50f, 1.75f, 2.00f};
    float target = 1.0f;
    if (!reset) {
        size_t bestIdx = 2; // 1.00
        float bestDist = 999.0f;
        for (size_t i = 0; i < kScales.size(); ++i) {
            const float d = std::fabs(settings_.uiScale - kScales[i]);
            if (d < bestDist) {
                bestDist = d;
                bestIdx = i;
            }
        }
        const int nextIdx = std::clamp(static_cast<int>(bestIdx) + direction, 0, static_cast<int>(kScales.size()) - 1);
        target = kScales[static_cast<size_t>(nextIdx)];
    }

    if (std::fabs(target - settings_.uiScale) < 0.005f) {
        return;
    }
    settings_.uiScale = target;
    settings_.Save();
    ApplyEffectiveDpi();
    ShowToast(std::format(L"UI Zoom: {:.0f}%", settings_.uiScale * 100.0f), false);
}

void WaveformWindow::AdjustInfoFontSize(float deltaDip) {
    const float next = std::clamp(settings_.infoFontSizeDip + deltaDip, 8.0f, 22.0f);
    if (std::fabs(next - settings_.infoFontSizeDip) < 0.05f) {
        return;
    }
    settings_.infoFontSizeDip = next;
    settings_.Save();
    RecreateInfoTextFormats();
    ShowToast(std::format(L"Info text size: {:.0f} pt", settings_.infoFontSizeDip), false);
}

void WaveformWindow::InvalidateSpectrogram() noexcept {
    spectrogramBitmap_.Reset();
    spectrogramDirty_ = true;
}

void WaveformWindow::EnsureSpectrogramBitmap() {
    if (!spectrogramDirty_ && spectrogramBitmap_) {
        return;
    }
    if (!renderTarget_ || !audioBuffer_ || audioBuffer_->frameCount == 0) {
        return;
    }

    const uint8_t alpha = (settings_.specDisplayMode == 1) ? 165 : 255;
    const ableton_core::SpectrogramData spec = ableton_core::ComputeSpectrogramHeatmap(
        *audioBuffer_,
        512,
        96,
        alpha);
    if (spec.Empty()) {
        spectrogramBitmap_.Reset();
        spectrogramDirty_ = false;
        return;
    }

    D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    spectrogramBitmap_.Reset();
    const HRESULT hr = renderTarget_->CreateBitmap(
        D2D1::SizeU(spec.widthCols, spec.heightBins),
        spec.bgraPixels.data(),
        spec.widthCols * 4u,
        props,
        &spectrogramBitmap_);
    if (SUCCEEDED(hr)) {
        spectrogramDirty_ = false;
    }
}

void WaveformWindow::SyncAuditionGain() noexcept {
    const float volNorm = std::clamp(settings_.mixerVolume, 0.0f, 1.0f);
    const double mixerGain = (volNorm <= 0.001f)
        ? 0.0
        : static_cast<double>(volNorm) * static_cast<double>(volNorm);

    double matchGain = 1.0;
    if (settings_.loudnessMatchEnabled && audioBuffer_) {
        // Target -14.0 LUFS with safe peak headroom ceiling (-0.5 dBFS) so quiet/spiky samples never clip.
        const double lufs = loudnessStats_.integratedLufs;
        if (lufs > -65.0 && std::isfinite(lufs)) {
            const double desiredDb = std::clamp(-14.0 - lufs, -24.0, 12.0);
            matchGain = std::pow(10.0, desiredDb / 20.0);
            if (audioBuffer_->peakLinear > 1e-5f) {
                const double maxSafe = 0.944 / static_cast<double>(audioBuffer_->peakLinear); // ~ -0.5 dBFS
                matchGain = std::min(matchGain, maxSafe);
            }
            matchGain = std::clamp(matchGain, 0.05, 4.0);
        }
    }

    double previewGain = 1.0;
    if (gainPopupOpen_) {
        previewGain = std::pow(10.0, static_cast<double>(std::clamp(gainPreviewDb_, -24.0f, 24.0f)) / 20.0);
    }

    player_.SetGain(static_cast<float>(std::clamp(matchGain * mixerGain * previewGain, 0.0, 16.0)));
    player_.SetPan(std::clamp(settings_.mixerPan, -1.0f, 1.0f));
}

void WaveformWindow::RefreshLoudnessStats() {
    player_.ClearClipHold();
    if (!audioBuffer_) {
        loudnessStats_ = {};
        return;
    }
    loudnessStats_ = ableton_core::ComputeBufferLoudnessStats(*audioBuffer_);
    SyncAuditionGain();
}

bool WaveformWindow::IsClipHoldActive() const noexcept {
    return player_.HasOutputClipped();
}

void WaveformWindow::LoadFileAsync(std::wstring_view filePath) {
    CommitInlineMarkerRename(true);
    CancelActiveLoad();
    EndMarkerSegmentHoldLoop();
    CloseGainPopover(false);
    gainPreviewDb_ = 0.0f;
    hoveredGainItem_ = GainHitId::None;
    player_.Stop();
    player_.SetBuffer(nullptr);
    player_.ClearClipHold();
    SyncPlaybackTimer(false);

    audioBuffer_.reset();
    loudnessStats_ = {};
    InvalidateSpectrogram();
    alsInfo_.reset();
    alsScrollDip_ = 0.0f;
    alsMaxScrollDip_ = 0.0f;
    hoveredAlsBtn_ = ButtonId::None;
    undoStack_.clear();
    hasUnsavedEdits_ = false;
    hasSelection_ = false;
    selStartFrame_ = 0;
    selEndFrame_ = 0;
    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    markerDragDirty_ = false;
    hoveredMarkerSegIdx_ = -1;
    hoveredMarkerSegStart_ = 0;
    hoveredMarkerSegEnd_ = 0;
    hoveringMarkerSegment_ = false;
    markerSegmentTooltipVisible_ = false;
    pendingDragSegValid_ = false;
    pendingDragSegStart_ = 0;
    pendingDragSegEnd_ = 0;
    pendingDragSegLabel_.clear();
    hoveredMixerItem_ = MixerHitId::None;
    mixerPopupOpen_ = settings_.mixerBoxOpen;
    infoPopupOpen_ = settings_.infoBoxOpen;
    toastMessage_.clear();

    currentPath_.assign(filePath);
    const bool isAls = ableton_core::IsAlsExtension(filePath);
    viewMode_ = isAls ? ViewMode::AlsProject : ViewMode::Audio;
    statusMessage_ = isAls ? L"Parsing Ableton Live set (.als)..." : L"Loading audio...";
    loadState_ = LoadState::Loading;
    viewStartFrame_ = 0.0;
    viewEndFrame_ = 0.0;
    followPausedByUser_ = false;

    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }

    const uint64_t generation = loadGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    activeCancelFlag_ = cancelFlag;

    HWND targetHwnd = hwnd_;
    std::wstring pathCopy = currentPath_;
    const bool autoSaveTags = settings_.autoSaveBpmKeyMetadata;

    loadThread_ = std::jthread([this, generation, isAls, autoSaveTags, cancelFlag = std::move(cancelFlag), pathCopy = std::move(pathCopy), targetHwnd]() {
        auto delivery = std::make_unique<PendingLoadDelivery>();
        delivery->generation = generation;

        if (isAls) {
            delivery->mode = ViewMode::AlsProject;
            delivery->alsResult = ableton_core::LoadAlsProjectNoLock(pathCopy, cancelFlag.get());
            if (cancelFlag->load(std::memory_order_acquire) || delivery->alsResult.cancelled) {
                return;
            }
        } else {
            delivery->mode = ViewMode::Audio;
            delivery->audioResult = ableton_core::LoadAudioFileNoLock(pathCopy, cancelFlag.get());
            if (cancelFlag->load(std::memory_order_acquire) || delivery->audioResult.cancelled) {
                return;
            }
            if (delivery->audioResult.Ok()) {
                delivery->loudnessStats = ableton_core::ComputeBufferLoudnessStats(*delivery->audioResult.buffer);
                if (cancelFlag->load(std::memory_order_acquire)) {
                    return;
                }
                if (autoSaveTags) {
                    ableton_core::AudioAnalysisMetrics metrics =
                        ableton_core::AnalyzeAudioBuffer(*delivery->audioResult.buffer, 0);
                    const ableton_core::BpmKeyMetadata tags{metrics.bpm, metrics.musicalKey, metrics.camelotKey};
                    const auto wRes = ableton_core::WriteBpmKeyMetadataNoLock(pathCopy, tags);
                    if (wRes.status == ableton_core::MetadataWriteStatus::Written) {
                        uint64_t newMt = 0, newSz = 0;
                        if (ableton_core::QueryFileFingerprint(pathCopy, newMt, newSz)) {
                            metrics.mtimeTicks = newMt;
                            metrics.sizeBytes = newSz;
                            ableton_core::MetadataCacheDb db;
                            if (db.Open()) {
                                db.UpsertAudio(metrics);
                            }
                        }
                        delivery->metadataTagMessage = wRes.message;
                    }
                }
            }
        }

        {
            std::scoped_lock lock(pendingMutex_);
            pendingDelivery_ = std::move(delivery);
        }

        if (targetHwnd != nullptr && ::IsWindow(targetHwnd)) {
            ::PostMessageW(targetHwnd, kMsgLoadComplete, 0, 0);
        }
    });
}

void WaveformWindow::Clear() {
    CommitInlineMarkerRename(true);
    CancelActiveLoad();
    EndMarkerSegmentHoldLoop();
    CloseGainPopover(false);
    gainPreviewDb_ = 0.0f;
    hoveredGainItem_ = GainHitId::None;
    player_.Stop();
    player_.SetBuffer(nullptr);
    player_.ClearClipHold();
    SyncPlaybackTimer(false);

    audioBuffer_.reset();
    loudnessStats_ = {};
    InvalidateSpectrogram();
    alsInfo_.reset();
    alsScrollDip_ = 0.0f;
    alsMaxScrollDip_ = 0.0f;
    hoveredAlsBtn_ = ButtonId::None;
    undoStack_.clear();
    hasUnsavedEdits_ = false;
    hasSelection_ = false;
    selStartFrame_ = 0;
    selEndFrame_ = 0;
    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    markerDragDirty_ = false;
    hoveredMarkerSegIdx_ = -1;
    hoveredMarkerSegStart_ = 0;
    hoveredMarkerSegEnd_ = 0;
    hoveringMarkerSegment_ = false;
    markerSegmentTooltipVisible_ = false;
    pendingDragSegValid_ = false;
    pendingDragSegStart_ = 0;
    pendingDragSegEnd_ = 0;
    pendingDragSegLabel_.clear();
    hoveredMixerItem_ = MixerHitId::None;
    mixerPopupOpen_ = settings_.mixerBoxOpen;
    infoPopupOpen_ = settings_.infoBoxOpen;
    convertOpen_ = false;
    hoveredConvertItem_ = ConvertHitId::None;
    currentPath_.clear();
    statusMessage_.clear();
    toastMessage_.clear();
    viewMode_ = ViewMode::Audio;
    loadState_ = LoadState::Empty;
    viewStartFrame_ = 0.0;
    viewEndFrame_ = 0.0;
    followPausedByUser_ = false;

    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::SetDarkMode(bool dark) {
    hostDarkHint_ = dark;
    ApplyCurrentTheme();
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::CancelActiveLoad() {
    loadGeneration_.fetch_add(1, std::memory_order_acq_rel);
    if (activeCancelFlag_) {
        activeCancelFlag_->store(true, std::memory_order_release);
    }
    if (loadThread_.joinable()) {
        loadThread_.join();
    }
    activeCancelFlag_.reset();
    std::scoped_lock lock(pendingMutex_);
    pendingDelivery_.reset();
}

void WaveformWindow::ApplyPendingLoadResult() {
    std::unique_ptr<PendingLoadDelivery> delivery;
    {
        std::scoped_lock lock(pendingMutex_);
        delivery = std::move(pendingDelivery_);
    }

    if (!delivery || delivery->generation != loadGeneration_.load(std::memory_order_acquire)) {
        return;
    }

    viewMode_ = delivery->mode;
    player_.ClearClipHold();
    if (delivery->mode == ViewMode::AlsProject) {
        audioBuffer_.reset();
        loudnessStats_ = {};
        InvalidateSpectrogram();
        player_.SetBuffer(nullptr);
        if (delivery->alsResult.Ok()) {
            alsInfo_ = std::move(delivery->alsResult.info);
            alsScrollDip_ = 0.0f;
            loadState_ = LoadState::Ready;
            statusMessage_.clear();
        } else {
            alsInfo_.reset();
            loadState_ = LoadState::Error;
            statusMessage_ = delivery->alsResult.errorMessage.empty()
                ? L"Unable to parse Ableton Live .als file."
                : delivery->alsResult.errorMessage;
        }
    } else if (delivery->audioResult.Ok()) {
        alsInfo_.reset();
        audioBuffer_ = std::move(delivery->audioResult.buffer);
        loudnessStats_ = delivery->loudnessStats;
        InvalidateSpectrogram();
        LoadCachedMarkersIfNeeded();
        selectedMarkerIdx_ = -1;
        hoveredMarkerIdx_ = -1;
        draggingMarkerIdx_ = -1;
        loadState_ = LoadState::Ready;
        statusMessage_.clear();
        ClearSelection();
        ResetViewRange();
        player_.SetBuffer(audioBuffer_);
        SyncAuditionGain();
        if (settings_.autoPlayOnSelect) {
            player_.Play();
        }
        if (!delivery->metadataTagMessage.empty()) {
            ShowToast(delivery->metadataTagMessage, false);
        }
    } else {
        alsInfo_.reset();
        audioBuffer_.reset();
        loudnessStats_ = {};
        InvalidateSpectrogram();
        loadState_ = LoadState::Error;
        statusMessage_ = delivery->audioResult.errorMessage.empty()
            ? L"Unable to decode audio file."
            : delivery->audioResult.errorMessage;
        player_.SetBuffer(nullptr);
    }

    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::SyncPlaybackTimer(bool playing) {
    if (hwnd_ == nullptr || !::IsWindow(hwnd_)) {
        return;
    }
    if (playing) {
        ::SetTimer(hwnd_, kPlayheadTimerId, 16, nullptr);
    } else {
        ::KillTimer(hwnd_, kPlayheadTimerId);
    }
}

void WaveformWindow::ShowToast(std::wstring message, bool isError) {
    toastMessage_ = std::move(message);
    toastIsError_ = isError;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::SetTimer(hwnd_, kToastTimerId, 3200, nullptr);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::ClearSelection() noexcept {
    hasSelection_ = false;
    selStartFrame_ = 0;
    selEndFrame_ = 0;
    hoveringSelection_ = false;
    selectionTooltipVisible_ = false;
    SyncPlayerRegion();
}

void WaveformWindow::SetSelectionFrames(uint64_t a, uint64_t b, bool applyZeroCrossingSnap) noexcept {
    if (!audioBuffer_ || audioBuffer_->frameCount < 2) {
        ClearSelection();
        return;
    }

    uint64_t lo = std::min(a, b);
    uint64_t hi = std::max(a, b);
    lo = std::min<uint64_t>(lo, audioBuffer_->frameCount - 1);
    hi = std::min<uint64_t>(hi, audioBuffer_->frameCount);

    if (applyZeroCrossingSnap && snapToZeroCrossing_) {
        lo = ableton_core::SnapToZeroCrossing(*audioBuffer_, lo, 256);
        if (hi > 0 && hi < audioBuffer_->frameCount) {
            hi = ableton_core::SnapToZeroCrossing(*audioBuffer_, hi, 256);
        }
        if (hi < lo) {
            std::swap(lo, hi);
        }
    }

    if (hi <= lo + 8) {
        ClearSelection();
        return;
    }

    hasSelection_ = true;
    selStartFrame_ = lo;
    selEndFrame_ = hi;
    SyncPlayerRegion();
}

void WaveformWindow::SyncPlayerRegion() noexcept {
    if (HasSelection()) {
        player_.SetPlayRegion(selStartFrame_, selEndFrame_);
    } else {
        player_.SetPlayRegion(0, 0);
    }
}

void WaveformWindow::PushUndoSnapshot() {
    if (!audioBuffer_) {
        return;
    }
    if (undoStack_.size() >= kMaxUndoDepth) {
        undoStack_.erase(undoStack_.begin());
    }
    undoStack_.push_back(audioBuffer_);
}

void WaveformWindow::LoadCachedMarkersIfNeeded() {
    if (!audioBuffer_ || audioBuffer_->markersFromFile || currentPath_.empty()) {
        return;
    }

    ableton_core::MetadataCacheDb db;
    if (!db.Open()) {
        return;
    }

    auto cached = db.LoadMarkers(currentPath_);
    if (cached.empty()) {
        return;
    }

    auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);
    for (auto& m : cached) {
        m.frame = std::min<uint64_t>(m.frame, mutableCopy->frameCount > 0 ? mutableCopy->frameCount - 1 : 0);
    }
    std::sort(cached.begin(), cached.end(),
        [](const ableton_core::AudioMarker& a, const ableton_core::AudioMarker& b) noexcept {
            return a.frame < b.frame;
        });
    mutableCopy->markers = std::move(cached);
    mutableCopy->markersFromFile = false;
    audioBuffer_ = std::move(mutableCopy);
}

void WaveformWindow::PersistMarkersToCache() {
    if (!audioBuffer_ || currentPath_.empty()) {
        return;
    }
    ableton_core::MetadataCacheDb db;
    if (!db.Open()) {
        return;
    }
    db.ReplaceMarkers(currentPath_, audioBuffer_->markers);
}

void WaveformWindow::AddMarkerAtFrame(uint64_t frame) {
    if (!audioBuffer_ || audioBuffer_->frameCount == 0) {
        return;
    }

    uint64_t target = std::min<uint64_t>(frame, audioBuffer_->frameCount - 1);
    if (snapToZeroCrossing_) {
        target = ableton_core::SnapToZeroCrossing(*audioBuffer_, target, 256);
    }

    PushUndoSnapshot();
    auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);

    // Choose next available M# label that doesn't collide with existing default labels.
    int nextNum = static_cast<int>(mutableCopy->markers.size()) + 1;
    std::wstring label;
    while (true) {
        label = L"M" + std::to_wstring(nextNum);
        const bool exists = std::any_of(mutableCopy->markers.begin(), mutableCopy->markers.end(),
            [&label](const ableton_core::AudioMarker& m) { return m.label == label; });
        if (!exists) {
            break;
        }
        ++nextNum;
    }

    mutableCopy->markers.push_back(ableton_core::AudioMarker{target, label});
    std::sort(mutableCopy->markers.begin(), mutableCopy->markers.end(),
        [](const ableton_core::AudioMarker& a, const ableton_core::AudioMarker& b) noexcept {
            return a.frame < b.frame;
        });

    selectedMarkerIdx_ = -1;
    for (size_t i = 0; i < mutableCopy->markers.size(); ++i) {
        if (mutableCopy->markers[i].frame == target && mutableCopy->markers[i].label == label) {
            selectedMarkerIdx_ = static_cast<int>(i);
            break;
        }
    }

    audioBuffer_ = std::move(mutableCopy);
    if (ableton_core::IsWavExtension(currentPath_)) {
        hasUnsavedEdits_ = true;
    }
    PersistMarkersToCache();

    const bool isWav = ableton_core::IsWavExtension(currentPath_);
    ShowToast(
        isWav
            ? std::format(L"Added {} (SAVE embeds WAV cue)", label)
            : std::format(L"Added {} (cached)", label),
        false);
}

void WaveformWindow::DeleteMarkerAtIndex(size_t idx) {
    if (!audioBuffer_ || idx >= audioBuffer_->markers.size()) {
        return;
    }

    PushUndoSnapshot();
    auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);
    const std::wstring removedLabel = mutableCopy->markers[idx].label;
    mutableCopy->markers.erase(mutableCopy->markers.begin() + static_cast<std::ptrdiff_t>(idx));
    audioBuffer_ = std::move(mutableCopy);

    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    if (ableton_core::IsWavExtension(currentPath_)) {
        hasUnsavedEdits_ = true;
    }
    PersistMarkersToCache();
    ShowToast(std::format(L"Deleted marker {}", removedLabel), false);
}

void WaveformWindow::DeleteSelectedMarker() {
    if (selectedMarkerIdx_ < 0 || !audioBuffer_) {
        ShowToast(L"Click a marker flag first to delete it", true);
        return;
    }
    DeleteMarkerAtIndex(static_cast<size_t>(selectedMarkerIdx_));
}

void WaveformWindow::MoveMarker(size_t idx, uint64_t newFrame, bool applySnap) {
    if (!audioBuffer_ || audioBuffer_->frameCount == 0 || idx >= audioBuffer_->markers.size()) {
        return;
    }

    uint64_t target = std::min<uint64_t>(newFrame, audioBuffer_->frameCount - 1);
    if (applySnap && snapToZeroCrossing_) {
        target = ableton_core::SnapToZeroCrossing(*audioBuffer_, target, 256);
    }

    if (audioBuffer_->markers[idx].frame == target) {
        return;
    }

    auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);
    mutableCopy->markers[idx].frame = target;

    // Re-sort while tracking the dragged marker index cleanly.
    std::vector<size_t> order(mutableCopy->markers.size());
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(),
        [&mutableCopy](size_t a, size_t b) noexcept {
            return mutableCopy->markers[a].frame < mutableCopy->markers[b].frame;
        });

    std::vector<ableton_core::AudioMarker> sorted;
    sorted.reserve(order.size());
    int newIdx = -1;
    for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] == idx) {
            newIdx = static_cast<int>(i);
        }
        sorted.push_back(std::move(mutableCopy->markers[order[i]]));
    }

    mutableCopy->markers = std::move(sorted);
    audioBuffer_ = std::move(mutableCopy);
    selectedMarkerIdx_ = newIdx;
    draggingMarkerIdx_ = newIdx;
    hoveredMarkerIdx_ = newIdx;
    markerDragDirty_ = true;
}

void WaveformWindow::JumpToMarker(bool next) {
    if (!audioBuffer_ || audioBuffer_->frameCount == 0) {
        return;
    }
    const uint64_t cur = player_.GetPlayheadFrame();
    if (audioBuffer_->markers.empty()) {
        player_.SeekToFrame(next ? audioBuffer_->frameCount - 1 : 0);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
        return;
    }

    if (next) {
        for (size_t i = 0; i < audioBuffer_->markers.size(); ++i) {
            if (audioBuffer_->markers[i].frame > cur + 16) {
                selectedMarkerIdx_ = static_cast<int>(i);
                player_.SeekToFrame(audioBuffer_->markers[i].frame);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
        player_.SeekToFrame(audioBuffer_->frameCount - 1);
    } else {
        for (size_t i = audioBuffer_->markers.size(); i-- > 0;) {
            if (audioBuffer_->markers[i].frame + 16 < cur) {
                selectedMarkerIdx_ = static_cast<int>(i);
                player_.SeekToFrame(audioBuffer_->markers[i].frame);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return;
            }
        }
        selectedMarkerIdx_ = -1;
        player_.SeekToFrame(0);
    }
    ::InvalidateRect(hwnd_, nullptr, FALSE);
}

bool WaveformWindow::SelectAndLoopMarkerSegmentAtFrame(uint64_t frame) {
    if (!audioBuffer_ || audioBuffer_->markers.empty() || audioBuffer_->frameCount < 16) {
        return false;
    }

    uint64_t segStart = 0;
    uint64_t segEnd = audioBuffer_->frameCount;
    for (const auto& m : audioBuffer_->markers) {
        if (m.frame <= frame) {
            segStart = m.frame;
        } else if (m.frame > frame) {
            segEnd = m.frame;
            break;
        }
    }

    if (segEnd <= segStart + 8) {
        return false;
    }
    SetSelectionFrames(segStart, segEnd, false);
    const bool shouldLoop = ShouldLoopMarkerSegment(segStart, segEnd);
    player_.SetLoopEnabled(shouldLoop);
    player_.SeekToFrame(segStart);
    ShowToast(
        shouldLoop
            ? L"Looping marker segment (drag to Live!)"
            : L"Selected short marker segment (one-shot)",
        false);
    return true;
}

WaveformWindow::MarkerSegment WaveformWindow::ComputeMarkerSegmentAtFrame(uint64_t frame) const noexcept {
    MarkerSegment seg{};
    if (!audioBuffer_ || audioBuffer_->markers.empty() || audioBuffer_->frameCount < 16) {
        return seg;
    }

    const uint64_t totalFrames = audioBuffer_->frameCount;
    uint64_t segStart = 0;
    uint64_t segEnd = totalFrames;
    int segIndex = 0;
    std::wstring segLabel = L"start";

    for (size_t i = 0; i < audioBuffer_->markers.size(); ++i) {
        const auto& m = audioBuffer_->markers[i];
        const uint64_t mf = std::min<uint64_t>(m.frame, totalFrames);
        if (mf <= frame) {
            segStart = mf;
            segIndex = static_cast<int>(i) + 1;
            segLabel = m.label.empty() ? (L"seg" + std::to_wstring(segIndex)) : m.label;
        } else {
            segEnd = mf;
            break;
        }
    }

    if (segEnd <= segStart + 8) {
        return {};
    }

    seg.segmentIndex = segIndex;
    seg.startFrame = segStart;
    seg.endFrame = segEnd;
    seg.label = std::move(segLabel);
    seg.valid = true;
    return seg;
}

bool WaveformWindow::ShouldLoopMarkerSegment(uint64_t startFrame, uint64_t endFrame) const noexcept {
    if (settings_.markerMinLoopSec <= 0.0f) {
        return true;
    }
    if (!audioBuffer_ || audioBuffer_->sampleRate == 0 || endFrame <= startFrame) {
        return false;
    }
    const double durSec = static_cast<double>(endFrame - startFrame) / static_cast<double>(audioBuffer_->sampleRate);
    return durSec >= static_cast<double>(settings_.markerMinLoopSec) - 1e-6;
}

void WaveformWindow::AdjustMarkerMinLoop(int deltaTenths) {
    const int curTenths = static_cast<int>(std::lround(std::clamp(settings_.markerMinLoopSec, 0.0f, 5.0f) * 10.0f));
    const int nextTenths = std::clamp(curTenths + deltaTenths, 0, 50);
    settings_.markerMinLoopSec = static_cast<float>(nextTenths) / 10.0f;
    settings_.Save();
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
    if (nextTenths == 0) {
        ShowToast(L"Marker min loop: Off (always loop)", false);
    } else {
        ShowToast(std::format(L"Marker min loop: {:.1f} s", settings_.markerMinLoopSec), false);
    }
}

void WaveformWindow::BeginMarkerSegmentHoldLoop(const MarkerSegment& seg) {
    if (!seg.valid) {
        return;
    }
    if (markerHoldLoop_.active) {
        EndMarkerSegmentHoldLoop();
    }

    const bool shouldLoop = ShouldLoopMarkerSegment(seg.startFrame, seg.endFrame);
    markerHoldLoop_.active = true;
    markerHoldLoop_.isOneShot = !shouldLoop;
    markerHoldLoop_.wasLoopEnabled = player_.IsLoopEnabled();
    markerHoldLoop_.prevPlayhead = player_.GetPlayheadFrame();
    markerHoldLoop_.segStart = seg.startFrame;
    markerHoldLoop_.segEnd = seg.endFrame;
    markerHoldLoop_.segIndex = seg.segmentIndex;

    player_.SetPlayRegion(seg.startFrame, seg.endFrame);
    player_.SetLoopEnabled(shouldLoop);
    player_.SeekToFrame(seg.startFrame);
    player_.Play();
}

void WaveformWindow::UpdateMarkerSegmentHoldLoop(const MarkerSegment& seg) {
    if (!seg.valid) {
        return;
    }
    if (!markerHoldLoop_.active) {
        BeginMarkerSegmentHoldLoop(seg);
        return;
    }
    if (seg.segmentIndex == markerHoldLoop_.segIndex &&
        seg.startFrame == markerHoldLoop_.segStart &&
        seg.endFrame == markerHoldLoop_.segEnd) {
        return;
    }

    const bool shouldLoop = ShouldLoopMarkerSegment(seg.startFrame, seg.endFrame);
    markerHoldLoop_.isOneShot = !shouldLoop;
    markerHoldLoop_.segStart = seg.startFrame;
    markerHoldLoop_.segEnd = seg.endFrame;
    markerHoldLoop_.segIndex = seg.segmentIndex;

    player_.SetLoopEnabled(shouldLoop);
    player_.SetPlayRegion(seg.startFrame, seg.endFrame);
    player_.SeekToFrame(seg.startFrame);
    if (!player_.IsPlaying()) {
        player_.Play();
    }
}

void WaveformWindow::EndMarkerSegmentHoldLoop() noexcept {
    if (!markerHoldLoop_.active) {
        return;
    }

    const bool prevLoop = markerHoldLoop_.wasLoopEnabled;
    const uint64_t prevPlayhead = markerHoldLoop_.prevPlayhead;
    markerHoldLoop_ = {};

    player_.Stop();
    player_.SetLoopEnabled(prevLoop);
    SyncPlayerRegion();
    player_.SeekToFrame(prevPlayhead);
}

LRESULT CALLBACK WaveformWindow::RenameEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<WaveformWindow*>(::GetPropW(hwnd, kRenamePropSelf));
    auto oldProc = reinterpret_cast<WNDPROC>(::GetPropW(hwnd, kRenamePropOldProc));

    if (msg == WM_KEYDOWN) {
        if (wParam == VK_RETURN && self != nullptr) {
            self->CommitInlineMarkerRename(false);
            return 0;
        }
        if (wParam == VK_ESCAPE && self != nullptr) {
            self->CommitInlineMarkerRename(true);
            return 0;
        }
    } else if (msg == WM_GETDLGCODE) {
        return DLGC_WANTALLKEYS;
    } else if (msg == WM_KILLFOCUS && self != nullptr) {
        self->CommitInlineMarkerRename(false);
        return 0;
    } else if (msg == WM_NCDESTROY) {
        ::RemovePropW(hwnd, kRenamePropSelf);
        ::RemovePropW(hwnd, kRenamePropOldProc);
    }

    return (oldProc != nullptr) ? ::CallWindowProcW(oldProc, hwnd, msg, wParam, lParam) : ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void WaveformWindow::BeginInlineMarkerRename(size_t idx) {
    if (!audioBuffer_ || idx >= audioBuffer_->markers.size() || hwnd_ == nullptr) {
        return;
    }
    CommitInlineMarkerRename(false);

    const LayoutMetrics layout = ComputeLayout();
    if (!layout.hasMarkerBar) {
        return;
    }
    const D2D1_RECT_F flag = ComputeMarkerFlagRect(idx, layout);
    const int editX = DipToPx(std::max(layout.markerBarRect.left, flag.left));
    const int editY = DipToPx(std::max(0.0f, flag.top - 1.0f));
    const int editW = std::max(72, DipToPx(std::max(flag.right - flag.left, 82.0f)));
    const int editH = std::max(18, DipToPx(flag.bottom - flag.top + 2.0f));

    HWND edit = ::CreateWindowExW(
        0,
        L"EDIT",
        audioBuffer_->markers[idx].label.c_str(),
        WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL,
        editX,
        editY,
        editW,
        editH,
        hwnd_,
        nullptr,
        reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(hwnd_, GWLP_HINSTANCE)),
        nullptr);

    if (edit == nullptr) {
        return;
    }

    auto hFont = static_cast<HFONT>(::GetStockObject(DEFAULT_GUI_FONT));
    ::SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(hFont), TRUE);
    ::SendMessageW(edit, EM_SETLIMITTEXT, 64, 0);
    ::SendMessageW(edit, EM_SETSEL, 0, -1);

    auto oldProc = reinterpret_cast<WNDPROC>(::SetWindowLongPtrW(edit, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WaveformWindow::RenameEditSubclassProc)));
    ::SetPropW(edit, kRenamePropSelf, this);
    ::SetPropW(edit, kRenamePropOldProc, reinterpret_cast<HANDLE>(oldProc));

    renameEditHwnd_ = edit;
    renamingMarkerIdx_ = static_cast<int>(idx);
    ::SetFocus(edit);
}

void WaveformWindow::CommitInlineMarkerRename(bool cancel) {
    if (renameCommitting_ || renameEditHwnd_ == nullptr) {
        return;
    }
    renameCommitting_ = true;

    HWND edit = renameEditHwnd_;
    const int idx = renamingMarkerIdx_;
    renameEditHwnd_ = nullptr;
    renamingMarkerIdx_ = -1;

    std::wstring newLabel;
    if (!cancel && ::IsWindow(edit)) {
        const int len = ::GetWindowTextLengthW(edit);
        if (len > 0) {
            newLabel.resize(static_cast<size_t>(len));
            ::GetWindowTextW(edit, newLabel.data(), len + 1);
            while (!newLabel.empty() && (newLabel.front() == L' ' || newLabel.front() == L'\t')) {
                newLabel.erase(newLabel.begin());
            }
            while (!newLabel.empty() && (newLabel.back() == L' ' || newLabel.back() == L'\t')) {
                newLabel.pop_back();
            }
        }
    }

    if (::IsWindow(edit)) {
        ::DestroyWindow(edit);
    }

    if (!cancel && !newLabel.empty() && audioBuffer_ && idx >= 0 && idx < static_cast<int>(audioBuffer_->markers.size())) {
        if (audioBuffer_->markers[static_cast<size_t>(idx)].label != newLabel) {
            PushUndoSnapshot();
            auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);
            mutableCopy->markers[static_cast<size_t>(idx)].label = newLabel;
            audioBuffer_ = std::move(mutableCopy);
            if (ableton_core::IsWavExtension(currentPath_)) {
                hasUnsavedEdits_ = true;
            }
            PersistMarkersToCache();
            ShowToast(std::format(L"Renamed marker -> {}", newLabel), false);
        }
    }

    renameCommitting_ = false;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::SetFocus(hwnd_);
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::PerformExportSlicesFromMarkers(std::wstring_view targetDir, bool confirmInPlace) {
    if (!audioBuffer_ || audioBuffer_->markers.empty()) {
        ShowToast(L"Place at least one marker (M) first", true);
        return;
    }

    if (targetDir.empty() && confirmInPlace && settings_.confirmSliceSaveInPlace && audioBuffer_->frameCount > 16) {
        std::vector<uint64_t> sortedFrames;
        sortedFrames.reserve(audioBuffer_->markers.size());
        for (const auto& m : audioBuffer_->markers) {
            sortedFrames.push_back(std::min<uint64_t>(m.frame, audioBuffer_->frameCount - 1));
        }
        std::sort(sortedFrames.begin(), sortedFrames.end());

        uint64_t lastBound = 0;
        size_t interiorCount = 0;
        for (uint64_t f : sortedFrames) {
            if (f > lastBound + 8 && f + 8 < audioBuffer_->frameCount) {
                ++interiorCount;
                lastBound = f;
            }
        }

        if (interiorCount > 0) {
            const size_t sliceCount = interiorCount + 1;
            std::wstring srcDir;
            const std::wstring& srcPath = audioBuffer_->filePath.empty() ? currentPath_ : audioBuffer_->filePath;
            const size_t slash = srcPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                srcDir = srcPath.substr(0, slash);
            }
            const std::wstring msg = srcDir.empty()
                ? std::format(L"Save {} slice WAV file(s) to the source folder?\n\nYou can disable this prompt in Settings → Split.", sliceCount)
                : std::format(L"Save {} slice WAV file(s) to:\n{}\n\nYou can disable this prompt in Settings → Split.", sliceCount, srcDir);
            const int choice = ::MessageBoxW(
                hwnd_,
                msg.c_str(),
                L"Save Slices to Source Folder",
                MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
            if (choice != IDYES) {
                return;
            }
        }
    }

    const auto res = ableton_core::ExportSlicesFromMarkers(
        *audioBuffer_,
        snapToZeroCrossing_,
        settings_.defaultFadeMs,
        targetDir);
    if (!res.ok) {
        ShowToast(res.errorMessage.empty() ? L"Marker slice export failed." : res.errorMessage, true);
        return;
    }
    if (targetDir.empty()) {
        ShowToast(std::format(L"Saved {} slice(s) to source folder", res.exportedPaths.size()), false);
    } else {
        ShowToast(std::format(L"Saved {} slice(s) to chosen folder", res.exportedPaths.size()), false);
    }
}

std::wstring WaveformWindow::PickSlicesDestinationFolder() const {
    struct CoInitGuard {
        HRESULT hr = E_FAIL;
        CoInitGuard() noexcept {
            hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        }
        ~CoInitGuard() noexcept {
            if (hr == S_OK || hr == S_FALSE) {
                ::CoUninitialize();
            }
        }
    } coInit;

    if (FAILED(coInit.hr) && coInit.hr != RPC_E_CHANGED_MODE) {
        return {};
    }

    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg))) || !dlg) {
        return {};
    }

    DWORD opts = 0;
    if (SUCCEEDED(dlg->GetOptions(&opts))) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    }
    dlg->SetTitle(L"Choose Folder to Save Marker Slices");

    if (!currentPath_.empty()) {
        const size_t slash = currentPath_.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            const std::wstring parentDir = currentPath_.substr(0, slash);
            ComPtr<IShellItem> initFolder;
            if (SUCCEEDED(::SHCreateItemFromParsingName(parentDir.c_str(), nullptr, IID_PPV_ARGS(&initFolder))) && initFolder) {
                dlg->SetFolder(initFolder.Get());
            }
        }
    }

    if (FAILED(dlg->Show(hwnd_))) {
        return {};
    }

    ComPtr<IShellItem> resultItem;
    if (FAILED(dlg->GetResult(&resultItem)) || !resultItem) {
        return {};
    }

    struct CoTaskMemFreeGuard {
        PWSTR ptr = nullptr;
        ~CoTaskMemFreeGuard() noexcept {
            if (ptr != nullptr) {
                ::CoTaskMemFree(ptr);
            }
        }
    } folderPath;

    if (FAILED(resultItem->GetDisplayName(SIGDN_FILESYSPATH, &folderPath.ptr)) || folderPath.ptr == nullptr) {
        return {};
    }

    return std::wstring(folderPath.ptr);
}

std::wstring WaveformWindow::BuildAlsReportText() const {
    if (!alsInfo_) {
        return {};
    }
    const auto& info = *alsInfo_;
    std::wstring out;
    out += std::format(L"Ableton Live Project X-Ray: {}\r\n", info.fileName);
    out += std::format(L"Path: {}\r\n", info.filePath);
    out += std::format(L"Version: {}\r\n", info.liveVersion.empty() ? L"Unknown" : info.liveVersion);
    out += std::format(L"Tempo: {:.2f} BPM\r\n", info.tempoBpm);
    if (!info.rootKey.empty()) {
        out += std::format(L"Scale: {} {}\r\n", info.rootKey, info.scaleName);
    }
    out += std::format(
        L"Tracks: {} MIDI, {} Audio, {} Group, {} Return\r\n",
        info.midiTrackCount, info.audioTrackCount, info.groupTrackCount, info.returnTrackCount);
    out += std::format(L"\r\nThird-Party Plugins ({}):\r\n", info.plugins.size());
    for (const auto& p : info.plugins) {
        out += std::format(L"  - [{}] {}\r\n", p.format, p.name);
    }
    out += std::format(L"\r\nMissing Samples ({} / {}):\r\n", info.missingSamples.size(), info.totalSampleRefs);
    for (const auto& m : info.missingSamples) {
        out += std::format(L"  - {}\r\n", m);
    }
    return out;
}

bool WaveformWindow::CopyTextToClipboard(std::wstring_view text) const {
    if (text.empty() || !::OpenClipboard(hwnd_)) {
        return false;
    }
    ::EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = ::GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem == nullptr) {
        ::CloseClipboard();
        return false;
    }
    void* dst = ::GlobalLock(hMem);
    if (dst != nullptr) {
        std::memcpy(dst, text.data(), text.size() * sizeof(wchar_t));
        static_cast<wchar_t*>(dst)[text.size()] = L'\0';
        ::GlobalUnlock(hMem);
        ::SetClipboardData(CF_UNICODETEXT, hMem);
    } else {
        ::GlobalFree(hMem);
        ::CloseClipboard();
        return false;
    }
    ::CloseClipboard();
    return true;
}

void WaveformWindow::ExecuteAlsAction(ButtonId id) {
    if (!alsInfo_) {
        return;
    }

    switch (id) {
        case ButtonId::AlsOpenLive:
            ::ShellExecuteW(hwnd_, L"open", alsInfo_->filePath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            ShowToast(L"Opening project in Ableton Live...", false);
            break;

        case ButtonId::AlsMissingDir: {
            if (!alsInfo_->missingSamples.empty()) {
                std::wstring first = alsInfo_->missingSamples.front();
                const size_t slash = first.find_last_of(L"\\/");
                std::wstring dir = (slash != std::wstring::npos) ? first.substr(0, slash) : std::wstring{};
                if (!dir.empty() && ::GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    ::ShellExecuteW(hwnd_, L"explore", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    ShowToast(L"Opened missing sample folder", false);
                    break;
                }
            }
            const size_t pSlash = alsInfo_->filePath.find_last_of(L"\\/");
            if (pSlash != std::wstring::npos) {
                const std::wstring projDir = alsInfo_->filePath.substr(0, pSlash);
                ::ShellExecuteW(hwnd_, L"explore", projDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                ShowToast(L"Opened project folder", false);
            }
            break;
        }

        case ButtonId::AlsCopyList: {
            const std::wstring report = BuildAlsReportText();
            if (CopyTextToClipboard(report)) {
                ShowToast(L"Copied .als X-Ray report to clipboard", false);
            } else {
                ShowToast(L"Clipboard copy failed", true);
            }
            break;
        }

        case ButtonId::AlsSaveTxt: {
            const std::wstring report = BuildAlsReportText();
            const size_t dot = alsInfo_->filePath.find_last_of(L'.');
            const std::wstring outPath = ((dot != std::wstring::npos) ? alsInfo_->filePath.substr(0, dot) : alsInfo_->filePath) + L"_xray.txt";
            // UTF-8 write via Win32 Unicode API
            const int utf8Len = ::WideCharToMultiByte(
                CP_UTF8, 0, report.data(), static_cast<int>(report.size()), nullptr, 0, nullptr, nullptr);
            if (utf8Len > 0) {
                std::string utf8(static_cast<size_t>(utf8Len), '\0');
                ::WideCharToMultiByte(
                    CP_UTF8, 0, report.data(), static_cast<int>(report.size()), utf8.data(), utf8Len, nullptr, nullptr);
                ableton_core::UniqueHandle hFile(::CreateFileW(
                    outPath.c_str(),
                    GENERIC_WRITE,
                    FILE_SHARE_READ,
                    nullptr,
                    CREATE_ALWAYS,
                    FILE_ATTRIBUTE_NORMAL,
                    nullptr));
                if (hFile) {
                    DWORD written = 0;
                    ::WriteFile(hFile.Get(), utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
                    ShowToast(L"Saved _xray.txt beside project", false);
                    break;
                }
            }
            ShowToast(L"Failed to write _xray.txt", true);
            break;
        }

        default:
            break;
    }
}

void WaveformWindow::OpenWaveformColorPicker(WaveformColorSlot slot) {
    uint32_t currentRgb = 0x4EA1D3u;
    switch (slot) {
        case WaveformColorSlot::PeakFill:
            currentRgb = (settings_.wavePrimaryRgb != 0)
                ? settings_.wavePrimaryRgb
                : (theme_.isDark ? 0x4EA1D3u : 0x2B7BB9u);
            break;
        case WaveformColorSlot::RmsFill:
            currentRgb = (settings_.waveSecondaryRgb != 0)
                ? settings_.waveSecondaryRgb
                : (theme_.isDark ? 0x88CCF1u : 0x165383u);
            break;
        case WaveformColorSlot::PeakOutline:
            currentRgb = (settings_.wavePeakOutlineRgb != 0)
                ? settings_.wavePeakOutlineRgb
                : (theme_.isDark ? 0x7CC8F8u : 0x155A92u);
            break;
        case WaveformColorSlot::RmsOutline:
            currentRgb = (settings_.waveRmsOutlineRgb != 0)
                ? settings_.waveRmsOutlineRgb
                : (theme_.isDark ? 0xFFE082u : 0xC26A00u);
            break;
        case WaveformColorSlot::Playhead:
            currentRgb = (settings_.playheadRgb != 0)
                ? settings_.playheadRgb
                : (theme_.isDark ? 0xFF764Du : 0xE04F26u);
            break;
        case WaveformColorSlot::SelectionEdge:
            currentRgb = (settings_.selectionEdgeRgb != 0)
                ? settings_.selectionEdgeRgb
                : (theme_.isDark ? 0xFF764Du : 0xE04F26u);
            break;
        case WaveformColorSlot::SelectionFill:
            currentRgb = (settings_.selectionFillRgb != 0)
                ? settings_.selectionFillRgb
                : (theme_.isDark ? 0xFF764Du : 0xE04F26u);
            break;
    }

    CHOOSECOLORW cc{};
    cc.lStructSize = sizeof(cc);
    cc.hwndOwner = hwnd_;
    cc.lpCustColors = customPalette_.data();
    cc.rgbResult = RgbHexToColorRef(currentRgb);
    cc.Flags = CC_FULLOPEN | CC_RGBINIT;

    if (::ChooseColorW(&cc)) {
        const uint32_t chosen = ColorRefToRgbHex(cc.rgbResult);
        switch (slot) {
            case WaveformColorSlot::PeakFill:
                settings_.wavePrimaryRgb = chosen;
                ShowToast(std::format(L"Peak fill color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::RmsFill:
                settings_.waveSecondaryRgb = chosen;
                ShowToast(std::format(L"RMS fill color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::PeakOutline:
                settings_.wavePeakOutlineRgb = chosen;
                ShowToast(std::format(L"Peak outline color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::RmsOutline:
                settings_.waveRmsOutlineRgb = chosen;
                ShowToast(std::format(L"RMS outline color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::Playhead:
                settings_.playheadRgb = chosen;
                ShowToast(std::format(L"Playhead color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::SelectionEdge:
                settings_.selectionEdgeRgb = chosen;
                ShowToast(std::format(L"Selection edges color: #{:06X}", chosen), false);
                break;
            case WaveformColorSlot::SelectionFill:
                settings_.selectionFillRgb = chosen;
                ShowToast(std::format(L"Selection fill color: #{:06X}", chosen), false);
                break;
        }
        settings_.Save();
        ApplyCurrentTheme();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

void WaveformWindow::ApplyDspResult(ableton_core::DspResult result, bool clearSelectionAfter) {
    if (!result.Ok()) {
        ShowToast(result.message.empty() ? L"DSP operation skipped." : result.message, true);
        return;
    }

    PushUndoSnapshot();

    const bool wasPlaying = player_.IsPlaying();
    audioBuffer_ = std::move(result.buffer);
    hasUnsavedEdits_ = true;
    InvalidateSpectrogram();
    RefreshLoudnessStats();
    if (selectedMarkerIdx_ >= static_cast<int>(audioBuffer_->markers.size())) {
        selectedMarkerIdx_ = -1;
    }

    if (clearSelectionAfter || !HasSelection() || selEndFrame_ > audioBuffer_->frameCount) {
        hasSelection_ = false;
        selStartFrame_ = 0;
        selEndFrame_ = 0;
        ResetViewRange();
    }

    player_.SetBuffer(audioBuffer_);
    SyncPlayerRegion();
    if (wasPlaying && player_.Play()) {
        OnPlaybackStartedForFollow();
    }

    ShowToast(result.message, false);
}

void WaveformWindow::PerformUndo() {
    if (undoStack_.empty()) {
        return;
    }

    audioBuffer_ = std::move(undoStack_.back());
    undoStack_.pop_back();
    hasUnsavedEdits_ = !undoStack_.empty();
    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    InvalidateSpectrogram();
    RefreshLoudnessStats();

    ClearSelection();
    ResetViewRange();
    player_.SetBuffer(audioBuffer_);
    PersistMarkersToCache();
    ShowToast(L"Undid last edit", false);
}

void WaveformWindow::PerformSaveAtomic() {
    if (!audioBuffer_ || currentPath_.empty()) {
        return;
    }

    const std::wstring targetPath = EnsureWavOutputPath(currentPath_);
    std::wstring err;
    if (!ableton_core::SaveAudioWavAtomic(*audioBuffer_, targetPath, err)) {
        ShowToast(err, true);
        return;
    }

    hasUnsavedEdits_ = false;
    if (targetPath == currentPath_) {
        // WAV file now holds the authoritative RIFF cue/labl chunks; clear stale SQLite overrides.
        ableton_core::MetadataCacheDb db;
        if (db.Open()) {
            db.ReplaceMarkers(currentPath_, {});
        }
        auto mutableCopy = std::make_shared<ableton_core::AudioBuffer>(*audioBuffer_);
        mutableCopy->markersFromFile = !mutableCopy->markers.empty();
        audioBuffer_ = std::move(mutableCopy);
        ShowToast(
            audioBuffer_->markers.empty()
                ? L"Saved WAV atomically"
                : std::format(L"Saved WAV + {} cue marker(s)", audioBuffer_->markers.size()),
            false);
    } else {
        ShowToast(L"Saved edited copy as WAV", false);
    }
}

void WaveformWindow::PerformSplitStereo() {
    if (!audioBuffer_ || audioBuffer_->channels < 2) {
        ShowToast(L"Split L/R requires stereo audio", true);
        return;
    }

    const auto splitRes = ableton_core::SplitStereoToDualMonoFiles(*audioBuffer_);
    if (!splitRes.ok) {
        ShowToast(splitRes.errorMessage, true);
        return;
    }

    ShowToast(L"Exported _L.wav & _R.wav", false);
}

void WaveformWindow::BeginDragRangeToAbleton(
    uint64_t startFrame,
    uint64_t endFrame,
    std::wstring_view tagSuffix,
    std::wstring_view toastLabel) {
    if (!audioBuffer_ || loadState_ != LoadState::Ready) {
        return;
    }

    const bool isSubRange = !(startFrame == 0 && endFrame >= audioBuffer_->frameCount);
    const bool microFade = isSubRange && settings_.microFadesOnDrag;

    std::wstring err;
    const std::wstring bouncePath = ableton_core::BounceSelectionToTempWav(
        *audioBuffer_,
        startFrame,
        endFrame,
        microFade,
        err,
        tagSuffix);

    if (bouncePath.empty()) {
        pendingDragSegValid_ = false;
        pendingDragSegLabel_.clear();
        pointerMode_ = PointerMode::None;
        if (::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
        ShowToast(err.empty() ? L"Failed to bounce temp WAV." : err, true);
        return;
    }

    // Clear pointer mode before ReleaseCapture so synchronous WM_CAPTURECHANGED stays a no-op.
    pendingDragSegValid_ = false;
    pendingDragSegLabel_.clear();
    pointerMode_ = PointerMode::None;
    if (::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }

    std::vector<std::wstring> files;
    files.push_back(bouncePath);
    const DragDropResult result = StartOleFilesDragDrop(files);
    if (result.outcome == DragDropOutcome::Dropped) {
        if (result.target == DragDropTargetKind::AbletonLive) {
            ShowToast(std::wstring(toastLabel) + L" -> Ableton Live", false);
        } else if (result.target == DragDropTargetKind::FolderOrDesktop) {
            ShowToast(std::wstring(toastLabel) + L" -> Folder", false);
        } else {
            ShowToast(std::wstring(toastLabel), false);
        }
    } else if (result.outcome == DragDropOutcome::Failed) {
        ShowToast(L"Drag-and-drop failed", true);
    }
}

void WaveformWindow::BeginDragSelectionToAbleton() {
    if (!audioBuffer_ || loadState_ != LoadState::Ready) {
        return;
    }

    const bool hasSel = HasSelection();
    const uint64_t startF = hasSel ? selStartFrame_ : 0;
    const uint64_t endF = hasSel ? selEndFrame_ : audioBuffer_->frameCount;
    BeginDragRangeToAbleton(
        startF,
        endF,
        {},
        hasSel ? L"Dropped slice (.wav)" : L"Dropped sample (.wav)");
}

void WaveformWindow::BeginDragAllSlices() {
    pointerMode_ = PointerMode::None;
    if (::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }

    if (!audioBuffer_ || loadState_ != LoadState::Ready || audioBuffer_->markers.empty()) {
        ShowToast(L"Place at least one marker (M) first", true);
        return;
    }

    wchar_t tempRoot[MAX_PATH]{};
    const DWORD tempLen = ::GetTempPathW(MAX_PATH, tempRoot);
    if (tempLen == 0 || tempLen >= MAX_PATH) {
        ShowToast(L"Failed to access temporary directory.", true);
        return;
    }

    std::wstring batchDir(tempRoot, tempLen);
    if (!batchDir.empty() && batchDir.back() != L'\\') {
        batchDir.push_back(L'\\');
    }
    batchDir += L"DOpusAbletonSlices";
    ::CreateDirectoryW(batchDir.c_str(), nullptr);
    batchDir += std::format(L"\\batch_{}", ::GetTickCount64());
    ::CreateDirectoryW(batchDir.c_str(), nullptr);

    const auto res = ableton_core::ExportSlicesFromMarkers(
        *audioBuffer_,
        snapToZeroCrossing_,
        settings_.defaultFadeMs,
        batchDir);
    if (!res.ok || res.exportedPaths.empty()) {
        ShowToast(res.errorMessage.empty() ? L"Marker slice export failed." : res.errorMessage, true);
        return;
    }

    const DragDropResult dragRes = StartOleFilesDragDrop(res.exportedPaths, true);
    if (dragRes.outcome == DragDropOutcome::Dropped) {
        if (dragRes.target == DragDropTargetKind::AbletonLive) {
            ShowToast(std::format(L"Dropped {} slice(s) -> Ableton Live", res.exportedPaths.size()), false);
        } else if (dragRes.target == DragDropTargetKind::FolderOrDesktop) {
            ShowToast(std::format(L"Copied {} slice(s) -> Folder", res.exportedPaths.size()), false);
        } else {
            ShowToast(std::format(L"Dropped {} slice(s)", res.exportedPaths.size()), false);
        }
    } else if (dragRes.outcome == DragDropOutcome::Failed) {
        ShowToast(L"Slice drag-and-drop failed", true);
    }
}

void WaveformWindow::ExecuteSettingsItem(SettingsHitId item) {
    auto cycleValue = [](float cur, const float* vals, size_t n) -> float {
        for (size_t i = 0; i < n; ++i) {
            if (std::fabs(cur - vals[i]) < 0.05f) {
                return vals[(i + 1) % n];
            }
        }
        return vals[0];
    };

    switch (item) {
        case SettingsHitId::TabGeneral:
            settingsTab_ = SettingsTab::General;
            return;
        case SettingsHitId::TabColors:
            settingsTab_ = SettingsTab::ColorsAndDsp;
            return;
        case SettingsHitId::TabSplit:
            settingsTab_ = SettingsTab::Split;
            return;
        case SettingsHitId::TabAbout:
            settingsTab_ = SettingsTab::About;
            return;

        case SettingsHitId::ToggleConfirmSliceSave:
            settings_.confirmSliceSaveInPlace = !settings_.confirmSliceSaveInPlace;
            settings_.Save();
            ShowToast(
                settings_.confirmSliceSaveInPlace
                    ? L"Confirm slice save to source: ON"
                    : L"Confirm slice save to source: OFF",
                false);
            break;

        case SettingsHitId::ToggleTooltips:
            settings_.showTooltips = !settings_.showTooltips;
            settings_.Save();
            if (!settings_.showTooltips) {
                HideTooltip();
            }
            ShowToast(settings_.showTooltips ? L"Tooltips: ON" : L"Tooltips: OFF", false);
            break;

        case SettingsHitId::ToggleShortcutHints:
            settings_.showShortcutHints = !settings_.showShortcutHints;
            settings_.Save();
            ShowToast(settings_.showShortcutHints ? L"Shortcut hints: ON" : L"Shortcut hints: OFF", false);
            break;

        case SettingsHitId::ToggleAutoPlay:
            settings_.autoPlayOnSelect = !settings_.autoPlayOnSelect;
            settings_.Save();
            if (hwnd_ != nullptr) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            ShowToast(settings_.autoPlayOnSelect ? L"Autoplay on select: ON" : L"Autoplay on select: OFF", false);
            break;

        case SettingsHitId::ToggleFollowPlayhead:
            settings_.followPlayhead = !settings_.followPlayhead;
            followPausedByUser_ = false;
            settings_.Save();
            if (settings_.followPlayhead && player_.IsPlaying()) {
                SnapViewPlayheadToLeft(player_.GetPlayheadFrame());
            }
            if (hwnd_ != nullptr) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            ShowToast(settings_.followPlayhead ? L"Follow playhead: ON" : L"Follow playhead: OFF", false);
            break;

        case SettingsHitId::ToggleDefaultSnap:
            settings_.snapZeroCrossing = !settings_.snapZeroCrossing;
            snapToZeroCrossing_ = settings_.snapZeroCrossing;
            settings_.Save();
            ShowToast(snapToZeroCrossing_ ? L"Default snap: ON" : L"Default snap: OFF", false);
            break;

        case SettingsHitId::ToggleDragFades:
            settings_.microFadesOnDrag = !settings_.microFadesOnDrag;
            settings_.Save();
            ShowToast(settings_.microFadesOnDrag ? L"Drag micro-fades: ON" : L"Drag micro-fades: OFF", false);
            break;

        case SettingsHitId::ToggleLoudnessMatch:
            settings_.loudnessMatchEnabled = !settings_.loudnessMatchEnabled;
            settings_.Save();
            SyncAuditionGain();
            ShowToast(settings_.loudnessMatchEnabled ? L"Loudness match (-14 LUFS): ON" : L"Loudness match: OFF", false);
            break;

        case SettingsHitId::ToggleAutoSaveTags:
            settings_.autoSaveBpmKeyMetadata = !settings_.autoSaveBpmKeyMetadata;
            settings_.Save();
            ShowToast(
                settings_.autoSaveBpmKeyMetadata
                    ? L"Auto-save BPM/Key to file tags: ON"
                    : L"Auto-save BPM/Key to file tags: OFF",
                false);
            break;

        case SettingsHitId::CycleThemeMode: {
            settings_.themeMode = (settings_.themeMode + 1) % 3;
            settings_.Save();
            ApplyCurrentTheme();
            const wchar_t* name = (settings_.themeMode == 1) ? L"Dark" : (settings_.themeMode == 2 ? L"Light" : L"Auto");
            ShowToast(std::format(L"Theme mode: {}", name), false);
            break;
        }

        case SettingsHitId::MarkerMinLoopDec:
            AdjustMarkerMinLoop(-1);
            break;

        case SettingsHitId::MarkerMinLoopInc:
            AdjustMarkerMinLoop(1);
            break;

        case SettingsHitId::InfoFontDec:
            AdjustInfoFontSize(-1.0f);
            break;

        case SettingsHitId::InfoFontInc:
            AdjustInfoFontSize(1.0f);
            break;

        case SettingsHitId::UiScaleDec:
            AdjustUiScale(-1, false);
            break;

        case SettingsHitId::UiScaleInc:
            AdjustUiScale(1, false);
            break;

        case SettingsHitId::UiScaleReset:
            AdjustUiScale(0, true);
            break;

        case SettingsHitId::CycleNormTarget: {
            constexpr float kNormOpts[] = {-0.1f, -1.0f, -3.0f, -6.0f};
            settings_.normalizeTargetDbfs = cycleValue(settings_.normalizeTargetDbfs, kNormOpts, std::size(kNormOpts));
            settings_.Save();
            ShowToast(std::format(L"Norm target: {:+.1f} dBFS", settings_.normalizeTargetDbfs), false);
            break;
        }

        case SettingsHitId::CycleStripThresh: {
            constexpr float kThreshOpts[] = {-60.0f, -48.0f, -36.0f, -24.0f};
            settings_.stripSilenceThresholdDbfs = cycleValue(settings_.stripSilenceThresholdDbfs, kThreshOpts, std::size(kThreshOpts));
            settings_.Save();
            ShowToast(std::format(L"Strip threshold: {:.0f} dBFS", settings_.stripSilenceThresholdDbfs), false);
            break;
        }

        case SettingsHitId::CycleStripPad: {
            constexpr float kPadOpts[] = {0.0f, 5.0f, 10.0f, 20.0f};
            settings_.stripSilencePadMs = cycleValue(settings_.stripSilencePadMs, kPadOpts, std::size(kPadOpts));
            settings_.Save();
            ShowToast(std::format(L"Strip pad: {:.0f} ms", settings_.stripSilencePadMs), false);
            break;
        }

        case SettingsHitId::CycleFadeMs: {
            constexpr float kFadeOpts[] = {1.0f, 3.0f, 5.0f, 10.0f};
            settings_.defaultFadeMs = cycleValue(settings_.defaultFadeMs, kFadeOpts, std::size(kFadeOpts));
            settings_.Save();
            ShowToast(std::format(L"Default fade: {:.1f} ms", settings_.defaultFadeMs), false);
            break;
        }

        case SettingsHitId::ViewModeWave:
            settings_.specDisplayMode = 0;
            settings_.Save();
            InvalidateSpectrogram();
            ShowToast(L"View: Waveform only", false);
            break;

        case SettingsHitId::ViewModeOverlay:
            settings_.specDisplayMode = 1;
            settings_.Save();
            InvalidateSpectrogram();
            ShowToast(L"View: Waveform + Spectrogram overlay", false);
            break;

        case SettingsHitId::ViewModeSpec:
            settings_.specDisplayMode = 2;
            settings_.Save();
            InvalidateSpectrogram();
            ShowToast(L"View: Spectrogram heatmap", false);
            break;

        case SettingsHitId::WaveStyleFilled:
            settings_.waveformStyle = 0;
            settings_.Save();
            ShowToast(L"Waveform style: Filled", false);
            break;

        case SettingsHitId::WaveStyleOutline:
            settings_.waveformStyle = 1;
            settings_.Save();
            ShowToast(L"Waveform style: Outline", false);
            break;

        case SettingsHitId::WaveStyleBoth:
            settings_.waveformStyle = 2;
            settings_.Save();
            ShowToast(L"Waveform style: Filled + Outline", false);
            break;

        case SettingsHitId::ToggleShowWavePeak:
            settings_.showWavePeak = !settings_.showWavePeak;
            settings_.Save();
            ShowToast(settings_.showWavePeak ? L"Show Peak: ON" : L"Show Peak: OFF", false);
            break;

        case SettingsHitId::ToggleShowWaveRms:
            settings_.showWaveRms = !settings_.showWaveRms;
            settings_.Save();
            ShowToast(settings_.showWaveRms ? L"Show RMS: ON" : L"Show RMS: OFF", false);
            break;

        case SettingsHitId::PickPrimaryColor:
            OpenWaveformColorPicker(WaveformColorSlot::PeakFill);
            break;

        case SettingsHitId::PickSecondaryColor:
            OpenWaveformColorPicker(WaveformColorSlot::RmsFill);
            break;

        case SettingsHitId::PickPeakOutlineColor:
            OpenWaveformColorPicker(WaveformColorSlot::PeakOutline);
            break;

        case SettingsHitId::PickRmsOutlineColor:
            OpenWaveformColorPicker(WaveformColorSlot::RmsOutline);
            break;

        case SettingsHitId::PickPlayheadColor:
            OpenWaveformColorPicker(WaveformColorSlot::Playhead);
            break;

        case SettingsHitId::PickSelectionEdgeColor:
            OpenWaveformColorPicker(WaveformColorSlot::SelectionEdge);
            break;

        case SettingsHitId::PickSelectionFillColor:
            OpenWaveformColorPicker(WaveformColorSlot::SelectionFill);
            break;

        case SettingsHitId::ResetColors:
            settings_.wavePrimaryRgb = 0;
            settings_.waveSecondaryRgb = 0;
            settings_.wavePeakOutlineRgb = 0;
            settings_.waveRmsOutlineRgb = 0;
            settings_.playheadRgb = 0;
            settings_.selectionEdgeRgb = 0;
            settings_.selectionFillRgb = 0;
            settings_.Save();
            ApplyCurrentTheme();
            ShowToast(L"Reset waveform colors to theme defaults", false);
            break;

        case SettingsHitId::AboutOpenGitHub:
            OpenUrlInBrowser(kGitHubRepoUrl);
            break;

        case SettingsHitId::AboutOpenUsePolicy:
            OpenUrlInBrowser(kUsePolicyUrl);
            break;

        case SettingsHitId::AboutDownloadUpdate:
            OpenUrlInBrowser(updateDownloadUrl_.empty() ? kGitHubReleasesUrl : updateDownloadUrl_);
            break;

        case SettingsHitId::AboutCheckUpdate:
            StartUpdateCheckAsync(true);
            break;

        default:
            break;
    }
}

void WaveformWindow::ResetTooltipTimer(ButtonId hovered) {
    if (!settings_.showTooltips || settingsOpen_ || convertOpen_ ||
        openOverflowMenu_ != OverflowMenuKind::None ||
        hovered == ButtonId::None || hovered == ButtonId::InfoBadge ||
        (hovered == ButtonId::MixerBadge && mixerPopupOpen_)) {
        HideTooltip();
        return;
    }
    if (hovered != tooltipButton_) {
        hoveringSelection_ = false;
        selectionTooltipVisible_ = false;
        hoveringMarkerSegment_ = false;
        markerSegmentTooltipVisible_ = false;
        tooltipButton_ = hovered;
        tooltipVisible_ = false;
        if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
            ::SetTimer(hwnd_, kTooltipTimerId, 420, nullptr);
        }
    }
}

void WaveformWindow::HideTooltip() noexcept {
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::KillTimer(hwnd_, kTooltipTimerId);
    }
    tooltipButton_ = ButtonId::None;
    tooltipVisible_ = false;
    hoveringSelection_ = false;
    selectionTooltipVisible_ = false;
    hoveringMarkerSegment_ = false;
    markerSegmentTooltipVisible_ = false;
}

void WaveformWindow::ExecuteButtonAction(ButtonId id, bool shiftHeld, bool rightClick) {
    if (id == ButtonId::Row1Overflow) {
        settingsOpen_ = false;
        CloseGainPopover();
        openOverflowMenu_ = (openOverflowMenu_ == OverflowMenuKind::Row1)
            ? OverflowMenuKind::None
            : OverflowMenuKind::Row1;
        hoveredOverflowItem_ = ButtonId::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::Row2Overflow) {
        settingsOpen_ = false;
        CloseGainPopover();
        openOverflowMenu_ = (openOverflowMenu_ == OverflowMenuKind::Row2)
            ? OverflowMenuKind::None
            : OverflowMenuKind::Row2;
        hoveredOverflowItem_ = ButtonId::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::Row3Overflow) {
        settingsOpen_ = false;
        CloseGainPopover();
        openOverflowMenu_ = (openOverflowMenu_ == OverflowMenuKind::Row3)
            ? OverflowMenuKind::None
            : OverflowMenuKind::Row3;
        hoveredOverflowItem_ = ButtonId::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::Settings) {
        convertOpen_ = false;
        CloseGainPopover();
        openOverflowMenu_ = OverflowMenuKind::None;
        hoveredOverflowItem_ = ButtonId::None;
        settingsOpen_ = !settingsOpen_;
        hoveredSettingsItem_ = SettingsHitId::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::MixerBadge) {
        mixerPopupOpen_ = !mixerPopupOpen_;
        settings_.mixerBoxOpen = mixerPopupOpen_;
        settings_.Save();
        hoveredMixerItem_ = MixerHitId::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::InfoBadge) {
        infoPopupOpen_ = !infoPopupOpen_;
        settings_.infoBoxOpen = infoPopupOpen_;
        settings_.Save();
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::ClipBadge) {
        if (!player_.HasOutputClipped() && !player_.IsLiveClipping()) {
            return;
        }
        player_.ClearClipHold();
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        ShowToast(L"Clip indicator reset", false);
        return;
    }

    if (id == ButtonId::UpdateBanner) {
        OpenUrlInBrowser(updateDownloadUrl_.empty() ? kGitHubReleasesUrl : updateDownloadUrl_);
        return;
    }

    if (id == ButtonId::AutoPlay) {
        settings_.autoPlayOnSelect = !settings_.autoPlayOnSelect;
        settings_.Save();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        ShowToast(settings_.autoPlayOnSelect ? L"Autoplay on select: ON" : L"Autoplay on select: OFF", false);
        return;
    }

    if (id == ButtonId::Follow) {
        if (settings_.followPlayhead && followPausedByUser_ && player_.IsPlaying()) {
            followPausedByUser_ = false;
            SnapViewPlayheadToLeft(player_.GetPlayheadFrame());
            if (hwnd_ != nullptr) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            ShowToast(L"Follow playhead: resumed", false);
            return;
        }
        settings_.followPlayhead = !settings_.followPlayhead;
        followPausedByUser_ = false;
        settings_.Save();
        if (settings_.followPlayhead && player_.IsPlaying()) {
            SnapViewPlayheadToLeft(player_.GetPlayheadFrame());
        }
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        ShowToast(settings_.followPlayhead ? L"Follow playhead: ON" : L"Follow playhead: OFF", false);
        return;
    }

    if (loadState_ != LoadState::Ready || !audioBuffer_) {
        return;
    }

    if (markerHoldLoop_.active && markerHoldLoop_.isOneShot) {
        EndMarkerSegmentHoldLoop();
    }

    const uint64_t selA = HasSelection() ? selStartFrame_ : 0;
    const uint64_t selB = HasSelection() ? selEndFrame_ : 0;

    switch (id) {
        case ButtonId::Play:
            TogglePlaybackWithFollow();
            break;

        case ButtonId::Loop:
            player_.SetLoopEnabled(!player_.IsLoopEnabled());
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ButtonId::Snap:
            snapToZeroCrossing_ = !snapToZeroCrossing_;
            if (snapToZeroCrossing_ && HasSelection() && audioBuffer_) {
                uint64_t snappedA = selStartFrame_;
                uint64_t snappedB = selEndFrame_;
                if (ableton_core::SnapSelectionToAudioBounds(
                        *audioBuffer_,
                        snappedA,
                        snappedB,
                        settings_.stripSilenceThresholdDbfs,
                        256)) {
                    selStartFrame_ = snappedA;
                    selEndFrame_ = snappedB;
                    SyncPlayerRegion();
                    player_.SeekToFrame(selStartFrame_);
                }
            }
            if (hwnd_ != nullptr) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            ShowToast(snapToZeroCrossing_ ? L"Audio & zero-crossing snap: ON" : L"Snap: OFF", false);
            break;

        case ButtonId::PitchBadge: {
            if (shiftHeld) {
                player_.SetPitchSemitones(0.0f);
                ShowToast(L"Pitch reset: 0 st", false);
            } else {
                const float delta = rightClick ? -1.0f : 1.0f;
                const float next = std::clamp(player_.GetPitchSemitones() + delta, -12.0f, 12.0f);
                player_.SetPitchSemitones(next);
                ShowToast(std::format(L"Audition pitch: {:+.0f} st", next), false);
            }
            break;
        }

        case ButtonId::LoudnessMatch:
            settings_.loudnessMatchEnabled = !settings_.loudnessMatchEnabled;
            settings_.Save();
            SyncAuditionGain();
            ShowToast(settings_.loudnessMatchEnabled ? L"Loudness match (-14 LUFS): ON" : L"Loudness match: OFF", false);
            break;

        case ButtonId::DspTrim:
            if (HasSelection()) {
                ApplyDspResult(ableton_core::DspTrimToSelection(*audioBuffer_, selStartFrame_, selEndFrame_), true);
            } else {
                ShowToast(L"Drag on waveform to select a region first", true);
            }
            break;

        case ButtonId::DspStrip:
            ApplyDspResult(
                ableton_core::DspStripSilence(*audioBuffer_, settings_.stripSilenceThresholdDbfs, settings_.stripSilencePadMs),
                true);
            break;

        case ButtonId::DspGain:
            if (gainPopupOpen_) {
                CloseGainPopover(true);
            } else {
                OpenGainPopover();
            }
            break;

        case ButtonId::DspNormalize: {
            const float targetDb = shiftHeld ? -3.0f : settings_.normalizeTargetDbfs;
            ApplyDspResult(ableton_core::DspNormalizePeak(*audioBuffer_, targetDb, selA, selB), false);
            break;
        }

        case ButtonId::DspDcOffset:
            ApplyDspResult(ableton_core::DspRemoveDcOffset(*audioBuffer_, selA, selB), false);
            break;

        case ButtonId::DspSplitLR:
            PerformSplitStereo();
            break;

        case ButtonId::DspMono:
            ApplyDspResult(ableton_core::DspSumToMono(*audioBuffer_), false);
            break;

        case ButtonId::DspReverse:
            ApplyDspResult(ableton_core::DspReverse(*audioBuffer_, selA, selB), false);
            break;

        case ButtonId::DspMicroFade:
            ApplyDspResult(ableton_core::DspApplyMicroFades(*audioBuffer_, settings_.defaultFadeMs, selA, selB), false);
            break;

        case ButtonId::MarkerAdd:
            AddMarkerAtFrame(player_.GetPlayheadFrame());
            break;

        case ButtonId::MarkerDel:
            DeleteSelectedMarker();
            break;

        case ButtonId::MarkerSplit:
            PerformExportSlicesFromMarkers({}, true);
            break;

        case ButtonId::Undo:
            PerformUndo();
            break;

        case ButtonId::Save:
            PerformSaveAtomic();
            break;

        case ButtonId::Convert:
            OpenConvertDialog();
            break;

        default:
            break;
    }
}

LRESULT CALLBACK WaveformWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WaveformWindow* self = nullptr;

    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<WaveformWindow*>(createStruct->lpCreateParams);
        self->hwnd_ = hwnd;
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<WaveformWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (self == nullptr) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_NCDESTROY) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        std::unique_ptr<WaveformWindow> owned(self);
        owned->hwnd_ = nullptr;
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    return self->HandleMessage(msg, wParam, lParam);
}

LRESULT WaveformWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (customHook_) {
        LRESULT customResult = 0;
        if (customHook_(*this, msg, wParam, lParam, customResult)) {
            return customResult;
        }
    }

    switch (msg) {
        case WM_CREATE: {
            UpdateDpi(::GetDpiForWindow(hwnd_));
            EnsureDeviceIndependentResources();
            ableton_core::CleanupOldTempBounces(24);
            player_.SetStateCallback([hwnd = hwnd_](bool isPlaying) {
                if (hwnd != nullptr && ::IsWindow(hwnd)) {
                    ::PostMessageW(hwnd, kMsgPlaybackState, isPlaying ? 1u : 0u, 0);
                }
            });
            {
                const uint64_t nowUnix = CurrentUnixTimeSeconds();
                if (settings_.lastUpdateCheckUnix == 0 ||
                    nowUnix < settings_.lastUpdateCheckUnix ||
                    nowUnix >= settings_.lastUpdateCheckUnix + 86400ULL) {
                    StartUpdateCheckAsync(false);
                }
            }
            return 0;
        }

        case WM_DESTROY: {
            CancelActiveUpdateCheck();
            CancelActiveConvert();
            CancelActiveLoad();
            player_.SetStateCallback(nullptr);
            EndMarkerSegmentHoldLoop();
            player_.Stop();
            SyncPlaybackTimer(false);
            ::KillTimer(hwnd_, kToastTimerId);
            ::KillTimer(hwnd_, kTooltipTimerId);
            DiscardDeviceResources();
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE: {
            const UINT width = LOWORD(lParam);
            const UINT height = HIWORD(lParam);
            if (renderTarget_ && width > 0 && height > 0) {
                const HRESULT hr = renderTarget_->Resize(D2D1::SizeU(width, height));
                if (hr == D2DERR_RECREATE_TARGET) {
                    DiscardDeviceResources();
                }
            }
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_DPICHANGED: {
            UpdateDpi(HIWORD(wParam));
            ApplyEffectiveDpi();
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_SETTINGCHANGE: {
            hostDarkHint_ = IsSystemDarkModeEnabled();
            ApplyCurrentTheme();
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(hwnd_, &ps);
            Render();
            ::EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_TIMER: {
            if (wParam == kPlayheadTimerId) {
                UpdateFollowPlayhead();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wParam == kToastTimerId) {
                ::KillTimer(hwnd_, kToastTimerId);
                toastMessage_.clear();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }
            if (wParam == kTooltipTimerId) {
                ::KillTimer(hwnd_, kTooltipTimerId);
                if (settings_.showTooltips && !settingsOpen_ && !convertOpen_ &&
                    openOverflowMenu_ == OverflowMenuKind::None) {
                    if (tooltipButton_ != ButtonId::None) {
                        tooltipVisible_ = true;
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (hoveringSelection_ && HasSelection()) {
                        selectionTooltipVisible_ = true;
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (hoveringMarkerSegment_ && hoveredMarkerSegIdx_ >= 0) {
                        markerSegmentTooltipVisible_ = true;
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                }
                return 0;
            }
            break;
        }

        case WM_MOUSELEAVE: {
            hoveredButton_ = ButtonId::None;
            hoveredAlsBtn_ = ButtonId::None;
            hoveredSettingsItem_ = SettingsHitId::None;
            hoveredConvertItem_ = ConvertHitId::None;
            hoveredOverflowItem_ = ButtonId::None;
            hoveredMixerItem_ = MixerHitId::None;
            hoveredGainItem_ = GainHitId::None;
            hoveredMarkerIdx_ = -1;
            hoveredMarkerSegIdx_ = -1;
            HideTooltip();
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case kMsgLoadComplete: {
            ApplyPendingLoadResult();
            return 0;
        }

        case kMsgConvertComplete: {
            ApplyPendingConvertResult();
            return 0;
        }

        case kMsgUpdateCheckComplete: {
            ApplyPendingUpdateResult();
            return 0;
        }

        case kMsgPlaybackState: {
            const bool playing = (wParam != 0);
            if (!playing) {
                followPausedByUser_ = false;
                if (markerHoldLoop_.active && markerHoldLoop_.isOneShot &&
                    pointerMode_ != PointerMode::LoopingMarkerSegment) {
                    EndMarkerSegmentHoldLoop();
                }
            }
            SyncPlaybackTimer(playing);
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            ::SetFocus(hwnd_);
            const int pxX = GET_X_LPARAM(lParam);
            const int pxY = GET_Y_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const float y = PxToDip(pxY);
            if (viewMode_ == ViewMode::AlsProject && loadState_ == LoadState::Ready && alsInfo_) {
                RECT rc{};
                ::GetClientRect(hwnd_, &rc);
                const float wDip = std::max(1.0f, PxToDip(rc.right - rc.left));
                const auto alsBtns = ComputeAlsHeaderButtons(wDip);
                for (const auto& b : alsBtns) {
                    if (b.enabled && PointInRect(x, y, b.rect)) {
                        ExecuteAlsAction(b.id);
                        return 0;
                    }
                }
                return 0;
            }
            const bool shiftHeld = (wParam & MK_SHIFT) != 0;
            const bool altHeld = (::GetKeyState(VK_MENU) & 0x8000) != 0;

            const LayoutMetrics layout = ComputeLayout();

            if (convertOpen_) {
                const D2D1_RECT_F dlgRect = ComputeConvertDialogRect(layout);
                const ConvertHitId hit = HitTestConvert(x, y, dlgRect);
                if (hit != ConvertHitId::None) {
                    ExecuteConvertItem(hit);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                } else if (!PointInRect(x, y, dlgRect) && !convertBusy_) {
                    CloseConvertDialog();
                }
                return 0;
            }

            if (settingsOpen_) {
                const D2D1_RECT_F popRect = ComputeSettingsPopoverRect(layout);
                const SettingsHitId item = HitTestSettings(x, y, popRect);
                if (item != SettingsHitId::None) {
                    ExecuteSettingsItem(item);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (HitTestButton(x, y, layout) == ButtonId::Settings) {
                    settingsOpen_ = false;
                    hoveredSettingsItem_ = SettingsHitId::None;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                settingsOpen_ = false;
                hoveredSettingsItem_ = SettingsHitId::None;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                if (PointInRect(x, y, popRect)) {
                    return 0;
                }
            }

            if (openOverflowMenu_ != OverflowMenuKind::None) {
                const auto& ovItems = ActiveOverflowItems(layout);
                if (ovItems.empty()) {
                    CloseOverflowMenu();
                } else {
                    bool insideMenu = false;
                    const ButtonId ovHit = HitTestOverflowMenu(x, y, layout, insideMenu);
                    if (ovHit != ButtonId::None) {
                        if (ovHit == ButtonId::DragToLive) {
                            CloseOverflowMenu();
                            if (loadState_ == LoadState::Ready) {
                                pointerMode_ = PointerMode::PendingDragToLive;
                                dragAnchorPx_ = POINT{pxX, pxY};
                                ::SetCapture(hwnd_);
                            }
                            return 0;
                        }
                        if (ovHit == ButtonId::MarkerSplit) {
                            CloseOverflowMenu();
                            if (loadState_ == LoadState::Ready && audioBuffer_ && !audioBuffer_->markers.empty()) {
                                pointerMode_ = PointerMode::PendingDragSlices;
                                dragAnchorPx_ = POINT{pxX, pxY};
                                ::SetCapture(hwnd_);
                            } else {
                                ShowToast(L"Place at least one marker (M) first", true);
                            }
                            return 0;
                        }
                        const bool keepOpen =
                            ((openOverflowMenu_ == OverflowMenuKind::Row1) &&
                             (ovHit == ButtonId::Loop || ovHit == ButtonId::AutoPlay ||
                              ovHit == ButtonId::Follow || ovHit == ButtonId::Snap ||
                              ovHit == ButtonId::LoudnessMatch)) ||
                            ((openOverflowMenu_ == OverflowMenuKind::Row2) &&
                             (ovHit == ButtonId::PitchBadge));
                        if (!keepOpen) {
                            CloseOverflowMenu();
                        }
                        ExecuteButtonAction(ovHit, shiftHeld, false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                        return 0;
                    }
                    if (insideMenu) {
                        return 0;
                    }
                    const ButtonId outsideBtn = HitTestButton(x, y, layout);
                    const bool clickedSelfTrigger =
                        (openOverflowMenu_ == OverflowMenuKind::Row1 && outsideBtn == ButtonId::Row1Overflow) ||
                        (openOverflowMenu_ == OverflowMenuKind::Row2 && outsideBtn == ButtonId::Row2Overflow) ||
                        (openOverflowMenu_ == OverflowMenuKind::Row3 && outsideBtn == ButtonId::Row3Overflow);
                    CloseOverflowMenu();
                    if (clickedSelfTrigger) {
                        return 0;
                    }
                    // Fall through if user clicked another toolbar button so it triggers in 1 click.
                    if (outsideBtn == ButtonId::None) {
                        return 0;
                    }
                }
            }

            if (gainPopupOpen_) {
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(layout);
                if (PointInRect(x, y, gainRect)) {
                    const GainHitId gHit = HitTestGain(x, y, gainRect);
                    if (gHit == GainHitId::Slider) {
                        HideTooltip();
                        UpdateGainDbFromDipX(x, gainRect);
                        pointerMode_ = PointerMode::DraggingGainSlider;
                        ::SetCapture(hwnd_);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (gHit == GainHitId::StepDown) {
                        const float next = std::clamp(gainPreviewDb_ - 0.5f, -24.0f, 24.0f);
                        gainPreviewDb_ = (std::fabs(next) < 0.05f) ? 0.0f : next;
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (gHit == GainHitId::StepUp) {
                        const float next = std::clamp(gainPreviewDb_ + 0.5f, -24.0f, 24.0f);
                        gainPreviewDb_ = (std::fabs(next) < 0.05f) ? 0.0f : next;
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (gHit == GainHitId::Reset) {
                        gainPreviewDb_ = 0.0f;
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (gHit == GainHitId::Apply) {
                        ApplyGainPopover();
                    } else if (gHit == GainHitId::Cancel) {
                        CloseGainPopover(true);
                    }
                    return 0;
                }

                const bool insideMixer = mixerPopupOpen_ && PointInRect(x, y, ComputeMixerCardRect(layout));
                const bool onInfoControls = (loadState_ == LoadState::Ready && audioBuffer_) && (
                    (infoPopupOpen_ && layout.infoFontDecRect.right > layout.infoFontDecRect.left && PointInRect(x, y, layout.infoFontDecRect)) ||
                    (infoPopupOpen_ && layout.infoFontIncRect.right > layout.infoFontIncRect.left && PointInRect(x, y, layout.infoFontIncRect)) ||
                    (layout.infoSummaryRect.right > layout.infoSummaryRect.left && PointInRect(x, y, layout.infoSummaryRect)));
                const ButtonId outsideBtn = HitTestButton(x, y, layout);
                if (outsideBtn == ButtonId::DspGain) {
                    CloseGainPopover(true);
                    return 0;
                }
                const bool keepGainOpen = insideMixer || onInfoControls ||
                    outsideBtn == ButtonId::Play ||
                    outsideBtn == ButtonId::Loop ||
                    outsideBtn == ButtonId::AutoPlay ||
                    outsideBtn == ButtonId::Follow ||
                    outsideBtn == ButtonId::MixerBadge ||
                    outsideBtn == ButtonId::ClipBadge ||
                    outsideBtn == ButtonId::InfoBadge;
                if (!keepGainOpen) {
                    CloseGainPopover(true);
                }
            }

            if (mixerPopupOpen_) {
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(layout);
                if (PointInRect(x, y, mixRect)) {
                    const MixerHitId mHit = HitTestMixer(x, y, mixRect);
                    if (mHit == MixerHitId::VolumeSlider) {
                        HideTooltip();
                        UpdateMixerVolumeFromDipX(x, mixRect);
                        pointerMode_ = PointerMode::DraggingMixerVolume;
                        ::SetCapture(hwnd_);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (mHit == MixerHitId::PanSlider) {
                        HideTooltip();
                        UpdateMixerPanFromDipX(x, mixRect);
                        pointerMode_ = PointerMode::DraggingMixerPan;
                        ::SetCapture(hwnd_);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (mHit == MixerHitId::Reset) {
                        settings_.mixerVolume = 1.0f;
                        settings_.mixerPan = 0.0f;
                        settings_.Save();
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ShowToast(L"Mixer reset (0.0 dB, C)", false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }

            if (loadState_ == LoadState::Ready && audioBuffer_) {
                if (infoPopupOpen_) {
                    if (layout.infoFontDecRect.right > layout.infoFontDecRect.left &&
                        PointInRect(x, y, layout.infoFontDecRect)) {
                        AdjustInfoFontSize(-1.0f);
                        return 0;
                    }
                    if (layout.infoFontIncRect.right > layout.infoFontIncRect.left &&
                        PointInRect(x, y, layout.infoFontIncRect)) {
                        AdjustInfoFontSize(1.0f);
                        return 0;
                    }
                }
                // Clicking the inline bottom-right summary text also expands/collapses the info card.
                if (layout.infoSummaryRect.right > layout.infoSummaryRect.left &&
                    PointInRect(x, y, layout.infoSummaryRect)) {
                    ExecuteButtonAction(ButtonId::InfoBadge, shiftHeld);
                    return 0;
                }
            }

            const ButtonId btn = HitTestButton(x, y, layout);

            if (btn == ButtonId::Settings || btn == ButtonId::MixerBadge ||
                btn == ButtonId::InfoBadge || btn == ButtonId::UpdateBanner) {
                ExecuteButtonAction(btn, shiftHeld);
                return 0;
            }

            if (btn == ButtonId::DragToLive) {
                if (loadState_ == LoadState::Ready) {
                    pointerMode_ = PointerMode::PendingDragToLive;
                    dragAnchorPx_ = POINT{pxX, pxY};
                    ::SetCapture(hwnd_);
                }
                return 0;
            }

            if (btn == ButtonId::MarkerSplit) {
                if (loadState_ == LoadState::Ready && audioBuffer_ && !audioBuffer_->markers.empty()) {
                    pointerMode_ = PointerMode::PendingDragSlices;
                    dragAnchorPx_ = POINT{pxX, pxY};
                    ::SetCapture(hwnd_);
                } else {
                    ShowToast(L"Place at least one marker (M) first", true);
                }
                return 0;
            }

            if (btn != ButtonId::None) {
                ExecuteButtonAction(btn, shiftHeld);
                return 0;
            }

            // Dedicated Marker Bar: Alt+Drag extracts segment to Ableton Live 12;
            // clicking a marker tag pill selects/drags it; click+hold on any segment momentarily loops it.
            if (layout.hasMarkerBar && PointInRect(x, y, layout.markerBarRect) &&
                loadState_ == LoadState::Ready && audioBuffer_) {
                if (altHeld) {
                    const uint64_t frame = DipXToFrame(x, layout.canvasRect);
                    const MarkerSegment seg = ComputeMarkerSegmentAtFrame(frame);
                    if (seg.valid) {
                        HideTooltip();
                        pendingDragSegValid_ = true;
                        pendingDragSegStart_ = seg.startFrame;
                        pendingDragSegEnd_ = seg.endFrame;
                        pendingDragSegLabel_ = seg.label;
                        pointerMode_ = PointerMode::PendingDragMarkerSegmentToLive;
                        dragAnchorPx_ = POINT{pxX, pxY};
                        ::SetCapture(hwnd_);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }

                const int markerHit = HitTestMarker(x, y, layout);
                if (markerHit >= 0) {
                    if (markerHoldLoop_.active && markerHoldLoop_.isOneShot) {
                        EndMarkerSegmentHoldLoop();
                    }
                    selectedMarkerIdx_ = markerHit;
                    draggingMarkerIdx_ = markerHit;
                    markerDragDirty_ = false;
                    PushUndoSnapshot();
                    player_.SeekToFrame(audioBuffer_->markers[static_cast<size_t>(markerHit)].frame);
                    pointerMode_ = PointerMode::DraggingMarker;
                    ::SetCapture(hwnd_);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }

                const uint64_t frame = DipXToFrame(x, layout.canvasRect);
                const MarkerSegment seg = ComputeMarkerSegmentAtFrame(frame);
                if (seg.valid) {
                    HideTooltip();
                    BeginMarkerSegmentHoldLoop(seg);
                    pointerMode_ = PointerMode::LoopingMarkerSegment;
                    ::SetCapture(hwnd_);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }

            if ((PointInRect(x, y, layout.canvasRect) || PointInRect(x, y, layout.rulerRect)) &&
                loadState_ == LoadState::Ready && audioBuffer_) {
                if (markerHoldLoop_.active && markerHoldLoop_.isOneShot) {
                    EndMarkerSegmentHoldLoop();
                }
                // Alt+Drag anywhere inside the selection starts OLE drag straight to Ableton Live 12.
                if (altHeld && HasSelection()) {
                    const float x0 = FrameToDipX(selStartFrame_, layout.canvasRect);
                    const float x1 = FrameToDipX(selEndFrame_, layout.canvasRect);
                    if (x >= x0 && x <= x1) {
                        pointerMode_ = PointerMode::PendingDragToLive;
                        dragAnchorPx_ = POINT{pxX, pxY};
                        ::SetCapture(hwnd_);
                        return 0;
                    }
                }

                // Check if clicking or dragging a waveform marker flag / line.
                const int markerHit = HitTestMarker(x, y, layout);
                if (markerHit >= 0) {
                    selectedMarkerIdx_ = markerHit;
                    draggingMarkerIdx_ = markerHit;
                    markerDragDirty_ = false;
                    PushUndoSnapshot();
                    player_.SeekToFrame(audioBuffer_->markers[static_cast<size_t>(markerHit)].frame);
                    pointerMode_ = PointerMode::DraggingMarker;
                    ::SetCapture(hwnd_);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }

                // Check if dragging left or right selection boundary handle.
                bool isStartEdge = false;
                if (IsNearSelectionEdge(x, layout.canvasRect, isStartEdge)) {
                    pointerMode_ = isStartEdge ? PointerMode::DraggingSelStart : PointerMode::DraggingSelEnd;
                    ::SetCapture(hwnd_);
                    return 0;
                }

                // Clicking empty waveform deselects active marker and starts seek/select.
                selectedMarkerIdx_ = -1;
                pointerMode_ = PointerMode::PendingSelectOrSeek;
                dragAnchorPx_ = POINT{pxX, pxY};
                selectAnchorFrame_ = DipXToFrame(x, layout.canvasRect);
                ::SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            const int pxX = GET_X_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const LayoutMetrics layout = ComputeLayout();

            if (pointerMode_ == PointerMode::DraggingMarker && loadState_ == LoadState::Ready) {
                if (markerDragDirty_) {
                    if (ableton_core::IsWavExtension(currentPath_)) {
                        hasUnsavedEdits_ = true;
                    }
                    PersistMarkersToCache();
                } else if (!undoStack_.empty()) {
                    // Marker was clicked without moving — pop the unused drag undo snapshot.
                    undoStack_.pop_back();
                }
                draggingMarkerIdx_ = -1;
                markerDragDirty_ = false;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::PendingSelectOrSeek && loadState_ == LoadState::Ready) {
                // Plain click without dragging: clear selection and seek playhead.
                ClearSelection();
                player_.SeekToFrame(DipXToFrame(x, layout.canvasRect));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::Selecting ||
                       pointerMode_ == PointerMode::DraggingSelStart ||
                       pointerMode_ == PointerMode::DraggingSelEnd) {
                if (HasSelection() && snapToZeroCrossing_ && audioBuffer_) {
                    uint64_t snappedA = selStartFrame_;
                    uint64_t snappedB = selEndFrame_;
                    if (ableton_core::SnapSelectionToAudioBounds(
                            *audioBuffer_,
                            snappedA,
                            snappedB,
                            settings_.stripSilenceThresholdDbfs,
                            256)) {
                        selStartFrame_ = snappedA;
                        selEndFrame_ = snappedB;
                        SyncPlayerRegion();
                    }
                }
                if (HasSelection()) {
                    player_.SeekToFrame(selStartFrame_);
                    if (settings_.showTooltips) {
                        tooltipButton_ = ButtonId::None;
                        tooltipVisible_ = false;
                        hoveringSelection_ = true;
                        selectionTooltipVisible_ = true;
                    }
                } else {
                    HideTooltip();
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::DraggingMixerVolume ||
                       pointerMode_ == PointerMode::DraggingMixerPan) {
                settings_.Save();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::DraggingGainSlider) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::LoopingMarkerSegment) {
                if (!markerHoldLoop_.isOneShot || !player_.IsPlaying()) {
                    EndMarkerSegmentHoldLoop();
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::PendingDragMarkerSegmentToLive) {
                pendingDragSegValid_ = false;
                pendingDragSegLabel_.clear();
                ShowToast(L"Alt+Drag a marker bar segment onto Ableton Live 12", false);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::PendingDragToLive) {
                ShowToast(L"Hold & drag 'DRAG -> LIVE' onto Ableton Live 12 or a folder", false);
            } else if (pointerMode_ == PointerMode::PendingDragSlices) {
                pointerMode_ = PointerMode::None;
                if (::GetCapture() == hwnd_) {
                    ::ReleaseCapture();
                }
                PerformExportSlicesFromMarkers({}, true);
                return 0;
            }

            pointerMode_ = PointerMode::None;
            if (::GetCapture() == hwnd_) {
                ::ReleaseCapture();
            }
            return 0;
        }

        case WM_CAPTURECHANGED: {
            if (reinterpret_cast<HWND>(lParam) == hwnd_) {
                return 0;
            }
            if (pointerMode_ == PointerMode::LoopingMarkerSegment) {
                EndMarkerSegmentHoldLoop();
            } else if (pointerMode_ == PointerMode::DraggingMixerVolume ||
                       pointerMode_ == PointerMode::DraggingMixerPan) {
                settings_.Save();
            } else if (pointerMode_ == PointerMode::DraggingMarker && loadState_ == LoadState::Ready) {
                if (markerDragDirty_) {
                    if (ableton_core::IsWavExtension(currentPath_)) {
                        hasUnsavedEdits_ = true;
                    }
                    PersistMarkersToCache();
                } else if (!undoStack_.empty()) {
                    undoStack_.pop_back();
                }
                draggingMarkerIdx_ = -1;
                markerDragDirty_ = false;
            }
            pendingDragSegValid_ = false;
            pendingDragSegLabel_.clear();
            pointerMode_ = PointerMode::None;
            if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            if (viewMode_ == ViewMode::AlsProject) {
                return 0;
            }
            const float x = PxToDip(GET_X_LPARAM(lParam));
            const float y = PxToDip(GET_Y_LPARAM(lParam));
            const LayoutMetrics layout = ComputeLayout();
            if (openOverflowMenu_ != OverflowMenuKind::None) {
                bool insideMenu = false;
                const ButtonId ovHit = HitTestOverflowMenu(x, y, layout, insideMenu);
                if (ovHit == ButtonId::PitchBadge) {
                    ExecuteButtonAction(ButtonId::PitchBadge, (wParam & MK_SHIFT) != 0, true);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (ovHit == ButtonId::DspNormalize) {
                    CloseOverflowMenu();
                    ExecuteButtonAction(ButtonId::DspNormalize, true, true);
                    return 0;
                }
                if (ovHit == ButtonId::MarkerSplit) {
                    CloseOverflowMenu();
                    if (loadState_ != LoadState::Ready || !audioBuffer_ || audioBuffer_->markers.empty()) {
                        ShowToast(L"Place at least one marker (M) first", true);
                        return 0;
                    }
                    const std::wstring dir = PickSlicesDestinationFolder();
                    if (!dir.empty()) {
                        PerformExportSlicesFromMarkers(dir, false);
                    }
                    return 0;
                }
                if (insideMenu) {
                    return 0;
                }
            }
            if (gainPopupOpen_ && !convertOpen_ && !settingsOpen_) {
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(layout);
                if (PointInRect(x, y, gainRect)) {
                    if (HitTestGain(x, y, gainRect) == GainHitId::Slider) {
                        gainPreviewDb_ = 0.0f;
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            if (mixerPopupOpen_ && !convertOpen_ && !settingsOpen_) {
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(layout);
                if (PointInRect(x, y, mixRect)) {
                    const MixerHitId mHit = HitTestMixer(x, y, mixRect);
                    if (mHit == MixerHitId::VolumeSlider) {
                        settings_.mixerVolume = 1.0f;
                        settings_.Save();
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ShowToast(L"Mixer volume reset (0.0 dB)", false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (mHit == MixerHitId::PanSlider) {
                        settings_.mixerPan = 0.0f;
                        settings_.Save();
                        SyncAuditionGain();
                        ShowToast(L"Mixer pan reset (C)", false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            const ButtonId rBtn = HitTestButton(x, y, layout);
            // Right-click NORM button normalizes to -3.0 dBFS as a quick shortcut.
            if (rBtn == ButtonId::DspNormalize) {
                ExecuteButtonAction(ButtonId::DspNormalize, true, true);
                return 0;
            }
            // Right-click PitchBadge lowers pitch by 1 semitone.
            if (rBtn == ButtonId::PitchBadge) {
                ExecuteButtonAction(ButtonId::PitchBadge, (wParam & MK_SHIFT) != 0, true);
                return 0;
            }
            // Right-click SLICES opens Save As folder picker.
            if (rBtn == ButtonId::MarkerSplit) {
                if (loadState_ != LoadState::Ready || !audioBuffer_ || audioBuffer_->markers.empty()) {
                    ShowToast(L"Place at least one marker (M) first", true);
                    return 0;
                }
                const std::wstring dir = PickSlicesDestinationFolder();
                if (!dir.empty()) {
                    PerformExportSlicesFromMarkers(dir, false);
                }
                return 0;
            }
            // Right-click a marker flag / line to delete it quickly.
            if (loadState_ == LoadState::Ready && audioBuffer_) {
                const int markerHit = HitTestMarker(x, y, layout);
                if (markerHit >= 0) {
                    DeleteMarkerAtIndex(static_cast<size_t>(markerHit));
                    return 0;
                }
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            return 0;
        }

        case WM_CONTEXTMENU: {
            // Swallow context menu requests so Directory Opus does not show its host menu over the plugin.
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            const float x = PxToDip(GET_X_LPARAM(lParam));
            const float y = PxToDip(GET_Y_LPARAM(lParam));
            if (viewMode_ == ViewMode::Audio && !convertOpen_ && !settingsOpen_ &&
                openOverflowMenu_ == OverflowMenuKind::None && gainPopupOpen_) {
                const LayoutMetrics gainLayout = ComputeLayout();
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(gainLayout);
                if (PointInRect(x, y, gainRect)) {
                    if (HitTestGain(x, y, gainRect) == GainHitId::Slider) {
                        gainPreviewDb_ = 0.0f;
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            if (viewMode_ == ViewMode::Audio && !convertOpen_ && mixerPopupOpen_) {
                const LayoutMetrics mixLayout = ComputeLayout();
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(mixLayout);
                if (PointInRect(x, y, mixRect)) {
                    const MixerHitId mHit = HitTestMixer(x, y, mixRect);
                    if (mHit == MixerHitId::VolumeSlider) {
                        settings_.mixerVolume = 1.0f;
                        settings_.Save();
                        SyncAuditionGain();
                        player_.ClearClipHold();
                        ShowToast(L"Mixer volume reset (0.0 dB)", false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    } else if (mHit == MixerHitId::PanSlider) {
                        settings_.mixerPan = 0.0f;
                        settings_.Save();
                        SyncAuditionGain();
                        ShowToast(L"Mixer pan reset (C)", false);
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }

            if (viewMode_ == ViewMode::AlsProject || loadState_ != LoadState::Ready || !audioBuffer_ || convertOpen_) {
                return 0;
            }
            const LayoutMetrics layout = ComputeLayout();
            const bool ctrlHeld = (wParam & MK_CONTROL) != 0;

            // Double-click timeline ruler -> reset zoom to full sample.
            if (PointInRect(x, y, layout.rulerRect)) {
                ResetViewRange();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            // Double-click in Marker Bar: pill -> inline rename, empty segment -> latch & loop segment.
            if (layout.hasMarkerBar && PointInRect(x, y, layout.markerBarRect)) {
                const int markerHit = HitTestMarker(x, y, layout);
                if (markerHit >= 0) {
                    BeginInlineMarkerRename(static_cast<size_t>(markerHit));
                    return 0;
                }
                const uint64_t frame = DipXToFrame(x, layout.canvasRect);
                if (SelectAndLoopMarkerSegmentAtFrame(frame)) {
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }

            if (PointInRect(x, y, layout.canvasRect)) {
                if (!ctrlHeld && !audioBuffer_->markers.empty()) {
                    const uint64_t frame = DipXToFrame(x, layout.canvasRect);
                    if (SelectAndLoopMarkerSegmentAtFrame(frame)) {
                        return 0;
                    }
                }
                ResetViewRange();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MBUTTONDOWN: {
            if (viewMode_ == ViewMode::AlsProject) {
                return 0;
            }
            if (loadState_ == LoadState::Ready) {
                ::SetFocus(hwnd_);
                pointerMode_ = PointerMode::Panning;
                lastPanX_ = GET_X_LPARAM(lParam);
                ::SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (pointerMode_ == PointerMode::Panning) {
                pointerMode_ = PointerMode::None;
                if (::GetCapture() == hwnd_) {
                    ::ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            ::TrackMouseEvent(&tme);

            const int pxX = GET_X_LPARAM(lParam);
            const int pxY = GET_Y_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const float y = PxToDip(pxY);
            cursorPosDip_ = D2D1::Point2F(x, y);

            if (viewMode_ == ViewMode::AlsProject) {
                ButtonId newHover = ButtonId::None;
                if (loadState_ == LoadState::Ready && alsInfo_) {
                    RECT rc{};
                    ::GetClientRect(hwnd_, &rc);
                    const float wDip = std::max(1.0f, PxToDip(rc.right - rc.left));
                    for (const auto& b : ComputeAlsHeaderButtons(wDip)) {
                        if (b.enabled && PointInRect(x, y, b.rect)) {
                            newHover = b.id;
                            break;
                        }
                    }
                }
                if (newHover != hoveredAlsBtn_) {
                    hoveredAlsBtn_ = newHover;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                ::SetCursor(::LoadCursorW(nullptr, newHover != ButtonId::None ? IDC_HAND : IDC_ARROW));
                return 0;
            }

            const LayoutMetrics layout = ComputeLayout();

            if (convertOpen_) {
                const D2D1_RECT_F dlgRect = ComputeConvertDialogRect(layout);
                const ConvertHitId hit = HitTestConvert(x, y, dlgRect);
                if (hit != hoveredConvertItem_) {
                    hoveredConvertItem_ = hit;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                ::SetCursor(::LoadCursorW(nullptr, hit != ConvertHitId::None ? IDC_HAND : IDC_ARROW));
                return 0;
            }

            if (settingsOpen_) {
                const D2D1_RECT_F popRect = ComputeSettingsPopoverRect(layout);
                const SettingsHitId item = HitTestSettings(x, y, popRect);
                if (item != hoveredSettingsItem_) {
                    hoveredSettingsItem_ = item;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                ::SetCursor(::LoadCursorW(nullptr, item != SettingsHitId::None ? IDC_HAND : IDC_ARROW));
                return 0;
            }

            if (openOverflowMenu_ != OverflowMenuKind::None) {
                if (ActiveOverflowItems(layout).empty()) {
                    CloseOverflowMenu();
                } else {
                    bool insideMenu = false;
                    const ButtonId hit = HitTestOverflowMenu(x, y, layout, insideMenu);
                    if (hit != hoveredOverflowItem_) {
                        hoveredOverflowItem_ = hit;
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    if (insideMenu) {
                        ::SetCursor(::LoadCursorW(nullptr, hit != ButtonId::None ? IDC_HAND : IDC_ARROW));
                        return 0;
                    }
                }
            }

            if (pointerMode_ == PointerMode::PendingDragToLive) {
                HideTooltip();
                const int dx = std::abs(pxX - dragAnchorPx_.x);
                const int dy = std::abs(pxY - dragAnchorPx_.y);
                const int dragThreshX = ::GetSystemMetrics(SM_CXDRAG);
                const int dragThreshY = ::GetSystemMetrics(SM_CYDRAG);
                if (dx >= dragThreshX || dy >= dragThreshY) {
                    BeginDragSelectionToAbleton();
                }
                return 0;
            }

            if (pointerMode_ == PointerMode::PendingDragSlices) {
                HideTooltip();
                const int dx = std::abs(pxX - dragAnchorPx_.x);
                const int dy = std::abs(pxY - dragAnchorPx_.y);
                const int dragThreshX = ::GetSystemMetrics(SM_CXDRAG);
                const int dragThreshY = ::GetSystemMetrics(SM_CYDRAG);
                if (dx >= dragThreshX || dy >= dragThreshY) {
                    BeginDragAllSlices();
                }
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingMixerVolume) {
                HideTooltip();
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(layout);
                UpdateMixerVolumeFromDipX(x, mixRect);
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingMixerPan) {
                HideTooltip();
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(layout);
                UpdateMixerPanFromDipX(x, mixRect);
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingGainSlider) {
                HideTooltip();
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(layout);
                UpdateGainDbFromDipX(x, gainRect);
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::PendingDragMarkerSegmentToLive) {
                HideTooltip();
                const int dx = std::abs(pxX - dragAnchorPx_.x);
                const int dy = std::abs(pxY - dragAnchorPx_.y);
                const int dragThreshX = ::GetSystemMetrics(SM_CXDRAG);
                const int dragThreshY = ::GetSystemMetrics(SM_CYDRAG);
                if ((dx >= dragThreshX || dy >= dragThreshY) && pendingDragSegValid_) {
                    const uint64_t segStart = pendingDragSegStart_;
                    const uint64_t segEnd = pendingDragSegEnd_;
                    const std::wstring segLabel = pendingDragSegLabel_;
                    BeginDragRangeToAbleton(segStart, segEnd, segLabel, L"Dropped marker segment (.wav)");
                }
                return 0;
            }

            if (pointerMode_ == PointerMode::LoopingMarkerSegment && loadState_ == LoadState::Ready && audioBuffer_) {
                HideTooltip();
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                const MarkerSegment seg = ComputeMarkerSegmentAtFrame(curFrame);
                if (seg.valid) {
                    UpdateMarkerSegmentHoldLoop(seg);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                return 0;
            }

            if (pointerMode_ == PointerMode::PendingSelectOrSeek) {
                const int dx = std::abs(pxX - dragAnchorPx_.x);
                if (dx >= 4) {
                    pointerMode_ = PointerMode::Selecting;
                } else {
                    return 0;
                }
            }

            if (pointerMode_ == PointerMode::Selecting && loadState_ == LoadState::Ready) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                SetSelectionFrames(selectAnchorFrame_, curFrame, true);
                if (settings_.showTooltips && HasSelection()) {
                    tooltipButton_ = ButtonId::None;
                    tooltipVisible_ = false;
                    hoveringSelection_ = true;
                    selectionTooltipVisible_ = true;
                } else {
                    HideTooltip();
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingSelStart && loadState_ == LoadState::Ready) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                SetSelectionFrames(curFrame, selEndFrame_, true);
                if (settings_.showTooltips && HasSelection()) {
                    tooltipButton_ = ButtonId::None;
                    tooltipVisible_ = false;
                    hoveringSelection_ = true;
                    selectionTooltipVisible_ = true;
                } else {
                    HideTooltip();
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingSelEnd && loadState_ == LoadState::Ready) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                SetSelectionFrames(selStartFrame_, curFrame, true);
                if (settings_.showTooltips && HasSelection()) {
                    tooltipButton_ = ButtonId::None;
                    tooltipVisible_ = false;
                    hoveringSelection_ = true;
                    selectionTooltipVisible_ = true;
                } else {
                    HideTooltip();
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingMarker && loadState_ == LoadState::Ready &&
                draggingMarkerIdx_ >= 0) {
                HideTooltip();
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                MoveMarker(static_cast<size_t>(draggingMarkerIdx_), curFrame, true);
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::Panning && loadState_ == LoadState::Ready) {
                HideTooltip();
                const float deltaDip = PxToDip(pxX - lastPanX_);
                lastPanX_ = pxX;
                PanByDipDelta(deltaDip);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            // Floating Gain popover hover tracking (takes precedence over waveform/mixer beneath it).
            bool gainHoverChanged = false;
            if (gainPopupOpen_) {
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(layout);
                if (PointInRect(x, y, gainRect)) {
                    const GainHitId gHit = HitTestGain(x, y, gainRect);
                    const bool anyChanged = (gHit != hoveredGainItem_) ||
                                            (hoveredButton_ != ButtonId::None) ||
                                            (hoveredMixerItem_ != MixerHitId::None) ||
                                            (hoveredMarkerIdx_ != -1) ||
                                            (hoveredMarkerSegIdx_ != -1);
                    hoveredGainItem_ = gHit;
                    hoveredButton_ = ButtonId::None;
                    hoveredMixerItem_ = MixerHitId::None;
                    hoveredMarkerIdx_ = -1;
                    hoveredMarkerSegIdx_ = -1;
                    HideTooltip();
                    ::SetCursor(::LoadCursorW(nullptr, gHit != GainHitId::None ? IDC_HAND : IDC_ARROW));
                    if (anyChanged) {
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
                if (hoveredGainItem_ != GainHitId::None) {
                    hoveredGainItem_ = GainHitId::None;
                    gainHoverChanged = true;
                }
            } else if (hoveredGainItem_ != GainHitId::None) {
                hoveredGainItem_ = GainHitId::None;
                gainHoverChanged = true;
            }

            // Floating Mixer card hover tracking (keeps waveform/marker bar interactive outside card).
            bool mixHoverChanged = gainHoverChanged;
            if (mixerPopupOpen_) {
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(layout);
                if (PointInRect(x, y, mixRect)) {
                    const MixerHitId mHit = HitTestMixer(x, y, mixRect);
                    const bool anyChanged = (mHit != hoveredMixerItem_) ||
                                            (hoveredButton_ != ButtonId::None) ||
                                            (hoveredMarkerIdx_ != -1) ||
                                            (hoveredMarkerSegIdx_ != -1) ||
                                            gainHoverChanged;
                    hoveredMixerItem_ = mHit;
                    hoveredButton_ = ButtonId::None;
                    hoveredMarkerIdx_ = -1;
                    hoveredMarkerSegIdx_ = -1;
                    HideTooltip();
                    ::SetCursor(::LoadCursorW(nullptr, mHit != MixerHitId::None ? IDC_HAND : IDC_ARROW));
                    if (anyChanged) {
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
                if (hoveredMixerItem_ != MixerHitId::None) {
                    hoveredMixerItem_ = MixerHitId::None;
                    mixHoverChanged = true;
                }
            } else if (hoveredMixerItem_ != MixerHitId::None) {
                hoveredMixerItem_ = MixerHitId::None;
                mixHoverChanged = true;
            }

            // Dedicated Marker Bar segment & tag pill hover tracking
            if (layout.hasMarkerBar && PointInRect(x, y, layout.markerBarRect) &&
                loadState_ == LoadState::Ready && audioBuffer_) {
                const bool altHeld = (::GetKeyState(VK_MENU) & 0x8000) != 0;
                const int mkrHit = altHeld ? -1 : HitTestMarker(x, y, layout);
                const bool mkrChanged = (mkrHit != hoveredMarkerIdx_);
                hoveredMarkerIdx_ = mkrHit;

                const uint64_t frame = DipXToFrame(x, layout.canvasRect);
                const MarkerSegment seg = ComputeMarkerSegmentAtFrame(frame);
                const int newSegIdx = (mkrHit < 0 && seg.valid) ? seg.segmentIndex : -1;
                const uint64_t newSegStart = (newSegIdx >= 0) ? seg.startFrame : 0;
                const uint64_t newSegEnd = (newSegIdx >= 0) ? seg.endFrame : 0;
                const bool segChanged = (newSegIdx != hoveredMarkerSegIdx_) ||
                                        (newSegStart != hoveredMarkerSegStart_) ||
                                        (newSegEnd != hoveredMarkerSegEnd_);
                hoveredMarkerSegIdx_ = newSegIdx;
                hoveredMarkerSegStart_ = newSegStart;
                hoveredMarkerSegEnd_ = newSegEnd;

                const bool btnChanged = (hoveredButton_ != ButtonId::None);
                hoveredButton_ = ButtonId::None;

                ::SetCursor(::LoadCursorW(nullptr, (!altHeld && mkrHit >= 0) ? IDC_SIZEWE : IDC_HAND));

                if (settings_.showTooltips && !settingsOpen_ && !convertOpen_ &&
                    openOverflowMenu_ == OverflowMenuKind::None && mkrHit < 0 && seg.valid) {
                    tooltipButton_ = ButtonId::None;
                    tooltipVisible_ = false;
                    hoveringSelection_ = false;
                    selectionTooltipVisible_ = false;
                    const bool wasHoveringSeg = hoveringMarkerSegment_;
                    hoveringMarkerSegment_ = true;
                    if (!wasHoveringSeg && hwnd_ != nullptr && ::IsWindow(hwnd_)) {
                        ::SetTimer(hwnd_, kTooltipTimerId, 420, nullptr);
                    }
                } else {
                    HideTooltip();
                }

                if (segChanged || mkrChanged || btnChanged || mixHoverChanged || markerSegmentTooltipVisible_) {
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }

            const bool segWasHovered = (hoveredMarkerSegIdx_ != -1);
            hoveredMarkerSegIdx_ = -1;

            // Update hovered marker state and cursor shape for selection edges / markers
            const int hoveredMkr = (loadState_ == LoadState::Ready && audioBuffer_)
                ? HitTestMarker(x, y, layout)
                : -1;
            const bool mkrHoverChanged = (hoveredMkr != hoveredMarkerIdx_);
            if (mkrHoverChanged || segWasHovered || mixHoverChanged) {
                hoveredMarkerIdx_ = hoveredMkr;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }

            const ButtonId btn = HitTestButton(x, y, layout);
            bool dummyStart = false;
            if (btn == ButtonId::UpdateBanner) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
            } else if (hoveredMkr >= 0) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
            } else if (loadState_ == LoadState::Ready &&
                       PointInRect(x, y, layout.canvasRect) &&
                       IsNearSelectionEdge(x, layout.canvasRect, dummyStart)) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
            } else {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            }

            const bool overSelection =
                loadState_ == LoadState::Ready &&
                audioBuffer_ &&
                HasSelection() &&
                btn == ButtonId::None &&
                hoveredMkr < 0 &&
                PointInRect(x, y, layout.canvasRect) &&
                x >= FrameToDipX(selStartFrame_, layout.canvasRect) &&
                x <= FrameToDipX(selEndFrame_, layout.canvasRect);

            if (btn != ButtonId::None) {
                if (btn != hoveredButton_) {
                    hoveredButton_ = btn;
                    ResetTooltipTimer(btn);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                } else if (!tooltipVisible_) {
                    ResetTooltipTimer(btn);
                }
            } else if (overSelection && settings_.showTooltips) {
                const bool wasHoveringBtn = (hoveredButton_ != ButtonId::None);
                hoveredButton_ = ButtonId::None;
                tooltipButton_ = ButtonId::None;
                tooltipVisible_ = false;
                hoveringMarkerSegment_ = false;
                markerSegmentTooltipVisible_ = false;
                const bool wasHoveringSel = hoveringSelection_;
                hoveringSelection_ = true;
                if (selectionTooltipVisible_ || wasHoveringBtn) {
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                } else if (!wasHoveringSel && hwnd_ != nullptr && ::IsWindow(hwnd_)) {
                    ::SetTimer(hwnd_, kTooltipTimerId, 420, nullptr);
                }
            } else {
                const bool needsRepaint = (hoveredButton_ != ButtonId::None) || selectionTooltipVisible_ ||
                                          markerSegmentTooltipVisible_ || segWasHovered || mixHoverChanged;
                hoveredButton_ = ButtonId::None;
                if (tooltipButton_ != ButtonId::None || tooltipVisible_ || hoveringSelection_ ||
                    selectionTooltipVisible_ || hoveringMarkerSegment_ || markerSegmentTooltipVisible_) {
                    HideTooltip();
                }
                if (needsRepaint) {
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (convertOpen_) {
                return 0;
            }
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ::ScreenToClient(hwnd_, &pt);
            const float dipX = PxToDip(pt.x);
            const float dipY = PxToDip(pt.y);

            if (viewMode_ == ViewMode::Audio && gainPopupOpen_ && !settingsOpen_ &&
                openOverflowMenu_ == OverflowMenuKind::None) {
                const LayoutMetrics gainLayout = ComputeLayout();
                const D2D1_RECT_F gainRect = ComputeGainPopoverRect(gainLayout);
                if (PointInRect(dipX, dipY, gainRect)) {
                    if (HitTestGain(dipX, dipY, gainRect) == GainHitId::Slider) {
                        const float next = std::clamp(gainPreviewDb_ + (delta > 0 ? 0.5f : -0.5f), -24.0f, 24.0f);
                        const float snapped = (std::fabs(next) < 0.05f) ? 0.0f : next;
                        if (std::fabs(snapped - gainPreviewDb_) > 1e-4f) {
                            gainPreviewDb_ = snapped;
                            SyncAuditionGain();
                            player_.ClearClipHold();
                            ::InvalidateRect(hwnd_, nullptr, FALSE);
                        }
                    }
                    return 0;
                }
            }

            if (viewMode_ == ViewMode::Audio && mixerPopupOpen_) {
                const LayoutMetrics mixLayout = ComputeLayout();
                const D2D1_RECT_F mixRect = ComputeMixerCardRect(mixLayout);
                if (PointInRect(dipX, dipY, mixRect)) {
                    const MixerHitId mHit = HitTestMixer(dipX, dipY, mixRect);
                    if (mHit == MixerHitId::VolumeSlider) {
                        const float next = std::clamp(settings_.mixerVolume + (delta > 0 ? 0.05f : -0.05f), 0.0f, 1.0f);
                        const float snapped = (next <= 0.005f) ? 0.0f : (next >= 0.995f ? 1.0f : next);
                        if (std::fabs(snapped - settings_.mixerVolume) > 1e-4f) {
                            settings_.mixerVolume = snapped;
                            settings_.Save();
                            SyncAuditionGain();
                            player_.ClearClipHold();
                            ::InvalidateRect(hwnd_, nullptr, FALSE);
                        }
                    } else if (mHit == MixerHitId::PanSlider) {
                        const float next = std::clamp(settings_.mixerPan + (delta > 0 ? 0.04f : -0.04f), -1.0f, 1.0f);
                        settings_.mixerPan = (std::fabs(next) < 0.03f) ? 0.0f : next;
                        settings_.Save();
                        SyncAuditionGain();
                        ::InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    return 0;
                }
            }

            if (loadState_ != LoadState::Ready) {
                return 0;
            }
            if (viewMode_ == ViewMode::AlsProject) {
                alsScrollDip_ = std::clamp(alsScrollDip_ - static_cast<float>(delta) * 0.35f, 0.0f, alsMaxScrollDip_);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            const bool shiftHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
            const LayoutMetrics layout = ComputeLayout();

            // Mouse wheel while hovering PitchBadge (toolbar or overflow menu) adjusts varispeed pitch ±1 semitone.
            if (openOverflowMenu_ == OverflowMenuKind::Row1) {
                bool insideMenu = false;
                if (HitTestOverflowMenu(dipX, dipY, layout, insideMenu) == ButtonId::PitchBadge) {
                    ExecuteButtonAction(ButtonId::PitchBadge, false, delta < 0);
                    return 0;
                }
            }
            if (HitTestButton(dipX, dipY, layout) == ButtonId::PitchBadge) {
                ExecuteButtonAction(ButtonId::PitchBadge, false, delta < 0);
                return 0;
            }

            if (shiftHeld) {
                const float canvasW = std::max(1.0f, layout.canvasRect.right - layout.canvasRect.left);
                const float panStep = (delta > 0 ? 0.15f : -0.15f) * canvasW;
                PanByDipDelta(panStep);
            } else {
                const double zoomFactor = (delta > 0) ? 0.75 : 1.3333333333;
                ZoomAroundDipX(dipX, zoomFactor);
            }
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_KEYDOWN: {
            const bool ctrlHeld = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shiftHeld = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;

            // Global UI Zoom shortcuts (scales menu bars, buttons, ruler, info box & .als X-Ray)
            if (ctrlHeld && (wParam == VK_OEM_PLUS || wParam == VK_ADD)) {
                AdjustUiScale(1, false);
                return 0;
            }
            if (ctrlHeld && (wParam == VK_OEM_MINUS || wParam == VK_SUBTRACT)) {
                AdjustUiScale(-1, false);
                return 0;
            }
            if (ctrlHeld && (wParam == '0' || wParam == VK_NUMPAD0)) {
                AdjustUiScale(0, true);
                return 0;
            }

            if (convertOpen_) {
                if (wParam == VK_ESCAPE) {
                    if (convertBusy_) {
                        if (convertCancelFlag_) {
                            convertCancelFlag_->store(true, std::memory_order_release);
                        }
                    } else {
                        CloseConvertDialog();
                    }
                    return 0;
                }
                if (wParam == VK_RETURN && !convertBusy_) {
                    StartConvertAsync();
                    return 0;
                }
                return 0;
            }

            if (loadState_ != LoadState::Ready || viewMode_ != ViewMode::Audio) {
                return 0;
            }

            if (gainPopupOpen_) {
                if (wParam == VK_RETURN) {
                    ApplyGainPopover();
                    return 0;
                }
                if (wParam == VK_ESCAPE) {
                    CloseGainPopover(true);
                    return 0;
                }
            }

            if (ctrlHeld && shiftHeld && wParam == 'M') {
                PerformExportSlicesFromMarkers({}, true);
                return 0;
            }
            if (ctrlHeld && shiftHeld && wParam == 'C') {
                OpenConvertDialog();
                return 0;
            }
            if (ctrlHeld && wParam == 'Z') {
                PerformUndo();
                return 0;
            }
            if (ctrlHeld && wParam == 'S') {
                PerformSaveAtomic();
                return 0;
            }

            switch (wParam) {
                case VK_SPACE:
                    TogglePlaybackWithFollow();
                    return 0;
                case 'L':
                    player_.SetLoopEnabled(!player_.IsLoopEnabled());
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case 'A':
                    if (!ctrlHeld) {
                        ExecuteButtonAction(ButtonId::AutoPlay, false);
                    }
                    return 0;
                case 'F':
                    if (!ctrlHeld) {
                        ExecuteButtonAction(ButtonId::Follow, false);
                    }
                    return 0;
                case 'Z':
                    ExecuteButtonAction(ButtonId::Snap, false);
                    return 0;
                case 'M':
                    AddMarkerAtFrame(player_.GetPlayheadFrame());
                    return 0;
                case VK_OEM_4: // '[' previous marker
                    JumpToMarker(false);
                    return 0;
                case VK_OEM_6: // ']' next marker
                    JumpToMarker(true);
                    return 0;
                case VK_DELETE:
                case VK_BACK:
                    if (selectedMarkerIdx_ >= 0) {
                        DeleteSelectedMarker();
                    }
                    return 0;
                case VK_ESCAPE:
                    if (markerHoldLoop_.active) {
                        EndMarkerSegmentHoldLoop();
                        pointerMode_ = PointerMode::None;
                        if (::GetCapture() == hwnd_) {
                            ::ReleaseCapture();
                        }
                    } else if (openOverflowMenu_ != OverflowMenuKind::None) {
                        CloseOverflowMenu();
                    } else if (settingsOpen_) {
                        settingsOpen_ = false;
                        hoveredSettingsItem_ = SettingsHitId::None;
                    } else if (gainPopupOpen_) {
                        CloseGainPopover(true);
                    } else {
                        ClearSelection();
                    }
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case VK_HOME:
                    player_.SeekToFrame(HasSelection() ? selStartFrame_ : 0);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case '0':
                    ResetViewRange();
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case VK_OEM_PLUS:
                case VK_ADD: {
                    const LayoutMetrics layout = ComputeLayout();
                    const float midX = 0.5f * (layout.canvasRect.left + layout.canvasRect.right);
                    ZoomAroundDipX(midX, 0.75);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                case VK_OEM_MINUS:
                case VK_SUBTRACT: {
                    const LayoutMetrics layout = ComputeLayout();
                    const float midX = 0.5f * (layout.canvasRect.left + layout.canvasRect.right);
                    ZoomAroundDipX(midX, 1.3333333333);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                default:
                    break;
            }
            break;
        }

        case WM_SYSKEYDOWN:
        case WM_SYSKEYUP: {
            if (wParam == VK_MENU && hoveredMarkerSegIdx_ >= 0) {
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            break;
        }

        case WM_GETDLGCODE:
            return DLGC_WANTARROWS | DLGC_WANTCHARS;

        default:
            break;
    }

    return ::DefWindowProcW(hwnd_, msg, wParam, lParam);
}

HRESULT WaveformWindow::EnsureDeviceIndependentResources() {
    if (!d2dFactory_) {
        const HRESULT hr = ::D2D1CreateFactory(
            D2D1_FACTORY_TYPE_SINGLE_THREADED,
            d2dFactory_.GetAddressOf());
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (!dwriteFactory_) {
        const HRESULT hr = ::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
        if (FAILED(hr)) {
            return hr;
        }
    }

    if (!uiTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.5f, L"en-US", &uiTextFormat_);
        if (FAILED(hr)) return hr;
        uiTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        uiTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        uiTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!smallBtnFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.5f, L"en-US", &smallBtnFormat_);
        if (FAILED(hr)) return hr;
        smallBtnFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        smallBtnFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!monoTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Consolas", nullptr, DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"en-US", &monoTextFormat_);
        if (FAILED(hr)) return hr;
        monoTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        monoTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!badgeTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            11.0f, L"en-US", &badgeTextFormat_);
        if (FAILED(hr)) return hr;
        badgeTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        badgeTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        badgeTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!clipRegularFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.0f, L"en-US", &clipRegularFormat_);
        if (FAILED(hr)) return hr;
        clipRegularFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        clipRegularFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        clipRegularFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!clipBoldFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            10.0f, L"en-US", &clipBoldFormat_);
        if (FAILED(hr)) return hr;
        clipBoldFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        clipBoldFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        clipBoldFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!centerTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            13.0f, L"en-US", &centerTextFormat_);
        if (FAILED(hr)) return hr;
        centerTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        centerTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    }

    if (!headingTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_BOLD,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            15.0f, L"en-US", &headingTextFormat_);
        if (FAILED(hr)) return hr;
        headingTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        headingTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        headingTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!leftBodyFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            12.0f, L"en-US", &leftBodyFormat_);
        if (FAILED(hr)) return hr;
        leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        leftBodyFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!infoTitleFormat_ || !infoBodyFormat_) {
        const HRESULT hr = RecreateInfoTextFormats();
        if (FAILED(hr)) return hr;
    }

    return S_OK;
}

HRESULT WaveformWindow::RecreateInfoTextFormats() {
    if (!dwriteFactory_) {
        return E_FAIL;
    }
    infoTitleFormat_.Reset();
    infoBodyFormat_.Reset();

    const float bodyDip = std::clamp(settings_.infoFontSizeDip, 8.0f, 22.0f);
    const float titleDip = std::min(24.0f, bodyDip + 1.0f);

    HRESULT hr = dwriteFactory_->CreateTextFormat(
        L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        titleDip, L"en-US", &infoTitleFormat_);
    if (FAILED(hr)) return hr;
    infoTitleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    infoTitleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    infoTitleFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);

    hr = dwriteFactory_->CreateTextFormat(
        L"Consolas", nullptr, DWRITE_FONT_WEIGHT_REGULAR,
        DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
        bodyDip, L"en-US", &infoBodyFormat_);
    if (FAILED(hr)) return hr;
    infoBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    infoBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    infoBodyFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return S_OK;
}

HRESULT WaveformWindow::EnsureDeviceResources() {
    const HRESULT baseHr = EnsureDeviceIndependentResources();
    if (FAILED(baseHr)) {
        return baseHr;
    }

    if (!renderTarget_) {
        RECT rc{};
        ::GetClientRect(hwnd_, &rc);
        const D2D1_SIZE_U pixelSize = D2D1::SizeU(
            static_cast<UINT32>(std::max<LONG>(1, rc.right - rc.left)),
            static_cast<UINT32>(std::max<LONG>(1, rc.bottom - rc.top)));

        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties();
        rtProps.dpiX = EffectiveDpi();
        rtProps.dpiY = EffectiveDpi();

        const HRESULT hr = d2dFactory_->CreateHwndRenderTarget(
            rtProps,
            D2D1::HwndRenderTargetProperties(hwnd_, pixelSize),
            &renderTarget_);
        if (FAILED(hr)) {
            return hr;
        }

        renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    }

    if (!brush_) {
        const HRESULT hr = renderTarget_->CreateSolidColorBrush(theme_.textPrimary, &brush_);
        if (FAILED(hr)) {
            return hr;
        }
    }

    return S_OK;
}

void WaveformWindow::DiscardDeviceResources() noexcept {
    spectrogramBitmap_.Reset();
    spectrogramDirty_ = true;
    brush_.Reset();
    renderTarget_.Reset();
}

void WaveformWindow::UpdateDpi(UINT newDpi) noexcept {
    dpi_ = (newDpi > 0) ? static_cast<float>(newDpi) : 96.0f;
}

std::vector<WaveformWindow::ToolbarButton> WaveformWindow::ComputeAlsHeaderButtons(float widthDip) const {
    std::vector<ToolbarButton> btns;
    if (!alsInfo_) {
        return btns;
    }
    const bool hasMissing = !alsInfo_->missingSamples.empty();
    float right = widthDip - 14.0f;
    constexpr float kTop = 14.0f;
    constexpr float kBot = 38.0f;
    constexpr float kGap = 6.0f;

    auto pushRight = [&](ButtonId id, float w, std::wstring label, bool enabled, bool accent = false) {
        if (right - w < 180.0f) {
            return;
        }
        btns.push_back(ToolbarButton{
            id,
            D2D1::RectF(right - w, kTop, right, kBot),
            std::move(label),
            false,
            enabled,
            false,
            accent,
            false
        });
        right -= (w + kGap);
    };

    pushRight(ButtonId::AlsSaveTxt, 68.0f, L"SAVE TXT", true);
    pushRight(ButtonId::AlsCopyList, 72.0f, L"COPY LIST", true);
    pushRight(ButtonId::AlsMissingDir, 86.0f, L"MISSING DIR", hasMissing);
    pushRight(ButtonId::AlsOpenLive, 92.0f, L"OPEN IN LIVE", true, true);
    return btns;
}

std::wstring WaveformWindow::FormatActiveTimecode() const {
    if (loadState_ != LoadState::Ready || !audioBuffer_ || audioBuffer_->sampleRate == 0) {
        return {};
    }
    const double sr = static_cast<double>(audioBuffer_->sampleRate);
    if (HasSelection()) {
        const double selLen = static_cast<double>(selEndFrame_ - selStartFrame_) / sr;
        return std::format(
            L"SEL {} - {} ({:.2f}s)",
            FormatTimecode(static_cast<double>(selStartFrame_) / sr),
            FormatTimecode(static_cast<double>(selEndFrame_) / sr),
            selLen);
    }
    const double curSec = static_cast<double>(player_.GetPlayheadFrame()) / sr;
    return FormatTimecode(curSec) + L" / " + FormatTimecode(audioBuffer_->durationSeconds);
}

WaveformWindow::LayoutMetrics WaveformWindow::ComputeLayout() const {
    LayoutMetrics m{};
    RECT rc{};
    if (hwnd_ != nullptr) {
        ::GetClientRect(hwnd_, &rc);
    }
    const float w = std::max(1.0f, PxToDip(rc.right - rc.left));
    const float h = std::max(1.0f, PxToDip(rc.bottom - rc.top));

    constexpr float kPad = 8.0f;
    const float row1H = compactPreviewMode_ ? 34.0f : 38.0f;
    const float row2H = compactPreviewMode_ ? 30.0f : 32.0f;
    const float row3H = compactPreviewMode_ ? 30.0f : 32.0f;
    constexpr float kRulerH = 20.0f;

    m.clientRect = D2D1::RectF(0.0f, 0.0f, w, h);
    m.transportBarRect = D2D1::RectF(0.0f, 0.0f, w, row1H);
    m.dspBarRect = D2D1::RectF(0.0f, row1H, w, row1H + row2H);
    m.row3BarRect = D2D1::RectF(0.0f, row1H + row2H, w, row1H + row2H + row3H);

    const bool ready = (loadState_ == LoadState::Ready && audioBuffer_ != nullptr);
    const bool stereo = ready && (audioBuffer_->channels >= 2);
    const bool hasSel = ready && HasSelection();
    const bool hasMarkers = ready && !audioBuffer_->markers.empty();

    // Row 1: Responsive Settings button on right (full "SETTINGS" label when wide, gear icon when narrow)
    const float r1Top = 5.0f;
    const float r1Bot = row1H - 5.0f;
    const bool wideSettings = (w >= 640.0f);
    const float settingsW = wideSettings ? 68.0f : 28.0f;
    float rightEdge = w - kPad;
    const float settingsLeft = std::max(kPad, rightEdge - settingsW);
    m.buttons.push_back(ToolbarButton{
        ButtonId::Settings,
        D2D1::RectF(settingsLeft, r1Top, settingsLeft + settingsW, r1Bot),
        wideSettings ? L"SETTINGS" : L"",
        settingsOpen_,
        true,
        false,
        false,
        false
    });
    rightEdge = settingsLeft - 5.0f;

    // Build full ordered Row 1 candidate list (priority order: high-use controls stay visible longest)
    struct R1Candidate {
        ButtonId id;
        float width;
        std::wstring label;
        std::wstring menuLabel;
        std::wstring shortcut;
        bool active;
        bool enabled;
        bool isDragPill;
    };

    const int pitchInt = static_cast<int>(std::lround(player_.GetPitchSemitones()));
    const std::wstring pitchLabel = (pitchInt == 0) ? L"0st" : std::format(L"{:+}st", pitchInt);

    std::vector<R1Candidate> r1Items;
    r1Items.reserve(7);
    r1Items.push_back({ButtonId::Play, 52.0f, player_.IsPlaying() ? L"PAUSE" : L"PLAY",
                       player_.IsPlaying() ? L"Pause" : L"Play", L"Space", player_.IsPlaying(), ready, false});
    r1Items.push_back({ButtonId::Loop, 44.0f, L"LOOP", L"Loop", L"L", player_.IsLoopEnabled(), ready, false});
    r1Items.push_back({ButtonId::AutoPlay, 44.0f, L"AUTO", L"Autoplay on Select", L"A", settings_.autoPlayOnSelect, true, false});
    const bool followPaused = settings_.followPlayhead && followPausedByUser_ && player_.IsPlaying();
    const bool followActiveVisual = settings_.followPlayhead && !followPaused;
    r1Items.push_back({ButtonId::Follow, 54.0f, L"FOLLOW",
                       followPaused ? L"Follow Playhead (Paused)" : L"Follow Playhead",
                       L"F", followActiveVisual, true, false});
    r1Items.push_back({ButtonId::Snap, 44.0f, L"SNAP", L"Audio & Zero-Cross Snap", L"Z", snapToZeroCrossing_, ready, false});
    r1Items.push_back({ButtonId::LoudnessMatch, 50.0f, L"MATCH", L"Loudness Match (-14 LUFS)", L"", settings_.loudnessMatchEnabled, ready, false});
    r1Items.push_back({ButtonId::DragToLive, 86.0f, L"DRAG -> LIVE", L"Drag -> Ableton Live 12 / Folder", L"", false, ready, true});

    constexpr float kR1Gap = 5.0f;
    float totalR1W = 0.0f;
    for (size_t i = 0; i < r1Items.size(); ++i) {
        totalR1W += r1Items[i].width + (i > 0 ? kR1Gap : 0.0f);
    }

    const float r1AvailW = std::max(0.0f, rightEdge - kPad);
    const bool r1NeedsOverflow = (totalR1W > r1AvailW);
    constexpr float kR1OverflowW = 26.0f;
    const float r1LimitX = r1NeedsOverflow ? (rightEdge - kR1OverflowW - kR1Gap) : rightEdge;

    float x = kPad;
    bool r1Overflowed = false;
    bool r1OverflowHasActive = false;
    for (auto& item : r1Items) {
        if (!r1Overflowed && (x + item.width <= r1LimitX + 0.5f)) {
            m.buttons.push_back(ToolbarButton{
                item.id,
                D2D1::RectF(x, r1Top, x + item.width, r1Bot),
                std::move(item.label),
                item.active,
                item.enabled,
                item.isDragPill,
                false,
                false
            });
            x += item.width + kR1Gap;
        } else {
            r1Overflowed = true;
            if (item.active && item.id != ButtonId::Play) {
                r1OverflowHasActive = true;
            }
            m.row1Overflow.push_back(OverflowMenuItem{
                item.id,
                std::move(item.menuLabel),
                std::move(item.shortcut),
                item.active,
                item.enabled,
                item.isDragPill,
                false,
                false
            });
        }
    }

    float timeRightEdge = rightEdge - 4.0f;
    if (!m.row1Overflow.empty()) {
        const float ovLeft = std::max(kPad, rightEdge - kR1OverflowW);
        m.row1OverflowBtnRect = D2D1::RectF(ovLeft, r1Top, ovLeft + kR1OverflowW, r1Bot);
        m.buttons.push_back(ToolbarButton{
            ButtonId::Row1Overflow,
            m.row1OverflowBtnRect,
            L"▾",
            openOverflowMenu_ == OverflowMenuKind::Row1,
            true,
            false,
            r1OverflowHasActive && openOverflowMenu_ != OverflowMenuKind::Row1,
            false
        });
        timeRightEdge = ovLeft - 6.0f;
    }

    const std::wstring activeTimeStr = ready ? FormatActiveTimecode() : std::wstring{};
    const float minTopTimeW = std::max(132.0f, static_cast<float>(activeTimeStr.size()) * 6.4f + 8.0f);
    const bool timeFitsTopRow = ready && m.row1Overflow.empty() && ((timeRightEdge - (x + 6.0f)) >= minTopTimeW);
    if (timeFitsTopRow) {
        m.timeTextRect = D2D1::RectF(x + 6.0f, 0.0f, timeRightEdge, row1H);
        m.timeInCanvasBottomRight = false;
    } else {
        m.timeTextRect = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    // Row 2: Quick DSP Toolbar + Varispeed Pitch (after FADE)
    const float r2Top = row1H + 4.0f;
    const float r2Bot = row1H + row2H - 4.0f;

    const bool hasSelectedMarker = ready &&
        selectedMarkerIdx_ >= 0 &&
        selectedMarkerIdx_ < static_cast<int>(audioBuffer_->markers.size());

    struct RowCandidate {
        ButtonId id;
        float width;
        std::wstring label;
        std::wstring menuLabel;
        std::wstring shortcut;
        bool active;
        bool enabled;
        bool accent;
        float extraGapBefore;
        bool groupStart;
        bool isDragPill = false;
    };

    std::vector<RowCandidate> r2Items;
    r2Items.reserve(10);
    r2Items.push_back({ButtonId::DspTrim,      42.0f, L"TRIM",      L"Trim to Selection",         L"",           false,        hasSel, false, 0.0f, false});
    r2Items.push_back({ButtonId::DspStrip,     46.0f, L"STRIP",     L"Strip Silence",             L"",           false,        ready,  false, 0.0f, false});
    r2Items.push_back({ButtonId::DspGain,      42.0f, L"GAIN",      L"Adjust Sample Gain...",     L"",           gainPopupOpen_, ready, false, 0.0f, false});
    r2Items.push_back({ButtonId::DspNormalize, 46.0f, L"NORM",      L"Normalize Peak",            L"",           false,        ready,  false, 0.0f, false});
    r2Items.push_back({ButtonId::DspDcOffset,  30.0f, L"DC",        L"Remove DC Offset",          L"",           false,        ready,  false, 0.0f, false});
    r2Items.push_back({ButtonId::DspSplitLR,   60.0f, L"SPLIT L/R", L"Split Stereo (L / R WAV)",  L"",           false,        stereo, false, 0.0f, false});
    r2Items.push_back({ButtonId::DspMono,      44.0f, L"MONO",      L"Sum to Mono",               L"",           false,        stereo, false, 0.0f, false});
    r2Items.push_back({ButtonId::DspReverse,   36.0f, L"REV",       L"Reverse",                   L"",           false,        ready,  false, 0.0f, false});
    r2Items.push_back({ButtonId::DspMicroFade, 42.0f, L"FADE",      L"Apply Micro-Fades",         L"",           false,        ready,  false, 0.0f, false});
    r2Items.push_back({ButtonId::PitchBadge,   42.0f, pitchLabel,   std::format(L"Pitch: {}  (L+/R-)", pitchLabel), L"", pitchInt != 0, ready, false, 4.0f, true});

    constexpr float kR2Gap = 4.0f;
    float totalR2W = 0.0f;
    for (size_t i = 0; i < r2Items.size(); ++i) {
        if (i > 0) {
            totalR2W += kR2Gap + r2Items[i].extraGapBefore;
        }
        totalR2W += r2Items[i].width;
    }

    const float r2AvailW = std::max(0.0f, w - kPad * 2.0f);
    const bool r2NeedsOverflow = (totalR2W > r2AvailW);
    const float kR2OverflowW = (w >= 170.0f) ? 56.0f : 26.0f;
    const float r2OverflowLeft = w - kPad - kR2OverflowW;
    const float r2LimitX = r2NeedsOverflow ? (r2OverflowLeft - 4.0f) : (w - kPad);

    float dx = kPad;
    bool r2Overflowed = false;
    bool r2OverflowHasActive = false;
    for (size_t i = 0; i < r2Items.size(); ++i) {
        auto& item = r2Items[i];
        const float preGap = (i > 0 && !r2Overflowed) ? item.extraGapBefore : 0.0f;
        if (!r2Overflowed && (dx + preGap + item.width <= r2LimitX + 0.5f)) {
            dx += preGap;
            const D2D1_RECT_F btnRect = D2D1::RectF(dx, r2Top, dx + item.width, r2Bot);
            if (item.id == ButtonId::DspGain) {
                m.dspGainBtnRect = btnRect;
            }
            m.buttons.push_back(ToolbarButton{
                item.id,
                btnRect,
                std::move(item.label),
                item.active,
                item.enabled,
                false,
                item.accent,
                false
            });
            dx += item.width + kR2Gap;
        } else {
            r2Overflowed = true;
            if (item.active) {
                r2OverflowHasActive = true;
            }
            const bool sepBefore = !m.row2Overflow.empty() && item.groupStart;
            m.row2Overflow.push_back(OverflowMenuItem{
                item.id,
                std::move(item.menuLabel),
                std::move(item.shortcut),
                item.active,
                item.enabled,
                false,
                item.accent,
                sepBefore
            });
        }
    }

    if (!m.row2Overflow.empty()) {
        m.row2OverflowBtnRect = D2D1::RectF(std::max(kPad, r2OverflowLeft), r2Top, w - kPad, r2Bot);
        m.buttons.push_back(ToolbarButton{
            ButtonId::Row2Overflow,
            m.row2OverflowBtnRect,
            (w >= 170.0f) ? L"MORE ▾" : L"▾",
            openOverflowMenu_ == OverflowMenuKind::Row2,
            true,
            false,
            r2OverflowHasActive && openOverflowMenu_ != OverflowMenuKind::Row2,
            false
        });
    }

    // Row 3: Undo (far left) + Markers (+M / -M / SLICES) + File functions (SAVE / CONVERT)
    const float r3Top = row1H + row2H + 4.0f;
    const float r3Bot = row1H + row2H + row3H - 4.0f;

    std::vector<RowCandidate> r3Items;
    r3Items.reserve(6);
    r3Items.push_back({ButtonId::Undo,        44.0f, L"UNDO",    L"Undo",                   L"Ctrl+Z",     false, ready && !undoStack_.empty(), false, 0.0f, false});
    r3Items.push_back({ButtonId::MarkerAdd,   30.0f, L"+M",      L"Add Marker at Playhead", L"M",          false, ready,                      false, 6.0f, true});
    r3Items.push_back({ButtonId::MarkerDel,   30.0f, L"-M",      L"Delete Selected Marker", L"Del",        false, hasSelectedMarker,          false, 0.0f, false});
    r3Items.push_back({ButtonId::MarkerSplit, 48.0f, L"SLICES",  L"Drag / Export Slices",   L"Ctrl+Shf+M", false, hasMarkers,                 false, 0.0f, false, true});
    r3Items.push_back({ButtonId::Save,        44.0f, L"SAVE",    hasUnsavedEdits_ ? L"Save WAV *" : L"Save WAV", L"Ctrl+S", false, ready && hasUnsavedEdits_, hasUnsavedEdits_, 6.0f, true});
    r3Items.push_back({ButtonId::Convert,     56.0f, L"CONVERT", L"Convert / Export...",    L"Ctrl+Shf+C", false, ready,                      false, 0.0f, false});

    float totalR3W = 0.0f;
    for (size_t i = 0; i < r3Items.size(); ++i) {
        if (i > 0) {
            totalR3W += kR2Gap + r3Items[i].extraGapBefore;
        }
        totalR3W += r3Items[i].width;
    }

    const bool r3NeedsOverflow = (totalR3W > r2AvailW);
    const float r3LimitX = r3NeedsOverflow ? (r2OverflowLeft - 4.0f) : (w - kPad);

    float r3x = kPad;
    bool r3Overflowed = false;
    bool r3OverflowHasUnsavedSave = false;
    for (size_t i = 0; i < r3Items.size(); ++i) {
        auto& item = r3Items[i];
        const float preGap = (i > 0 && !r3Overflowed) ? item.extraGapBefore : 0.0f;
        if (!r3Overflowed && (r3x + preGap + item.width <= r3LimitX + 0.5f)) {
            r3x += preGap;
            m.buttons.push_back(ToolbarButton{
                item.id,
                D2D1::RectF(r3x, r3Top, r3x + item.width, r3Bot),
                std::move(item.label),
                item.active,
                item.enabled,
                item.isDragPill,
                item.accent,
                false
            });
            r3x += item.width + kR2Gap;
        } else {
            r3Overflowed = true;
            if (item.id == ButtonId::Save && item.accent) {
                r3OverflowHasUnsavedSave = true;
            }
            const bool sepBefore = !m.row3Overflow.empty() && item.groupStart;
            m.row3Overflow.push_back(OverflowMenuItem{
                item.id,
                std::move(item.menuLabel),
                std::move(item.shortcut),
                item.active,
                item.enabled,
                item.isDragPill,
                item.accent,
                sepBefore
            });
        }
    }

    float toastRightEdge = w - kPad;
    if (!m.row3Overflow.empty()) {
        m.row3OverflowBtnRect = D2D1::RectF(std::max(kPad, r2OverflowLeft), r3Top, w - kPad, r3Bot);
        m.buttons.push_back(ToolbarButton{
            ButtonId::Row3Overflow,
            m.row3OverflowBtnRect,
            (w >= 170.0f) ? L"MORE ▾" : L"▾",
            openOverflowMenu_ == OverflowMenuKind::Row3,
            true,
            false,
            r3OverflowHasUnsavedSave && openOverflowMenu_ != OverflowMenuKind::Row3,
            false
        });
        toastRightEdge = std::max(kPad, r2OverflowLeft - 6.0f);
    }

    if (toastRightEdge > r3x + 6.0f) {
        m.toastTextRect = D2D1::RectF(r3x + 6.0f, row1H + row2H, toastRightEdge, row1H + row2H + row3H);
    }

    // Bottom footer bar (bottom-left MIXER toggle + right-aligned info summary & INFO pill)
    const float markerBarH = hasMarkers ? kMarkerBarHeightDip : 0.0f;
    const float footerTop = std::max(row1H + row2H + row3H + kPad + kRulerH + markerBarH + 16.0f, h - kBottomFooterHeightDip);
    m.bottomBarRect = D2D1::RectF(0.0f, footerTop, w, std::max(footerTop + 1.0f, h));

    const float contentTop = row1H + row2H + row3H + kPad;
    const float contentBottom = std::max(contentTop + kRulerH + markerBarH + 16.0f, footerTop - 6.0f);
    const float boxRight = std::max(kPad + 1.0f, w - kPad);

    m.rulerRect = D2D1::RectF(kPad, contentTop, boxRight, contentTop + kRulerH);
    if (hasMarkers) {
        m.hasMarkerBar = true;
        m.markerBarRect = D2D1::RectF(kPad, m.rulerRect.bottom, boxRight, m.rulerRect.bottom + markerBarH);
        m.canvasRect = D2D1::RectF(kPad, m.markerBarRect.bottom, boxRight, contentBottom);
    } else {
        m.hasMarkerBar = false;
        m.markerBarRect = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        m.canvasRect = D2D1::RectF(kPad, m.rulerRect.bottom, boxRight, contentBottom);
    }

    if (ready && !timeFitsTopRow && !activeTimeStr.empty()) {
        m.timeInCanvasBottomRight = true;
        constexpr float kTimeBadgeH = 20.0f;
        constexpr float kInsetX = 6.0f;
        constexpr float kInsetY = 5.0f;
        const float maxBadgeW = std::max(40.0f, (m.canvasRect.right - m.canvasRect.left) - kInsetX * 2.0f);
        const float desiredBadgeW = std::max(128.0f, static_cast<float>(activeTimeStr.size()) * 6.4f + 16.0f);
        const float badgeW = std::min(maxBadgeW, desiredBadgeW);
        const float bRight = m.canvasRect.right - kInsetX;
        const float bBottom = m.canvasRect.bottom - kInsetY;
        const float bTop = std::max(m.canvasRect.top + 4.0f, bBottom - kTimeBadgeH);
        const float bLeft = std::max(m.canvasRect.left + kInsetX, bRight - badgeW);
        m.canvasTimeRect = D2D1::RectF(bLeft, bTop, bRight, bBottom);
    }

    if (updateAvailable_ && (m.canvasRect.right - m.canvasRect.left) >= 72.0f) {
        const float canvasW = m.canvasRect.right - m.canvasRect.left;
        const float bw = std::min(126.0f, canvasW - 12.0f);
        const float cx = 0.5f * (m.canvasRect.left + m.canvasRect.right);
        m.updateBannerRect = D2D1::RectF(
            cx - bw * 0.5f,
            m.canvasRect.top + 5.0f,
            cx + bw * 0.5f,
            m.canvasRect.top + 25.0f);
        m.buttons.push_back(ToolbarButton{
            ButtonId::UpdateBanner,
            m.updateBannerRect,
            L"Update Available",
            false,
            true,
            false,
            false,
            false
        });
    }

    // Bottom-left MIXER toggle pill (always available in Audio mode, even before loading a sample)
    constexpr float kMixerBadgeW = 66.0f;
    constexpr float kBadgeH = 18.0f;
    const float badgeTop = m.bottomBarRect.top + std::max(1.0f, (kBottomFooterHeightDip - kBadgeH) * 0.5f);
    const float badgeBottom = badgeTop + kBadgeH;
    m.mixerBadgeRect = D2D1::RectF(
        m.canvasRect.left,
        badgeTop,
        std::min(m.canvasRect.right, m.canvasRect.left + kMixerBadgeW),
        badgeBottom);
    m.buttons.push_back(ToolbarButton{
        ButtonId::MixerBadge,
        m.mixerBadgeRect,
        mixerPopupOpen_ ? L"MIXER ▾" : L"MIXER ▴",
        mixerPopupOpen_,
        true,
        false,
        false,
        false
    });

    if (ready) {
        constexpr float kBadgeW = 58.0f;
        const float badgeRight = m.canvasRect.right;
        const float infoLeft = std::min(badgeRight, std::max(m.mixerBadgeRect.right + 4.0f, badgeRight - kBadgeW));
        m.infoBadgeRect = D2D1::RectF(
            infoLeft,
            badgeTop,
            badgeRight,
            badgeBottom);

        float nextRight = m.infoBadgeRect.left - 4.0f;
        constexpr float kSizeBtnW = 24.0f;
        const float summaryLeft = m.mixerBadgeRect.right + 8.0f;
        if (infoPopupOpen_ && nextRight - (kSizeBtnW * 2.0f + 3.0f) >= summaryLeft) {
            m.infoFontIncRect = D2D1::RectF(nextRight - kSizeBtnW, badgeTop, nextRight, badgeBottom);
            const float decRight = m.infoFontIncRect.left - 3.0f;
            m.infoFontDecRect = D2D1::RectF(decRight - kSizeBtnW, badgeTop, decRight, badgeBottom);
            nextRight = m.infoFontDecRect.left - 8.0f;
        } else {
            nextRight -= 4.0f;
        }

        const bool clipLatched = player_.HasOutputClipped();
        constexpr float kDotW = 14.0f;
        constexpr float kDotPillGap = 4.0f;
        constexpr float kClipPillW = 36.0f;
        constexpr float kIndGap = 8.0f;
        constexpr float kIndicatorW = kDotW + kDotPillGap + kClipPillW;
        const float maxSummaryW = nextRight - (summaryLeft + kIndicatorW + kIndGap);

        if (maxSummaryW >= 80.0f) {
            m.infoSummaryText = FormatFooterSummary(maxSummaryW);
            const float rawMeasuredW = MeasureTextWidthDip(m.infoSummaryText, badgeTextFormat_.Get(), maxSummaryW);
            const float measuredW = std::clamp(rawMeasuredW + 4.0f, 40.0f, maxSummaryW);
            m.infoSummaryRect = D2D1::RectF(nextRight - measuredW, m.bottomBarRect.top, nextRight, m.bottomBarRect.bottom);

            const float indRight = m.infoSummaryRect.left - kIndGap;
            const float indLeft = indRight - kIndicatorW;
            m.clipIndicatorRect = D2D1::RectF(indLeft, badgeTop, indRight, badgeBottom);
            m.clipDotRect = D2D1::RectF(indLeft, badgeTop, indLeft + kDotW, badgeBottom);
            m.clipPillRect = D2D1::RectF(indLeft + kDotW + kDotPillGap, badgeTop + 1.0f, indRight, badgeBottom - 1.0f);
        } else if (nextRight - summaryLeft >= kIndicatorW + 2.0f) {
            const float indRight = nextRight;
            const float indLeft = indRight - kIndicatorW;
            m.clipIndicatorRect = D2D1::RectF(indLeft, badgeTop, indRight, badgeBottom);
            m.clipDotRect = D2D1::RectF(indLeft, badgeTop, indLeft + kDotW, badgeBottom);
            m.clipPillRect = D2D1::RectF(indLeft + kDotW + kDotPillGap, badgeTop + 1.0f, indRight, badgeBottom - 1.0f);
        }

        if (m.clipIndicatorRect.right > m.clipIndicatorRect.left) {
            m.buttons.push_back(ToolbarButton{
                ButtonId::ClipBadge,
                m.clipIndicatorRect,
                L"CLIP",
                false,
                true,
                false,
                false,
                clipLatched
            });
        }

        if (m.infoBadgeRect.right > m.infoBadgeRect.left + 8.0f) {
            m.buttons.push_back(ToolbarButton{
                ButtonId::InfoBadge,
                m.infoBadgeRect,
                infoPopupOpen_ ? L"INFO ▾" : L"INFO ▴",
                infoPopupOpen_,
                true,
                false,
                false,
                false
            });
        }
    }

    return m;
}

float WaveformWindow::MeasureTextWidthDip(
    std::wstring_view text,
    IDWriteTextFormat* format,
    float maxWidthDip) const noexcept {
    if (text.empty()) {
        return 0.0f;
    }
    const float safeMax = std::max(1.0f, maxWidthDip);
    if (dwriteFactory_ && format != nullptr) {
        ComPtr<IDWriteTextLayout> layout;
        const HRESULT hr = dwriteFactory_->CreateTextLayout(
            text.data(),
            static_cast<UINT32>(text.size()),
            format,
            safeMax,
            32.0f,
            &layout);
        if (SUCCEEDED(hr) && layout) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics))) {
                return std::min(safeMax, std::max(0.0f, metrics.widthIncludingTrailingWhitespace));
            }
        }
    }
    return std::min(safeMax, static_cast<float>(text.size()) * 6.0f);
}

std::wstring WaveformWindow::FormatFooterSummary(float availWidthDip) const {
    if (!audioBuffer_) {
        return {};
    }
    const auto& buf = *audioBuffer_;
    const double kHz = static_cast<double>(buf.sampleRate) / 1000.0;
    const std::wstring chLabel = (buf.channels == 1)
        ? L"Mono"
        : (buf.channels == 2 ? L"Stereo" : std::format(L"{} ch", buf.channels));

    const std::array<std::wstring, 3> candidates = {
        std::format(
            L"{} | {:.1f} kHz | {} | {:.1f} LUFS | {:+.1f} dBTP",
            buf.formatLabel,
            kHz,
            chLabel,
            loudnessStats_.integratedLufs,
            loudnessStats_.truePeakDbtp),
        std::format(
            L"{} | {:.1f} kHz | {} | {:+.1f} dBFS",
            buf.formatLabel,
            kHz,
            chLabel,
            buf.peakDbfs),
        std::format(L"{} | {:.1f} kHz", buf.formatLabel, kHz)
    };

    const float limitW = std::max(0.0f, availWidthDip - 4.0f);
    for (const auto& candidate : candidates) {
        if (MeasureTextWidthDip(candidate, badgeTextFormat_.Get(), availWidthDip + 64.0f) <= limitW) {
            return candidate;
        }
    }
    return candidates.back();
}

WaveformWindow::ButtonId WaveformWindow::HitTestButton(
    float dipX,
    float dipY,
    const LayoutMetrics& layout) const noexcept {
    if (layout.updateBannerRect.right > layout.updateBannerRect.left &&
        PointInRect(dipX, dipY, layout.updateBannerRect)) {
        return ButtonId::UpdateBanner;
    }
    // Test footer pills first so they take precedence cleanly inside the footer bar.
    if (layout.mixerBadgeRect.right > layout.mixerBadgeRect.left && PointInRect(dipX, dipY, layout.mixerBadgeRect)) {
        return ButtonId::MixerBadge;
    }
    if (layout.clipIndicatorRect.right > layout.clipIndicatorRect.left && PointInRect(dipX, dipY, layout.clipIndicatorRect)) {
        return ButtonId::ClipBadge;
    }
    if (layout.infoBadgeRect.right > layout.infoBadgeRect.left && PointInRect(dipX, dipY, layout.infoBadgeRect)) {
        return ButtonId::InfoBadge;
    }
    for (const auto& btn : layout.buttons) {
        if (btn.enabled && PointInRect(dipX, dipY, btn.rect)) {
            return btn.id;
        }
    }
    return ButtonId::None;
}

D2D1_RECT_F WaveformWindow::ComputeMarkerFlagRect(size_t markerIdx, const LayoutMetrics& layout) const noexcept {
    if (!audioBuffer_ || markerIdx >= audioBuffer_->markers.size() || !layout.hasMarkerBar) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const auto& m = audioBuffer_->markers[markerIdx];
    const float mx = FrameToDipX(m.frame, layout.canvasRect);
    const float flagW = std::clamp(static_cast<float>(m.label.size()) * 6.4f + 10.0f, 20.0f, 76.0f);
    float right = mx + flagW;
    if (markerIdx + 1 < audioBuffer_->markers.size()) {
        const float nextMx = FrameToDipX(audioBuffer_->markers[markerIdx + 1].frame, layout.canvasRect);
        right = std::min(right, nextMx - 2.0f);
    }
    const float top = layout.markerBarRect.top + 2.0f;
    const float bottom = layout.markerBarRect.bottom - 2.0f;
    if (right <= mx + 2.0f) {
        return D2D1::RectF(mx, top, mx, bottom);
    }
    return D2D1::RectF(mx, top, right, bottom);
}

int WaveformWindow::HitTestMarker(float dipX, float dipY, const LayoutMetrics& layout) const noexcept {
    if (!audioBuffer_ || audioBuffer_->markers.empty()) {
        return -1;
    }
    // Check tag pills inside the dedicated Marker Bar only (do not hit-test vertical stems
    // inside markerBarRect so clicking just left of a marker cleanly loops the left segment).
    if (layout.hasMarkerBar && PointInRect(dipX, dipY, layout.markerBarRect)) {
        for (size_t i = audioBuffer_->markers.size(); i-- > 0;) {
            const D2D1_RECT_F flag = ComputeMarkerFlagRect(i, layout);
            if (flag.right <= flag.left ||
                flag.right < layout.markerBarRect.left ||
                flag.left > layout.markerBarRect.right) {
                continue;
            }
            if (PointInRect(dipX, dipY, flag)) {
                return static_cast<int>(i);
            }
        }
        return -1;
    }
    // Check vertical marker lines inside the waveform canvas.
    if (PointInRect(dipX, dipY, layout.canvasRect)) {
        int closestIdx = -1;
        float closestDist = kMarkerHitDip;
        for (size_t i = 0; i < audioBuffer_->markers.size(); ++i) {
            const float mx = FrameToDipX(audioBuffer_->markers[i].frame, layout.canvasRect);
            if (mx < layout.canvasRect.left - kMarkerHitDip || mx > layout.canvasRect.right + kMarkerHitDip) {
                continue;
            }
            const float d = std::fabs(dipX - mx);
            if (d <= closestDist) {
                closestDist = d;
                closestIdx = static_cast<int>(i);
            }
        }
        return closestIdx;
    }
    return -1;
}

bool WaveformWindow::IsNearSelectionEdge(
    float dipX,
    const D2D1_RECT_F& canvas,
    bool& outIsStart) const noexcept {
    if (!HasSelection()) {
        return false;
    }
    const float x0 = FrameToDipX(selStartFrame_, canvas);
    const float x1 = FrameToDipX(selEndFrame_, canvas);

    if (std::fabs(dipX - x0) <= kEdgeHitDip) {
        outIsStart = true;
        return true;
    }
    if (std::fabs(dipX - x1) <= kEdgeHitDip) {
        outIsStart = false;
        return true;
    }
    return false;
}

void WaveformWindow::ResetViewRange() noexcept {
    viewStartFrame_ = 0.0;
    viewEndFrame_ = audioBuffer_ ? static_cast<double>(audioBuffer_->frameCount) : 0.0;
    followPausedByUser_ = false;
}

void WaveformWindow::ZoomAroundDipX(float dipX, double zoomFactor) noexcept {
    if (!audioBuffer_ || audioBuffer_->frameCount < 2) {
        return;
    }
    const LayoutMetrics layout = ComputeLayout();
    const float canvasW = std::max(1.0f, layout.canvasRect.right - layout.canvasRect.left);
    const double t = std::clamp(
        static_cast<double>(dipX - layout.canvasRect.left) / static_cast<double>(canvasW),
        0.0,
        1.0);

    const double total = static_cast<double>(audioBuffer_->frameCount);
    const double curSpan = std::max(1.0, viewEndFrame_ - viewStartFrame_);
    const double anchorFrame = viewStartFrame_ + t * curSpan;

    const double minSpan = std::min(total, 64.0);
    const double newSpan = std::clamp(curSpan * zoomFactor, minSpan, total);

    double newStart = anchorFrame - t * newSpan;
    double newEnd = newStart + newSpan;

    if (newStart < 0.0) {
        newStart = 0.0;
        newEnd = newSpan;
    }
    if (newEnd > total) {
        newEnd = total;
        newStart = std::max(0.0, total - newSpan);
    }

    viewStartFrame_ = newStart;
    viewEndFrame_ = newEnd;

    if (player_.IsPlaying() && settings_.followPlayhead && !followPausedByUser_ &&
        (viewEndFrame_ - viewStartFrame_) < total - 0.5) {
        const double p = static_cast<double>(player_.GetPlayheadFrame());
        if (p < viewStartFrame_ || p > viewEndFrame_) {
            followPausedByUser_ = true;
        }
    }
}

void WaveformWindow::PanByDipDelta(float dipDeltaX) noexcept {
    if (!audioBuffer_ || audioBuffer_->frameCount < 2) {
        return;
    }
    const LayoutMetrics layout = ComputeLayout();
    const float canvasW = std::max(1.0f, layout.canvasRect.right - layout.canvasRect.left);
    const double span = viewEndFrame_ - viewStartFrame_;
    const double total = static_cast<double>(audioBuffer_->frameCount);
    if (span >= total) {
        return;
    }

    const double frameShift = -static_cast<double>(dipDeltaX) * (span / static_cast<double>(canvasW));
    const double newStart = std::clamp(viewStartFrame_ + frameShift, 0.0, total - span);
    if (std::fabs(newStart - viewStartFrame_) > 1e-6 && player_.IsPlaying() && settings_.followPlayhead) {
        followPausedByUser_ = true;
    }
    viewStartFrame_ = newStart;
    viewEndFrame_ = newStart + span;
}

void WaveformWindow::TogglePlaybackWithFollow() {
    if (markerHoldLoop_.active && markerHoldLoop_.isOneShot) {
        EndMarkerSegmentHoldLoop();
    }
    if (player_.IsPlaying()) {
        player_.Pause();
        followPausedByUser_ = false;
    } else if (player_.Play()) {
        OnPlaybackStartedForFollow();
    }
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::ComputeFollowBounds(double& outMaxStart, uint64_t& outRegionStart) const noexcept {
    const double total = static_cast<double>(audioBuffer_->frameCount);
    const double span = std::max(1.0, viewEndFrame_ - viewStartFrame_);
    const double sampleMaxStart = std::max(0.0, total - span);
    if (HasSelection()) {
        outRegionStart = selStartFrame_;
        const double rStart = static_cast<double>(selStartFrame_);
        const double rEnd = static_cast<double>(std::min<uint64_t>(selEndFrame_, audioBuffer_->frameCount));
        const double selMaxStart = std::max(rStart, rEnd - span);
        outMaxStart = std::clamp(selMaxStart, 0.0, sampleMaxStart);
    } else {
        outRegionStart = 0;
        outMaxStart = sampleMaxStart;
    }
}

void WaveformWindow::SnapViewPlayheadToLeft(uint64_t playFrame) noexcept {
    if (!audioBuffer_ || audioBuffer_->frameCount < 2) {
        return;
    }
    const double total = static_cast<double>(audioBuffer_->frameCount);
    const double span = viewEndFrame_ - viewStartFrame_;
    if (span >= total - 0.5 || span < 1.0) {
        return;
    }
    double maxStart = 0.0;
    uint64_t regionStart = 0;
    ComputeFollowBounds(maxStart, regionStart);
    const double p = static_cast<double>(std::min<uint64_t>(playFrame, audioBuffer_->frameCount));
    const double newStart = std::clamp(p, 0.0, maxStart);
    viewStartFrame_ = newStart;
    viewEndFrame_ = std::min(total, newStart + span);
}

void WaveformWindow::OnPlaybackStartedForFollow() noexcept {
    followPausedByUser_ = false;
    if (!settings_.followPlayhead || markerHoldLoop_.active) {
        return;
    }
    SnapViewPlayheadToLeft(player_.GetPlayheadFrame());
}

void WaveformWindow::UpdateFollowPlayhead() noexcept {
    if (!settings_.followPlayhead || followPausedByUser_ || markerHoldLoop_.active ||
        !player_.IsPlaying() || !audioBuffer_ || audioBuffer_->frameCount < 2) {
        return;
    }
    if (pointerMode_ == PointerMode::Selecting ||
        pointerMode_ == PointerMode::DraggingSelStart ||
        pointerMode_ == PointerMode::DraggingSelEnd ||
        pointerMode_ == PointerMode::DraggingMarker ||
        pointerMode_ == PointerMode::Panning ||
        pointerMode_ == PointerMode::LoopingMarkerSegment) {
        return;
    }
    const double total = static_cast<double>(audioBuffer_->frameCount);
    const double span = viewEndFrame_ - viewStartFrame_;
    if (span >= total - 0.5 || span < 1.0) {
        return;
    }
    double maxStart = 0.0;
    uint64_t regionStart = 0;
    ComputeFollowBounds(maxStart, regionStart);
    const uint64_t playFrame = player_.GetPlayheadFrame();
    const double p = static_cast<double>(std::min<uint64_t>(playFrame, audioBuffer_->frameCount));
    if (p < viewStartFrame_ - 0.5 || p > viewEndFrame_ + 0.5) {
        uint64_t snapFrame = playFrame;
        if (p < viewStartFrame_ - 0.5 && playFrame >= regionStart &&
            static_cast<double>(playFrame - regionStart) < span * 0.25) {
            snapFrame = regionStart;
        }
        SnapViewPlayheadToLeft(snapFrame);
        return;
    }
    const double center = viewStartFrame_ + 0.5 * span;
    if (p >= center) {
        const double targetStart = std::clamp(p - 0.5 * span, 0.0, maxStart);
        if (targetStart > viewStartFrame_) {
            viewStartFrame_ = targetStart;
            viewEndFrame_ = std::min(total, targetStart + span);
        }
    }
}

uint64_t WaveformWindow::DipXToFrame(float dipX, const D2D1_RECT_F& canvas) const noexcept {
    if (!audioBuffer_ || audioBuffer_->frameCount == 0) {
        return 0;
    }
    const float canvasW = std::max(1.0f, canvas.right - canvas.left);
    const double t = std::clamp(
        static_cast<double>(dipX - canvas.left) / static_cast<double>(canvasW),
        0.0,
        1.0);
    const double frame = viewStartFrame_ + t * (viewEndFrame_ - viewStartFrame_);
    return std::min<uint64_t>(
        static_cast<uint64_t>(std::max(0.0, frame)),
        audioBuffer_->frameCount - 1);
}

float WaveformWindow::FrameToDipX(uint64_t frame, const D2D1_RECT_F& canvas) const noexcept {
    const double span = std::max(1.0, viewEndFrame_ - viewStartFrame_);
    const double t = (static_cast<double>(frame) - viewStartFrame_) / span;
    return canvas.left + static_cast<float>(t) * (canvas.right - canvas.left);
}

void WaveformWindow::Render() {
    if (FAILED(EnsureDeviceResources())) {
        return;
    }

    const LayoutMetrics layout = ComputeLayout();

    renderTarget_->BeginDraw();
    renderTarget_->Clear(theme_.background);

    if (viewMode_ == ViewMode::AlsProject && loadState_ == LoadState::Ready && alsInfo_) {
        DrawAlsXRayView();
        const HRESULT hr = renderTarget_->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) {
            DiscardDeviceResources();
        }
        return;
    }

    DrawToolbarBars(layout);

    const D2D1_RECT_F outerBox = D2D1::RectF(
        layout.rulerRect.left,
        layout.rulerRect.top,
        layout.canvasRect.right,
        layout.canvasRect.bottom);

    brush_->SetColor(theme_.canvasBg);
    renderTarget_->FillRectangle(outerBox, brush_.Get());

    if (loadState_ == LoadState::Ready && audioBuffer_) {
        DrawRuler(layout);
        DrawWaveform(layout);
        DrawMarkers(layout);
    } else if (loadState_ == LoadState::Loading) {
        DrawCenterMessage(outerBox, statusMessage_, false);
    } else if (loadState_ == LoadState::Error) {
        DrawCenterMessage(outerBox, statusMessage_, true);
    } else {
        DrawCenterMessage(outerBox, L"Select a WAV, FLAC, AIFF, or MP3 sample to inspect, edit, or drag to Ableton Live 12.", false);
    }

    brush_->SetColor(theme_.border);
    renderTarget_->DrawRectangle(outerBox, brush_.Get(), 1.0f);

    DrawBottomFooterAndInfoCard(layout);
    DrawUpdateBanner(layout);

    if (convertOpen_) {
        DrawConvertOverlay(layout);
    } else if (settingsOpen_) {
        DrawSettingsPopover(layout);
    } else if (openOverflowMenu_ != OverflowMenuKind::None) {
        DrawOverflowMenu(layout);
    } else if (gainPopupOpen_) {
        DrawGainPopover(layout);
    } else if (tooltipVisible_ && settings_.showTooltips) {
        DrawTooltipOverlay(layout);
    } else if (selectionTooltipVisible_ && settings_.showTooltips) {
        DrawSelectionTooltipOverlay(layout);
    } else if (markerSegmentTooltipVisible_ && settings_.showTooltips) {
        DrawMarkerSegmentTooltipOverlay(layout);
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
    }
}

void WaveformWindow::DrawGearIcon(
    const D2D1_RECT_F& rect,
    const D2D1_COLOR_F& strokeColor,
    const D2D1_COLOR_F& holeColor) {
    const float cx = 0.5f * (rect.left + rect.right);
    const float cy = 0.5f * (rect.top + rect.bottom);
    const float minDim = std::min(rect.right - rect.left, rect.bottom - rect.top);
    const float bodyR = std::max(4.0f, minDim * 0.25f);
    const float toothOuterR = bodyR + 2.3f;
    const float toothInnerR = bodyR - 0.5f;
    const float holeR = std::max(1.8f, bodyR * 0.48f);

    brush_->SetColor(strokeColor);
    constexpr int kTeeth = 8;
    constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
    for (int i = 0; i < kTeeth; ++i) {
        const float angle = (static_cast<float>(i) / static_cast<float>(kTeeth)) * kTwoPi;
        const float ca = std::cos(angle);
        const float sa = std::sin(angle);
        renderTarget_->DrawLine(
            D2D1::Point2F(cx + ca * toothInnerR, cy + sa * toothInnerR),
            D2D1::Point2F(cx + ca * toothOuterR, cy + sa * toothOuterR),
            brush_.Get(),
            2.4f);
    }

    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), bodyR, bodyR), brush_.Get());
    brush_->SetColor(holeColor);
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), holeR, holeR), brush_.Get());
}

void WaveformWindow::DrawButton(const ToolbarButton& btn) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(btn.rect, 4.0f, 4.0f);
    const bool hovered = (hoveredButton_ == btn.id || hoveredAlsBtn_ == btn.id) && btn.enabled;

    D2D1_COLOR_F bg = theme_.buttonBg;
    D2D1_COLOR_F fg = theme_.textPrimary;

    if (!btn.enabled) {
        bg = theme_.buttonDisabled;
        fg = theme_.textDisabled;
    } else if (btn.isAlert) {
        bg = theme_.clipWarning;
        fg = D2D1::ColorF(D2D1::ColorF::White);
    } else if (btn.isDragPill) {
        bg = hovered ? theme_.dragPillHover : theme_.dragPillBg;
        fg = D2D1::ColorF(D2D1::ColorF::White);
    } else if (btn.active || btn.isAccentAction) {
        bg = theme_.buttonActive;
        fg = D2D1::ColorF(D2D1::ColorF::White);
    } else if (hovered) {
        bg = theme_.buttonHover;
    }

    brush_->SetColor(bg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());

    if (btn.id == ButtonId::Follow && settings_.followPlayhead && followPausedByUser_ && player_.IsPlaying()) {
        brush_->SetColor(theme_.accent);
        renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.35f);
    }

    if (btn.id == ButtonId::Settings && btn.label.empty()) {
        DrawGearIcon(btn.rect, fg, bg);
        return;
    }

    brush_->SetColor(fg);
    const bool isRow2 = (viewMode_ == ViewMode::Audio) && (btn.rect.top >= 30.0f);
    IDWriteTextFormat* fmt = isRow2 ? smallBtnFormat_.Get() : uiTextFormat_.Get();
    renderTarget_->DrawTextW(
        btn.label.c_str(),
        static_cast<UINT32>(btn.label.size()),
        fmt,
        btn.rect,
        brush_.Get());
}

void WaveformWindow::DrawToolbarBars(const LayoutMetrics& layout) {
    // Row 1 background
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRectangle(layout.transportBarRect, brush_.Get());

    // Row 2 & Row 3 background
    brush_->SetColor(theme_.dspBarBg);
    renderTarget_->FillRectangle(layout.dspBarRect, brush_.Get());
    renderTarget_->FillRectangle(layout.row3BarRect, brush_.Get());

    // Hairline borders
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(0.0f, layout.transportBarRect.bottom - 0.5f),
        D2D1::Point2F(layout.transportBarRect.right, layout.transportBarRect.bottom - 0.5f),
        brush_.Get(),
        1.0f);
    renderTarget_->DrawLine(
        D2D1::Point2F(0.0f, layout.dspBarRect.bottom - 0.5f),
        D2D1::Point2F(layout.dspBarRect.right, layout.dspBarRect.bottom - 0.5f),
        brush_.Get(),
        1.0f);
    renderTarget_->DrawLine(
        D2D1::Point2F(0.0f, layout.row3BarRect.bottom - 0.5f),
        D2D1::Point2F(layout.row3BarRect.right, layout.row3BarRect.bottom - 0.5f),
        brush_.Get(),
        1.0f);

    for (const auto& btn : layout.buttons) {
        if (btn.id == ButtonId::ClipBadge || btn.id == ButtonId::MixerBadge ||
            btn.id == ButtonId::InfoBadge || btn.id == ButtonId::UpdateBanner) {
            continue;
        }
        DrawButton(btn);
    }

    if (loadState_ == LoadState::Ready && audioBuffer_ &&
        !layout.timeInCanvasBottomRight &&
        (layout.timeTextRect.right - layout.timeTextRect.left >= 60.0f)) {
        const std::wstring timeStr = FormatActiveTimecode();

        brush_->SetColor(HasSelection() ? theme_.accent : theme_.textPrimary);
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            timeStr.c_str(),
            static_cast<UINT32>(timeStr.size()),
            monoTextFormat_.Get(),
            layout.timeTextRect,
            brush_.Get());
    }

    if (!toastMessage_.empty() && (layout.toastTextRect.right - layout.toastTextRect.left > 60.0f)) {
        brush_->SetColor(toastIsError_ ? theme_.clipWarning : theme_.successText);
        renderTarget_->DrawTextW(
            toastMessage_.c_str(),
            static_cast<UINT32>(toastMessage_.size()),
            badgeTextFormat_.Get(),
            layout.toastTextRect,
            brush_.Get());
    }
}

void WaveformWindow::DrawRuler(const LayoutMetrics& layout) {
    brush_->SetColor(theme_.rulerBg);
    renderTarget_->FillRectangle(layout.rulerRect, brush_.Get());

    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(layout.rulerRect.left, layout.rulerRect.bottom - 0.5f),
        D2D1::Point2F(layout.rulerRect.right, layout.rulerRect.bottom - 0.5f),
        brush_.Get(),
        1.0f);

    const double sr = static_cast<double>(audioBuffer_->sampleRate);
    const double startSec = viewStartFrame_ / sr;
    const double endSec = viewEndFrame_ / sr;
    const double visibleSec = std::max(1e-6, endSec - startSec);
    const float canvasW = std::max(1.0f, layout.rulerRect.right - layout.rulerRect.left);

    const double stepSec = ChooseRulerIntervalSeconds(visibleSec, canvasW);
    const double firstTick = std::ceil(startSec / stepSec) * stepSec;

    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    for (double tSec = firstTick; tSec <= endSec; tSec += stepSec) {
        const float x = layout.rulerRect.left +
                        static_cast<float>((tSec - startSec) / visibleSec) * canvasW;
        if (x < layout.rulerRect.left || x > layout.rulerRect.right) {
            continue;
        }

        brush_->SetColor(theme_.gridLine);
        renderTarget_->DrawLine(
            D2D1::Point2F(x, layout.canvasRect.top),
            D2D1::Point2F(x, layout.canvasRect.bottom),
            brush_.Get(),
            1.0f);

        brush_->SetColor(theme_.border);
        renderTarget_->DrawLine(
            D2D1::Point2F(x, layout.rulerRect.bottom - 5.0f),
            D2D1::Point2F(x, layout.rulerRect.bottom),
            brush_.Get(),
            1.0f);

        const std::wstring tickLabel = FormatRulerTick(tSec);
        brush_->SetColor(theme_.textSecondary);
        const D2D1_RECT_F textRect = D2D1::RectF(x + 3.0f, layout.rulerRect.top, x + 70.0f, layout.rulerRect.bottom - 2.0f);
        renderTarget_->DrawTextW(
            tickLabel.c_str(),
            static_cast<UINT32>(tickLabel.size()),
            monoTextFormat_.Get(),
            textRect,
            brush_.Get());
    }
}

void WaveformWindow::DrawWaveform(const LayoutMetrics& layout) {
    const D2D1_RECT_F& canvas = layout.canvasRect;
    const float canvasW = canvas.right - canvas.left;
    const float canvasH = canvas.bottom - canvas.top;
    if (canvasW <= 2.0f || canvasH <= 4.0f) {
        return;
    }

    renderTarget_->PushAxisAlignedClip(canvas, D2D1_ANTIALIAS_MODE_ALIASED);

    // Optional STFT spectrogram heatmap overlay (1 = behind waveform, 2 = spectrogram only)
    if (settings_.specDisplayMode == 1 || settings_.specDisplayMode == 2) {
        EnsureSpectrogramBitmap();
        if (spectrogramBitmap_ && audioBuffer_->frameCount > 0) {
            const D2D1_SIZE_F bmpSize = spectrogramBitmap_->GetSize();
            const double totalF = static_cast<double>(audioBuffer_->frameCount);
            const float srcLeft = static_cast<float>(std::clamp(viewStartFrame_ / totalF, 0.0, 1.0)) * bmpSize.width;
            const float srcRight = static_cast<float>(std::clamp(viewEndFrame_ / totalF, 0.0, 1.0)) * bmpSize.width;
            if (srcRight > srcLeft + 0.01f) {
                renderTarget_->DrawBitmap(
                    spectrogramBitmap_.Get(),
                    canvas,
                    (settings_.specDisplayMode == 2) ? 1.0f : 0.78f,
                    D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                    D2D1::RectF(srcLeft, 0.0f, srcRight, bmpSize.height));
            }
        }
    }

    if (settings_.specDisplayMode != 2) {
        const uint32_t displayChannels = std::min<uint32_t>(audioBuffer_->channels, 2u);
        const float laneHeight = canvasH / static_cast<float>(displayChannels);
        const int columnCount = std::max(1, static_cast<int>(std::ceil(canvasW)));
        const double framesPerCol = (viewEndFrame_ - viewStartFrame_) / static_cast<double>(columnCount);

        const int waveStyle = std::clamp(settings_.waveformStyle, 0, 2);
        const bool drawFill = (waveStyle == 0 || waveStyle == 2);
        const bool drawOutline = (waveStyle == 1 || waveStyle == 2);
        const bool showPeak = settings_.showWavePeak;
        const bool showRms = settings_.showWaveRms;

        std::vector<float> colXs;
        std::vector<float> peakTops;
        std::vector<float> peakBots;
        std::vector<float> rmsHeights;
        if (drawOutline && (showPeak || showRms)) {
            colXs.reserve(static_cast<size_t>(columnCount));
            peakTops.reserve(static_cast<size_t>(columnCount));
            peakBots.reserve(static_cast<size_t>(columnCount));
            rmsHeights.reserve(static_cast<size_t>(columnCount));
        }

        auto drawPolyline = [&](const std::vector<float>& ys, const D2D1_COLOR_F& color, float strokeWidth) {
            if (colXs.empty() || !d2dFactory_) {
                return;
            }
            brush_->SetColor(color);
            if (colXs.size() == 1) {
                renderTarget_->DrawLine(
                    D2D1::Point2F(colXs[0] - 0.5f, ys[0]),
                    D2D1::Point2F(colXs[0] + 0.5f, ys[0]),
                    brush_.Get(),
                    strokeWidth);
                return;
            }
            ComPtr<ID2D1PathGeometry> geo;
            if (FAILED(d2dFactory_->CreatePathGeometry(&geo)) || !geo) {
                return;
            }
            ComPtr<ID2D1GeometrySink> sink;
            if (FAILED(geo->Open(&sink)) || !sink) {
                return;
            }
            sink->BeginFigure(D2D1::Point2F(colXs[0], ys[0]), D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t i = 1; i < colXs.size(); ++i) {
                sink->AddLine(D2D1::Point2F(colXs[i], ys[i]));
            }
            sink->EndFigure(D2D1_FIGURE_END_OPEN);
            if (SUCCEEDED(sink->Close())) {
                renderTarget_->DrawGeometry(geo.Get(), brush_.Get(), strokeWidth);
            }
        };

        for (uint32_t ch = 0; ch < displayChannels; ++ch) {
            const float laneTop = canvas.top + laneHeight * static_cast<float>(ch);
            const float laneBottom = laneTop + laneHeight;
            const float midY = 0.5f * (laneTop + laneBottom);
            const float halfAmp = 0.45f * laneHeight;

            if (ch > 0) {
                brush_->SetColor(theme_.border);
                renderTarget_->DrawLine(
                    D2D1::Point2F(canvas.left, laneTop),
                    D2D1::Point2F(canvas.right, laneTop),
                    brush_.Get(),
                    1.0f);
            }

            brush_->SetColor(theme_.centerLine);
            renderTarget_->DrawLine(
                D2D1::Point2F(canvas.left, midY),
                D2D1::Point2F(canvas.right, midY),
                brush_.Get(),
                1.0f);

            colXs.clear();
            peakTops.clear();
            peakBots.clear();
            rmsHeights.clear();

            if (showPeak || showRms) {
                for (int col = 0; col < columnCount; ++col) {
                    const uint64_t f0 = static_cast<uint64_t>(std::max(0.0, viewStartFrame_ + col * framesPerCol));
                    const uint64_t f1 = std::max<uint64_t>(
                        f0 + 1,
                        static_cast<uint64_t>(std::ceil(viewStartFrame_ + (col + 1) * framesPerCol)));

                    if (f0 >= audioBuffer_->frameCount) {
                        break;
                    }

                    const ableton_core::PeakBin bin = audioBuffer_->pyramid.QueryRange(
                        audioBuffer_->samples,
                        ch,
                        f0,
                        std::min<uint64_t>(f1, audioBuffer_->frameCount));

                    const float x = canvas.left + static_cast<float>(col) + 0.5f;
                    const float yTop = midY - std::clamp(bin.maxVal, -1.0f, 1.0f) * halfAmp;
                    const float yBot = midY - std::clamp(bin.minVal, -1.0f, 1.0f) * halfAmp;
                    const float clampedTop = std::min(yTop, midY - 0.5f);
                    const float clampedBot = std::max(yBot, midY + 0.5f);
                    const float rmsH = std::clamp(bin.rms, 0.0f, 1.0f) * halfAmp;

                    if (drawFill) {
                        if (showPeak) {
                            brush_->SetColor(theme_.wavePeak);
                            renderTarget_->DrawLine(
                                D2D1::Point2F(x, clampedTop),
                                D2D1::Point2F(x, clampedBot),
                                brush_.Get(),
                                1.0f);
                        }
                        if (showRms && rmsH > 0.75f) {
                            brush_->SetColor(theme_.waveRms);
                            renderTarget_->DrawLine(
                                D2D1::Point2F(x, midY - rmsH),
                                D2D1::Point2F(x, midY + rmsH),
                                brush_.Get(),
                                1.0f);
                        }
                    }

                    if (drawOutline) {
                        colXs.push_back(x);
                        peakTops.push_back(clampedTop);
                        peakBots.push_back(clampedBot);
                        rmsHeights.push_back(rmsH);
                    }
                }

                if (drawOutline && !colXs.empty()) {
                    if (showPeak) {
                        drawPolyline(peakTops, theme_.wavePeakOutline, 1.25f);
                        drawPolyline(peakBots, theme_.wavePeakOutline, 1.25f);
                    }
                    if (showRms) {
                        std::vector<float> rmsUpper;
                        std::vector<float> rmsLower;
                        rmsUpper.reserve(rmsHeights.size());
                        rmsLower.reserve(rmsHeights.size());
                        for (float rh : rmsHeights) {
                            rmsUpper.push_back(midY - rh);
                            rmsLower.push_back(midY + rh);
                        }
                        drawPolyline(rmsUpper, theme_.waveRmsOutline, 1.15f);
                        drawPolyline(rmsLower, theme_.waveRmsOutline, 1.15f);
                    }
                }
            }

            if (displayChannels == 2) {
                const wchar_t* chTag = (ch == 0) ? L"L" : L"R";
                brush_->SetColor(theme_.textSecondary);
                monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
                renderTarget_->DrawTextW(
                    chTag,
                    1,
                    monoTextFormat_.Get(),
                    D2D1::RectF(canvas.left + 6.0f, laneTop + 3.0f, canvas.left + 24.0f, laneTop + 19.0f),
                    brush_.Get());
            }
        }
    }

    // Highlighted selection overlay + vertical drag handles
    if (HasSelection()) {
        const float x0 = FrameToDipX(selStartFrame_, canvas);
        const float x1 = FrameToDipX(selEndFrame_, canvas);
        const float leftX = std::max(canvas.left, std::min(x0, x1));
        const float rightX = std::min(canvas.right, std::max(x0, x1));

        if (rightX > leftX) {
            const D2D1_RECT_F selRect = D2D1::RectF(leftX, canvas.top, rightX, canvas.bottom);
            brush_->SetColor(theme_.selectionFill);
            renderTarget_->FillRectangle(selRect, brush_.Get());

            brush_->SetColor(theme_.selectionBorder);
            if (x0 >= canvas.left && x0 <= canvas.right) {
                renderTarget_->DrawLine(
                    D2D1::Point2F(x0, canvas.top),
                    D2D1::Point2F(x0, canvas.bottom),
                    brush_.Get(),
                    1.75f);
            }
            if (x1 >= canvas.left && x1 <= canvas.right) {
                renderTarget_->DrawLine(
                    D2D1::Point2F(x1, canvas.top),
                    D2D1::Point2F(x1, canvas.bottom),
                    brush_.Get(),
                    1.75f);
            }
        }
    }

    // Playhead cursor line
    const uint64_t playFrame = player_.GetPlayheadFrame();
    const float playX = FrameToDipX(playFrame, canvas);
    if (playX >= canvas.left - 1.0f && playX <= canvas.right + 1.0f) {
        brush_->SetColor(theme_.playhead);
        renderTarget_->DrawLine(
            D2D1::Point2F(playX, canvas.top),
            D2D1::Point2F(playX, canvas.bottom),
            brush_.Get(),
            1.75f);
    }

    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawMarkers(const LayoutMetrics& layout) {
    if (!audioBuffer_ || audioBuffer_->markers.empty() || !layout.hasMarkerBar) {
        return;
    }

    const D2D1_RECT_F& bar = layout.markerBarRect;
    const D2D1_RECT_F& canvas = layout.canvasRect;

    // Dedicated Marker Bar background & bottom hairline border
    brush_->SetColor(theme_.dspBarBg);
    renderTarget_->FillRectangle(bar, brush_.Get());

    renderTarget_->PushAxisAlignedClip(bar, D2D1_ANTIALIAS_MODE_ALIASED);

    // Highlight active hold-loop segment, pending Alt+Drag segment, or hovered segment in the Marker Bar.
    const bool altHeld = (::GetKeyState(VK_MENU) & 0x8000) != 0;
    auto fillBarSegment = [&](uint64_t segStart, uint64_t segEnd, const D2D1_COLOR_F& fillCol, bool drawAccentBars) {
        const float rawL = FrameToDipX(segStart, canvas);
        const float rawR = FrameToDipX(segEnd, canvas);
        const float segL = std::max(bar.left, rawL);
        const float segR = std::min(bar.right, rawR);
        if (segR <= segL + 0.5f) {
            return;
        }
        brush_->SetColor(fillCol);
        renderTarget_->FillRectangle(D2D1::RectF(segL, bar.top, segR, bar.bottom), brush_.Get());
        if (drawAccentBars) {
            brush_->SetColor(theme_.accent);
            renderTarget_->FillRectangle(D2D1::RectF(segL, bar.top, segR, bar.top + 2.0f), brush_.Get());
            renderTarget_->FillRectangle(D2D1::RectF(segL, bar.bottom - 2.0f, segR, bar.bottom), brush_.Get());
        }
    };

    if (markerHoldLoop_.active) {
        D2D1_COLOR_F c = theme_.accent;
        c.a = 0.42f;
        fillBarSegment(markerHoldLoop_.segStart, markerHoldLoop_.segEnd, c, true);
    } else if (pendingDragSegValid_) {
        D2D1_COLOR_F c = theme_.dragPillBg;
        c.a = 0.45f;
        fillBarSegment(pendingDragSegStart_, pendingDragSegEnd_, c, false);
    } else if (hoveredMarkerSegIdx_ >= 0) {
        D2D1_COLOR_F c = altHeld ? theme_.dragPillBg : theme_.accent;
        c.a = altHeld ? 0.40f : 0.18f;
        fillBarSegment(hoveredMarkerSegStart_, hoveredMarkerSegEnd_, c, false);
    }

    // Playhead indicator across the Marker Bar
    const float barPlayX = FrameToDipX(player_.GetPlayheadFrame(), canvas);
    if (barPlayX >= bar.left - 1.0f && barPlayX <= bar.right + 1.0f) {
        brush_->SetColor(theme_.playhead);
        renderTarget_->DrawLine(
            D2D1::Point2F(barPlayX, bar.top),
            D2D1::Point2F(barPlayX, bar.bottom),
            brush_.Get(),
            1.5f);
    }

    renderTarget_->PopAxisAlignedClip();

    // Bottom hairline separating Marker Bar from waveform canvas
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(bar.left, bar.bottom - 0.5f),
        D2D1::Point2F(bar.right, bar.bottom - 0.5f),
        brush_.Get(),
        1.0f);

    // Subtle canvas segment highlight while hold-looping
    if (markerHoldLoop_.active) {
        renderTarget_->PushAxisAlignedClip(canvas, D2D1_ANTIALIAS_MODE_ALIASED);
        const float rawL = FrameToDipX(markerHoldLoop_.segStart, canvas);
        const float rawR = FrameToDipX(markerHoldLoop_.segEnd, canvas);
        const float segL = std::max(canvas.left, rawL);
        const float segR = std::min(canvas.right, rawR);
        if (segR > segL + 0.5f) {
            D2D1_COLOR_F canvasHi = theme_.marker;
            canvasHi.a = 0.13f;
            brush_->SetColor(canvasHi);
            renderTarget_->FillRectangle(D2D1::RectF(segL, canvas.top, segR, canvas.bottom), brush_.Get());

            brush_->SetColor(theme_.accent);
            if (rawL >= canvas.left && rawL <= canvas.right) {
                renderTarget_->DrawLine(D2D1::Point2F(rawL, canvas.top), D2D1::Point2F(rawL, canvas.bottom), brush_.Get(), 1.5f);
            }
            if (rawR >= canvas.left && rawR <= canvas.right) {
                renderTarget_->DrawLine(D2D1::Point2F(rawR, canvas.top), D2D1::Point2F(rawR, canvas.bottom), brush_.Get(), 1.5f);
            }
        }
        renderTarget_->PopAxisAlignedClip();
    }

    // Marker dividers (inside Marker Bar), vertical stems (inside canvas), and clipped tag pills (inside Marker Bar)
    const D2D1_RECT_F outerClip = D2D1::RectF(bar.left, bar.top, canvas.right, canvas.bottom);
    renderTarget_->PushAxisAlignedClip(outerClip, D2D1_ANTIALIAS_MODE_ALIASED);

    const D2D1_COLOR_F labelTextDark = RgbHex(0x161618);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    for (size_t i = 0; i < audioBuffer_->markers.size(); ++i) {
        const auto& m = audioBuffer_->markers[i];
        const float mx = FrameToDipX(m.frame, canvas);
        if (mx < canvas.left - 80.0f || mx > canvas.right + 4.0f) {
            continue;
        }

        const bool isSelected = (static_cast<int>(i) == selectedMarkerIdx_);
        const bool isHovered = (static_cast<int>(i) == hoveredMarkerIdx_);

        // Vertical divider inside Marker Bar and vertical stem across waveform canvas
        D2D1_COLOR_F stemColor = theme_.marker;
        stemColor.a = (isSelected || isHovered) ? 0.98f : 0.72f;
        brush_->SetColor(stemColor);
        if (mx >= canvas.left && mx <= canvas.right) {
            renderTarget_->DrawLine(
                D2D1::Point2F(mx, bar.top),
                D2D1::Point2F(mx, bar.bottom),
                brush_.Get(),
                isSelected ? 1.75f : 1.0f);
            renderTarget_->DrawLine(
                D2D1::Point2F(mx, bar.bottom),
                D2D1::Point2F(mx, canvas.bottom),
                brush_.Get(),
                isSelected ? 1.75f : 1.0f);
        }

        // Tag pill inside Marker Bar
        const D2D1_RECT_F flagRect = ComputeMarkerFlagRect(i, layout);
        if (flagRect.right <= flagRect.left + 2.0f) {
            continue;
        }
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(flagRect, 3.0f, 3.0f);
        if (isSelected) {
            brush_->SetColor(theme_.marker);
            renderTarget_->FillRoundedRectangle(rr, brush_.Get());
            brush_->SetColor(D2D1::ColorF(D2D1::ColorF::White));
            renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
            brush_->SetColor(labelTextDark);
        } else if (isHovered) {
            brush_->SetColor(theme_.marker);
            renderTarget_->FillRoundedRectangle(rr, brush_.Get());
            brush_->SetColor(labelTextDark);
        } else {
            D2D1_COLOR_F pillBg = theme_.marker;
            pillBg.a = 0.85f;
            brush_->SetColor(pillBg);
            renderTarget_->FillRoundedRectangle(rr, brush_.Get());
            brush_->SetColor(labelTextDark);
        }

        renderTarget_->PushAxisAlignedClip(flagRect, D2D1_ANTIALIAS_MODE_ALIASED);
        renderTarget_->DrawTextW(
            m.label.c_str(),
            static_cast<UINT32>(m.label.size()),
            smallBtnFormat_.Get(),
            flagRect,
            brush_.Get());
        renderTarget_->PopAxisAlignedClip();
    }

    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawBottomFooterAndInfoCard(const LayoutMetrics& layout) {
    // Draw bottom footer strip with top hairline border
    brush_->SetColor(theme_.dspBarBg);
    renderTarget_->FillRectangle(layout.bottomBarRect, brush_.Get());
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(0.0f, layout.bottomBarRect.top + 0.5f),
        D2D1::Point2F(layout.bottomBarRect.right, layout.bottomBarRect.top + 0.5f),
        brush_.Get(),
        1.0f);

    // Always draw bottom-left expandable [MIXER ▴] / [MIXER ▾] pill in Audio mode.
    if (layout.mixerBadgeRect.right > layout.mixerBadgeRect.left) {
        const bool mixHovered = (hoveredButton_ == ButtonId::MixerBadge);
        const bool mixModified = (settings_.mixerVolume < 0.995f) || (std::fabs(settings_.mixerPan) > 0.005f);
        const D2D1_ROUNDED_RECT mixRr = D2D1::RoundedRect(layout.mixerBadgeRect, 3.5f, 3.5f);
        brush_->SetColor(mixerPopupOpen_ ? theme_.buttonActive : (mixHovered ? theme_.buttonHover : theme_.buttonBg));
        renderTarget_->FillRoundedRectangle(mixRr, brush_.Get());
        brush_->SetColor((mixerPopupOpen_ || mixHovered || mixModified) ? theme_.accent : theme_.border);
        renderTarget_->DrawRoundedRectangle(mixRr, brush_.Get(), 1.0f);

        const wchar_t* mixLabel = mixerPopupOpen_ ? L"MIXER ▾" : L"MIXER ▴";
        brush_->SetColor(mixerPopupOpen_ ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            mixLabel,
            static_cast<UINT32>(std::wcslen(mixLabel)),
            smallBtnFormat_.Get(),
            layout.mixerBadgeRect,
            brush_.Get());
    }

    if (loadState_ != LoadState::Ready || !audioBuffer_) {
        if (mixerPopupOpen_) {
            DrawMixerCard(layout);
        }
        return;
    }

    const auto& buf = *audioBuffer_;
    const double sr = static_cast<double>(buf.sampleRate);
    const bool liveDotOn = player_.IsLiveClipping();
    const bool clipLatched = player_.HasOutputClipped();

    // Hardware-style live clip indicator immediately left of the file info summary:
    // momentary LED dot (dark off, glowing red during live clip) + outlined CLIP button
    // (gray/regular when off, red fill/white bold when latched).
    if (layout.clipDotRect.right > layout.clipDotRect.left) {
        const float dotCx = 0.5f * (layout.clipDotRect.left + layout.clipDotRect.right);
        const float dotCy = 0.5f * (layout.clipDotRect.top + layout.clipDotRect.bottom);
        if (liveDotOn) {
            D2D1_COLOR_F glow = theme_.clipWarning;
            glow.a = 0.32f;
            brush_->SetColor(glow);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 6.8f, 6.8f), brush_.Get());

            brush_->SetColor(theme_.clipWarning);
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 4.5f, 4.5f), brush_.Get());
        } else {
            brush_->SetColor(theme_.isDark ? RgbHex(0x141416) : RgbHex(0x2B2B30));
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 4.5f, 4.5f), brush_.Get());
            brush_->SetColor(theme_.border);
            renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(dotCx, dotCy), 4.5f, 4.5f), brush_.Get(), 1.0f);
        }

        if (layout.clipPillRect.right > layout.clipPillRect.left) {
            const bool clipHovered = (hoveredButton_ == ButtonId::ClipBadge);
            const D2D1_ROUNDED_RECT clipRr = D2D1::RoundedRect(layout.clipPillRect, 3.0f, 3.0f);
            if (clipLatched) {
                brush_->SetColor(theme_.clipWarning);
                renderTarget_->FillRoundedRectangle(clipRr, brush_.Get());
                brush_->SetColor(clipHovered ? D2D1::ColorF(D2D1::ColorF::White, 0.85f) : theme_.clipWarning);
                renderTarget_->DrawRoundedRectangle(clipRr, brush_.Get(), 1.0f);
            } else {
                brush_->SetColor(clipHovered ? theme_.buttonHover : theme_.buttonBg);
                renderTarget_->FillRoundedRectangle(clipRr, brush_.Get());
                brush_->SetColor(clipHovered ? theme_.accent : theme_.border);
                renderTarget_->DrawRoundedRectangle(clipRr, brush_.Get(), 1.0f);
            }
            constexpr wchar_t kClipWord[] = L"CLIP";
            brush_->SetColor(clipLatched ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textSecondary);
            IDWriteTextFormat* clipFmt = clipLatched ? clipBoldFormat_.Get() : clipRegularFormat_.Get();
            if (clipFmt == nullptr) {
                clipFmt = smallBtnFormat_.Get();
            }
            clipFmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(
                kClipWord,
                static_cast<UINT32>(std::wcslen(kClipWord)),
                clipFmt,
                layout.clipPillRect,
                brush_.Get());
        }
    }

    // Right-aligned inline summary directly left of [A-][A+] / [INFO ▲/▼] (always neutral gray)
    if (!layout.infoSummaryText.empty() && layout.infoSummaryRect.right > layout.infoSummaryRect.left) {
        renderTarget_->PushAxisAlignedClip(layout.infoSummaryRect, D2D1_ANTIALIAS_MODE_ALIASED);
        brush_->SetColor(theme_.textSecondary);
        badgeTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        renderTarget_->DrawTextW(
            layout.infoSummaryText.c_str(),
            static_cast<UINT32>(layout.infoSummaryText.size()),
            badgeTextFormat_.Get(),
            layout.infoSummaryRect,
            brush_.Get());
        renderTarget_->PopAxisAlignedClip();
    }

    const bool hovered = (hoveredButton_ == ButtonId::InfoBadge);

    // Expandable [INFO ▴] / [INFO ▾] pill flush right with the waveform box
    const D2D1_ROUNDED_RECT pillRr = D2D1::RoundedRect(layout.infoBadgeRect, 3.5f, 3.5f);
    brush_->SetColor(infoPopupOpen_ ? theme_.buttonActive : (hovered ? theme_.buttonHover : theme_.buttonBg));
    renderTarget_->FillRoundedRectangle(pillRr, brush_.Get());
    brush_->SetColor((infoPopupOpen_ || hovered) ? theme_.accent : theme_.border);
    renderTarget_->DrawRoundedRectangle(pillRr, brush_.Get(), 1.0f);

    const wchar_t* badgeLabel = infoPopupOpen_ ? L"INFO ▾" : L"INFO ▴";
    brush_->SetColor(infoPopupOpen_ ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        badgeLabel,
        static_cast<UINT32>(std::wcslen(badgeLabel)),
        smallBtnFormat_.Get(),
        layout.infoBadgeRect,
        brush_.Get());

    if (layout.timeInCanvasBottomRight && (layout.canvasTimeRect.right - layout.canvasTimeRect.left > 20.0f)) {
        std::wstring timeStr = FormatActiveTimecode();
        if (((layout.canvasTimeRect.right - layout.canvasTimeRect.left) < 165.0f) && HasSelection() && sr > 0.0) {
            timeStr = std::format(L"SEL {:.2f}s", static_cast<double>(selEndFrame_ - selStartFrame_) / sr);
        }

        const D2D1_ROUNDED_RECT timeRr = D2D1::RoundedRect(layout.canvasTimeRect, 4.0f, 4.0f);
        D2D1_COLOR_F badgeBg = theme_.toolbarBg;
        badgeBg.a = 0.90f;
        brush_->SetColor(badgeBg);
        renderTarget_->FillRoundedRectangle(timeRr, brush_.Get());
        brush_->SetColor(HasSelection() ? theme_.accent : theme_.border);
        renderTarget_->DrawRoundedRectangle(timeRr, brush_.Get(), 1.0f);

        renderTarget_->PushAxisAlignedClip(layout.canvasTimeRect, D2D1_ANTIALIAS_MODE_ALIASED);
        brush_->SetColor(HasSelection() ? theme_.accent : theme_.textPrimary);
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            timeStr.c_str(),
            static_cast<UINT32>(timeStr.size()),
            monoTextFormat_.Get(),
            layout.canvasTimeRect,
            brush_.Get());
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->PopAxisAlignedClip();
    }

    if (!infoPopupOpen_) {
        if (mixerPopupOpen_) {
            DrawMixerCard(layout);
        }
        return;
    }

    // Inline A- / A+ text size pills right next to INFO badge inside footer bar
    auto drawMiniBtn = [&](const D2D1_RECT_F& r, const wchar_t* label) {
        if (r.right <= r.left) {
            return;
        }
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 3.0f, 3.0f);
        brush_->SetColor(theme_.buttonBg);
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());
        brush_->SetColor(theme_.border);
        renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
        brush_->SetColor(theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(label, static_cast<UINT32>(std::wcslen(label)), smallBtnFormat_.Get(), r, brush_.Get());
    };
    drawMiniBtn(layout.infoFontDecRect, L"A-");
    drawMiniBtn(layout.infoFontIncRect, L"A+");

    if (!infoTitleFormat_ || !infoBodyFormat_) {
        RecreateInfoTextFormats();
    }

    std::wstring bitrateLine;
    if (buf.fileSizeBytes > 0 && buf.durationSeconds > 0.001) {
        const double kbps = (static_cast<double>(buf.fileSizeBytes) * 8.0) / (buf.durationSeconds * 1000.0);
        bitrateLine = std::format(L"{:.0f} kbps  |  {}", kbps, FormatFileSize(buf.fileSizeBytes));
    } else if (buf.fileSizeBytes > 0) {
        bitrateLine = FormatFileSize(buf.fileSizeBytes);
    } else {
        bitrateLine = std::format(L"{} smp", buf.frameCount);
    }

    std::wstring markerLine;
    if (buf.markers.empty()) {
        markerLine = L"Markers: None (M to add)";
    } else {
        markerLine = std::format(
            L"Markers: {} ({})",
            buf.markers.size(),
            buf.markersFromFile ? L"WAV cue" : L"cached");
    }

    struct InfoRow {
        std::wstring text;
        D2D1_COLOR_F color;
    };

    const double kHz = sr / 1000.0;
    const std::wstring chLabel = (buf.channels == 1)
        ? L"Mono"
        : (buf.channels == 2 ? L"Stereo" : std::format(L"{} ch", buf.channels));
    const std::wstring peakLine = std::format(
        L"Peak {:+.1f} dB | TP {:+.1f} dBTP",
        buf.peakDbfs,
        loudnessStats_.truePeakDbtp);
    const std::wstring loudLine = std::format(
        L"LUFS {:.1f} | RMS {:.1f} dBFS",
        loudnessStats_.integratedLufs,
        loudnessStats_.rmsDbfs);
    const InfoRow rows[] = {
        {buf.fileName, theme_.textPrimary},
        {std::format(L"{} | {:.1f} kHz | {}", buf.formatLabel, kHz, chLabel), theme_.textSecondary},
        {bitrateLine, theme_.textSecondary},
        {std::format(L"Len: {} ({} smp)", FormatTimecode(buf.durationSeconds), buf.frameCount), theme_.textSecondary},
        {loudLine, theme_.textSecondary},
        {peakLine, theme_.textPrimary},
        {markerLine, buf.markers.empty() ? theme_.textSecondary : theme_.marker}
    };

    const float fontDip = std::clamp(settings_.infoFontSizeDip, 8.0f, 22.0f);
    const float rowH = fontDip + 6.5f;
    const float kPadX = 10.0f;
    const float kPadY = 7.0f;

    size_t maxChars = 26;
    for (const auto& r : rows) {
        if (r.text.size() > maxChars) {
            maxChars = std::min<size_t>(r.text.size(), 42);
        }
    }
    const float estW = static_cast<float>(maxChars) * (fontDip * 0.62f) + kPadX * 2.0f + 8.0f;
    const float maxCardW = std::max(140.0f, (layout.canvasRect.right - layout.canvasRect.left) - 8.0f);
    const float cardW = std::min(maxCardW, std::max(220.0f, estW));
    const float cardH = kPadY * 2.0f + static_cast<float>(std::size(rows)) * rowH;

    // Anchor bottom-right directly above the timecode badge (when relocated) or footer bar, flush right with the waveform box
    const float right = layout.canvasRect.right;
    const float left = std::max(layout.canvasRect.left, right - cardW);
    const float cardBottomAnchor = layout.timeInCanvasBottomRight
        ? (layout.canvasTimeRect.top - 5.0f)
        : (layout.bottomBarRect.top - 6.0f);
    const float bottom = std::max(kPadY * 2.0f + rowH, cardBottomAnchor);
    const float top = std::max(layout.rulerRect.top + 4.0f, bottom - cardH);

    const D2D1_RECT_F cardRect = D2D1::RectF(left, top, right, bottom);
    const D2D1_ROUNDED_RECT cardRr = D2D1::RoundedRect(cardRect, 6.0f, 6.0f);

    D2D1_COLOR_F cardBg = theme_.toolbarBg;
    cardBg.a = 0.96f;
    brush_->SetColor(cardBg);
    renderTarget_->FillRoundedRectangle(cardRr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(cardRr, brush_.Get(), 1.1f);

    renderTarget_->PushAxisAlignedClip(cardRect, D2D1_ANTIALIAS_MODE_ALIASED);

    for (size_t i = 0; i < std::size(rows); ++i) {
        const float rowTop = top + kPadY + static_cast<float>(i) * rowH;
        const D2D1_RECT_F r = D2D1::RectF(left + kPadX, rowTop, right - kPadX, rowTop + rowH);
        brush_->SetColor(rows[i].color);
        IDWriteTextFormat* fmt = (i == 0) ? infoTitleFormat_.Get() : infoBodyFormat_.Get();
        renderTarget_->DrawTextW(
            rows[i].text.c_str(),
            static_cast<UINT32>(rows[i].text.size()),
            fmt,
            r,
            brush_.Get());
    }

    renderTarget_->PopAxisAlignedClip();

    if (mixerPopupOpen_) {
        DrawMixerCard(layout);
    }
}

D2D1_RECT_F WaveformWindow::ComputeMixerCardRect(const LayoutMetrics& layout) const noexcept {
    constexpr float kTargetW = 236.0f;
    constexpr float kCardH = 96.0f;
    const float availW = std::max(120.0f, layout.canvasRect.right - layout.canvasRect.left);
    const float cardW = std::min(availW, kTargetW);
    const float left = layout.canvasRect.left;
    const float right = left + cardW;
    const float bottom = std::max(layout.rulerRect.top + 40.0f, layout.bottomBarRect.top - 6.0f);
    const float top = std::max(layout.rulerRect.top + 4.0f, bottom - kCardH);
    return D2D1::RectF(left, top, right, bottom);
}

std::vector<WaveformWindow::MixerHitZone> WaveformWindow::BuildMixerHitZones(
    const D2D1_RECT_F& cardRect,
    D2D1_RECT_F& outVolTrack,
    D2D1_RECT_F& outPanTrack) const {
    std::vector<MixerHitZone> zones;
    zones.reserve(3);

    constexpr float kPadX = 10.0f;
    constexpr float kResetW = 46.0f;
    constexpr float kResetH = 17.0f;
    const float resetTop = cardRect.top + 7.0f;
    zones.push_back({
        MixerHitId::Reset,
        D2D1::RectF(cardRect.right - kPadX - kResetW, resetTop, cardRect.right - kPadX, resetTop + kResetH)
    });

    ComputeMixerSliderTracks(cardRect, outVolTrack, outPanTrack);
    const float volCenterY = 0.5f * (outVolTrack.top + outVolTrack.bottom);
    const float panCenterY = 0.5f * (outPanTrack.top + outPanTrack.bottom);
    constexpr float kHitHalfH = 11.0f;

    zones.push_back({
        MixerHitId::VolumeSlider,
        D2D1::RectF(outVolTrack.left - 6.0f, volCenterY - kHitHalfH, outVolTrack.right + 6.0f, volCenterY + kHitHalfH)
    });
    zones.push_back({
        MixerHitId::PanSlider,
        D2D1::RectF(outPanTrack.left - 6.0f, panCenterY - kHitHalfH, outPanTrack.right + 6.0f, panCenterY + kHitHalfH)
    });

    return zones;
}

WaveformWindow::MixerHitId WaveformWindow::HitTestMixer(
    float dipX,
    float dipY,
    const D2D1_RECT_F& cardRect) const {
    if (!PointInRect(dipX, dipY, cardRect)) {
        return MixerHitId::None;
    }
    D2D1_RECT_F volTrack{};
    D2D1_RECT_F panTrack{};
    for (const auto& z : BuildMixerHitZones(cardRect, volTrack, panTrack)) {
        if (PointInRect(dipX, dipY, z.rect)) {
            return z.id;
        }
    }
    return MixerHitId::None;
}

void WaveformWindow::UpdateMixerVolumeFromDipX(float dipX, const D2D1_RECT_F& cardRect) noexcept {
    D2D1_RECT_F volTrack{};
    D2D1_RECT_F panTrack{};
    ComputeMixerSliderTracks(cardRect, volTrack, panTrack);
    const float span = std::max(1.0f, volTrack.right - volTrack.left);
    const float norm = std::clamp((dipX - volTrack.left) / span, 0.0f, 1.0f);
    const float nextVol = (norm <= 0.005f) ? 0.0f : (norm >= 0.995f ? 1.0f : norm);
    if (std::fabs(nextVol - settings_.mixerVolume) > 1e-4f) {
        settings_.mixerVolume = nextVol;
        SyncAuditionGain();
        player_.ClearClipHold();
    }
}

void WaveformWindow::UpdateMixerPanFromDipX(float dipX, const D2D1_RECT_F& cardRect) noexcept {
    D2D1_RECT_F volTrack{};
    D2D1_RECT_F panTrack{};
    ComputeMixerSliderTracks(cardRect, volTrack, panTrack);
    const float span = std::max(1.0f, panTrack.right - panTrack.left);
    const float norm = std::clamp((dipX - panTrack.left) / span, 0.0f, 1.0f);
    const float rawPan = norm * 2.0f - 1.0f;
    // Soft center detent so returning to exact C is effortless.
    settings_.mixerPan = (std::fabs(rawPan) < 0.03f) ? 0.0f : std::clamp(rawPan, -1.0f, 1.0f);
    SyncAuditionGain();
}

void WaveformWindow::DrawMixerCard(const LayoutMetrics& layout) {
    const D2D1_RECT_F card = ComputeMixerCardRect(layout);
    const D2D1_ROUNDED_RECT cardRr = D2D1::RoundedRect(card, 6.0f, 6.0f);

    D2D1_COLOR_F cardBg = theme_.toolbarBg;
    cardBg.a = 0.97f;
    brush_->SetColor(cardBg);
    renderTarget_->FillRoundedRectangle(cardRr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(cardRr, brush_.Get(), 1.1f);

    D2D1_RECT_F volTrack{};
    D2D1_RECT_F panTrack{};
    const auto zones = BuildMixerHitZones(card, volTrack, panTrack);
    auto findZone = [&zones](MixerHitId id) -> D2D1_RECT_F {
        for (const auto& z : zones) {
            if (z.id == id) {
                return z.rect;
            }
        }
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    };

    renderTarget_->PushAxisAlignedClip(card, D2D1_ANTIALIAS_MODE_ALIASED);

    // Header label
    constexpr wchar_t kTitle[] = L"MIXER";
    brush_->SetColor(theme_.textPrimary);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    renderTarget_->DrawTextW(
        kTitle,
        static_cast<UINT32>(std::wcslen(kTitle)),
        leftBodyFormat_.Get(),
        D2D1::RectF(card.left + 10.0f, card.top + 6.0f, card.right - 64.0f, card.top + 25.0f),
        brush_.Get());

    // [RESET] mini button
    const D2D1_RECT_F resetRect = findZone(MixerHitId::Reset);
    const bool resetHovered = (hoveredMixerItem_ == MixerHitId::Reset);
    const D2D1_ROUNDED_RECT resetRr = D2D1::RoundedRect(resetRect, 3.0f, 3.0f);
    brush_->SetColor(resetHovered ? theme_.buttonHover : theme_.buttonBg);
    renderTarget_->FillRoundedRectangle(resetRr, brush_.Get());
    brush_->SetColor(resetHovered ? theme_.accent : theme_.border);
    renderTarget_->DrawRoundedRectangle(resetRr, brush_.Get(), 1.0f);
    constexpr wchar_t kResetLabel[] = L"RESET";
    brush_->SetColor(theme_.textSecondary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        kResetLabel,
        static_cast<UINT32>(std::wcslen(kResetLabel)),
        smallBtnFormat_.Get(),
        resetRect,
        brush_.Get());

    // Header divider
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(card.left + 10.0f, card.top + 29.0f),
        D2D1::Point2F(card.right - 10.0f, card.top + 29.0f),
        brush_.Get(),
        1.0f);

    // Volume slider row
    const float volNorm = std::clamp(settings_.mixerVolume, 0.0f, 1.0f);
    const float volCy = 0.5f * (volTrack.top + volTrack.bottom);
    const float volThumbX = volTrack.left + volNorm * (volTrack.right - volTrack.left);

    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    brush_->SetColor(theme_.textSecondary);
    renderTarget_->DrawTextW(
        L"VOL",
        3,
        smallBtnFormat_.Get(),
        D2D1::RectF(card.left + 10.0f, volCy - 10.0f, volTrack.left - 4.0f, volCy + 10.0f),
        brush_.Get());

    brush_->SetColor(theme_.canvasBg);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(volTrack, 2.5f, 2.5f), brush_.Get());
    brush_->SetColor(theme_.border);
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(volTrack, 2.5f, 2.5f), brush_.Get(), 1.0f);
    if (volThumbX > volTrack.left + 0.5f) {
        const D2D1_RECT_F volFill = D2D1::RectF(volTrack.left, volTrack.top, volThumbX, volTrack.bottom);
        brush_->SetColor(theme_.accent);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(volFill, 2.5f, 2.5f), brush_.Get());
    }
    const bool volActive = (hoveredMixerItem_ == MixerHitId::VolumeSlider) ||
                           (pointerMode_ == PointerMode::DraggingMixerVolume);
    brush_->SetColor(volActive ? theme_.accent : theme_.textPrimary);
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(volThumbX, volCy), volActive ? 6.0f : 5.0f, volActive ? 6.0f : 5.0f), brush_.Get());
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(volThumbX, volCy), volActive ? 6.0f : 5.0f, volActive ? 6.0f : 5.0f), brush_.Get(), 1.0f);

    const std::wstring volStr = FormatMixerVolumeDb(volNorm);
    brush_->SetColor(volNorm <= 0.001f ? theme_.clipWarning : theme_.textPrimary);
    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    renderTarget_->DrawTextW(
        volStr.c_str(),
        static_cast<UINT32>(volStr.size()),
        monoTextFormat_.Get(),
        D2D1::RectF(volTrack.right + 4.0f, volCy - 10.0f, card.right - 10.0f, volCy + 10.0f),
        brush_.Get());

    // Pan slider row
    const float panVal = std::clamp(settings_.mixerPan, -1.0f, 1.0f);
    const float panNorm = 0.5f * (panVal + 1.0f);
    const float panCy = 0.5f * (panTrack.top + panTrack.bottom);
    const float panMidX = 0.5f * (panTrack.left + panTrack.right);
    const float panThumbX = panTrack.left + panNorm * (panTrack.right - panTrack.left);

    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    brush_->SetColor(theme_.textSecondary);
    renderTarget_->DrawTextW(
        L"PAN",
        3,
        smallBtnFormat_.Get(),
        D2D1::RectF(card.left + 10.0f, panCy - 10.0f, panTrack.left - 4.0f, panCy + 10.0f),
        brush_.Get());

    brush_->SetColor(theme_.canvasBg);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(panTrack, 2.5f, 2.5f), brush_.Get());
    brush_->SetColor(theme_.border);
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(panTrack, 2.5f, 2.5f), brush_.Get(), 1.0f);

    // Center detent tick
    brush_->SetColor(theme_.textSecondary);
    renderTarget_->DrawLine(
        D2D1::Point2F(panMidX, panTrack.top - 3.0f),
        D2D1::Point2F(panMidX, panTrack.bottom + 3.0f),
        brush_.Get(),
        1.0f);

    if (std::fabs(panThumbX - panMidX) > 0.5f) {
        const D2D1_RECT_F panFill = D2D1::RectF(
            std::min(panMidX, panThumbX),
            panTrack.top,
            std::max(panMidX, panThumbX),
            panTrack.bottom);
        brush_->SetColor(theme_.accent);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(panFill, 2.0f, 2.0f), brush_.Get());
    }
    const bool panActive = (hoveredMixerItem_ == MixerHitId::PanSlider) ||
                           (pointerMode_ == PointerMode::DraggingMixerPan);
    brush_->SetColor(panActive ? theme_.accent : theme_.textPrimary);
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(panThumbX, panCy), panActive ? 6.0f : 5.0f, panActive ? 6.0f : 5.0f), brush_.Get());
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(panThumbX, panCy), panActive ? 6.0f : 5.0f, panActive ? 6.0f : 5.0f), brush_.Get(), 1.0f);

    const std::wstring panStr = FormatMixerPan(panVal);
    brush_->SetColor(theme_.textPrimary);
    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    renderTarget_->DrawTextW(
        panStr.c_str(),
        static_cast<UINT32>(panStr.size()),
        monoTextFormat_.Get(),
        D2D1::RectF(panTrack.right + 4.0f, panCy - 10.0f, card.right - 10.0f, panCy + 10.0f),
        brush_.Get());

    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::OpenGainPopover() {
    if (loadState_ != LoadState::Ready || !audioBuffer_) {
        return;
    }
    settingsOpen_ = false;
    hoveredSettingsItem_ = SettingsHitId::None;
    openOverflowMenu_ = OverflowMenuKind::None;
    hoveredOverflowItem_ = ButtonId::None;
    HideTooltip();
    gainPreviewDb_ = 0.0f;
    hoveredGainItem_ = GainHitId::None;
    gainPopupOpen_ = true;
    SyncAuditionGain();
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::CloseGainPopover(bool restoreAudition) noexcept {
    const bool wasOpen = gainPopupOpen_;
    const float prevDb = gainPreviewDb_;
    gainPopupOpen_ = false;
    gainPreviewDb_ = 0.0f;
    hoveredGainItem_ = GainHitId::None;
    if (pointerMode_ == PointerMode::DraggingGainSlider) {
        pointerMode_ = PointerMode::None;
        if (hwnd_ != nullptr && ::GetCapture() == hwnd_) {
            ::ReleaseCapture();
        }
    }
    if (wasOpen && restoreAudition) {
        SyncAuditionGain();
        if (std::fabs(prevDb) > 1e-4f) {
            player_.ClearClipHold();
        }
    }
    if (wasOpen && hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::ApplyGainPopover() {
    if (!gainPopupOpen_ || loadState_ != LoadState::Ready || !audioBuffer_) {
        CloseGainPopover(true);
        return;
    }
    const float db = std::clamp(gainPreviewDb_, -24.0f, 24.0f);
    if (std::fabs(db) < 0.05f) {
        CloseGainPopover(true);
        ShowToast(L"Gain unchanged (0.0 dB)", false);
        return;
    }
    const uint64_t selA = HasSelection() ? selStartFrame_ : 0;
    const uint64_t selB = HasSelection() ? selEndFrame_ : 0;
    const auto buf = audioBuffer_;
    CloseGainPopover(false);
    ApplyDspResult(ableton_core::DspApplyGain(*buf, db, selA, selB), false);
}

D2D1_RECT_F WaveformWindow::ComputeGainPopoverRect(const LayoutMetrics& layout) const noexcept {
    constexpr float kIdealW = 286.0f;
    constexpr float kPopH = 104.0f;
    const float clientW = std::max(1.0f, layout.clientRect.right);
    const float popW = std::min(kIdealW, std::max(160.0f, clientW - 16.0f));

    float left = layout.dspBarRect.left + 8.0f;
    if (layout.dspGainBtnRect.right > layout.dspGainBtnRect.left) {
        left = layout.dspGainBtnRect.left;
    } else if (layout.row2OverflowBtnRect.right > layout.row2OverflowBtnRect.left) {
        left = layout.row2OverflowBtnRect.right - popW;
    }
    left = std::clamp(left, 8.0f, std::max(8.0f, clientW - 8.0f - popW));

    const float top = layout.dspBarRect.bottom + 3.0f;
    const float maxBottom = std::max(top + 60.0f, layout.bottomBarRect.top - 4.0f);
    return D2D1::RectF(left, top, left + popW, std::min(top + kPopH, maxBottom));
}

std::vector<WaveformWindow::GainHitZone> WaveformWindow::BuildGainHitZones(
    const D2D1_RECT_F& pop,
    D2D1_RECT_F& outSliderTrack) const {
    ComputeGainSliderTrack(pop, outSliderTrack);
    std::vector<GainHitZone> zones;
    zones.reserve(6);

    zones.push_back({
        GainHitId::Slider,
        D2D1::RectF(outSliderTrack.left - 6.0f, outSliderTrack.top - 9.0f, outSliderTrack.right + 6.0f, outSliderTrack.bottom + 9.0f)
    });

    const float btnTop = pop.top + 70.0f;
    const float btnBot = std::min(pop.bottom - 8.0f, btnTop + 22.0f);
    const float pad = 10.0f;
    const float gap = 4.0f;
    const float innerW = std::max(120.0f, (pop.right - pop.left) - pad * 2.0f);
    const float scale = std::min(1.0f, innerW / 246.0f);
    const float stepW = 36.0f * scale;
    const float resetW = 36.0f * scale;
    const float cancelW = 52.0f * scale;
    const float applyW = 54.0f * scale;

    float lx = pop.left + pad;
    zones.push_back({GainHitId::StepDown, D2D1::RectF(lx, btnTop, lx + stepW, btnBot)});
    lx += stepW + gap;
    zones.push_back({GainHitId::StepUp, D2D1::RectF(lx, btnTop, lx + stepW, btnBot)});
    lx += stepW + gap;
    zones.push_back({GainHitId::Reset, D2D1::RectF(lx, btnTop, lx + resetW, btnBot)});

    float rx = pop.right - pad;
    zones.push_back({GainHitId::Apply, D2D1::RectF(rx - applyW, btnTop, rx, btnBot)});
    rx -= applyW + gap;
    zones.push_back({GainHitId::Cancel, D2D1::RectF(rx - cancelW, btnTop, rx, btnBot)});

    return zones;
}

WaveformWindow::GainHitId WaveformWindow::HitTestGain(float dipX, float dipY, const D2D1_RECT_F& popRect) const {
    D2D1_RECT_F sliderTrack{};
    for (const auto& z : BuildGainHitZones(popRect, sliderTrack)) {
        if (PointInRect(dipX, dipY, z.rect)) {
            return z.id;
        }
    }
    return GainHitId::None;
}

void WaveformWindow::UpdateGainDbFromDipX(float dipX, const D2D1_RECT_F& popRect) noexcept {
    D2D1_RECT_F track{};
    ComputeGainSliderTrack(popRect, track);
    const float span = std::max(1.0f, track.right - track.left);
    const float norm = std::clamp((dipX - track.left) / span, 0.0f, 1.0f);
    const float rawDb = (norm * 2.0f - 1.0f) * 24.0f;
    // Soft detent around 0 dB for clean reset.
    const float nextDb = (std::fabs(rawDb) < 0.25f) ? 0.0f : std::clamp(rawDb, -24.0f, 24.0f);
    if (std::fabs(nextDb - gainPreviewDb_) > 1e-4f) {
        gainPreviewDb_ = nextDb;
        SyncAuditionGain();
        player_.ClearClipHold();
    }
}

void WaveformWindow::DrawGainPopover(const LayoutMetrics& layout) {
    if (!gainPopupOpen_ || loadState_ != LoadState::Ready || !audioBuffer_) {
        return;
    }

    const D2D1_RECT_F pop = ComputeGainPopoverRect(layout);
    const D2D1_ROUNDED_RECT popRr = D2D1::RoundedRect(pop, 6.0f, 6.0f);

    D2D1_COLOR_F bg = theme_.toolbarBg;
    bg.a = 0.97f;
    brush_->SetColor(bg);
    renderTarget_->FillRoundedRectangle(popRr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(popRr, brush_.Get(), 1.15f);

    D2D1_RECT_F sliderTrack{};
    const auto zones = BuildGainHitZones(pop, sliderTrack);
    auto findZone = [&zones](GainHitId id) -> D2D1_RECT_F {
        for (const auto& z : zones) {
            if (z.id == id) {
                return z.rect;
            }
        }
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    };

    renderTarget_->PushAxisAlignedClip(pop, D2D1_ANTIALIAS_MODE_ALIASED);

    // Header: GAIN title + projected Peak/True-Peak readout
    const wchar_t* title = HasSelection() ? L"GAIN (SEL)" : L"GAIN";
    brush_->SetColor(theme_.textPrimary);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    renderTarget_->DrawTextW(
        title,
        static_cast<UINT32>(std::wcslen(title)),
        leftBodyFormat_.Get(),
        D2D1::RectF(pop.left + 12.0f, pop.top + 6.0f, pop.left + 96.0f, pop.top + 25.0f),
        brush_.Get());

    const double projectedPeakDb = std::isfinite(audioBuffer_->peakDbfs)
        ? (static_cast<double>(audioBuffer_->peakDbfs) + static_cast<double>(gainPreviewDb_))
        : -120.0;
    const double projectedTpDb = std::isfinite(loudnessStats_.truePeakDbtp)
        ? (loudnessStats_.truePeakDbtp + static_cast<double>(gainPreviewDb_))
        : -120.0;
    const bool willClip = (projectedPeakDb >= -0.01) || (projectedTpDb >= 0.0);
    const std::wstring peakStr = std::isfinite(audioBuffer_->peakDbfs)
        ? std::format(L"Peak {:+.1f} dB{}", projectedPeakDb, willClip ? L"  CLIP" : L"")
        : L"Peak -∞ dB";

    brush_->SetColor(willClip ? theme_.clipWarning : theme_.textSecondary);
    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    renderTarget_->DrawTextW(
        peakStr.c_str(),
        static_cast<UINT32>(peakStr.size()),
        monoTextFormat_.Get(),
        D2D1::RectF(pop.left + 92.0f, pop.top + 6.0f, pop.right - 12.0f, pop.top + 25.0f),
        brush_.Get());

    // Slider track + center 0 dB tick + active fill + thumb
    const float trackCy = 0.5f * (sliderTrack.top + sliderTrack.bottom);
    const float midX = 0.5f * (sliderTrack.left + sliderTrack.right);
    const float norm = std::clamp((gainPreviewDb_ / 24.0f + 1.0f) * 0.5f, 0.0f, 1.0f);
    const float thumbX = sliderTrack.left + norm * (sliderTrack.right - sliderTrack.left);

    brush_->SetColor(theme_.canvasBg);
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sliderTrack, 2.5f, 2.5f), brush_.Get());
    brush_->SetColor(theme_.border);
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(sliderTrack, 2.5f, 2.5f), brush_.Get(), 1.0f);

    brush_->SetColor(theme_.textSecondary);
    renderTarget_->DrawLine(
        D2D1::Point2F(midX, sliderTrack.top - 4.0f),
        D2D1::Point2F(midX, sliderTrack.bottom + 4.0f),
        brush_.Get(),
        1.0f);

    if (std::fabs(thumbX - midX) > 0.5f) {
        const D2D1_RECT_F fillR = D2D1::RectF(
            std::min(midX, thumbX),
            sliderTrack.top,
            std::max(midX, thumbX),
            sliderTrack.bottom);
        brush_->SetColor(willClip ? theme_.clipWarning : theme_.accent);
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fillR, 2.0f, 2.0f), brush_.Get());
    }

    const bool sliderActive = (hoveredGainItem_ == GainHitId::Slider) ||
                              (pointerMode_ == PointerMode::DraggingGainSlider);
    const float thumbR = sliderActive ? 6.0f : 5.0f;
    brush_->SetColor(willClip ? theme_.clipWarning : (sliderActive ? theme_.accent : theme_.textPrimary));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, trackCy), thumbR, thumbR), brush_.Get());
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, trackCy), thumbR, thumbR), brush_.Get(), 1.0f);

    const std::wstring dbStr = (std::fabs(gainPreviewDb_) < 0.05f)
        ? L"0.0 dB"
        : std::format(L"{:+.1f} dB", gainPreviewDb_);
    brush_->SetColor(theme_.textPrimary);
    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    renderTarget_->DrawTextW(
        dbStr.c_str(),
        static_cast<UINT32>(dbStr.size()),
        monoTextFormat_.Get(),
        D2D1::RectF(sliderTrack.right + 4.0f, trackCy - 10.0f, pop.right - 10.0f, trackCy + 10.0f),
        brush_.Get());

    auto drawMiniBtn = [&](GainHitId id, const wchar_t* lbl, bool primary) {
        const D2D1_RECT_F r = findZone(id);
        const bool hovered = (hoveredGainItem_ == id);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, 3.5f, 3.5f);
        if (primary) {
            brush_->SetColor(hovered ? theme_.accent : theme_.buttonActive);
        } else {
            brush_->SetColor(hovered ? theme_.buttonHover : theme_.buttonBg);
        }
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());
        if (!primary) {
            brush_->SetColor(hovered ? theme_.accent : theme_.border);
            renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
        }
        brush_->SetColor(primary ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(lbl, static_cast<UINT32>(std::wcslen(lbl)), smallBtnFormat_.Get(), r, brush_.Get());
    };

    drawMiniBtn(GainHitId::StepDown, L"-0.5", false);
    drawMiniBtn(GainHitId::StepUp,   L"+0.5", false);
    drawMiniBtn(GainHitId::Reset,    L"0 dB", false);
    drawMiniBtn(GainHitId::Cancel,   L"Cancel", false);
    drawMiniBtn(GainHitId::Apply,    L"Apply", true);

    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawCenterMessage(const D2D1_RECT_F& rect, std::wstring_view text, bool isError) {
    brush_->SetColor(isError ? theme_.clipWarning : theme_.textSecondary);
    renderTarget_->DrawTextW(
        text.data(),
        static_cast<UINT32>(text.size()),
        centerTextFormat_.Get(),
        rect,
        brush_.Get());
}

void WaveformWindow::DrawAlsXRayView() {
    RECT rc{};
    if (hwnd_ != nullptr) {
        ::GetClientRect(hwnd_, &rc);
    }
    const float w = std::max(1.0f, PxToDip(rc.right - rc.left));
    const float h = std::max(1.0f, PxToDip(rc.bottom - rc.top));
    const float pad = 14.0f;
    const float innerW = std::max(100.0f, w - pad * 2.0f);

    const auto& info = *alsInfo_;

    // Header bar
    const float headerH = 54.0f;
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, 0.0f, w, headerH), brush_.Get());
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, headerH - 0.5f), D2D1::Point2F(w, headerH - 0.5f), brush_.Get(), 1.0f);

    const auto headerBtns = ComputeAlsHeaderButtons(w);
    const float textRightLimit = headerBtns.empty() ? (w - pad) : (headerBtns.back().rect.left - 10.0f);

    brush_->SetColor(theme_.textPrimary);
    renderTarget_->DrawTextW(
        info.fileName.c_str(),
        static_cast<UINT32>(info.fileName.size()),
        headingTextFormat_.Get(),
        D2D1::RectF(pad, 10.0f, std::max(pad + 40.0f, textRightLimit), 34.0f),
        brush_.Get());

    const std::wstring verLine = info.liveVersion.empty() ? L"Ableton Live Set (.als)" : info.liveVersion;
    brush_->SetColor(theme_.accent);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    renderTarget_->DrawTextW(
        verLine.c_str(),
        static_cast<UINT32>(verLine.size()),
        leftBodyFormat_.Get(),
        D2D1::RectF(pad, 31.0f, std::max(pad + 40.0f, textRightLimit), 50.0f),
        brush_.Get());

    for (const auto& btn : headerBtns) {
        DrawButton(btn);
    }

    // Scrollable body
    const D2D1_RECT_F bodyClip = D2D1::RectF(0.0f, headerH, w, h);
    renderTarget_->PushAxisAlignedClip(bodyClip, D2D1_ANTIALIAS_MODE_ALIASED);

    float y = headerH + 12.0f - alsScrollDip_;

    // Summary stat cards (BPM, Key/Scale, Tracks, Samples)
    const std::wstring bpmVal = (info.tempoBpm > 0.0) ? std::format(L"{:.1f}", info.tempoBpm) : L"--";
    std::wstring keyVal = info.rootKey;
    if (!keyVal.empty() && !info.scaleName.empty()) {
        keyVal += L" " + info.scaleName;
    } else if (keyVal.empty()) {
        keyVal = L"--";
    }
    const std::wstring tracksVal = std::format(
        L"{}M / {}A / {}G / {}R",
        info.midiTrackCount, info.audioTrackCount, info.groupTrackCount, info.returnTrackCount);
    const std::wstring samplesVal = info.missingSamples.empty()
        ? std::format(L"{} OK", info.totalSampleRefs)
        : std::format(L"{} missing / {}", info.missingSamples.size(), info.totalSampleRefs);

    struct StatCard {
        std::wstring label;
        std::wstring value;
        bool warn;
    };
    const StatCard cards[] = {
        {L"TEMPO (BPM)", bpmVal, false},
        {L"ROOT SCALE", keyVal, false},
        {L"TRACKS", tracksVal, false},
        {L"SAMPLES", samplesVal, !info.missingSamples.empty()}
    };

    const float gap = 8.0f;
    const float cardW = std::max(80.0f, (innerW - gap * 3.0f) / 4.0f);
    const float cardH = 48.0f;

    for (size_t i = 0; i < 4; ++i) {
        const float cx = pad + static_cast<float>(i) * (cardW + gap);
        const D2D1_RECT_F cardRect = D2D1::RectF(cx, y, cx + cardW, y + cardH);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(cardRect, 5.0f, 5.0f);
        brush_->SetColor(theme_.canvasBg);
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());
        brush_->SetColor(cards[i].warn ? theme_.clipWarning : theme_.border);
        renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

        brush_->SetColor(theme_.textSecondary);
        renderTarget_->DrawTextW(
            cards[i].label.c_str(),
            static_cast<UINT32>(cards[i].label.size()),
            smallBtnFormat_.Get(),
            D2D1::RectF(cx + 6.0f, y + 6.0f, cx + cardW - 6.0f, y + 20.0f),
            brush_.Get());

        brush_->SetColor(cards[i].warn ? theme_.clipWarning : theme_.textPrimary);
        uiTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            cards[i].value.c_str(),
            static_cast<UINT32>(cards[i].value.size()),
            uiTextFormat_.Get(),
            D2D1::RectF(cx + 6.0f, y + 20.0f, cx + cardW - 6.0f, y + 42.0f),
            brush_.Get());
    }
    y += cardH + 16.0f;

    // Third-party VST2 / VST3 / AU plugins section
    const std::wstring pluginHdr = std::format(L"THIRD-PARTY PLUGINS ({})", info.plugins.size());
    brush_->SetColor(theme_.textSecondary);
    renderTarget_->DrawTextW(
        pluginHdr.c_str(),
        static_cast<UINT32>(pluginHdr.size()),
        leftBodyFormat_.Get(),
        D2D1::RectF(pad, y, w - pad, y + 18.0f),
        brush_.Get());
    y += 22.0f;

    if (info.plugins.empty()) {
        brush_->SetColor(theme_.textDisabled);
        constexpr wchar_t kNoPlugins[] = L"None detected (stock Ableton Live devices only)";
        renderTarget_->DrawTextW(
            kNoPlugins,
            static_cast<UINT32>(std::wcslen(kNoPlugins)),
            leftBodyFormat_.Get(),
            D2D1::RectF(pad, y, w - pad, y + 20.0f),
            brush_.Get());
        y += 24.0f;
    } else {
        float px = pad;
        const float pillH = 22.0f;
        const float pillGap = 6.0f;
        for (const auto& plug : info.plugins) {
            const std::wstring chipText = std::format(L"[{}] {}", plug.format, plug.name);
            const float chipW = std::min(innerW, std::max(72.0f, static_cast<float>(chipText.size()) * 6.8f + 18.0f));
            if (px > pad && px + chipW > w - pad) {
                px = pad;
                y += pillH + pillGap;
            }
            const D2D1_RECT_F chipRect = D2D1::RectF(px, y, px + chipW, y + pillH);
            const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(chipRect, 4.0f, 4.0f);
            brush_->SetColor(theme_.buttonBg);
            renderTarget_->FillRoundedRectangle(rr, brush_.Get());
            brush_->SetColor(theme_.border);
            renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

            brush_->SetColor(theme_.textPrimary);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(
                chipText.c_str(),
                static_cast<UINT32>(chipText.size()),
                smallBtnFormat_.Get(),
                chipRect,
                brush_.Get());

            px += chipW + pillGap;
        }
        y += pillH + 18.0f;
    }

    // Missing samples section (if any)
    if (!info.missingSamples.empty()) {
        const std::wstring missHdr = std::format(L"MISSING SAMPLES ({})", info.missingSamples.size());
        brush_->SetColor(theme_.clipWarning);
        renderTarget_->DrawTextW(
            missHdr.c_str(),
            static_cast<UINT32>(missHdr.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(pad, y, w - pad, y + 18.0f),
            brush_.Get());
        y += 22.0f;

        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        for (const auto& miss : info.missingSamples) {
            brush_->SetColor(theme_.textPrimary);
            renderTarget_->DrawTextW(
                miss.c_str(),
                static_cast<UINT32>(miss.size()),
                monoTextFormat_.Get(),
                D2D1::RectF(pad + 6.0f, y, w - pad, y + 18.0f),
                brush_.Get());
            y += 18.0f;
        }
        y += 12.0f;
    }

    renderTarget_->PopAxisAlignedClip();

    const float totalContentH = (y + alsScrollDip_) - headerH;
    const float visibleH = std::max(1.0f, h - headerH);
    alsMaxScrollDip_ = std::max(0.0f, totalContentH - visibleH + 12.0f);
    alsScrollDip_ = std::clamp(alsScrollDip_, 0.0f, alsMaxScrollDip_);
}

D2D1_RECT_F WaveformWindow::ComputeSettingsPopoverRect(const LayoutMetrics& layout) const noexcept {
    constexpr float kPopW = 344.0f;
    const float colorPopH = (settings_.waveformStyle == 2) ? 413.0f : 363.0f;
    const float kPopH = (settingsTab_ == SettingsTab::General)
        ? 338.0f
        : (settingsTab_ == SettingsTab::ColorsAndDsp
            ? colorPopH
            : (settingsTab_ == SettingsTab::Split ? 242.0f : 282.0f));
    const float w = layout.clientRect.right;
    const float right = std::max(std::min(kPopW, w - 8.0f) + 8.0f, w - 8.0f);
    const float left = std::max(8.0f, right - std::min(kPopW, std::max(240.0f, w - 16.0f)));
    const float top = layout.transportBarRect.bottom + 2.0f;
    const float maxBottom = std::max(top + 100.0f, layout.clientRect.bottom - 6.0f);
    return D2D1::RectF(left, top, right, std::min(top + kPopH, maxBottom));
}

std::vector<WaveformWindow::SettingsHitZone> WaveformWindow::BuildSettingsHitZones(const D2D1_RECT_F& pop) const {
    std::vector<SettingsHitZone> zones;
    const float tabTop = pop.top + 6.0f;
    const float tabBot = tabTop + 22.0f;
    const float innerW = (pop.right - pop.left) - 12.0f;
    const float tabGap = 4.0f;
    const float availTabsW = std::max(120.0f, innerW - tabGap * 3.0f);
    const float wGen   = availTabsW * 0.24f;
    const float wDsp   = availTabsW * 0.34f;
    const float wSplit = availTabsW * 0.19f;
    const float t0 = pop.left + 6.0f;
    const float t1 = t0 + wGen + tabGap;
    const float t2 = t1 + wDsp + tabGap;
    const float t3 = t2 + wSplit + tabGap;
    zones.push_back({SettingsHitId::TabGeneral, D2D1::RectF(t0, tabTop, t0 + wGen, tabBot)});
    zones.push_back({SettingsHitId::TabColors,  D2D1::RectF(t1, tabTop, t1 + wDsp, tabBot)});
    zones.push_back({SettingsHitId::TabSplit,   D2D1::RectF(t2, tabTop, t2 + wSplit, tabBot)});
    zones.push_back({SettingsHitId::TabAbout,   D2D1::RectF(t3, tabTop, pop.right - 6.0f, tabBot)});

    float y = tabBot + 6.0f;

    if (settingsTab_ == SettingsTab::General) {
        const SettingsHitId ids[] = {
            SettingsHitId::ToggleTooltips,
            SettingsHitId::ToggleShortcutHints,
            SettingsHitId::ToggleAutoPlay,
            SettingsHitId::ToggleFollowPlayhead,
            SettingsHitId::ToggleDefaultSnap,
            SettingsHitId::ToggleDragFades,
            SettingsHitId::ToggleLoudnessMatch,
            SettingsHitId::ToggleAutoSaveTags,
            SettingsHitId::CycleThemeMode
        };
        for (SettingsHitId id : ids) {
            zones.push_back({id, D2D1::RectF(pop.left + 6.0f, y, pop.right - 6.0f, y + 22.0f)});
            y += 24.0f;
        }
        y += 2.0f;

        // Marker min loop length row: [-] [+] on the right
        zones.push_back({SettingsHitId::MarkerMinLoopInc, D2D1::RectF(pop.right - 34.0f, y + 1.0f, pop.right - 8.0f, y + 21.0f)});
        zones.push_back({SettingsHitId::MarkerMinLoopDec, D2D1::RectF(pop.right - 64.0f, y + 1.0f, pop.right - 38.0f, y + 21.0f)});
        y += 26.0f;

        // Info text size row: [-] [+] on the right
        zones.push_back({SettingsHitId::InfoFontInc, D2D1::RectF(pop.right - 34.0f, y + 1.0f, pop.right - 8.0f, y + 21.0f)});
        zones.push_back({SettingsHitId::InfoFontDec, D2D1::RectF(pop.right - 64.0f, y + 1.0f, pop.right - 38.0f, y + 21.0f)});
        y += 26.0f;

        // UI Zoom row: [-] [+] [100%] on the right
        zones.push_back({SettingsHitId::UiScaleReset, D2D1::RectF(pop.right - 44.0f, y + 1.0f, pop.right - 8.0f, y + 21.0f)});
        zones.push_back({SettingsHitId::UiScaleInc,   D2D1::RectF(pop.right - 74.0f, y + 1.0f, pop.right - 48.0f, y + 21.0f)});
        zones.push_back({SettingsHitId::UiScaleDec,   D2D1::RectF(pop.right - 104.0f, y + 1.0f, pop.right - 78.0f, y + 21.0f)});
    } else if (settingsTab_ == SettingsTab::ColorsAndDsp) {
        const SettingsHitId dspIds[] = {
            SettingsHitId::CycleNormTarget,
            SettingsHitId::CycleStripThresh,
            SettingsHitId::CycleStripPad,
            SettingsHitId::CycleFadeMs
        };
        for (SettingsHitId id : dspIds) {
            zones.push_back({id, D2D1::RectF(pop.left + 6.0f, y, pop.right - 6.0f, y + 22.0f)});
            y += 24.0f;
        }

        // View mode row: View  [Wave] [Overlay] [Spec]
        {
            const float viewPillH = 20.0f;
            const float viewPillTop = y + 1.0f;
            const float viewGap = 4.0f;
            const float viewW = std::max(54.0f, ((pop.right - 8.0f) - (pop.left + 72.0f) - viewGap * 2.0f) / 3.0f);
            float vx = pop.left + 72.0f;
            zones.push_back({SettingsHitId::ViewModeWave,    D2D1::RectF(vx, viewPillTop, vx + viewW, viewPillTop + viewPillH)});
            vx += viewW + viewGap;
            zones.push_back({SettingsHitId::ViewModeOverlay, D2D1::RectF(vx, viewPillTop, vx + viewW, viewPillTop + viewPillH)});
            vx += viewW + viewGap;
            zones.push_back({SettingsHitId::ViewModeSpec,    D2D1::RectF(vx, viewPillTop, pop.right - 8.0f, viewPillTop + viewPillH)});
            y += 24.0f;
        }

        // Waveform style row: Style  [Filled] [Outline] [Both]
        const float stylePillH = 20.0f;
        const float stylePillTop = y + 1.0f;
        const float styleGap = 4.0f;
        const float styleW = std::max(54.0f, ((pop.right - 8.0f) - (pop.left + 72.0f) - styleGap * 2.0f) / 3.0f);
        float px = pop.left + 72.0f;
        zones.push_back({SettingsHitId::WaveStyleFilled,  D2D1::RectF(px, stylePillTop, px + styleW, stylePillTop + stylePillH)});
        px += styleW + styleGap;
        zones.push_back({SettingsHitId::WaveStyleOutline, D2D1::RectF(px, stylePillTop, px + styleW, stylePillTop + stylePillH)});
        px += styleW + styleGap;
        zones.push_back({SettingsHitId::WaveStyleBoth,    D2D1::RectF(px, stylePillTop, pop.right - 8.0f, stylePillTop + stylePillH)});
        y += 24.0f;

        // Visibility checkboxes side by side: [✓] Show Peak   [✓] Show RMS
        const float halfW = ((pop.right - pop.left) - 16.0f) * 0.5f;
        zones.push_back({SettingsHitId::ToggleShowWavePeak, D2D1::RectF(pop.left + 6.0f, y, pop.left + 6.0f + halfW, y + 22.0f)});
        zones.push_back({SettingsHitId::ToggleShowWaveRms,  D2D1::RectF(pop.left + 10.0f + halfW, y, pop.right - 6.0f, y + 22.0f)});
        y += 26.0f;

        // Mode-aware single clickable current-color rectangle per row:
        // Both: Peak Line, Peak Fill, RMS Line, RMS Fill
        // Filled: Peak Fill, RMS Fill | Outline: Peak Line, RMS Line
        constexpr float kSwatchW = 68.0f;
        const float swatchLeft = pop.right - 8.0f - kSwatchW;
        auto pushColorRowZone = [&](SettingsHitId pickId) {
            zones.push_back({pickId, D2D1::RectF(swatchLeft, y + 2.0f, pop.right - 8.0f, y + 20.0f)});
            y += 25.0f;
        };

        const int style = std::clamp(settings_.waveformStyle, 0, 2);
        if (style == 1 || style == 2) {
            pushColorRowZone(SettingsHitId::PickPeakOutlineColor);
        }
        if (style == 0 || style == 2) {
            pushColorRowZone(SettingsHitId::PickPrimaryColor);
        }
        if (style == 1 || style == 2) {
            pushColorRowZone(SettingsHitId::PickRmsOutlineColor);
        }
        if (style == 0 || style == 2) {
            pushColorRowZone(SettingsHitId::PickSecondaryColor);
        }
        pushColorRowZone(SettingsHitId::PickPlayheadColor);
        pushColorRowZone(SettingsHitId::PickSelectionEdgeColor);
        pushColorRowZone(SettingsHitId::PickSelectionFillColor);

        // Reset colors button
        y += 2.0f;
        zones.push_back({SettingsHitId::ResetColors, D2D1::RectF(pop.left + 8.0f, y, pop.right - 8.0f, y + 22.0f)});
    } else if (settingsTab_ == SettingsTab::Split) {
        zones.push_back({SettingsHitId::ToggleConfirmSliceSave, D2D1::RectF(pop.left + 6.0f, y, pop.right - 6.0f, y + 22.0f)});
    } else {
        // About tab link & update buttons (aligned with DrawSettingsPopover)
        const float midX = 0.5f * (pop.left + pop.right);
        const float linkTop = pop.top + 161.0f;
        const float linkBot = linkTop + 24.0f;
        zones.push_back({SettingsHitId::AboutOpenGitHub,    D2D1::RectF(pop.left + 10.0f, linkTop, midX - 3.0f, linkBot)});
        zones.push_back({SettingsHitId::AboutOpenUsePolicy, D2D1::RectF(midX + 3.0f, linkTop, pop.right - 10.0f, linkBot)});

        const float divY = linkBot + 9.0f;
        if (updateAvailable_) {
            const float dlTop = divY + 28.0f;
            zones.push_back({SettingsHitId::AboutDownloadUpdate, D2D1::RectF(pop.left + 10.0f, dlTop, pop.right - 10.0f, dlTop + 24.0f)});
            const float chkTop = dlTop + 29.0f;
            zones.push_back({SettingsHitId::AboutCheckUpdate,    D2D1::RectF(pop.left + 10.0f, chkTop, pop.right - 10.0f, chkTop + 22.0f)});
        } else {
            const float chkTop = divY + 31.0f;
            zones.push_back({SettingsHitId::AboutCheckUpdate,    D2D1::RectF(pop.left + 10.0f, chkTop, pop.right - 10.0f, chkTop + 24.0f)});
        }
    }
    return zones;
}

WaveformWindow::SettingsHitId WaveformWindow::HitTestSettings(
    float dipX,
    float dipY,
    const D2D1_RECT_F& popRect) const {
    if (!PointInRect(dipX, dipY, popRect)) {
        return SettingsHitId::None;
    }
    for (const auto& z : BuildSettingsHitZones(popRect)) {
        if (PointInRect(dipX, dipY, z.rect)) {
            return z.id;
        }
    }
    return SettingsHitId::None;
}

std::wstring WaveformWindow::GetTooltipTextForButton(ButtonId id) const {
    auto tip = [this](std::wstring_view desc, std::wstring_view shortcut = {}) -> std::wstring {
        if (settings_.showShortcutHints && !shortcut.empty()) {
            return std::wstring(desc) + L" (" + std::wstring(shortcut) + L")";
        }
        return std::wstring(desc);
    };

    switch (id) {
        case ButtonId::Play:
            return tip(L"Play / Pause WASAPI audition", L"Space");
        case ButtonId::Loop:
            return tip(L"Loop playback or selected region", L"L");
        case ButtonId::AutoPlay:
            return tip(L"Autoplay audio sample when selected", L"A");
        case ButtonId::Follow:
            if (settings_.followPlayhead && followPausedByUser_ && player_.IsPlaying()) {
                return tip(L"Follow playhead paused (manual scroll) — click to resume", L"F");
            }
            return tip(L"Follow playhead when zoomed in (snap left -> center scroll)", L"F");
        case ButtonId::Snap:
            return tip(L"Snap selection to non-silent audio bounds & zero crossings", L"Z");
        case ButtonId::PitchBadge:
            return L"Varispeed pitch: L-click +1st, R-click -1st, Shift+click reset, Wheel ±1st";
        case ButtonId::LoudnessMatch:
            return L"Toggle loudness-matched audition (-14 LUFS target, peak-safe)";
        case ButtonId::ClipBadge:
            return (player_.HasOutputClipped() || player_.IsLiveClipping())
                ? L"Live output clipped (>= 0 dBFS) — click to reset"
                : L"Live clip indicator — lights red during playback if output clips (>= 0 dBFS)";
        case ButtonId::DragToLive:
            return tip(L"Hold & drag to Ableton Live 12 or any folder", L"or Alt+Drag selection");
        case ButtonId::DspTrim:
            return L"Crop waveform to highlighted selection";
        case ButtonId::DspStrip:
            return std::format(
                L"Strip silence ({:.0f} dBFS, {:.0f} ms pad)",
                settings_.stripSilenceThresholdDbfs,
                settings_.stripSilencePadMs);
        case ButtonId::DspGain:
            return L"Adjust sample gain (real-time preview while playing, Apply to commit)";
        case ButtonId::DspNormalize:
            return std::format(
                L"Normalize peak to {:+.1f} dBFS{}",
                settings_.normalizeTargetDbfs,
                settings_.showShortcutHints ? L" (Shift/R-click = -3 dB)" : L"");
        case ButtonId::DspDcOffset:
            return L"Remove per-channel DC offset";
        case ButtonId::DspSplitLR:
            return L"Export stereo audio as dual-mono _L.wav & _R.wav";
        case ButtonId::DspMono:
            return L"Sum stereo / multi-channel audio down to mono";
        case ButtonId::DspReverse:
            return L"Reverse selection (or full file)";
        case ButtonId::DspMicroFade:
            return std::format(L"Apply {:.1f} ms raised-cosine micro-fades", settings_.defaultFadeMs);
        case ButtonId::MarkerAdd:
            return tip(L"Add marker at playhead — drag flag to move, dbl-click to rename", L"M");
        case ButtonId::MarkerDel:
            return tip(L"Delete selected marker", L"Del or R-click flag");
        case ButtonId::MarkerSplit:
            return L"Hold & drag: Ableton / Folder (Drum Rack pads sequentially) | L-click: Save to source | R-click: Save As";
        case ButtonId::Undo:
            return tip(L"Undo last edit", L"Ctrl+Z");
        case ButtonId::Save:
            return tip(L"Atomic 24-bit WAV save (embeds cue markers)", L"Ctrl+S");
        case ButtonId::Convert:
            return tip(L"Convert / export to WAV, FLAC, AIFF, MP3, or OGG with custom settings", L"Ctrl+Shift+C");
        case ButtonId::Settings:
            return tip(L"Settings: tooltips, auto-tag, UI zoom, DSP, colors, Split & About", L"Ctrl +/-/0");
        case ButtonId::MixerBadge:
            return std::format(
                L"Audition Mixer ({}, {}) — preview only, saved across sessions",
                FormatMixerVolumeDb(settings_.mixerVolume),
                FormatMixerPan(settings_.mixerPan));
        case ButtonId::UpdateBanner:
            return std::format(
                L"Update available (v{}) — click to open GitHub download page",
                updateLatestVersion_.empty() ? L"latest" : updateLatestVersion_);
        default:
            return {};
    }
}

void WaveformWindow::DrawSettingsPopover(const LayoutMetrics& layout) {
    const D2D1_RECT_F pop = ComputeSettingsPopoverRect(layout);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(pop, 6.0f, 6.0f);

    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.25f);
    renderTarget_->PushAxisAlignedClip(pop, D2D1_ANTIALIAS_MODE_ALIASED);

    const auto zones = BuildSettingsHitZones(pop);
    auto findZone = [&zones](SettingsHitId id) -> D2D1_RECT_F {
        for (const auto& z : zones) {
            if (z.id == id) return z.rect;
        }
        return D2D1::RectF(0, 0, 0, 0);
    };

    // Header tabs
    auto drawTab = [&](SettingsHitId id, const wchar_t* label, bool active) {
        const D2D1_RECT_F r = findZone(id);
        const D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(r, 4.0f, 4.0f);
        brush_->SetColor(active ? theme_.buttonActive : (hoveredSettingsItem_ == id ? theme_.buttonHover : theme_.buttonBg));
        renderTarget_->FillRoundedRectangle(tr, brush_.Get());
        brush_->SetColor(active ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(label, static_cast<UINT32>(std::wcslen(label)), smallBtnFormat_.Get(), r, brush_.Get());
    };
    drawTab(SettingsHitId::TabGeneral, L"General", settingsTab_ == SettingsTab::General);
    drawTab(SettingsHitId::TabColors, L"DSP & Colors", settingsTab_ == SettingsTab::ColorsAndDsp);
    drawTab(SettingsHitId::TabSplit, L"Split", settingsTab_ == SettingsTab::Split);

    // About tab (highlights with yellow border + dot when an update is available)
    {
        const D2D1_RECT_F aboutR = findZone(SettingsHitId::TabAbout);
        const bool aboutActive = (settingsTab_ == SettingsTab::About);
        const D2D1_ROUNDED_RECT tr = D2D1::RoundedRect(aboutR, 4.0f, 4.0f);
        brush_->SetColor(aboutActive ? theme_.buttonActive : (hoveredSettingsItem_ == SettingsHitId::TabAbout ? theme_.buttonHover : theme_.buttonBg));
        renderTarget_->FillRoundedRectangle(tr, brush_.Get());
        if (updateAvailable_ && !aboutActive) {
            brush_->SetColor(RgbHex(0xFACC15));
            renderTarget_->DrawRoundedRectangle(tr, brush_.Get(), 1.2f);
        }
        const wchar_t* aboutLbl = (updateAvailable_ && !aboutActive) ? L"About ●" : L"About";
        brush_->SetColor(aboutActive ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(aboutLbl, static_cast<UINT32>(std::wcslen(aboutLbl)), smallBtnFormat_.Get(), aboutR, brush_.Get());
    }

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    auto drawRow = [&](SettingsHitId id, const std::wstring& label) {
        const D2D1_RECT_F r = findZone(id);
        if (hoveredSettingsItem_ == id) {
            brush_->SetColor(theme_.buttonHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 4.0f, 4.0f), brush_.Get());
        }
        brush_->SetColor(theme_.textPrimary);
        renderTarget_->DrawTextW(
            label.c_str(),
            static_cast<UINT32>(label.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(r.left + 6.0f, r.top, r.right - 6.0f, r.bottom),
            brush_.Get());
    };

    auto drawMiniAction = [&](SettingsHitId id, const wchar_t* label) {
        const D2D1_RECT_F r = findZone(id);
        const D2D1_ROUNDED_RECT br = D2D1::RoundedRect(r, 3.0f, 3.0f);
        brush_->SetColor(hoveredSettingsItem_ == id ? theme_.buttonHover : theme_.buttonBg);
        renderTarget_->FillRoundedRectangle(br, brush_.Get());
        brush_->SetColor(theme_.border);
        renderTarget_->DrawRoundedRectangle(br, brush_.Get(), 1.0f);
        brush_->SetColor(theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(label, static_cast<UINT32>(std::wcslen(label)), smallBtnFormat_.Get(), r, brush_.Get());
    };

    if (settingsTab_ == SettingsTab::General) {
        const wchar_t* themeStr = (settings_.themeMode == 1) ? L"Dark" : (settings_.themeMode == 2 ? L"Light" : L"Auto");
        drawRow(SettingsHitId::ToggleTooltips,      std::wstring(settings_.showTooltips ? L"[✓] " : L"[  ] ") + L"Show button tooltips");
        drawRow(SettingsHitId::ToggleShortcutHints, std::wstring(settings_.showShortcutHints ? L"[✓] " : L"[  ] ") + L"Show shortcut hints");
        drawRow(SettingsHitId::ToggleAutoPlay,      std::wstring(settings_.autoPlayOnSelect ? L"[✓] " : L"[  ] ") + L"Autoplay sample on select");
        drawRow(SettingsHitId::ToggleFollowPlayhead, std::wstring(settings_.followPlayhead ? L"[✓] " : L"[  ] ") + L"Follow playhead when zoomed");
        drawRow(SettingsHitId::ToggleDefaultSnap,   std::wstring(settings_.snapZeroCrossing ? L"[✓] " : L"[  ] ") + L"Default audio & zero-cross snap");
        drawRow(SettingsHitId::ToggleDragFades,     std::wstring(settings_.microFadesOnDrag ? L"[✓] " : L"[  ] ") + L"Micro-fades on Drag -> Live");
        drawRow(SettingsHitId::ToggleLoudnessMatch, std::wstring(settings_.loudnessMatchEnabled ? L"[✓] " : L"[  ] ") + L"Loudness match (-14 LUFS)");
        drawRow(SettingsHitId::ToggleAutoSaveTags,  std::wstring(settings_.autoSaveBpmKeyMetadata ? L"[✓] " : L"[  ] ") + L"Auto-save BPM/Key to file tags");
        drawRow(SettingsHitId::CycleThemeMode,      std::format(L"Theme: {}  (click to cycle)", themeStr));

        // Marker segment minimum loop length row: [-] [+] on the right
        const D2D1_RECT_F minLoopDecR = findZone(SettingsHitId::MarkerMinLoopDec);
        const std::wstring minLoopLbl = (settings_.markerMinLoopSec <= 0.001f)
            ? L"Marker min loop: Off (0 s)"
            : std::format(L"Marker min loop: {:.1f} s", settings_.markerMinLoopSec);
        brush_->SetColor(theme_.textPrimary);
        renderTarget_->DrawTextW(
            minLoopLbl.c_str(),
            static_cast<UINT32>(minLoopLbl.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(pop.left + 12.0f, minLoopDecR.top, minLoopDecR.left - 4.0f, minLoopDecR.bottom),
            brush_.Get());
        drawMiniAction(SettingsHitId::MarkerMinLoopDec, L"-");
        drawMiniAction(SettingsHitId::MarkerMinLoopInc, L"+");

        // Info text size row
        const D2D1_RECT_F infoDecR = findZone(SettingsHitId::InfoFontDec);
        const std::wstring infoSzLbl = std::format(L"Info text size: {:.0f} pt", settings_.infoFontSizeDip);
        brush_->SetColor(theme_.textPrimary);
        renderTarget_->DrawTextW(
            infoSzLbl.c_str(),
            static_cast<UINT32>(infoSzLbl.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(pop.left + 12.0f, infoDecR.top, infoDecR.left - 4.0f, infoDecR.bottom),
            brush_.Get());
        drawMiniAction(SettingsHitId::InfoFontDec, L"-");
        drawMiniAction(SettingsHitId::InfoFontInc, L"+");

        // Overall UI Zoom row
        const D2D1_RECT_F uiDecR = findZone(SettingsHitId::UiScaleDec);
        const std::wstring zoomLbl = std::format(L"UI Zoom: {:.0f}%", settings_.uiScale * 100.0f);
        brush_->SetColor(theme_.textPrimary);
        renderTarget_->DrawTextW(
            zoomLbl.c_str(),
            static_cast<UINT32>(zoomLbl.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(pop.left + 12.0f, uiDecR.top, uiDecR.left - 4.0f, uiDecR.bottom),
            brush_.Get());
        drawMiniAction(SettingsHitId::UiScaleDec, L"-");
        drawMiniAction(SettingsHitId::UiScaleInc, L"+");
        drawMiniAction(SettingsHitId::UiScaleReset, L"100%");
    } else if (settingsTab_ == SettingsTab::ColorsAndDsp) {
        drawRow(SettingsHitId::CycleNormTarget,  std::format(L"Normalize target: {:+.1f} dBFS", settings_.normalizeTargetDbfs));
        drawRow(SettingsHitId::CycleStripThresh, std::format(L"Strip silence: {:.0f} dBFS", settings_.stripSilenceThresholdDbfs));
        drawRow(SettingsHitId::CycleStripPad,    std::format(L"Strip pad margin: {:.0f} ms", settings_.stripSilencePadMs));
        drawRow(SettingsHitId::CycleFadeMs,      std::format(L"Default fade length: {:.1f} ms", settings_.defaultFadeMs));

        auto drawPill = [&](SettingsHitId id, const wchar_t* lbl, bool active) {
            const D2D1_RECT_F r = findZone(id);
            const D2D1_ROUNDED_RECT sr = D2D1::RoundedRect(r, 3.5f, 3.5f);
            brush_->SetColor(active ? theme_.buttonActive : (hoveredSettingsItem_ == id ? theme_.buttonHover : theme_.buttonBg));
            renderTarget_->FillRoundedRectangle(sr, brush_.Get());
            if (!active) {
                brush_->SetColor(hoveredSettingsItem_ == id ? theme_.accent : theme_.border);
                renderTarget_->DrawRoundedRectangle(sr, brush_.Get(), 1.0f);
            }
            brush_->SetColor(active ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(lbl, static_cast<UINT32>(std::wcslen(lbl)), smallBtnFormat_.Get(), r, brush_.Get());
        };

        // View mode selector row: View  [Wave] [Overlay] [Spec]
        {
            const D2D1_RECT_F waveR = findZone(SettingsHitId::ViewModeWave);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            brush_->SetColor(theme_.textSecondary);
            renderTarget_->DrawTextW(
                L"View",
                4,
                smallBtnFormat_.Get(),
                D2D1::RectF(pop.left + 12.0f, waveR.top, pop.left + 68.0f, waveR.bottom),
                brush_.Get());
            drawPill(SettingsHitId::ViewModeWave,    L"Wave",    settings_.specDisplayMode == 0);
            drawPill(SettingsHitId::ViewModeOverlay, L"Overlay", settings_.specDisplayMode == 1);
            drawPill(SettingsHitId::ViewModeSpec,    L"Spec",    settings_.specDisplayMode == 2);
        }

        // Waveform style selector row: Style  [Filled] [Outline] [Both]
        {
            const D2D1_RECT_F filledR = findZone(SettingsHitId::WaveStyleFilled);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            brush_->SetColor(theme_.textSecondary);
            renderTarget_->DrawTextW(
                L"Style",
                5,
                smallBtnFormat_.Get(),
                D2D1::RectF(pop.left + 12.0f, filledR.top, pop.left + 68.0f, filledR.bottom),
                brush_.Get());
            drawPill(SettingsHitId::WaveStyleFilled,  L"Filled",  settings_.waveformStyle == 0);
            drawPill(SettingsHitId::WaveStyleOutline, L"Outline", settings_.waveformStyle == 1);
            drawPill(SettingsHitId::WaveStyleBoth,    L"Both",    settings_.waveformStyle == 2);
        }

        // Visibility checkboxes: [✓] Show Peak   [✓] Show RMS
        drawRow(SettingsHitId::ToggleShowWavePeak, std::wstring(settings_.showWavePeak ? L"[✓] " : L"[  ] ") + L"Show Peak");
        drawRow(SettingsHitId::ToggleShowWaveRms,  std::wstring(settings_.showWaveRms  ? L"[✓] " : L"[  ] ") + L"Show RMS");

        auto drawColorRow = [&](const wchar_t* label, const D2D1_COLOR_F& activeColor, SettingsHitId pickId) {
            const D2D1_RECT_F swatchR = findZone(pickId);
            const std::wstring labelText = std::wstring(label) + L"  " + FormatD2dColorHex(activeColor);
            const D2D1_RECT_F labelR = D2D1::RectF(
                pop.left + 12.0f,
                swatchR.top - 1.0f,
                std::max(pop.left + 40.0f, swatchR.left - 8.0f),
                swatchR.bottom + 1.0f);
            brush_->SetColor(theme_.textPrimary);
            renderTarget_->DrawTextW(
                labelText.c_str(),
                static_cast<UINT32>(labelText.size()),
                leftBodyFormat_.Get(),
                labelR,
                brush_.Get());

            const D2D1_ROUNDED_RECT srr = D2D1::RoundedRect(swatchR, 3.5f, 3.5f);
            brush_->SetColor(D2D1::ColorF(activeColor.r, activeColor.g, activeColor.b, 1.0f));
            renderTarget_->FillRoundedRectangle(srr, brush_.Get());
            const bool hovered = (hoveredSettingsItem_ == pickId);
            brush_->SetColor(hovered ? D2D1::ColorF(D2D1::ColorF::White) : theme_.border);
            renderTarget_->DrawRoundedRectangle(srr, brush_.Get(), hovered ? 1.75f : 1.0f);
        };

        const int style = std::clamp(settings_.waveformStyle, 0, 2);
        if (style == 1 || style == 2) {
            drawColorRow(L"Peak Line", theme_.wavePeakOutline, SettingsHitId::PickPeakOutlineColor);
        }
        if (style == 0 || style == 2) {
            drawColorRow(L"Peak Fill", theme_.wavePeak, SettingsHitId::PickPrimaryColor);
        }
        if (style == 1 || style == 2) {
            drawColorRow(L"RMS Line", theme_.waveRmsOutline, SettingsHitId::PickRmsOutlineColor);
        }
        if (style == 0 || style == 2) {
            drawColorRow(L"RMS Fill", theme_.waveRms, SettingsHitId::PickSecondaryColor);
        }
        drawColorRow(L"Playhead", theme_.playhead, SettingsHitId::PickPlayheadColor);
        drawColorRow(L"Selection Edges", theme_.selectionBorder, SettingsHitId::PickSelectionEdgeColor);
        drawColorRow(L"Selection Fill", theme_.selectionFill, SettingsHitId::PickSelectionFillColor);

        // Reset button
        const D2D1_RECT_F resetR = findZone(SettingsHitId::ResetColors);
        const D2D1_ROUNDED_RECT rrr = D2D1::RoundedRect(resetR, 4.0f, 4.0f);
        brush_->SetColor(hoveredSettingsItem_ == SettingsHitId::ResetColors ? theme_.buttonHover : theme_.buttonBg);
        renderTarget_->FillRoundedRectangle(rrr, brush_.Get());
        brush_->SetColor(theme_.textSecondary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        constexpr wchar_t kResetLbl[] = L"Reset Waveform Colors";
        renderTarget_->DrawTextW(kResetLbl, static_cast<UINT32>(std::wcslen(kResetLbl)), smallBtnFormat_.Get(), resetR, brush_.Get());
    } else if (settingsTab_ == SettingsTab::Split) {
        drawRow(
            SettingsHitId::ToggleConfirmSliceSave,
            std::wstring(settings_.confirmSliceSaveInPlace ? L"[✓] " : L"[  ] ") +
                L"Confirm save to source folder");

        const float divY = pop.top + 66.0f;
        brush_->SetColor(theme_.border);
        renderTarget_->DrawLine(
            D2D1::Point2F(pop.left + 10.0f, divY),
            D2D1::Point2F(pop.right - 10.0f, divY),
            brush_.Get(),
            1.0f);

        float y = divY + 10.0f;
        auto drawSplitLine = [&](std::wstring_view text, const D2D1_COLOR_F& color, float h, IDWriteTextFormat* fmt) {
            brush_->SetColor(color);
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            renderTarget_->DrawTextW(
                text.data(),
                static_cast<UINT32>(text.size()),
                fmt,
                D2D1::RectF(pop.left + 12.0f, y, pop.right - 12.0f, y + h),
                brush_.Get());
            y += h;
        };

        drawSplitLine(L"SLICES Button & Context-Aware Drop", theme_.accent, 19.0f, leftBodyFormat_.Get());
        drawSplitLine(L"• L-click: Save slices to source folder", theme_.textPrimary, 17.0f, smallBtnFormat_.Get());
        drawSplitLine(L"• R-click: Save As... (pick folder)", theme_.textPrimary, 17.0f, smallBtnFormat_.Get());
        drawSplitLine(L"• Hold & drag (no modifier):", theme_.textPrimary, 17.0f, smallBtnFormat_.Get());
        drawSplitLine(L"   Drum Rack pad → C1, C#1, D1, D#1...", theme_.textSecondary, 16.0f, smallBtnFormat_.Get());
        drawSplitLine(L"   Arrangement / Session → drops as clips", theme_.textSecondary, 16.0f, smallBtnFormat_.Get());
        drawSplitLine(L"   Folder / Desktop → copies WAV slices", theme_.textSecondary, 16.0f, smallBtnFormat_.Get());
        y += 4.0f;
        drawSplitLine(L"Tip: Hold Alt only when dropping on a", theme_.textSecondary, 15.0f, smallBtnFormat_.Get());
        drawSplitLine(L"Drum Rack pad to layer into 1 Instrument Rack.", theme_.textSecondary, 15.0f, smallBtnFormat_.Get());
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        // About tab
        float y = pop.top + 38.0f;
        auto drawAboutLine = [&](std::wstring_view text, const D2D1_COLOR_F& color, float h, IDWriteTextFormat* fmt) {
            brush_->SetColor(color);
            renderTarget_->DrawTextW(
                text.data(),
                static_cast<UINT32>(text.size()),
                fmt,
                D2D1::RectF(pop.left + 12.0f, y, pop.right - 12.0f, y + h),
                brush_.Get());
            y += h;
        };

        const std::wstring titleLine = std::format(L"{} v{}", kSuiteName, kAppVersionString);
        drawAboutLine(titleLine, theme_.accent, 22.0f, leftBodyFormat_.Get());

        const std::wstring authorLine = std::format(L"Author: {}", kAuthorName);
        drawAboutLine(authorLine, theme_.textPrimary, 19.0f, leftBodyFormat_.Get());
        drawAboutLine(L"Platform: Windows 10 / 11 (x64 only)", theme_.textSecondary, 18.0f, leftBodyFormat_.Get());
        drawAboutLine(std::format(L"Contact: GitHub (@{})", kGitHubOwner), theme_.textSecondary, 18.0f, leftBodyFormat_.Get());

        y += 6.0f;
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        drawAboutLine(L"Provided AS-IS, no warranty. Free to use", theme_.textSecondary, 16.0f, smallBtnFormat_.Get());
        drawAboutLine(L"untouched; edits may not be attributed to author.", theme_.textSecondary, 16.0f, smallBtnFormat_.Get());

        y += 8.0f;
        const D2D1_RECT_F ghR = findZone(SettingsHitId::AboutOpenGitHub);
        const D2D1_RECT_F polR = findZone(SettingsHitId::AboutOpenUsePolicy);
        auto drawLinkBtn = [&](const D2D1_RECT_F& r, SettingsHitId id, const wchar_t* label) {
            const D2D1_ROUNDED_RECT br = D2D1::RoundedRect(r, 4.0f, 4.0f);
            brush_->SetColor(hoveredSettingsItem_ == id ? theme_.buttonHover : theme_.buttonBg);
            renderTarget_->FillRoundedRectangle(br, brush_.Get());
            brush_->SetColor(hoveredSettingsItem_ == id ? theme_.accent : theme_.border);
            renderTarget_->DrawRoundedRectangle(br, brush_.Get(), 1.0f);
            brush_->SetColor(theme_.textPrimary);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(label, static_cast<UINT32>(std::wcslen(label)), smallBtnFormat_.Get(), r, brush_.Get());
        };
        drawLinkBtn(ghR, SettingsHitId::AboutOpenGitHub, L"GitHub Page ↗");
        drawLinkBtn(polR, SettingsHitId::AboutOpenUsePolicy, L"Use Policy ↗");

        const float divY = ghR.bottom + 9.0f;
        brush_->SetColor(theme_.border);
        renderTarget_->DrawLine(
            D2D1::Point2F(pop.left + 10.0f, divY),
            D2D1::Point2F(pop.right - 10.0f, divY),
            brush_.Get(),
            1.0f);

        const std::wstring statusLine = updateStatusText_.empty()
            ? std::format(L"Up to date (v{})", kAppVersionString)
            : updateStatusText_;
        const D2D1_COLOR_F statusColor = updateAvailable_
            ? RgbHex(0xFACC15)
            : (updateCheckBusy_ ? theme_.accent : theme_.textSecondary);
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        brush_->SetColor(statusColor);
        renderTarget_->DrawTextW(
            statusLine.c_str(),
            static_cast<UINT32>(statusLine.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(pop.left + 10.0f, divY + 6.0f, pop.right - 10.0f, divY + 25.0f),
            brush_.Get());
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

        if (updateAvailable_) {
            const D2D1_RECT_F dlR = findZone(SettingsHitId::AboutDownloadUpdate);
            const D2D1_ROUNDED_RECT drr = D2D1::RoundedRect(dlR, 4.0f, 4.0f);
            brush_->SetColor(hoveredSettingsItem_ == SettingsHitId::AboutDownloadUpdate ? RgbHex(0xFDE047) : RgbHex(0xFACC15));
            renderTarget_->FillRoundedRectangle(drr, brush_.Get());
            brush_->SetColor(RgbHex(0xA16207));
            renderTarget_->DrawRoundedRectangle(drr, brush_.Get(), 1.0f);
            const std::wstring dlLabel = updateLatestVersion_.empty()
                ? L"Update Available — Download ↗"
                : std::format(L"Update Available (v{}) — Download ↗", updateLatestVersion_);
            brush_->SetColor(D2D1::ColorF(0.05f, 0.05f, 0.05f, 1.0f));
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(
                dlLabel.c_str(),
                static_cast<UINT32>(dlLabel.size()),
                smallBtnFormat_.Get(),
                dlR,
                brush_.Get());

            const D2D1_RECT_F chkR = findZone(SettingsHitId::AboutCheckUpdate);
            drawLinkBtn(chkR, SettingsHitId::AboutCheckUpdate, updateCheckBusy_ ? L"Checking..." : L"Re-check for Update");
        } else {
            const D2D1_RECT_F chkR = findZone(SettingsHitId::AboutCheckUpdate);
            drawLinkBtn(chkR, SettingsHitId::AboutCheckUpdate, updateCheckBusy_ ? L"Checking..." : L"Check for Update");
        }
    }

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawTooltipOverlay(const LayoutMetrics& layout) {
    const std::wstring text = GetTooltipTextForButton(tooltipButton_);
    if (text.empty()) {
        return;
    }

    D2D1_RECT_F anchor{};
    bool found = false;
    for (const auto& btn : layout.buttons) {
        if (btn.id == tooltipButton_) {
            anchor = btn.rect;
            found = true;
            break;
        }
    }
    if (!found) {
        return;
    }

    const float maxW = std::max(120.0f, layout.clientRect.right - 16.0f);
    const float tipW = std::min(maxW, std::max(110.0f, static_cast<float>(text.size()) * 6.3f + 18.0f));
    constexpr float kTipH = 24.0f;

    float left = anchor.left;
    if (left + tipW > layout.clientRect.right - 8.0f) {
        left = std::max(8.0f, layout.clientRect.right - 8.0f - tipW);
    }
    float top = anchor.bottom + 5.0f;
    if (top + kTipH > layout.clientRect.bottom - 4.0f) {
        top = std::max(4.0f, anchor.top - kTipH - 5.0f);
    }
    const D2D1_RECT_F tipRect = D2D1::RectF(left, top, left + tipW, top + kTipH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(tipRect, 4.0f, 4.0f);

    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

    brush_->SetColor(theme_.textPrimary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        text.c_str(),
        static_cast<UINT32>(text.size()),
        smallBtnFormat_.Get(),
        tipRect,
        brush_.Get());
}

void WaveformWindow::DrawSelectionTooltipOverlay(const LayoutMetrics& layout) {
    if (!HasSelection() || !settings_.showTooltips) {
        return;
    }

    constexpr wchar_t kText[] = L"Alt+Drag selection to Ableton Live 12";
    const UINT32 textLen = static_cast<UINT32>(std::wcslen(kText));
    const float maxW = std::max(120.0f, layout.clientRect.right - 16.0f);
    const float tipW = std::min(maxW, std::max(130.0f, static_cast<float>(textLen) * 6.3f + 18.0f));
    constexpr float kTipH = 24.0f;

    float left = cursorPosDip_.x + 14.0f;
    if (left + tipW > layout.clientRect.right - 8.0f) {
        const float flipped = cursorPosDip_.x - tipW - 10.0f;
        left = (flipped >= 8.0f)
            ? flipped
            : std::max(8.0f, layout.clientRect.right - 8.0f - tipW);
    }

    float top = cursorPosDip_.y + 18.0f;
    if (top + kTipH > layout.clientRect.bottom - 4.0f) {
        top = std::max(4.0f, cursorPosDip_.y - kTipH - 10.0f);
    }

    const D2D1_RECT_F tipRect = D2D1::RectF(left, top, left + tipW, top + kTipH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(tipRect, 4.0f, 4.0f);

    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

    renderTarget_->PushAxisAlignedClip(tipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    brush_->SetColor(theme_.textPrimary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        kText,
        textLen,
        smallBtnFormat_.Get(),
        tipRect,
        brush_.Get());
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawMarkerSegmentTooltipOverlay(const LayoutMetrics& layout) {
    if (!layout.hasMarkerBar || !settings_.showTooltips || hoveredMarkerSegIdx_ < 0) {
        return;
    }

    const bool isShortOneShot = !ShouldLoopMarkerSegment(hoveredMarkerSegStart_, hoveredMarkerSegEnd_);
    const wchar_t* kText = isShortOneShot
        ? L"Click to play one-shot  •  Alt+Drag to Ableton Live 12"
        : L"Hold to loop segment  •  Alt+Drag to Ableton Live 12";
    const UINT32 textLen = static_cast<UINT32>(std::wcslen(kText));
    const float maxW = std::max(120.0f, layout.clientRect.right - 16.0f);
    const float tipW = std::min(maxW, std::max(160.0f, static_cast<float>(textLen) * 6.0f + 18.0f));
    constexpr float kTipH = 24.0f;

    float left = cursorPosDip_.x + 12.0f;
    if (left + tipW > layout.clientRect.right - 8.0f) {
        const float flipped = cursorPosDip_.x - tipW - 10.0f;
        left = (flipped >= 8.0f)
            ? flipped
            : std::max(8.0f, layout.clientRect.right - 8.0f - tipW);
    }

    float top = layout.markerBarRect.bottom + 5.0f;
    if (top + kTipH > layout.clientRect.bottom - 4.0f) {
        top = std::max(4.0f, layout.markerBarRect.top - kTipH - 5.0f);
    }

    const D2D1_RECT_F tipRect = D2D1::RectF(left, top, left + tipW, top + kTipH);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(tipRect, 4.0f, 4.0f);

    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

    renderTarget_->PushAxisAlignedClip(tipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    brush_->SetColor(theme_.textPrimary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        kText,
        textLen,
        smallBtnFormat_.Get(),
        tipRect,
        brush_.Get());
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::OpenConvertDialog() {
    if (loadState_ != LoadState::Ready || !audioBuffer_ || currentPath_.empty()) {
        return;
    }

    settingsOpen_ = false;
    hoveredSettingsItem_ = SettingsHitId::None;
    openOverflowMenu_ = OverflowMenuKind::None;
    hoveredOverflowItem_ = ButtonId::None;
    CloseGainPopover();
    HideTooltip();

    if (!convertBusy_) {
        const auto detected = ableton_core::DetectFormatFromExtension(currentPath_);
        convertOpts_.format = detected;
        convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int24;
        convertOpts_.flacCompressionLevel = 5;
        convertOpts_.mp3BitrateMode = ableton_core::Mp3BitrateMode::Cbr;
        convertOpts_.mp3BitrateKbps = 320;
        convertOpts_.mp3VbrQuality = 2;
        convertOpts_.oggQuality = 0.6f;
        convertOpts_.targetSampleRate = 0;
        convertOpts_.channelMode = ableton_core::ChannelMode::Keep;
        convertOpts_.normalize = false;
        convertOpts_.normalizeTargetDbfs = settings_.normalizeTargetDbfs;
        convertOpts_.useSelectionOnly = HasSelection();
        convertOpts_.selStartFrame = HasSelection() ? selStartFrame_ : 0;
        convertOpts_.selEndFrame = HasSelection() ? selEndFrame_ : 0;
        convertOpts_.preserveMarkers = true;
        convertOpts_.preserveBpmKeyTags = true;
        convertOpts_.overwriteExisting = false;
        // Default Save As directory = exact same directory as current file
        convertOpts_.outputPath = ableton_core::BuildDefaultConvertedPath(currentPath_, convertOpts_.format, true);
        convertStatusText_.clear();
        convertStatusIsError_ = false;
    }

    convertOpen_ = true;
    hoveredConvertItem_ = ConvertHitId::None;
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::CloseConvertDialog() noexcept {
    convertOpen_ = false;
    hoveredConvertItem_ = ConvertHitId::None;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::UpdateConvertOutputExtension() {
    if (convertOpts_.outputPath.empty()) {
        convertOpts_.outputPath = ableton_core::BuildDefaultConvertedPath(
            currentPath_,
            convertOpts_.format,
            !convertOpts_.overwriteExisting);
        return;
    }

    const size_t slash = convertOpts_.outputPath.find_last_of(L"\\/");
    const size_t dot = convertOpts_.outputPath.find_last_of(L'.');
    const bool hasExt = (dot != std::wstring::npos) && (slash == std::wstring::npos || dot > slash);
    std::wstring base = hasExt ? convertOpts_.outputPath.substr(0, dot) : convertOpts_.outputPath;
    const std::wstring newExt = ableton_core::ConvertFormatExtension(convertOpts_.format);

    std::wstring candidate = base + newExt;
    // Avoid colliding directly with the source file unless overwrite is enabled.
    if (!convertOpts_.overwriteExisting && !currentPath_.empty()) {
        auto toLower = [](std::wstring_view s) {
            std::wstring out(s);
            for (wchar_t& ch : out) {
                ch = static_cast<wchar_t>(std::towlower(ch));
            }
            return out;
        };
        if (toLower(candidate) == toLower(currentPath_)) {
            candidate = base + L"_converted" + newExt;
        }
    }
    convertOpts_.outputPath = std::move(candidate);
}

void WaveformWindow::BrowseConvertOutputPath() {
    if (convertBusy_) {
        return;
    }

    std::array<wchar_t, 1024> fileBuf{};
    if (!convertOpts_.outputPath.empty()) {
        const size_t copyLen = std::min<size_t>(convertOpts_.outputPath.size(), fileBuf.size() - 1);
        std::wmemcpy(fileBuf.data(), convertOpts_.outputPath.c_str(), copyLen);
    }

    std::wstring initialDir;
    const std::wstring refPath = !convertOpts_.outputPath.empty() ? convertOpts_.outputPath : currentPath_;
    const size_t slash = refPath.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        initialDir = refPath.substr(0, slash);
    }

    static constexpr wchar_t kFilter[] =
        L"WAV Audio (*.wav)\0*.wav\0"
        L"FLAC Lossless (*.flac)\0*.flac\0"
        L"AIFF Audio (*.aiff;*.aif)\0*.aiff;*.aif\0"
        L"MP3 Audio (*.mp3)\0*.mp3\0"
        L"OGG Vorbis (*.ogg)\0*.ogg\0"
        L"All Files (*.*)\0*.*\0";

    DWORD filterIndex = 1;
    switch (convertOpts_.format) {
        case ableton_core::ConvertFormat::Wav:  filterIndex = 1; break;
        case ableton_core::ConvertFormat::Flac: filterIndex = 2; break;
        case ableton_core::ConvertFormat::Aiff: filterIndex = 3; break;
        case ableton_core::ConvertFormat::Mp3:  filterIndex = 4; break;
        case ableton_core::ConvertFormat::Ogg:  filterIndex = 5; break;
    }

    const std::wstring defExt = std::wstring(ableton_core::ConvertFormatExtension(convertOpts_.format)).substr(1);

    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_;
    ofn.lpstrFilter = kFilter;
    ofn.nFilterIndex = filterIndex;
    ofn.lpstrFile = fileBuf.data();
    ofn.nMaxFile = static_cast<DWORD>(fileBuf.size());
    ofn.lpstrInitialDir = initialDir.empty() ? nullptr : initialDir.c_str();
    ofn.lpstrDefExt = defExt.c_str();
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;

    if (::GetSaveFileNameW(&ofn)) {
        convertOpts_.outputPath = fileBuf.data();
        // Sync selected format tab with chosen extension if user changed it in the Save dialog.
        const auto pickedFmt = ableton_core::DetectFormatFromExtension(convertOpts_.outputPath);
        convertOpts_.format = pickedFmt;
        if (pickedFmt == ableton_core::ConvertFormat::Flac &&
            (convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int32 ||
             convertOpts_.bitDepth == ableton_core::PcmBitDepth::Float32)) {
            convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int24;
        }
        // User confirmed overwrite prompt if the file already existed.
        const DWORD attrs = ::GetFileAttributesW(convertOpts_.outputPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            convertOpts_.overwriteExisting = true;
        }
        convertStatusText_.clear();
        convertStatusIsError_ = false;
    }
}

void WaveformWindow::CancelActiveConvert() {
    if (convertCancelFlag_) {
        convertCancelFlag_->store(true, std::memory_order_release);
    }
    if (convertThread_.joinable()) {
        convertThread_.join();
    }
    convertCancelFlag_.reset();
    convertBusy_ = false;
    std::scoped_lock lock(pendingConvertMutex_);
    pendingConvertResult_.reset();
}

void WaveformWindow::StartConvertAsync() {
    if (convertBusy_ || !audioBuffer_) {
        return;
    }
    if (convertOpts_.outputPath.empty()) {
        convertStatusText_ = L"Please choose an output file path.";
        convertStatusIsError_ = true;
        return;
    }

    // Check overwrite guard upfront for instant feedback.
    if (!convertOpts_.overwriteExisting) {
        const DWORD attrs = ::GetFileAttributesW(convertOpts_.outputPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            convertStatusText_ = L"File exists — enable Overwrite or click Browse.";
            convertStatusIsError_ = true;
            return;
        }
    }

    if (convertThread_.joinable()) {
        convertThread_.join();
    }

    // Snapshot immutable data for safe background conversion.
    auto bufferSnap = audioBuffer_;
    ableton_core::ConvertOptions optsSnap = convertOpts_;
    if (optsSnap.useSelectionOnly && HasSelection()) {
        optsSnap.selStartFrame = selStartFrame_;
        optsSnap.selEndFrame = selEndFrame_;
    } else {
        optsSnap.useSelectionOnly = false;
    }

    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    convertCancelFlag_ = cancelFlag;
    convertBusy_ = true;
    convertStatusText_ = L"Converting...";
    convertStatusIsError_ = false;

    const HWND targetHwnd = hwnd_;
    const std::wstring sourcePathSnap = currentPath_;

    convertThread_ = std::jthread([this, bufferSnap = std::move(bufferSnap), optsSnap = std::move(optsSnap),
                                   cancelFlag, targetHwnd, sourcePathSnap]() mutable {
        ableton_core::BpmKeyMetadata tags{};
        bool hasTags = false;
        if (optsSnap.preserveBpmKeyTags && !sourcePathSnap.empty()) {
            uint64_t mt = 0, sz = 0;
            ableton_core::MetadataCacheDb db;
            if (db.Open() && ableton_core::QueryFileFingerprint(sourcePathSnap, mt, sz)) {
                if (const auto cached = db.LookupAudio(sourcePathSnap, mt, sz);
                    cached.has_value() && (cached->bpm > 0.0 || !cached->musicalKey.empty())) {
                    tags.bpm = cached->bpm;
                    tags.musicalKey = cached->musicalKey;
                    tags.camelotKey = cached->camelotKey;
                    hasTags = true;
                }
            }
        }

        auto result = std::make_unique<ableton_core::ConvertResult>(
            ableton_core::ConvertAudioFileAtomic(
                *bufferSnap,
                optsSnap,
                hasTags ? &tags : nullptr,
                cancelFlag.get()));

        {
            std::scoped_lock lock(pendingConvertMutex_);
            pendingConvertResult_ = std::move(result);
        }

        if (targetHwnd != nullptr && ::IsWindow(targetHwnd)) {
            ::PostMessageW(targetHwnd, kMsgConvertComplete, 0, 0);
        }
    });
}

void WaveformWindow::ApplyPendingConvertResult() {
    std::unique_ptr<ableton_core::ConvertResult> res;
    {
        std::scoped_lock lock(pendingConvertMutex_);
        res = std::move(pendingConvertResult_);
    }
    if (convertThread_.joinable()) {
        convertThread_.join();
    }
    convertCancelFlag_.reset();
    convertBusy_ = false;

    if (!res) {
        return;
    }

    if (res->cancelled) {
        convertStatusText_ = L"Conversion cancelled.";
        convertStatusIsError_ = false;
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (!res->ok) {
        convertStatusText_ = res->message.empty() ? L"Conversion failed." : res->message;
        convertStatusIsError_ = true;
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    const std::wstring outPath = res->outputPath;
    const std::wstring msg = res->message;
    convertOpen_ = false;
    hoveredConvertItem_ = ConvertHitId::None;
    convertStatusText_.clear();
    convertStatusIsError_ = false;

    if (settings_.convertLoadAfter && !outPath.empty()) {
        LoadFileAsync(outPath);
        ShowToast(msg + L" (loaded)", false);
    } else {
        ShowToast(msg, false);
    }
    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

D2D1_RECT_F WaveformWindow::ComputeConvertDialogRect(const LayoutMetrics& layout) const noexcept {
    const float winW = std::max(1.0f, layout.clientRect.right);
    const float winH = std::max(1.0f, layout.clientRect.bottom);
    const float dlgW = std::min(556.0f, std::max(300.0f, winW - 24.0f));
    const float dlgH = std::min(430.0f, std::max(340.0f, winH - 20.0f));
    const float left = std::max(4.0f, (winW - dlgW) * 0.5f);
    const float top = std::max(4.0f, (winH - dlgH) * 0.5f);
    return D2D1::RectF(left, top, std::min(winW - 4.0f, left + dlgW), std::min(winH - 4.0f, top + dlgH));
}

std::vector<WaveformWindow::ConvertHitZone> WaveformWindow::BuildConvertHitZones(const D2D1_RECT_F& dlg) const {
    std::vector<ConvertHitZone> zones;
    const float pad = 16.0f;
    const float dlgW = dlg.right - dlg.left;
    const float labelColW = (dlgW < 420.0f) ? 68.0f : 88.0f;
    const float pillStart = dlg.left + pad + labelColW;
    const float pillH = 22.0f;
    const float gap = 4.0f;
    const float rowStep = 30.0f;
    const bool controlsEnabled = !convertBusy_;

    auto addRowPills = [&](float y, std::initializer_list<std::pair<ConvertHitId, float>> items, bool rowEnabled = true) {
        float px = pillStart;
        for (const auto& [id, w] : items) {
            if (px + w > dlg.right - pad + 1.0f) {
                break;
            }
            zones.push_back({id, D2D1::RectF(px, y, px + w, y + pillH), controlsEnabled && rowEnabled});
            px += w + gap;
        }
    };

    // Header close button
    zones.push_back({ConvertHitId::Close, D2D1::RectF(dlg.right - pad - 24.0f, dlg.top + 12.0f, dlg.right - pad, dlg.top + 36.0f), controlsEnabled});

    float y = dlg.top + 58.0f;

    // Row 1: Format
    const float fmtW = std::min(62.0f, std::max(42.0f, ((dlg.right - pad - pillStart) - gap * 4.0f) / 5.0f));
    addRowPills(y, {
        {ConvertHitId::FormatWav,  fmtW},
        {ConvertHitId::FormatFlac, fmtW},
        {ConvertHitId::FormatAiff, fmtW},
        {ConvertHitId::FormatMp3,  fmtW},
        {ConvertHitId::FormatOgg,  fmtW}
    });
    y += rowStep;

    // Row 2: Format-specific settings
    if (convertOpts_.format == ableton_core::ConvertFormat::Wav ||
        convertOpts_.format == ableton_core::ConvertFormat::Aiff) {
        addRowPills(y, {
            {ConvertHitId::Bit16,  54.0f},
            {ConvertHitId::Bit24,  54.0f},
            {ConvertHitId::Bit32,  54.0f},
            {ConvertHitId::Bit32f, 68.0f}
        });
    } else if (convertOpts_.format == ableton_core::ConvertFormat::Flac) {
        addRowPills(y, {
            {ConvertHitId::Bit16, 52.0f},
            {ConvertHitId::Bit24, 52.0f}
        });
        const float lvlX = pillStart + 104.0f + gap * 2.0f + 46.0f;
        if (lvlX + 68.0f <= dlg.right - pad) {
            zones.push_back({ConvertHitId::FlacLevelDec, D2D1::RectF(lvlX, y, lvlX + 22.0f, y + pillH), controlsEnabled});
            zones.push_back({ConvertHitId::FlacLevelInc, D2D1::RectF(lvlX + 46.0f, y, lvlX + 68.0f, y + pillH), controlsEnabled});
        }
    } else if (convertOpts_.format == ableton_core::ConvertFormat::Mp3) {
        addRowPills(y, {
            {ConvertHitId::Mp3ModeCbr, 44.0f},
            {ConvertHitId::Mp3ModeVbr, 44.0f}
        });
        float subX = pillStart + 88.0f + gap * 2.0f + 8.0f;
        if (convertOpts_.mp3BitrateMode == ableton_core::Mp3BitrateMode::Cbr) {
            const ConvertHitId ids[] = {ConvertHitId::Mp3Rate128, ConvertHitId::Mp3Rate192, ConvertHitId::Mp3Rate256, ConvertHitId::Mp3Rate320};
            for (ConvertHitId id : ids) {
                if (subX + 44.0f <= dlg.right - pad + 1.0f) {
                    zones.push_back({id, D2D1::RectF(subX, y, subX + 44.0f, y + pillH), controlsEnabled});
                    subX += 44.0f + gap;
                }
            }
        } else {
            const ConvertHitId ids[] = {ConvertHitId::Mp3Vbr0, ConvertHitId::Mp3Vbr2, ConvertHitId::Mp3Vbr4, ConvertHitId::Mp3Vbr6, ConvertHitId::Mp3Vbr8};
            for (ConvertHitId id : ids) {
                if (subX + 34.0f <= dlg.right - pad + 1.0f) {
                    zones.push_back({id, D2D1::RectF(subX, y, subX + 34.0f, y + pillH), controlsEnabled});
                    subX += 34.0f + gap;
                }
            }
        }
    } else {
        // OGG Vorbis quality
        addRowPills(y, {
            {ConvertHitId::OggQ02, 48.0f},
            {ConvertHitId::OggQ04, 48.0f},
            {ConvertHitId::OggQ06, 48.0f},
            {ConvertHitId::OggQ08, 48.0f},
            {ConvertHitId::OggQ10, 48.0f}
        });
    }
    y += rowStep;

    // Row 3: Sample Rate
    const float srW = std::min(52.0f, std::max(38.0f, ((dlg.right - pad - pillStart) - gap * 5.0f) / 6.0f));
    addRowPills(y, {
        {ConvertHitId::SrKeep, srW},
        {ConvertHitId::Sr441,  srW},
        {ConvertHitId::Sr480,  srW},
        {ConvertHitId::Sr882,  srW},
        {ConvertHitId::Sr960,  srW},
        {ConvertHitId::Sr192,  srW}
    });
    y += rowStep;

    // Row 4: Channels
    addRowPills(y, {
        {ConvertHitId::ChKeep,   54.0f},
        {ConvertHitId::ChMono,   54.0f},
        {ConvertHitId::ChStereo, 58.0f}
    });
    y += rowStep;

    // Row 5: Range
    zones.push_back({ConvertHitId::RangeFull, D2D1::RectF(pillStart, y, pillStart + 64.0f, y + pillH), controlsEnabled});
    zones.push_back({ConvertHitId::RangeSel,  D2D1::RectF(pillStart + 68.0f, y, pillStart + 138.0f, y + pillH), controlsEnabled && HasSelection()});
    y += rowStep;

    // Row 6: Normalize
    const float normW = std::min(58.0f, std::max(42.0f, ((dlg.right - pad - pillStart) - gap * 4.0f) / 5.0f));
    addRowPills(y, {
        {ConvertHitId::NormOff, 42.0f},
        {ConvertHitId::Norm01,  normW},
        {ConvertHitId::Norm10,  normW},
        {ConvertHitId::Norm30,  normW},
        {ConvertHitId::Norm60,  normW}
    });
    y += rowStep + 4.0f;

    // Checkboxes (2x2 grid)
    const float halfW = (dlgW - pad * 2.0f) * 0.5f;
    const float cbH = 22.0f;
    zones.push_back({ConvertHitId::ToggleMarkers,   D2D1::RectF(dlg.left + pad, y, dlg.left + pad + halfW - 4.0f, y + cbH),
                     controlsEnabled && (convertOpts_.format == ableton_core::ConvertFormat::Wav)});
    zones.push_back({ConvertHitId::ToggleTags,      D2D1::RectF(dlg.left + pad + halfW + 4.0f, y, dlg.right - pad, y + cbH),
                     controlsEnabled && (convertOpts_.format != ableton_core::ConvertFormat::Ogg)});
    y += 24.0f;
    zones.push_back({ConvertHitId::ToggleOverwrite, D2D1::RectF(dlg.left + pad, y, dlg.left + pad + halfW - 4.0f, y + cbH), controlsEnabled});
    zones.push_back({ConvertHitId::ToggleLoadAfter, D2D1::RectF(dlg.left + pad + halfW + 4.0f, y, dlg.right - pad, y + cbH), controlsEnabled});
    y += 32.0f;

    // Save As path row (label sits at y, box sits at y+16)
    const float boxTop = y + 16.0f;
    const float boxH = 26.0f;
    const float browseW = 74.0f;
    zones.push_back({ConvertHitId::BrowsePath, D2D1::RectF(dlg.left + pad, boxTop, dlg.right - pad, boxTop + boxH), controlsEnabled});
    (void)browseW;

    // Footer action buttons anchored cleanly to dialog bottom
    const float btnH = 28.0f;
    const float btnTop = dlg.bottom - pad - btnH;
    zones.push_back({ConvertHitId::StartConvert,  D2D1::RectF(dlg.right - pad - 90.0f, btnTop, dlg.right - pad, btnTop + btnH), controlsEnabled});
    zones.push_back({ConvertHitId::CancelConvert, D2D1::RectF(dlg.right - pad - 90.0f - 8.0f - 74.0f, btnTop, dlg.right - pad - 90.0f - 8.0f, btnTop + btnH), true});

    return zones;
}

WaveformWindow::ConvertHitId WaveformWindow::HitTestConvert(float dipX, float dipY, const D2D1_RECT_F& dlg) const {
    if (!PointInRect(dipX, dipY, dlg)) {
        return ConvertHitId::None;
    }
    for (const auto& z : BuildConvertHitZones(dlg)) {
        if (z.enabled && PointInRect(dipX, dipY, z.rect)) {
            return z.id;
        }
    }
    return ConvertHitId::None;
}

void WaveformWindow::ExecuteConvertItem(ConvertHitId item) {
    if (item == ConvertHitId::CancelConvert) {
        if (convertBusy_) {
            if (convertCancelFlag_) {
                convertCancelFlag_->store(true, std::memory_order_release);
            }
        } else {
            CloseConvertDialog();
        }
        return;
    }
    if (convertBusy_) {
        return;
    }

    auto setFormat = [this](ableton_core::ConvertFormat fmt) {
        convertOpts_.format = fmt;
        if (fmt == ableton_core::ConvertFormat::Flac &&
            (convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int32 ||
             convertOpts_.bitDepth == ableton_core::PcmBitDepth::Float32)) {
            convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int24;
        }
        UpdateConvertOutputExtension();
        convertStatusText_.clear();
        convertStatusIsError_ = false;
    };

    switch (item) {
        case ConvertHitId::Close: CloseConvertDialog(); break;
        case ConvertHitId::FormatWav:  setFormat(ableton_core::ConvertFormat::Wav); break;
        case ConvertHitId::FormatFlac: setFormat(ableton_core::ConvertFormat::Flac); break;
        case ConvertHitId::FormatAiff: setFormat(ableton_core::ConvertFormat::Aiff); break;
        case ConvertHitId::FormatMp3:  setFormat(ableton_core::ConvertFormat::Mp3); break;
        case ConvertHitId::FormatOgg:  setFormat(ableton_core::ConvertFormat::Ogg); break;

        case ConvertHitId::Bit16:  convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int16; break;
        case ConvertHitId::Bit24:  convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int24; break;
        case ConvertHitId::Bit32:  convertOpts_.bitDepth = ableton_core::PcmBitDepth::Int32; break;
        case ConvertHitId::Bit32f: convertOpts_.bitDepth = ableton_core::PcmBitDepth::Float32; break;

        case ConvertHitId::FlacLevelDec:
            convertOpts_.flacCompressionLevel = std::max(0, convertOpts_.flacCompressionLevel - 1);
            break;
        case ConvertHitId::FlacLevelInc:
            convertOpts_.flacCompressionLevel = std::min(8, convertOpts_.flacCompressionLevel + 1);
            break;

        case ConvertHitId::Mp3ModeCbr: convertOpts_.mp3BitrateMode = ableton_core::Mp3BitrateMode::Cbr; break;
        case ConvertHitId::Mp3ModeVbr: convertOpts_.mp3BitrateMode = ableton_core::Mp3BitrateMode::Vbr; break;
        case ConvertHitId::Mp3Rate128: convertOpts_.mp3BitrateKbps = 128; break;
        case ConvertHitId::Mp3Rate192: convertOpts_.mp3BitrateKbps = 192; break;
        case ConvertHitId::Mp3Rate256: convertOpts_.mp3BitrateKbps = 256; break;
        case ConvertHitId::Mp3Rate320: convertOpts_.mp3BitrateKbps = 320; break;
        case ConvertHitId::Mp3Vbr0: convertOpts_.mp3VbrQuality = 0; break;
        case ConvertHitId::Mp3Vbr2: convertOpts_.mp3VbrQuality = 2; break;
        case ConvertHitId::Mp3Vbr4: convertOpts_.mp3VbrQuality = 4; break;
        case ConvertHitId::Mp3Vbr6: convertOpts_.mp3VbrQuality = 6; break;
        case ConvertHitId::Mp3Vbr8: convertOpts_.mp3VbrQuality = 8; break;

        case ConvertHitId::OggQ02: convertOpts_.oggQuality = 0.2f; break;
        case ConvertHitId::OggQ04: convertOpts_.oggQuality = 0.4f; break;
        case ConvertHitId::OggQ06: convertOpts_.oggQuality = 0.6f; break;
        case ConvertHitId::OggQ08: convertOpts_.oggQuality = 0.8f; break;
        case ConvertHitId::OggQ10: convertOpts_.oggQuality = 1.0f; break;

        case ConvertHitId::SrKeep: convertOpts_.targetSampleRate = 0; break;
        case ConvertHitId::Sr441:  convertOpts_.targetSampleRate = 44100; break;
        case ConvertHitId::Sr480:  convertOpts_.targetSampleRate = 48000; break;
        case ConvertHitId::Sr882:  convertOpts_.targetSampleRate = 88200; break;
        case ConvertHitId::Sr960:  convertOpts_.targetSampleRate = 96000; break;
        case ConvertHitId::Sr192:  convertOpts_.targetSampleRate = 192000; break;

        case ConvertHitId::ChKeep:   convertOpts_.channelMode = ableton_core::ChannelMode::Keep; break;
        case ConvertHitId::ChMono:   convertOpts_.channelMode = ableton_core::ChannelMode::Mono; break;
        case ConvertHitId::ChStereo: convertOpts_.channelMode = ableton_core::ChannelMode::Stereo; break;

        case ConvertHitId::RangeFull: convertOpts_.useSelectionOnly = false; break;
        case ConvertHitId::RangeSel:
            if (HasSelection()) {
                convertOpts_.useSelectionOnly = true;
            }
            break;

        case ConvertHitId::NormOff: convertOpts_.normalize = false; break;
        case ConvertHitId::Norm01:  convertOpts_.normalize = true; convertOpts_.normalizeTargetDbfs = -0.1f; break;
        case ConvertHitId::Norm10:  convertOpts_.normalize = true; convertOpts_.normalizeTargetDbfs = -1.0f; break;
        case ConvertHitId::Norm30:  convertOpts_.normalize = true; convertOpts_.normalizeTargetDbfs = -3.0f; break;
        case ConvertHitId::Norm60:  convertOpts_.normalize = true; convertOpts_.normalizeTargetDbfs = -6.0f; break;

        case ConvertHitId::ToggleMarkers:   convertOpts_.preserveMarkers = !convertOpts_.preserveMarkers; break;
        case ConvertHitId::ToggleTags:      convertOpts_.preserveBpmKeyTags = !convertOpts_.preserveBpmKeyTags; break;
        case ConvertHitId::ToggleOverwrite:
            convertOpts_.overwriteExisting = !convertOpts_.overwriteExisting;
            convertStatusText_.clear();
            convertStatusIsError_ = false;
            break;
        case ConvertHitId::ToggleLoadAfter:
            settings_.convertLoadAfter = !settings_.convertLoadAfter;
            settings_.Save();
            break;

        case ConvertHitId::BrowsePath:   BrowseConvertOutputPath(); break;
        case ConvertHitId::StartConvert: StartConvertAsync(); break;
        default: break;
    }
}

void WaveformWindow::DrawConvertOverlay(const LayoutMetrics& layout) {
    // Dim translucent backdrop over the viewer pane
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.54f));
    renderTarget_->FillRectangle(layout.clientRect, brush_.Get());

    const D2D1_RECT_F dlg = ComputeConvertDialogRect(layout);
    const D2D1_ROUNDED_RECT dlgRr = D2D1::RoundedRect(dlg, 8.0f, 8.0f);

    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRoundedRectangle(dlgRr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(dlgRr, brush_.Get(), 1.3f);

    const float pad = 16.0f;
    const float dlgW = dlg.right - dlg.left;
    const float labelColW = (dlgW < 420.0f) ? 68.0f : 88.0f;
    const auto zones = BuildConvertHitZones(dlg);

    auto findZone = [&zones](ConvertHitId id) -> const ConvertHitZone* {
        for (const auto& z : zones) {
            if (z.id == id) return &z;
        }
        return nullptr;
    };

    auto drawPill = [&](ConvertHitId id, const wchar_t* label, bool active, bool accentAction = false) {
        const ConvertHitZone* z = findZone(id);
        if (!z) return;
        const bool hovered = (hoveredConvertItem_ == id) && z->enabled;
        D2D1_COLOR_F bg = theme_.buttonBg;
        D2D1_COLOR_F fg = theme_.textPrimary;
        if (!z->enabled) {
            bg = theme_.buttonDisabled;
            fg = theme_.textDisabled;
        } else if (active || accentAction) {
            bg = theme_.buttonActive;
            fg = D2D1::ColorF(D2D1::ColorF::White);
        } else if (hovered) {
            bg = theme_.buttonHover;
        }
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(z->rect, 4.0f, 4.0f);
        brush_->SetColor(bg);
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());
        if (!active && !accentAction && z->enabled) {
            brush_->SetColor(hovered ? theme_.accent : theme_.border);
            renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);
        }
        brush_->SetColor(fg);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(label, static_cast<UINT32>(std::wcslen(label)), smallBtnFormat_.Get(), z->rect, brush_.Get());
    };

    auto drawRowLabel = [&](float y, const wchar_t* text) {
        brush_->SetColor(theme_.textSecondary);
        leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            text,
            static_cast<UINT32>(std::wcslen(text)),
            leftBodyFormat_.Get(),
            D2D1::RectF(dlg.left + pad, y, dlg.left + pad + labelColW - 6.0f, y + 22.0f),
            brush_.Get());
    };

    auto drawCheckbox = [&](ConvertHitId id, const wchar_t* label, bool checked) {
        const ConvertHitZone* z = findZone(id);
        if (!z) return;
        const bool hovered = (hoveredConvertItem_ == id) && z->enabled;
        if (hovered) {
            brush_->SetColor(theme_.buttonHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(z->rect, 3.0f, 3.0f), brush_.Get());
        }
        const std::wstring text = std::wstring(checked ? L"[✓] " : L"[  ] ") + label;
        brush_->SetColor(z->enabled ? theme_.textPrimary : theme_.textDisabled);
        leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(z->rect.left + 4.0f, z->rect.top, z->rect.right - 2.0f, z->rect.bottom),
            brush_.Get());
    };

    // Header
    headingTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    brush_->SetColor(theme_.textPrimary);
    renderTarget_->DrawTextW(
        L"Convert / Export Audio",
        22,
        headingTextFormat_.Get(),
        D2D1::RectF(dlg.left + pad, dlg.top + 10.0f, dlg.right - pad - 30.0f, dlg.top + 30.0f),
        brush_.Get());

    if (audioBuffer_) {
        const std::wstring chStr = (audioBuffer_->channels == 1)
            ? L"Mono"
            : (audioBuffer_->channels == 2 ? L"Stereo" : std::format(L"{} ch", audioBuffer_->channels));
        const std::wstring sub = std::format(
            L"{}  •  {}  •  {:.1f} kHz  •  {}",
            audioBuffer_->fileName,
            audioBuffer_->formatLabel,
            static_cast<double>(audioBuffer_->sampleRate) / 1000.0,
            chStr);
        brush_->SetColor(theme_.textSecondary);
        leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            sub.c_str(),
            static_cast<UINT32>(sub.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(dlg.left + pad, dlg.top + 30.0f, dlg.right - pad - 30.0f, dlg.top + 48.0f),
            brush_.Get());
    }

    drawPill(ConvertHitId::Close, L"×", false);

    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(dlg.left + pad, dlg.top + 50.0f),
        D2D1::Point2F(dlg.right - pad, dlg.top + 50.0f),
        brush_.Get(),
        1.0f);

    float y = dlg.top + 58.0f;
    constexpr float rowStep = 30.0f;

    // Row 1: Format
    drawRowLabel(y, L"Format");
    drawPill(ConvertHitId::FormatWav,  L"WAV",  convertOpts_.format == ableton_core::ConvertFormat::Wav);
    drawPill(ConvertHitId::FormatFlac, L"FLAC", convertOpts_.format == ableton_core::ConvertFormat::Flac);
    drawPill(ConvertHitId::FormatAiff, L"AIFF", convertOpts_.format == ableton_core::ConvertFormat::Aiff);
    drawPill(ConvertHitId::FormatMp3,  L"MP3",  convertOpts_.format == ableton_core::ConvertFormat::Mp3);
    drawPill(ConvertHitId::FormatOgg,  L"OGG",  convertOpts_.format == ableton_core::ConvertFormat::Ogg);
    y += rowStep;

    // Row 2: Format-specific settings
    if (convertOpts_.format == ableton_core::ConvertFormat::Wav ||
        convertOpts_.format == ableton_core::ConvertFormat::Aiff) {
        drawRowLabel(y, L"Bit Depth");
        drawPill(ConvertHitId::Bit16,  L"16-bit",    convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int16);
        drawPill(ConvertHitId::Bit24,  L"24-bit",    convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int24);
        drawPill(ConvertHitId::Bit32,  L"32-bit",    convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int32);
        drawPill(ConvertHitId::Bit32f, L"32f Float", convertOpts_.bitDepth == ableton_core::PcmBitDepth::Float32);
    } else if (convertOpts_.format == ableton_core::ConvertFormat::Flac) {
        drawRowLabel(y, L"FLAC");
        drawPill(ConvertHitId::Bit16, L"16-bit", convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int16);
        drawPill(ConvertHitId::Bit24, L"24-bit", convertOpts_.bitDepth == ableton_core::PcmBitDepth::Int24);
        if (const auto* decZ = findZone(ConvertHitId::FlacLevelDec)) {
            brush_->SetColor(theme_.textSecondary);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            renderTarget_->DrawTextW(
                L"Comp:",
                5,
                smallBtnFormat_.Get(),
                D2D1::RectF(decZ->rect.left - 44.0f, y, decZ->rect.left - 4.0f, y + 22.0f),
                brush_.Get());
            drawPill(ConvertHitId::FlacLevelDec, L"-", false);
            const std::wstring lvlStr = std::to_wstring(convertOpts_.flacCompressionLevel);
            brush_->SetColor(theme_.textPrimary);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawTextW(
                lvlStr.c_str(),
                static_cast<UINT32>(lvlStr.size()),
                smallBtnFormat_.Get(),
                D2D1::RectF(decZ->rect.right, y, decZ->rect.right + 24.0f, y + 22.0f),
                brush_.Get());
            drawPill(ConvertHitId::FlacLevelInc, L"+", false);
        }
    } else if (convertOpts_.format == ableton_core::ConvertFormat::Mp3) {
        drawRowLabel(y, L"MP3");
        drawPill(ConvertHitId::Mp3ModeCbr, L"CBR", convertOpts_.mp3BitrateMode == ableton_core::Mp3BitrateMode::Cbr);
        drawPill(ConvertHitId::Mp3ModeVbr, L"VBR", convertOpts_.mp3BitrateMode == ableton_core::Mp3BitrateMode::Vbr);
        if (convertOpts_.mp3BitrateMode == ableton_core::Mp3BitrateMode::Cbr) {
            drawPill(ConvertHitId::Mp3Rate128, L"128k", convertOpts_.mp3BitrateKbps == 128);
            drawPill(ConvertHitId::Mp3Rate192, L"192k", convertOpts_.mp3BitrateKbps == 192);
            drawPill(ConvertHitId::Mp3Rate256, L"256k", convertOpts_.mp3BitrateKbps == 256);
            drawPill(ConvertHitId::Mp3Rate320, L"320k", convertOpts_.mp3BitrateKbps == 320);
        } else {
            drawPill(ConvertHitId::Mp3Vbr0, L"V0", convertOpts_.mp3VbrQuality == 0);
            drawPill(ConvertHitId::Mp3Vbr2, L"V2", convertOpts_.mp3VbrQuality == 2);
            drawPill(ConvertHitId::Mp3Vbr4, L"V4", convertOpts_.mp3VbrQuality == 4);
            drawPill(ConvertHitId::Mp3Vbr6, L"V6", convertOpts_.mp3VbrQuality == 6);
            drawPill(ConvertHitId::Mp3Vbr8, L"V8", convertOpts_.mp3VbrQuality == 8);
        }
    } else {
        drawRowLabel(y, L"Quality");
        drawPill(ConvertHitId::OggQ02, L"Q0.2", std::fabs(convertOpts_.oggQuality - 0.2f) < 0.05f);
        drawPill(ConvertHitId::OggQ04, L"Q0.4", std::fabs(convertOpts_.oggQuality - 0.4f) < 0.05f);
        drawPill(ConvertHitId::OggQ06, L"Q0.6", std::fabs(convertOpts_.oggQuality - 0.6f) < 0.05f);
        drawPill(ConvertHitId::OggQ08, L"Q0.8", std::fabs(convertOpts_.oggQuality - 0.8f) < 0.05f);
        drawPill(ConvertHitId::OggQ10, L"Q1.0", std::fabs(convertOpts_.oggQuality - 1.0f) < 0.05f);
    }
    y += rowStep;

    // Row 3: Sample Rate
    drawRowLabel(y, L"Sample Rate");
    drawPill(ConvertHitId::SrKeep, L"Keep",  convertOpts_.targetSampleRate == 0);
    drawPill(ConvertHitId::Sr441,  L"44.1k", convertOpts_.targetSampleRate == 44100);
    drawPill(ConvertHitId::Sr480,  L"48k",   convertOpts_.targetSampleRate == 48000);
    drawPill(ConvertHitId::Sr882,  L"88.2k", convertOpts_.targetSampleRate == 88200);
    drawPill(ConvertHitId::Sr960,  L"96k",   convertOpts_.targetSampleRate == 96000);
    drawPill(ConvertHitId::Sr192,  L"192k",  convertOpts_.targetSampleRate == 192000);
    y += rowStep;

    // Row 4: Channels
    drawRowLabel(y, L"Channels");
    drawPill(ConvertHitId::ChKeep,   L"Keep",   convertOpts_.channelMode == ableton_core::ChannelMode::Keep);
    drawPill(ConvertHitId::ChMono,   L"Mono",   convertOpts_.channelMode == ableton_core::ChannelMode::Mono);
    drawPill(ConvertHitId::ChStereo, L"Stereo", convertOpts_.channelMode == ableton_core::ChannelMode::Stereo);
    if (convertOpts_.format == ableton_core::ConvertFormat::Mp3 &&
        audioBuffer_ && audioBuffer_->sampleRate > 48000 && convertOpts_.targetSampleRate == 0) {
        const float noteLeft = dlg.left + pad + labelColW + 178.0f;
        if (noteLeft + 140.0f <= dlg.right - pad) {
            brush_->SetColor(theme_.marker);
            smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            renderTarget_->DrawTextW(
                L"MP3 auto-resamples to <= 48 kHz",
                31,
                smallBtnFormat_.Get(),
                D2D1::RectF(noteLeft, y, dlg.right - pad, y + 22.0f),
                brush_.Get());
        }
    }
    y += rowStep;

    // Row 5: Range
    drawRowLabel(y, L"Range");
    drawPill(ConvertHitId::RangeFull, L"Full File", !convertOpts_.useSelectionOnly || !HasSelection());
    drawPill(ConvertHitId::RangeSel,  L"Selection", convertOpts_.useSelectionOnly && HasSelection());
    y += rowStep;

    // Row 6: Normalize
    drawRowLabel(y, L"Normalize");
    drawPill(ConvertHitId::NormOff, L"Off",     !convertOpts_.normalize);
    drawPill(ConvertHitId::Norm01,  L"-0.1 dB", convertOpts_.normalize && std::fabs(convertOpts_.normalizeTargetDbfs - (-0.1f)) < 0.1f);
    drawPill(ConvertHitId::Norm10,  L"-1.0 dB", convertOpts_.normalize && std::fabs(convertOpts_.normalizeTargetDbfs - (-1.0f)) < 0.1f);
    drawPill(ConvertHitId::Norm30,  L"-3.0 dB", convertOpts_.normalize && std::fabs(convertOpts_.normalizeTargetDbfs - (-3.0f)) < 0.1f);
    drawPill(ConvertHitId::Norm60,  L"-6.0 dB", convertOpts_.normalize && std::fabs(convertOpts_.normalizeTargetDbfs - (-6.0f)) < 0.1f);
    y += rowStep + 4.0f;

    // Checkboxes (2x2 grid)
    drawCheckbox(ConvertHitId::ToggleMarkers,   L"Preserve cue markers (WAV)",     convertOpts_.preserveMarkers);
    drawCheckbox(ConvertHitId::ToggleTags,      L"Preserve BPM/Key tags",          convertOpts_.preserveBpmKeyTags);
    drawCheckbox(ConvertHitId::ToggleOverwrite, L"Overwrite existing file",        convertOpts_.overwriteExisting);
    drawCheckbox(ConvertHitId::ToggleLoadAfter, L"Load converted file afterwards", settings_.convertLoadAfter);
    y += 24.0f + 32.0f;

    // Save As path box
    brush_->SetColor(theme_.textSecondary);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    renderTarget_->DrawTextW(
        L"Save As (defaults to current folder — click to browse)",
        54,
        leftBodyFormat_.Get(),
        D2D1::RectF(dlg.left + pad, y - 2.0f, dlg.right - pad, y + 14.0f),
        brush_.Get());

    if (const auto* pathZ = findZone(ConvertHitId::BrowsePath)) {
        const bool hovered = (hoveredConvertItem_ == ConvertHitId::BrowsePath) && pathZ->enabled;
        const D2D1_ROUNDED_RECT boxRr = D2D1::RoundedRect(pathZ->rect, 4.0f, 4.0f);
        brush_->SetColor(theme_.canvasBg);
        renderTarget_->FillRoundedRectangle(boxRr, brush_.Get());
        brush_->SetColor(hovered ? theme_.accent : theme_.border);
        renderTarget_->DrawRoundedRectangle(boxRr, brush_.Get(), 1.0f);

        const float browseW = 74.0f;
        const D2D1_RECT_F browseBtnR = D2D1::RectF(pathZ->rect.right - browseW, pathZ->rect.top, pathZ->rect.right, pathZ->rect.bottom);
        const D2D1_ROUNDED_RECT brRr = D2D1::RoundedRect(browseBtnR, 4.0f, 4.0f);
        brush_->SetColor(hovered ? theme_.buttonHover : theme_.buttonBg);
        renderTarget_->FillRoundedRectangle(brRr, brush_.Get());
        brush_->SetColor(theme_.border);
        renderTarget_->DrawRoundedRectangle(brRr, brush_.Get(), 1.0f);
        brush_->SetColor(theme_.textPrimary);
        smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(L"Browse...", 9, smallBtnFormat_.Get(), browseBtnR, brush_.Get());

        // Front-truncate long paths so filename & extension stay clearly visible.
        const D2D1_RECT_F textR = D2D1::RectF(pathZ->rect.left + 8.0f, pathZ->rect.top, browseBtnR.left - 8.0f, pathZ->rect.bottom);
        const float textW = std::max(40.0f, textR.right - textR.left);
        const size_t maxChars = std::max<size_t>(18, static_cast<size_t>(textW / 6.3f));
        std::wstring displayPath = convertOpts_.outputPath;
        if (displayPath.size() > maxChars) {
            displayPath = L"..." + displayPath.substr(displayPath.size() - (maxChars - 3));
        }

        brush_->SetColor(theme_.textPrimary);
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            displayPath.c_str(),
            static_cast<UINT32>(displayPath.size()),
            monoTextFormat_.Get(),
            textR,
            brush_.Get());
    }

    // Footer divider & buttons
    const float footerTop = dlg.bottom - pad - 36.0f;
    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(dlg.left + pad, footerTop),
        D2D1::Point2F(dlg.right - pad, footerTop),
        brush_.Get(),
        1.0f);

    if (!convertStatusText_.empty()) {
        brush_->SetColor(convertStatusIsError_ ? theme_.clipWarning : theme_.accent);
        leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            convertStatusText_.c_str(),
            static_cast<UINT32>(convertStatusText_.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(dlg.left + pad, footerTop + 6.0f, dlg.right - pad - 180.0f, dlg.bottom - pad),
            brush_.Get());
    }

    drawPill(ConvertHitId::CancelConvert, convertBusy_ ? L"Abort" : L"Cancel", false);
    drawPill(ConvertHitId::StartConvert, convertBusy_ ? L"Working..." : L"Convert", false, !convertBusy_);

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
}

void WaveformWindow::CloseOverflowMenu() noexcept {
    openOverflowMenu_ = OverflowMenuKind::None;
    hoveredOverflowItem_ = ButtonId::None;
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

const std::vector<WaveformWindow::OverflowMenuItem>& WaveformWindow::ActiveOverflowItems(
    const LayoutMetrics& layout) const noexcept {
    static const std::vector<OverflowMenuItem> kEmpty;
    if (openOverflowMenu_ == OverflowMenuKind::Row1) {
        return layout.row1Overflow;
    }
    if (openOverflowMenu_ == OverflowMenuKind::Row2) {
        return layout.row2Overflow;
    }
    if (openOverflowMenu_ == OverflowMenuKind::Row3) {
        return layout.row3Overflow;
    }
    return kEmpty;
}

D2D1_RECT_F WaveformWindow::ComputeOverflowMenuRect(const LayoutMetrics& layout) const noexcept {
    const auto& items = ActiveOverflowItems(layout);
    if (items.empty()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }

    constexpr float kPadY = 5.0f;
    constexpr float kRowH = 24.0f;
    constexpr float kSepH = 7.0f;

    float contentH = kPadY * 2.0f;
    size_t maxChars = 14;
    bool anyShortcut = false;
    for (const auto& item : items) {
        if (item.separatorBefore) {
            contentH += kSepH;
        }
        contentH += kRowH;
        size_t len = item.label.size();
        if (settings_.showShortcutHints && !item.shortcut.empty()) {
            anyShortcut = true;
            len += item.shortcut.size() + 3;
        }
        maxChars = std::max(maxChars, len);
    }

    const float estW = static_cast<float>(maxChars) * 6.4f + (anyShortcut ? 44.0f : 38.0f);
    const float maxAllowedW = std::max(150.0f, layout.clientRect.right - 12.0f);
    const float menuW = std::min(maxAllowedW, std::clamp(estW, 178.0f, 276.0f));

    const D2D1_RECT_F anchor = (openOverflowMenu_ == OverflowMenuKind::Row1)
        ? layout.row1OverflowBtnRect
        : ((openOverflowMenu_ == OverflowMenuKind::Row2)
            ? layout.row2OverflowBtnRect
            : layout.row3OverflowBtnRect);

    const float right = std::min(layout.clientRect.right - 6.0f, std::max(anchor.right, 6.0f + menuW));
    const float left = std::max(6.0f, right - menuW);
    const float top = anchor.bottom + 3.0f;
    const float maxBottom = std::max(top + 28.0f, layout.clientRect.bottom - 6.0f);
    return D2D1::RectF(left, top, right, std::min(top + contentH, maxBottom));
}

std::vector<WaveformWindow::OverflowHitZone> WaveformWindow::BuildOverflowHitZones(
    const D2D1_RECT_F& menuRect,
    const std::vector<OverflowMenuItem>& items) const {
    std::vector<OverflowHitZone> zones;
    zones.reserve(items.size());

    constexpr float kPadX = 5.0f;
    constexpr float kPadY = 5.0f;
    constexpr float kRowH = 24.0f;
    constexpr float kSepH = 7.0f;

    float y = menuRect.top + kPadY;
    for (const auto& item : items) {
        if (item.separatorBefore) {
            y += kSepH;
        }
        zones.push_back({
            item.id,
            D2D1::RectF(menuRect.left + kPadX, y, menuRect.right - kPadX, y + kRowH),
            item.enabled
        });
        y += kRowH;
    }
    return zones;
}

WaveformWindow::ButtonId WaveformWindow::HitTestOverflowMenu(
    float dipX,
    float dipY,
    const LayoutMetrics& layout,
    bool& outInsideMenu) const {
    outInsideMenu = false;
    const auto& items = ActiveOverflowItems(layout);
    if (items.empty()) {
        return ButtonId::None;
    }
    const D2D1_RECT_F menuRect = ComputeOverflowMenuRect(layout);
    if (!PointInRect(dipX, dipY, menuRect)) {
        return ButtonId::None;
    }
    outInsideMenu = true;
    const auto zones = BuildOverflowHitZones(menuRect, items);
    for (const auto& z : zones) {
        if (z.enabled && PointInRect(dipX, dipY, z.rect)) {
            return z.id;
        }
    }
    return ButtonId::None;
}

void WaveformWindow::DrawOverflowMenu(const LayoutMetrics& layout) {
    const auto& items = ActiveOverflowItems(layout);
    if (items.empty()) {
        return;
    }

    const D2D1_RECT_F menuRect = ComputeOverflowMenuRect(layout);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(menuRect, 6.0f, 6.0f);

    D2D1_COLOR_F bg = theme_.toolbarBg;
    bg.a = 0.98f;
    brush_->SetColor(bg);
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.15f);

    const auto zones = BuildOverflowHitZones(menuRect, items);
    renderTarget_->PushAxisAlignedClip(menuRect, D2D1_ANTIALIAS_MODE_ALIASED);

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    for (size_t i = 0; i < items.size() && i < zones.size(); ++i) {
        const auto& item = items[i];
        const auto& z = zones[i];

        if (item.separatorBefore) {
            const float sepY = z.rect.top - 3.5f;
            brush_->SetColor(theme_.border);
            renderTarget_->DrawLine(
                D2D1::Point2F(menuRect.left + 8.0f, sepY),
                D2D1::Point2F(menuRect.right - 8.0f, sepY),
                brush_.Get(),
                1.0f);
        }

        const bool hovered = (hoveredOverflowItem_ == item.id) && item.enabled;
        if (item.isDragPill && item.enabled) {
            brush_->SetColor(hovered ? theme_.dragPillHover : theme_.dragPillBg);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(z.rect, 4.0f, 4.0f), brush_.Get());
        } else if (hovered) {
            brush_->SetColor(theme_.buttonHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(z.rect, 4.0f, 4.0f), brush_.Get());
        } else if (item.isAccentAction && item.enabled) {
            D2D1_COLOR_F tint = theme_.buttonActive;
            tint.a = 0.25f;
            brush_->SetColor(tint);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(z.rect, 4.0f, 4.0f), brush_.Get());
        }

        const bool isCheckToggle = (item.id == ButtonId::Loop || item.id == ButtonId::Snap ||
                                    item.id == ButtonId::LoudnessMatch);
        std::wstring text;
        if (isCheckToggle) {
            text = (item.active ? L"✓  " : L"     ") + item.label;
        } else if (item.active && item.id != ButtonId::Play) {
            text = L"•  " + item.label;
        } else {
            text = item.label;
        }

        const float textLeft = z.rect.left + 8.0f;
        const bool showHint = settings_.showShortcutHints && !item.shortcut.empty();
        const float shortcutReserve = showHint ? 66.0f : 6.0f;
        const D2D1_RECT_F labelRect = D2D1::RectF(textLeft, z.rect.top, std::max(textLeft + 10.0f, z.rect.right - shortcutReserve), z.rect.bottom);

        if (!item.enabled) {
            brush_->SetColor(theme_.textDisabled);
        } else if (item.isDragPill) {
            brush_->SetColor(D2D1::ColorF(D2D1::ColorF::White));
        } else if (item.isAccentAction || (item.active && item.id != ButtonId::Play)) {
            brush_->SetColor(theme_.accent);
        } else {
            brush_->SetColor(theme_.textPrimary);
        }

        renderTarget_->DrawTextW(
            text.c_str(),
            static_cast<UINT32>(text.size()),
            leftBodyFormat_.Get(),
            labelRect,
            brush_.Get());

        if (showHint) {
            brush_->SetColor(item.enabled ? theme_.textSecondary : theme_.textDisabled);
            badgeTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            renderTarget_->DrawTextW(
                item.shortcut.c_str(),
                static_cast<UINT32>(item.shortcut.size()),
                badgeTextFormat_.Get(),
                D2D1::RectF(z.rect.right - 64.0f, z.rect.top, z.rect.right - 6.0f, z.rect.bottom),
                brush_.Get());
        }
    }

    renderTarget_->PopAxisAlignedClip();
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
}

void WaveformWindow::DrawUpdateBanner(const LayoutMetrics& layout) {
    if (!updateAvailable_ || layout.updateBannerRect.right <= layout.updateBannerRect.left) {
        return;
    }

    const bool hovered = (hoveredButton_ == ButtonId::UpdateBanner);
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(layout.updateBannerRect, 4.0f, 4.0f);
    brush_->SetColor(hovered ? RgbHex(0xFDE047) : RgbHex(0xFACC15));
    renderTarget_->FillRoundedRectangle(rr, brush_.Get());
    brush_->SetColor(RgbHex(0xA16207));
    renderTarget_->DrawRoundedRectangle(rr, brush_.Get(), 1.0f);

    renderTarget_->PushAxisAlignedClip(layout.updateBannerRect, D2D1_ANTIALIAS_MODE_ALIASED);
    constexpr wchar_t kBannerText[] = L"Update Available";
    brush_->SetColor(D2D1::ColorF(0.05f, 0.05f, 0.05f, 1.0f));
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        kBannerText,
        static_cast<UINT32>(std::wcslen(kBannerText)),
        smallBtnFormat_.Get(),
        layout.updateBannerRect,
        brush_.Get());
    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::StartUpdateCheckAsync(bool manual) {
    if (updateCheckBusy_) {
        return;
    }
    if (updateThread_.joinable()) {
        updateThread_.join();
    }

    auto cancelCtrl = std::make_shared<CancelableWinHttp>();
    updateCancelCtrl_ = cancelCtrl;
    updateCheckBusy_ = true;
    updateStatusText_ = L"Checking GitHub for updates...";
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }

    const HWND targetHwnd = hwnd_;
    updateThread_ = std::jthread([this, cancelCtrl, manual, targetHwnd]() {
        auto res = std::make_unique<UpdateCheckResult>(CheckGitHubForUpdates(cancelCtrl));
        res->manual = manual;

        if (cancelCtrl->cancelled.load(std::memory_order_acquire) || res->cancelled) {
            return;
        }

        {
            std::scoped_lock lock(pendingUpdateMutex_);
            pendingUpdateResult_ = std::move(res);
        }

        if (targetHwnd != nullptr && ::IsWindow(targetHwnd)) {
            ::PostMessageW(targetHwnd, kMsgUpdateCheckComplete, 0, 0);
        }
    });
}

void WaveformWindow::CancelActiveUpdateCheck() {
    if (updateCancelCtrl_) {
        updateCancelCtrl_->Cancel();
    }
    if (updateThread_.joinable()) {
        updateThread_.join();
    }
    updateCancelCtrl_.reset();
    updateCheckBusy_ = false;
    std::scoped_lock lock(pendingUpdateMutex_);
    pendingUpdateResult_.reset();
}

void WaveformWindow::ApplyPendingUpdateResult() {
    std::unique_ptr<UpdateCheckResult> res;
    {
        std::scoped_lock lock(pendingUpdateMutex_);
        res = std::move(pendingUpdateResult_);
    }
    if (updateThread_.joinable()) {
        updateThread_.join();
    }
    updateCancelCtrl_.reset();
    updateCheckBusy_ = false;

    if (!res || res->cancelled) {
        return;
    }

    if (res->ok) {
        settings_.lastUpdateCheckUnix = CurrentUnixTimeSeconds();
        settings_.latestKnownVersion = res->latestVersion;
        settings_.latestDownloadUrl = res->downloadUrl;
        settings_.Save();

        updateAvailable_ = res->updateAvailable;
        updateLatestVersion_ = res->latestVersion;
        updateDownloadUrl_ = res->downloadUrl.empty()
            ? std::wstring(kGitHubReleasesUrl)
            : res->downloadUrl;
        updateStatusText_ = res->statusMessage;
    } else {
        updateStatusText_ = res->statusMessage.empty()
            ? L"Could not reach GitHub (offline?)"
            : res->statusMessage;
    }

    if (res->manual) {
        ShowToast(updateStatusText_, !res->ok);
    }
    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::OpenUrlInBrowser(std::wstring_view url) const {
    if (!url.starts_with(L"https://")) {
        return;
    }
    const std::wstring urlStr(url);
    ::ShellExecuteW(hwnd_, L"open", urlStr.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

} // namespace viewer
