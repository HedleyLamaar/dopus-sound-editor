#include "viewer/waveform_window.h"
#include "viewer/ole_drag_drop.h"
#include "ableton_core/cache_db.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cwchar>
#include <cwctype>
#include <format>
#include <iterator>
#include <utility>

namespace viewer {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kWindowClassName[] = L"DOpusAbletonWaveformViewClass";
constexpr float kEdgeHitDip = 6.0f;
constexpr float kMarkerHitDip = 5.0f;
constexpr float kInlineSpecMinWidthDip = 235.0f;
constexpr size_t kMaxUndoDepth = 16;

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
      theme_(DetectSystemTheme()) {
    settings_.Load();
    snapToZeroCrossing_ = settings_.snapZeroCrossing;
}

WaveformWindow::~WaveformWindow() {
    CancelActiveLoad();
    player_.Stop();
    DiscardDeviceResources();
}

void WaveformWindow::LoadFileAsync(std::wstring_view filePath) {
    CancelActiveLoad();
    player_.Stop();
    player_.SetBuffer(nullptr);
    SyncPlaybackTimer(false);

    audioBuffer_.reset();
    alsInfo_.reset();
    alsScrollDip_ = 0.0f;
    alsMaxScrollDip_ = 0.0f;
    undoStack_.clear();
    hasUnsavedEdits_ = false;
    hasSelection_ = false;
    selStartFrame_ = 0;
    selEndFrame_ = 0;
    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    markerDragDirty_ = false;
    infoPopupOpen_ = false;
    toastMessage_.clear();

    currentPath_.assign(filePath);
    const bool isAls = ableton_core::IsAlsExtension(filePath);
    viewMode_ = isAls ? ViewMode::AlsProject : ViewMode::Audio;
    statusMessage_ = isAls ? L"Parsing Ableton Live set (.als)..." : L"Loading audio...";
    loadState_ = LoadState::Loading;
    viewStartFrame_ = 0.0;
    viewEndFrame_ = 0.0;

    if (hwnd_ != nullptr) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }

    const uint64_t generation = loadGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    activeCancelFlag_ = cancelFlag;

    HWND targetHwnd = hwnd_;
    std::wstring pathCopy = currentPath_;

    loadThread_ = std::jthread([this, generation, isAls, cancelFlag = std::move(cancelFlag), pathCopy = std::move(pathCopy), targetHwnd]() {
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
    CancelActiveLoad();
    player_.Stop();
    player_.SetBuffer(nullptr);
    SyncPlaybackTimer(false);

    audioBuffer_.reset();
    alsInfo_.reset();
    alsScrollDip_ = 0.0f;
    alsMaxScrollDip_ = 0.0f;
    undoStack_.clear();
    hasUnsavedEdits_ = false;
    hasSelection_ = false;
    selStartFrame_ = 0;
    selEndFrame_ = 0;
    selectedMarkerIdx_ = -1;
    hoveredMarkerIdx_ = -1;
    draggingMarkerIdx_ = -1;
    markerDragDirty_ = false;
    infoPopupOpen_ = false;
    currentPath_.clear();
    statusMessage_.clear();
    toastMessage_.clear();
    viewMode_ = ViewMode::Audio;
    loadState_ = LoadState::Empty;
    viewStartFrame_ = 0.0;
    viewEndFrame_ = 0.0;

    if (hwnd_ != nullptr && ::IsWindow(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void WaveformWindow::SetDarkMode(bool dark) {
    theme_ = dark ? MakeDarkTheme() : MakeLightTheme();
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
    if (delivery->mode == ViewMode::AlsProject) {
        audioBuffer_.reset();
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
        LoadCachedMarkersIfNeeded();
        selectedMarkerIdx_ = -1;
        hoveredMarkerIdx_ = -1;
        draggingMarkerIdx_ = -1;
        loadState_ = LoadState::Ready;
        statusMessage_.clear();
        ClearSelection();
        ResetViewRange();
        player_.SetBuffer(audioBuffer_);
    } else {
        alsInfo_.reset();
        audioBuffer_.reset();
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

void WaveformWindow::ApplyDspResult(ableton_core::DspResult result, bool clearSelectionAfter) {
    if (!result.Ok()) {
        ShowToast(result.message.empty() ? L"DSP operation skipped." : result.message, true);
        return;
    }

    PushUndoSnapshot();

    const bool wasPlaying = player_.IsPlaying();
    audioBuffer_ = std::move(result.buffer);
    hasUnsavedEdits_ = true;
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
    if (wasPlaying) {
        player_.Play();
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

void WaveformWindow::BeginDragSelectionToAbleton() {
    if (!audioBuffer_ || loadState_ != LoadState::Ready) {
        return;
    }

    const uint64_t startF = HasSelection() ? selStartFrame_ : 0;
    const uint64_t endF = HasSelection() ? selEndFrame_ : audioBuffer_->frameCount;
    const bool microFade = HasSelection() && settings_.microFadesOnDrag;

    std::wstring err;
    const std::wstring bouncePath = ableton_core::BounceSelectionToTempWav(
        *audioBuffer_,
        startF,
        endF,
        microFade,
        err);

    if (bouncePath.empty()) {
        ShowToast(err.empty() ? L"Failed to bounce temp WAV." : err, true);
        return;
    }

    if (::GetCapture() == hwnd_) {
        ::ReleaseCapture();
    }
    pointerMode_ = PointerMode::None;

    const DragDropOutcome outcome = StartOleFileDragDrop(bouncePath);
    if (outcome == DragDropOutcome::Dropped) {
        ShowToast(HasSelection() ? L"Dropped slice (.wav)" : L"Dropped sample (.wav)", false);
    } else if (outcome == DragDropOutcome::Failed) {
        ShowToast(L"Drag-and-drop failed", true);
    }
}

void WaveformWindow::ExecuteSettingsItem(SettingsItem item) {
    switch (item) {
        case SettingsItem::ToggleTooltips:
            settings_.showTooltips = !settings_.showTooltips;
            settings_.Save();
            if (!settings_.showTooltips) {
                HideTooltip();
            }
            ShowToast(settings_.showTooltips ? L"Tooltips: ON" : L"Tooltips: OFF", false);
            break;

        case SettingsItem::ToggleDefaultSnap:
            settings_.snapZeroCrossing = !settings_.snapZeroCrossing;
            snapToZeroCrossing_ = settings_.snapZeroCrossing;
            settings_.Save();
            ShowToast(snapToZeroCrossing_ ? L"Default snap: ON" : L"Default snap: OFF", false);
            break;

        case SettingsItem::ToggleDragFades:
            settings_.microFadesOnDrag = !settings_.microFadesOnDrag;
            settings_.Save();
            ShowToast(settings_.microFadesOnDrag ? L"Drag micro-fades: ON" : L"Drag micro-fades: OFF", false);
            break;

        case SettingsItem::ToggleNormTarget:
            settings_.normalizeTargetDbfs = (settings_.normalizeTargetDbfs <= -2.0f) ? -0.1f : -3.0f;
            settings_.Save();
            ShowToast(std::format(L"Norm target: {:+.1f} dBFS", settings_.normalizeTargetDbfs), false);
            break;

        default:
            break;
    }
}

void WaveformWindow::ResetTooltipTimer(ButtonId hovered) {
    if (!settings_.showTooltips || settingsOpen_ || hovered == ButtonId::None || hovered == ButtonId::InfoBadge) {
        HideTooltip();
        return;
    }
    if (hovered != tooltipButton_) {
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
}

void WaveformWindow::ExecuteButtonAction(ButtonId id, bool shiftHeld) {
    if (id == ButtonId::Settings) {
        settingsOpen_ = !settingsOpen_;
        if (settingsOpen_) {
            infoPopupOpen_ = false;
        }
        hoveredSettingsItem_ = SettingsItem::None;
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (id == ButtonId::InfoBadge) {
        infoPopupOpen_ = !infoPopupOpen_;
        if (infoPopupOpen_) {
            settingsOpen_ = false;
        }
        HideTooltip();
        if (hwnd_ != nullptr) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
        return;
    }

    if (loadState_ != LoadState::Ready || !audioBuffer_) {
        return;
    }

    const uint64_t selA = HasSelection() ? selStartFrame_ : 0;
    const uint64_t selB = HasSelection() ? selEndFrame_ : 0;

    switch (id) {
        case ButtonId::Play:
            player_.TogglePlayPause();
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ButtonId::Loop:
            player_.SetLoopEnabled(!player_.IsLoopEnabled());
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            break;

        case ButtonId::Snap:
            snapToZeroCrossing_ = !snapToZeroCrossing_;
            ShowToast(snapToZeroCrossing_ ? L"Zero-crossing snap: ON" : L"Zero-crossing snap: OFF", false);
            break;

        case ButtonId::DspTrim:
            if (HasSelection()) {
                ApplyDspResult(ableton_core::DspTrimToSelection(*audioBuffer_, selStartFrame_, selEndFrame_), true);
            } else {
                ShowToast(L"Drag on waveform to select a region first", true);
            }
            break;

        case ButtonId::DspStrip:
            ApplyDspResult(ableton_core::DspStripSilence(*audioBuffer_, -48.0f, 5.0f), true);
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
            ApplyDspResult(ableton_core::DspApplyMicroFades(*audioBuffer_, 3.0f, selA, selB), false);
            break;

        case ButtonId::MarkerAdd:
            AddMarkerAtFrame(player_.GetPlayheadFrame());
            break;

        case ButtonId::MarkerDel:
            DeleteSelectedMarker();
            break;

        case ButtonId::Undo:
            PerformUndo();
            break;

        case ButtonId::Save:
            PerformSaveAtomic();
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
            return 0;
        }

        case WM_DESTROY: {
            CancelActiveLoad();
            player_.SetStateCallback(nullptr);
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
            if (renderTarget_) {
                renderTarget_->SetDpi(dpi_, dpi_);
            }
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_SETTINGCHANGE: {
            theme_ = DetectSystemTheme();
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
                if (settings_.showTooltips && !settingsOpen_ && tooltipButton_ != ButtonId::None) {
                    tooltipVisible_ = true;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            break;
        }

        case WM_MOUSELEAVE: {
            hoveredButton_ = ButtonId::None;
            hoveredSettingsItem_ = SettingsItem::None;
            hoveredMarkerIdx_ = -1;
            HideTooltip();
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case kMsgLoadComplete: {
            ApplyPendingLoadResult();
            return 0;
        }

        case kMsgPlaybackState: {
            const bool playing = (wParam != 0);
            SyncPlaybackTimer(playing);
            ::InvalidateRect(hwnd_, nullptr, FALSE);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            ::SetFocus(hwnd_);
            if (viewMode_ == ViewMode::AlsProject) {
                return 0;
            }
            const int pxX = GET_X_LPARAM(lParam);
            const int pxY = GET_Y_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const float y = PxToDip(pxY);
            const bool shiftHeld = (wParam & MK_SHIFT) != 0;
            const bool altHeld = (::GetKeyState(VK_MENU) & 0x8000) != 0;

            const LayoutMetrics layout = ComputeLayout();

            if (settingsOpen_) {
                const D2D1_RECT_F popRect = ComputeSettingsPopoverRect(layout);
                const SettingsItem item = HitTestSettingsItem(x, y, popRect);
                if (item != SettingsItem::None) {
                    ExecuteSettingsItem(item);
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                if (HitTestButton(x, y, layout) == ButtonId::Settings) {
                    settingsOpen_ = false;
                    hoveredSettingsItem_ = SettingsItem::None;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                }
                settingsOpen_ = false;
                hoveredSettingsItem_ = SettingsItem::None;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                if (PointInRect(x, y, popRect)) {
                    return 0;
                }
            }

            const ButtonId btn = HitTestButton(x, y, layout);

            if (btn == ButtonId::Settings || btn == ButtonId::InfoBadge) {
                ExecuteButtonAction(btn, shiftHeld);
                return 0;
            }

            if (infoPopupOpen_) {
                infoPopupOpen_ = false;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }

            if (btn == ButtonId::DragToLive) {
                if (loadState_ == LoadState::Ready) {
                    pointerMode_ = PointerMode::PendingDragToLive;
                    dragAnchorPx_ = POINT{pxX, pxY};
                    ::SetCapture(hwnd_);
                }
                return 0;
            }

            if (btn != ButtonId::None) {
                ExecuteButtonAction(btn, shiftHeld);
                return 0;
            }

            if ((PointInRect(x, y, layout.canvasRect) || PointInRect(x, y, layout.rulerRect)) &&
                loadState_ == LoadState::Ready && audioBuffer_) {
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
                if (HasSelection()) {
                    player_.SeekToFrame(selStartFrame_);
                }
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (pointerMode_ == PointerMode::PendingDragToLive) {
                ShowToast(L"Hold & drag 'DRAG -> LIVE' onto Ableton Live 12", false);
            }

            pointerMode_ = PointerMode::None;
            if (::GetCapture() == hwnd_) {
                ::ReleaseCapture();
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
            // Right-click NORM button normalizes to -3.0 dBFS as a quick shortcut.
            if (HitTestButton(x, y, layout) == ButtonId::DspNormalize) {
                ExecuteButtonAction(ButtonId::DspNormalize, true);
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

        case WM_LBUTTONDBLCLK: {
            if (viewMode_ == ViewMode::AlsProject) {
                return 0;
            }
            const float x = PxToDip(GET_X_LPARAM(lParam));
            const float y = PxToDip(GET_Y_LPARAM(lParam));
            const LayoutMetrics layout = ComputeLayout();
            if (PointInRect(x, y, layout.canvasRect) && loadState_ == LoadState::Ready) {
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
            if (viewMode_ == ViewMode::AlsProject) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                return 0;
            }

            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            ::TrackMouseEvent(&tme);

            const int pxX = GET_X_LPARAM(lParam);
            const int pxY = GET_Y_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const float y = PxToDip(pxY);
            const LayoutMetrics layout = ComputeLayout();

            if (settingsOpen_) {
                const D2D1_RECT_F popRect = ComputeSettingsPopoverRect(layout);
                const SettingsItem item = HitTestSettingsItem(x, y, popRect);
                if (item != hoveredSettingsItem_) {
                    hoveredSettingsItem_ = item;
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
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
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingSelStart && loadState_ == LoadState::Ready) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                SetSelectionFrames(curFrame, selEndFrame_, true);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingSelEnd && loadState_ == LoadState::Ready) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                SetSelectionFrames(selStartFrame_, curFrame, true);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::DraggingMarker && loadState_ == LoadState::Ready &&
                draggingMarkerIdx_ >= 0) {
                const uint64_t curFrame = DipXToFrame(x, layout.canvasRect);
                MoveMarker(static_cast<size_t>(draggingMarkerIdx_), curFrame, true);
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (pointerMode_ == PointerMode::Panning && loadState_ == LoadState::Ready) {
                const float deltaDip = PxToDip(pxX - lastPanX_);
                lastPanX_ = pxX;
                PanByDipDelta(deltaDip);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            // Update hovered marker state and cursor shape for selection edges / markers
            const int hoveredMkr = (loadState_ == LoadState::Ready && audioBuffer_)
                ? HitTestMarker(x, y, layout)
                : -1;
            if (hoveredMkr != hoveredMarkerIdx_) {
                hoveredMarkerIdx_ = hoveredMkr;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }

            bool dummyStart = false;
            if (hoveredMkr >= 0) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
            } else if (loadState_ == LoadState::Ready &&
                       PointInRect(x, y, layout.canvasRect) &&
                       IsNearSelectionEdge(x, layout.canvasRect, dummyStart)) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_SIZEWE));
            } else {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            }

            const ButtonId btn = HitTestButton(x, y, layout);
            if (btn != hoveredButton_) {
                hoveredButton_ = btn;
                ResetTooltipTimer(btn);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (btn != ButtonId::None && !tooltipVisible_) {
                ResetTooltipTimer(btn);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (loadState_ != LoadState::Ready) {
                return 0;
            }
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (viewMode_ == ViewMode::AlsProject) {
                alsScrollDip_ = std::clamp(alsScrollDip_ - static_cast<float>(delta) * 0.35f, 0.0f, alsMaxScrollDip_);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            const bool shiftHeld = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;

            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ::ScreenToClient(hwnd_, &pt);
            const float dipX = PxToDip(pt.x);

            if (shiftHeld) {
                const LayoutMetrics layout = ComputeLayout();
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
            if (loadState_ != LoadState::Ready || viewMode_ != ViewMode::Audio) {
                return 0;
            }
            const bool ctrlHeld = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;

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
                    player_.TogglePlayPause();
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case 'L':
                    player_.SetLoopEnabled(!player_.IsLoopEnabled());
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                    return 0;
                case 'Z':
                    ExecuteButtonAction(ButtonId::Snap, false);
                    return 0;
                case 'M':
                    AddMarkerAtFrame(player_.GetPlayheadFrame());
                    return 0;
                case VK_DELETE:
                case VK_BACK:
                    if (selectedMarkerIdx_ >= 0) {
                        DeleteSelectedMarker();
                    }
                    return 0;
                case VK_ESCAPE:
                    if (settingsOpen_) {
                        settingsOpen_ = false;
                        hoveredSettingsItem_ = SettingsItem::None;
                    } else if (infoPopupOpen_) {
                        infoPopupOpen_ = false;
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
        rtProps.dpiX = dpi_;
        rtProps.dpiY = dpi_;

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
    brush_.Reset();
    renderTarget_.Reset();
}

void WaveformWindow::UpdateDpi(UINT newDpi) noexcept {
    dpi_ = (newDpi > 0) ? static_cast<float>(newDpi) : 96.0f;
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
    constexpr float kRulerH = 20.0f;

    m.clientRect = D2D1::RectF(0.0f, 0.0f, w, h);
    m.transportBarRect = D2D1::RectF(0.0f, 0.0f, w, row1H);
    m.dspBarRect = D2D1::RectF(0.0f, row1H, w, row1H + row2H);

    const bool ready = (loadState_ == LoadState::Ready && audioBuffer_ != nullptr);
    const bool stereo = ready && (audioBuffer_->channels >= 2);
    const bool hasSel = ready && HasSelection();

    // Row 1: Transport & Drag-to-Ableton buttons
    float x = kPad;
    const float r1Top = 5.0f;
    const float r1Bot = row1H - 5.0f;

    auto addRow1Btn = [&](ButtonId id, float width, std::wstring label, bool active, bool enabled, bool isDragPill = false) {
        m.buttons.push_back(ToolbarButton{
            id,
            D2D1::RectF(x, r1Top, x + width, r1Bot),
            std::move(label),
            active,
            enabled,
            isDragPill,
            false
        });
        x += width + 5.0f;
    };

    addRow1Btn(ButtonId::Play, 54.0f, player_.IsPlaying() ? L"PAUSE" : L"PLAY", player_.IsPlaying(), ready);
    addRow1Btn(ButtonId::Loop, 46.0f, L"LOOP", player_.IsLoopEnabled(), ready);
    addRow1Btn(ButtonId::Snap, 48.0f, L"SNAP", snapToZeroCrossing_, ready);
    addRow1Btn(ButtonId::DragToLive, 90.0f, L"DRAG -> LIVE", false, ready, true);

    constexpr float kSettingsW = 42.0f;
    const float settingsLeft = std::max(x + 6.0f, w - kPad - kSettingsW);
    m.buttons.push_back(ToolbarButton{
        ButtonId::Settings,
        D2D1::RectF(settingsLeft, r1Top, settingsLeft + kSettingsW, r1Bot),
        L"OPT",
        settingsOpen_,
        true,
        false,
        false
    });

    const float textMaxRight = std::max(x + 6.0f, settingsLeft - 8.0f);
    m.timeTextRect = D2D1::RectF(x + 6.0f, 0.0f, std::min(x + 210.0f, textMaxRight), row1H);
    m.specTextRect = D2D1::RectF(std::min(m.timeTextRect.right + 6.0f, textMaxRight), 0.0f, textMaxRight, row1H);

    // When the viewer pane is too narrow for the full inline format/rate/peak string,
    // move file info into a bottom-right INFO pill + popup card over the canvas.
    m.compactInfoMode = ready && ((m.specTextRect.right - m.specTextRect.left) < kInlineSpecMinWidthDip);
    if (m.compactInfoMode) {
        m.timeTextRect.right = textMaxRight;
    }

    // Row 2: Quick DSP Toolbar + Markers + Undo / Save
    float dx = kPad;
    const float r2Top = row1H + 4.0f;
    const float r2Bot = row1H + row2H - 4.0f;

    auto addDspBtn = [&](ButtonId id, float width, std::wstring label, bool enabled, bool accent = false) {
        if (dx + width > w - kPad) {
            return;
        }
        m.buttons.push_back(ToolbarButton{
            id,
            D2D1::RectF(dx, r2Top, dx + width, r2Bot),
            std::move(label),
            false,
            enabled,
            false,
            accent
        });
        dx += width + 4.0f;
    };

    const bool hasSelectedMarker = ready &&
        selectedMarkerIdx_ >= 0 &&
        selectedMarkerIdx_ < static_cast<int>(audioBuffer_->markers.size());

    addDspBtn(ButtonId::DspTrim, 42.0f, L"TRIM", hasSel);
    addDspBtn(ButtonId::DspStrip, 46.0f, L"STRIP", ready);
    addDspBtn(ButtonId::DspNormalize, 46.0f, L"NORM", ready);
    addDspBtn(ButtonId::DspDcOffset, 30.0f, L"DC", ready);
    addDspBtn(ButtonId::DspSplitLR, 60.0f, L"SPLIT L/R", stereo);
    addDspBtn(ButtonId::DspMono, 44.0f, L"MONO", stereo);
    addDspBtn(ButtonId::DspReverse, 36.0f, L"REV", ready);
    addDspBtn(ButtonId::DspMicroFade, 42.0f, L"FADE", ready);
    dx += 4.0f;
    addDspBtn(ButtonId::MarkerAdd, 30.0f, L"+M", ready);
    addDspBtn(ButtonId::MarkerDel, 30.0f, L"-M", hasSelectedMarker);
    dx += 6.0f;
    addDspBtn(ButtonId::Undo, 44.0f, L"UNDO", ready && !undoStack_.empty());
    addDspBtn(ButtonId::Save, 44.0f, L"SAVE", ready && hasUnsavedEdits_, hasUnsavedEdits_);

    m.toastTextRect = D2D1::RectF(std::min(dx + 6.0f, w - kPad), row1H, w - kPad, row1H + row2H);

    const float contentTop = row1H + row2H + kPad;
    const float contentBottom = std::max(contentTop + kRulerH + 16.0f, h - kPad);

    m.rulerRect = D2D1::RectF(kPad, contentTop, std::max(kPad + 1.0f, w - kPad), contentTop + kRulerH);
    m.canvasRect = D2D1::RectF(kPad, m.rulerRect.bottom, std::max(kPad + 1.0f, w - kPad), contentBottom);

    if (m.compactInfoMode) {
        constexpr float kBadgeW = 42.0f;
        constexpr float kBadgeH = 18.0f;
        const float badgeRight = m.canvasRect.right - 6.0f;
        const float badgeBottom = m.canvasRect.bottom - 6.0f;
        m.infoBadgeRect = D2D1::RectF(
            std::max(m.canvasRect.left + 4.0f, badgeRight - kBadgeW),
            std::max(m.canvasRect.top + 4.0f, badgeBottom - kBadgeH),
            badgeRight,
            badgeBottom);
        m.buttons.push_back(ToolbarButton{
            ButtonId::InfoBadge,
            m.infoBadgeRect,
            L"INFO",
            infoPopupOpen_,
            true,
            false,
            false
        });
    }

    return m;
}

WaveformWindow::ButtonId WaveformWindow::HitTestButton(
    float dipX,
    float dipY,
    const LayoutMetrics& layout) const noexcept {
    // Test floating InfoBadge first so it takes precedence over anything underneath.
    if (layout.compactInfoMode && PointInRect(dipX, dipY, layout.infoBadgeRect)) {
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
    if (!audioBuffer_ || markerIdx >= audioBuffer_->markers.size()) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const auto& m = audioBuffer_->markers[markerIdx];
    const float mx = FrameToDipX(m.frame, layout.canvasRect);
    const float flagW = std::clamp(static_cast<float>(m.label.size()) * 6.8f + 10.0f, 22.0f, 84.0f);
    return D2D1::RectF(mx, layout.rulerRect.top + 1.0f, mx + flagW, layout.rulerRect.bottom - 1.0f);
}

int WaveformWindow::HitTestMarker(float dipX, float dipY, const LayoutMetrics& layout) const noexcept {
    if (!audioBuffer_ || audioBuffer_->markers.empty()) {
        return -1;
    }
    // Check flag pills on the ruler first (reverse order so top-most/right-most wins on overlap).
    for (size_t i = audioBuffer_->markers.size(); i-- > 0;) {
        const D2D1_RECT_F flag = ComputeMarkerFlagRect(i, layout);
        if (flag.right < layout.rulerRect.left || flag.left > layout.rulerRect.right) {
            continue;
        }
        if (PointInRect(dipX, dipY, flag)) {
            return static_cast<int>(i);
        }
    }
    // Then check vertical marker lines inside the waveform canvas.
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
    viewStartFrame_ = newStart;
    viewEndFrame_ = newStart + span;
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

    if (layout.compactInfoMode && loadState_ == LoadState::Ready && audioBuffer_) {
        DrawInfoBadgeAndPopup(layout);
    } else {
        infoPopupOpen_ = false;
    }

    if (settingsOpen_) {
        DrawSettingsPopover(layout);
    } else if (tooltipVisible_ && settings_.showTooltips) {
        DrawTooltipOverlay(layout);
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
    }
}

void WaveformWindow::DrawButton(const ToolbarButton& btn) {
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(btn.rect, 4.0f, 4.0f);
    const bool hovered = (hoveredButton_ == btn.id) && btn.enabled;

    D2D1_COLOR_F bg = theme_.buttonBg;
    D2D1_COLOR_F fg = theme_.textPrimary;

    if (!btn.enabled) {
        bg = theme_.buttonDisabled;
        fg = theme_.textDisabled;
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

    brush_->SetColor(fg);
    const bool isRow2 = (btn.rect.top >= 30.0f);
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

    // Row 2 background
    brush_->SetColor(theme_.dspBarBg);
    renderTarget_->FillRectangle(layout.dspBarRect, brush_.Get());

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

    for (const auto& btn : layout.buttons) {
        if (btn.id == ButtonId::InfoBadge) {
            continue;
        }
        DrawButton(btn);
    }

    if (loadState_ == LoadState::Ready && audioBuffer_) {
        const double sr = static_cast<double>(audioBuffer_->sampleRate);
        std::wstring timeStr;
        if (HasSelection()) {
            const double selLen = static_cast<double>(selEndFrame_ - selStartFrame_) / sr;
            timeStr = std::format(
                L"SEL {} - {} ({:.2f}s)",
                FormatTimecode(static_cast<double>(selStartFrame_) / sr),
                FormatTimecode(static_cast<double>(selEndFrame_) / sr),
                selLen);
        } else {
            const double curSec = static_cast<double>(player_.GetPlayheadFrame()) / sr;
            timeStr = FormatTimecode(curSec) + L" / " + FormatTimecode(audioBuffer_->durationSeconds);
        }

        brush_->SetColor(HasSelection() ? theme_.accent : theme_.textPrimary);
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            timeStr.c_str(),
            static_cast<UINT32>(timeStr.size()),
            monoTextFormat_.Get(),
            layout.timeTextRect,
            brush_.Get());

        if (!layout.compactInfoMode && (layout.specTextRect.right - layout.specTextRect.left >= kInlineSpecMinWidthDip)) {
            const double kHz = sr / 1000.0;
            const std::wstring chLabel = (audioBuffer_->channels == 1)
                ? L"Mono"
                : (audioBuffer_->channels == 2 ? L"Stereo" : std::format(L"{}ch", audioBuffer_->channels));

            const std::wstring specStr = std::format(
                L"{}  |  {:.1f} kHz  |  {}  |  Peak {:+.1f} dBFS",
                audioBuffer_->formatLabel,
                kHz,
                chLabel,
                audioBuffer_->peakDbfs);

            brush_->SetColor(audioBuffer_->peakLinear >= 0.999f ? theme_.clipWarning : theme_.textSecondary);
            renderTarget_->DrawTextW(
                specStr.c_str(),
                static_cast<UINT32>(specStr.size()),
                badgeTextFormat_.Get(),
                layout.specTextRect,
                brush_.Get());
        }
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

    const uint32_t displayChannels = std::min<uint32_t>(audioBuffer_->channels, 2u);
    const float laneHeight = canvasH / static_cast<float>(displayChannels);
    const int columnCount = std::max(1, static_cast<int>(std::ceil(canvasW)));
    const double framesPerCol = (viewEndFrame_ - viewStartFrame_) / static_cast<double>(columnCount);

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

            brush_->SetColor(theme_.wavePeak);
            renderTarget_->DrawLine(
                D2D1::Point2F(x, clampedTop),
                D2D1::Point2F(x, clampedBot),
                brush_.Get(),
                1.0f);

            const float rmsH = std::clamp(bin.rms, 0.0f, 1.0f) * halfAmp;
            if (rmsH > 0.75f) {
                brush_->SetColor(theme_.waveRms);
                renderTarget_->DrawLine(
                    D2D1::Point2F(x, midY - rmsH),
                    D2D1::Point2F(x, midY + rmsH),
                    brush_.Get(),
                    1.0f);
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
    if (!audioBuffer_ || audioBuffer_->markers.empty()) {
        return;
    }

    const D2D1_RECT_F outerClip = D2D1::RectF(
        layout.rulerRect.left,
        layout.rulerRect.top,
        layout.canvasRect.right,
        layout.canvasRect.bottom);
    renderTarget_->PushAxisAlignedClip(outerClip, D2D1_ANTIALIAS_MODE_ALIASED);

    const D2D1_COLOR_F labelTextDark = RgbHex(0x161618);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);

    for (size_t i = 0; i < audioBuffer_->markers.size(); ++i) {
        const auto& m = audioBuffer_->markers[i];
        const float mx = FrameToDipX(m.frame, layout.canvasRect);
        if (mx < layout.canvasRect.left - 80.0f || mx > layout.canvasRect.right + 4.0f) {
            continue;
        }

        const bool isSelected = (static_cast<int>(i) == selectedMarkerIdx_);
        const bool isHovered = (static_cast<int>(i) == hoveredMarkerIdx_);

        // Vertical marker stem across waveform canvas
        D2D1_COLOR_F stemColor = theme_.marker;
        stemColor.a = (isSelected || isHovered) ? 0.98f : 0.72f;
        brush_->SetColor(stemColor);
        if (mx >= layout.canvasRect.left && mx <= layout.canvasRect.right) {
            renderTarget_->DrawLine(
                D2D1::Point2F(mx, layout.rulerRect.bottom),
                D2D1::Point2F(mx, layout.canvasRect.bottom),
                brush_.Get(),
                isSelected ? 1.75f : 1.0f);
        }

        // Ruler flag pill
        const D2D1_RECT_F flagRect = ComputeMarkerFlagRect(i, layout);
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

        renderTarget_->DrawTextW(
            m.label.c_str(),
            static_cast<UINT32>(m.label.size()),
            smallBtnFormat_.Get(),
            flagRect,
            brush_.Get());
    }

    renderTarget_->PopAxisAlignedClip();
}

void WaveformWindow::DrawInfoBadgeAndPopup(const LayoutMetrics& layout) {
    if (!audioBuffer_) {
        return;
    }

    const bool hovered = (hoveredButton_ == ButtonId::InfoBadge);
    const bool showPopup = infoPopupOpen_ || hovered;

    // Floating INFO pill at bottom-right of waveform canvas
    const D2D1_ROUNDED_RECT pillRr = D2D1::RoundedRect(layout.infoBadgeRect, 4.0f, 4.0f);
    D2D1_COLOR_F pillBg = theme_.toolbarBg;
    pillBg.a = 0.92f;
    brush_->SetColor(infoPopupOpen_ ? theme_.buttonActive : pillBg);
    renderTarget_->FillRoundedRectangle(pillRr, brush_.Get());
    brush_->SetColor((infoPopupOpen_ || hovered) ? theme_.accent : theme_.border);
    renderTarget_->DrawRoundedRectangle(pillRr, brush_.Get(), 1.0f);

    brush_->SetColor(infoPopupOpen_ ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
    smallBtnFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    renderTarget_->DrawTextW(
        L"INFO",
        4,
        smallBtnFormat_.Get(),
        layout.infoBadgeRect,
        brush_.Get());

    if (!showPopup) {
        return;
    }

    const auto& buf = *audioBuffer_;
    const double sr = static_cast<double>(buf.sampleRate);
    const double kHz = sr / 1000.0;
    const std::wstring chLabel = (buf.channels == 1)
        ? L"Mono"
        : (buf.channels == 2 ? L"Stereo" : std::format(L"{} ch", buf.channels));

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
        markerLine = L"Markers: None  (M to add)";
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

    const std::wstring peakLine = std::format(L"Peak: {:+.1f} dBFS", buf.peakDbfs);
    const InfoRow rows[] = {
        {buf.fileName, theme_.textPrimary},
        {std::format(L"{}  |  {:.1f} kHz  |  {}", buf.formatLabel, kHz, chLabel), theme_.textSecondary},
        {bitrateLine, theme_.textSecondary},
        {std::format(L"Length: {}  ({} smp)", FormatTimecode(buf.durationSeconds), buf.frameCount), theme_.textSecondary},
        {peakLine, buf.peakLinear >= 0.999f ? theme_.clipWarning : theme_.textPrimary},
        {markerLine, buf.markers.empty() ? theme_.textSecondary : theme_.marker}
    };

    constexpr float kRowH = 18.0f;
    constexpr float kPadX = 10.0f;
    constexpr float kPadY = 8.0f;
    const float maxCardW = std::max(140.0f, layout.clientRect.right - 16.0f);
    const float cardW = std::min(maxCardW, 248.0f);
    const float cardH = kPadY * 2.0f + static_cast<float>(std::size(rows)) * kRowH;

    const float right = std::min(layout.infoBadgeRect.right, layout.clientRect.right - 6.0f);
    const float left = std::max(6.0f, right - cardW);
    const float bottom = std::max(kPadY * 2.0f + kRowH, layout.infoBadgeRect.top - 5.0f);
    const float top = std::max(6.0f, bottom - cardH);

    const D2D1_RECT_F cardRect = D2D1::RectF(left, top, right, bottom);
    const D2D1_ROUNDED_RECT cardRr = D2D1::RoundedRect(cardRect, 6.0f, 6.0f);

    D2D1_COLOR_F cardBg = theme_.toolbarBg;
    cardBg.a = 0.97f;
    brush_->SetColor(cardBg);
    renderTarget_->FillRoundedRectangle(cardRr, brush_.Get());
    brush_->SetColor(theme_.accent);
    renderTarget_->DrawRoundedRectangle(cardRr, brush_.Get(), 1.1f);

    renderTarget_->PushAxisAlignedClip(cardRect, D2D1_ANTIALIAS_MODE_ALIASED);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    for (size_t i = 0; i < std::size(rows); ++i) {
        const float rowTop = top + kPadY + static_cast<float>(i) * kRowH;
        const D2D1_RECT_F r = D2D1::RectF(left + kPadX, rowTop, right - kPadX, rowTop + kRowH);
        brush_->SetColor(rows[i].color);
        renderTarget_->DrawTextW(
            rows[i].text.c_str(),
            static_cast<UINT32>(rows[i].text.size()),
            (i == 0) ? leftBodyFormat_.Get() : monoTextFormat_.Get(),
            r,
            brush_.Get());
    }

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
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

    brush_->SetColor(theme_.textPrimary);
    renderTarget_->DrawTextW(
        info.fileName.c_str(),
        static_cast<UINT32>(info.fileName.size()),
        headingTextFormat_.Get(),
        D2D1::RectF(pad, 10.0f, w - pad, 34.0f),
        brush_.Get());

    const std::wstring verLine = info.liveVersion.empty() ? L"Ableton Live Set (.als)" : info.liveVersion;
    brush_->SetColor(theme_.accent);
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
    renderTarget_->DrawTextW(
        verLine.c_str(),
        static_cast<UINT32>(verLine.size()),
        leftBodyFormat_.Get(),
        D2D1::RectF(pad, 31.0f, w - pad, 50.0f),
        brush_.Get());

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
    constexpr float kPopW = 240.0f;
    constexpr float kRowH = 26.0f;
    constexpr float kPopH = kRowH * 4.0f + 12.0f;
    const float w = layout.clientRect.right;
    const float right = std::max(kPopW + 8.0f, w - 8.0f);
    const float left = std::max(8.0f, right - kPopW);
    const float top = layout.transportBarRect.bottom + 2.0f;
    return D2D1::RectF(left, top, right, top + kPopH);
}

WaveformWindow::SettingsItem WaveformWindow::HitTestSettingsItem(
    float dipX,
    float dipY,
    const D2D1_RECT_F& popoverRect) const noexcept {
    if (!PointInRect(dipX, dipY, popoverRect)) {
        return SettingsItem::None;
    }
    const float relY = dipY - (popoverRect.top + 6.0f);
    if (relY < 0.0f) {
        return SettingsItem::None;
    }
    const int idx = static_cast<int>(relY / 26.0f);
    switch (idx) {
        case 0: return SettingsItem::ToggleTooltips;
        case 1: return SettingsItem::ToggleDefaultSnap;
        case 2: return SettingsItem::ToggleDragFades;
        case 3: return SettingsItem::ToggleNormTarget;
        default: return SettingsItem::None;
    }
}

std::wstring WaveformWindow::GetTooltipTextForButton(ButtonId id) const {
    switch (id) {
        case ButtonId::Play:
            return L"Play / Pause audition (Space) — WASAPI Shared Mode";
        case ButtonId::Loop:
            return L"Loop playback (L) — loops selected region if active";
        case ButtonId::Snap:
            return L"Snap selection boundaries to zero crossings (Z)";
        case ButtonId::DragToLive:
            return L"Hold & drag to Ableton Live 12 (or Alt+Drag selection)";
        case ButtonId::DspTrim:
            return L"Crop waveform to the highlighted selection";
        case ButtonId::DspStrip:
            return L"Strip leading & trailing silence (-48 dBFS, 5 ms pad)";
        case ButtonId::DspNormalize:
            return std::format(
                L"Normalize peak to {:+.1f} dBFS (Shift / Right-Click = -3.0 dB)",
                settings_.normalizeTargetDbfs);
        case ButtonId::DspDcOffset:
            return L"Remove per-channel DC offset";
        case ButtonId::DspSplitLR:
            return L"Export stereo audio as dual-mono _L.wav & _R.wav";
        case ButtonId::DspMono:
            return L"Sum stereo / multi-channel audio down to mono";
        case ButtonId::DspReverse:
            return L"Reverse selection (or full file)";
        case ButtonId::DspMicroFade:
            return L"Apply 3 ms raised-cosine micro-fades";
        case ButtonId::MarkerAdd:
            return L"Add marker at playhead (M) — drag flag to move";
        case ButtonId::MarkerDel:
            return L"Delete selected marker (Del or right-click flag)";
        case ButtonId::Undo:
            return L"Undo last edit (Ctrl+Z)";
        case ButtonId::Save:
            return L"Atomic 24-bit WAV save (Ctrl+S)";
        case ButtonId::Settings:
            return L"Viewer settings (toggle tooltips, snap, norm target)";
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

    struct RowDef {
        SettingsItem id;
        std::wstring label;
    };
    const RowDef rows[] = {
        {SettingsItem::ToggleTooltips,
         std::wstring(settings_.showTooltips ? L"[✓] " : L"[  ] ") + L"Show button tooltips"},
        {SettingsItem::ToggleDefaultSnap,
         std::wstring(settings_.snapZeroCrossing ? L"[✓] " : L"[  ] ") + L"Default zero-crossing snap"},
        {SettingsItem::ToggleDragFades,
         std::wstring(settings_.microFadesOnDrag ? L"[✓] " : L"[  ] ") + L"Micro-fades on Drag -> Live"},
        {SettingsItem::ToggleNormTarget,
         std::format(L"Norm target: {:+.1f} dBFS  (click)", settings_.normalizeTargetDbfs)}
    };

    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    leftBodyFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    for (size_t i = 0; i < 4; ++i) {
        const float rowTop = pop.top + 6.0f + static_cast<float>(i) * 26.0f;
        const D2D1_RECT_F rowRect = D2D1::RectF(pop.left + 4.0f, rowTop, pop.right - 4.0f, rowTop + 24.0f);
        if (hoveredSettingsItem_ == rows[i].id) {
            brush_->SetColor(theme_.buttonHover);
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, 4.0f, 4.0f), brush_.Get());
        }
        brush_->SetColor(theme_.textPrimary);
        renderTarget_->DrawTextW(
            rows[i].label.c_str(),
            static_cast<UINT32>(rows[i].label.size()),
            leftBodyFormat_.Get(),
            D2D1::RectF(rowRect.left + 8.0f, rowRect.top, rowRect.right - 6.0f, rowRect.bottom),
            brush_.Get());
    }
    leftBodyFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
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
    const float top = std::min(anchor.bottom + 5.0f, layout.clientRect.bottom - kTipH - 4.0f);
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

} // namespace viewer
