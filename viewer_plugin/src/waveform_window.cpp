#include "viewer/waveform_window.h"

#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <format>
#include <utility>

namespace viewer {

using Microsoft::WRL::ComPtr;

namespace {

constexpr wchar_t kWindowClassName[] = L"DOpusAbletonWaveformViewClass";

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
    wc.hbrBackground = nullptr; // Direct2D paints the entire client area (prevents flicker).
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

    // Ownership transferred to the HWND (freed deterministically in WM_NCDESTROY).
    controller.release();
    return hwnd;
}

WaveformWindow::WaveformWindow(CreateKey, bool compactPreviewMode, CustomMessageHook customHook)
    : compactPreviewMode_(compactPreviewMode),
      customHook_(std::move(customHook)),
      theme_(DetectSystemTheme()) {}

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
    currentPath_.assign(filePath);
    statusMessage_ = L"Loading audio...";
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

    loadThread_ = std::jthread([this, generation, cancelFlag = std::move(cancelFlag), pathCopy = std::move(pathCopy), targetHwnd]() {
        ableton_core::AudioLoadResult loadRes = ableton_core::LoadAudioFileNoLock(pathCopy, cancelFlag.get());

        if (cancelFlag->load(std::memory_order_acquire) || loadRes.cancelled) {
            return;
        }

        {
            std::scoped_lock lock(pendingMutex_);
            pendingDelivery_ = std::make_unique<PendingLoadDelivery>(
                PendingLoadDelivery{generation, std::move(loadRes)});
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
    currentPath_.clear();
    statusMessage_.clear();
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

    if (delivery->result.Ok()) {
        audioBuffer_ = std::move(delivery->result.buffer);
        loadState_ = LoadState::Ready;
        statusMessage_.clear();
        ResetViewRange();
        player_.SetBuffer(audioBuffer_);
    } else {
        audioBuffer_.reset();
        loadState_ = LoadState::Error;
        statusMessage_ = delivery->result.errorMessage.empty()
            ? L"Unable to decode audio file."
            : delivery->result.errorMessage;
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
        ::SetTimer(hwnd_, kPlayheadTimerId, 16, nullptr); // ~60 Hz playhead refresh
    } else {
        ::KillTimer(hwnd_, kPlayheadTimerId);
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
        // Reclaim ownership via unique_ptr for deterministic RAII cleanup.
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
            DiscardDeviceResources();
            return 0;
        }

        case WM_ERASEBKGND:
            return 1; // Direct2D handles full background fill.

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
            break;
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
            const float x = PxToDip(GET_X_LPARAM(lParam));
            const float y = PxToDip(GET_Y_LPARAM(lParam));
            const LayoutMetrics layout = ComputeLayout();
            const HitTarget hit = HitTest(x, y, layout);

            if (hit == HitTarget::PlayButton) {
                if (loadState_ == LoadState::Ready) {
                    player_.TogglePlayPause();
                    ::InvalidateRect(hwnd_, nullptr, FALSE);
                }
            } else if (hit == HitTarget::LoopButton) {
                player_.SetLoopEnabled(!player_.IsLoopEnabled());
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            } else if (hit == HitTarget::WaveformCanvas && loadState_ == LoadState::Ready) {
                scrubbing_ = true;
                ::SetCapture(hwnd_);
                player_.SeekToFrame(DipXToFrame(x, layout.canvasRect));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_LBUTTONUP: {
            if (scrubbing_) {
                scrubbing_ = false;
                if (::GetCapture() == hwnd_) {
                    ::ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            const float x = PxToDip(GET_X_LPARAM(lParam));
            const float y = PxToDip(GET_Y_LPARAM(lParam));
            const LayoutMetrics layout = ComputeLayout();
            if (HitTest(x, y, layout) == HitTarget::WaveformCanvas && loadState_ == LoadState::Ready) {
                ResetViewRange();
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MBUTTONDOWN: {
            if (loadState_ == LoadState::Ready) {
                ::SetFocus(hwnd_);
                panning_ = true;
                lastPanX_ = GET_X_LPARAM(lParam);
                ::SetCapture(hwnd_);
            }
            return 0;
        }

        case WM_MBUTTONUP: {
            if (panning_) {
                panning_ = false;
                if (::GetCapture() == hwnd_) {
                    ::ReleaseCapture();
                }
            }
            return 0;
        }

        case WM_MOUSEMOVE: {
            const int pxX = GET_X_LPARAM(lParam);
            const int pxY = GET_Y_LPARAM(lParam);
            const float x = PxToDip(pxX);
            const float y = PxToDip(pxY);
            const LayoutMetrics layout = ComputeLayout();

            if (scrubbing_ && loadState_ == LoadState::Ready) {
                player_.SeekToFrame(DipXToFrame(x, layout.canvasRect));
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            if (panning_ && loadState_ == LoadState::Ready) {
                const float deltaDip = PxToDip(pxX - lastPanX_);
                lastPanX_ = pxX;
                PanByDipDelta(deltaDip);
                ::InvalidateRect(hwnd_, nullptr, FALSE);
                return 0;
            }

            const HitTarget hit = HitTest(x, y, layout);
            if (hit != hoveredTarget_) {
                hoveredTarget_ = hit;
                ::InvalidateRect(hwnd_, nullptr, FALSE);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            if (loadState_ != LoadState::Ready) {
                return 0;
            }
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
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
            if (loadState_ != LoadState::Ready) {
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
                case VK_HOME:
                    player_.SeekToFrame(0);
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
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_SEMI_BOLD,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            12.0f,
            L"en-US",
            &uiTextFormat_);
        if (FAILED(hr)) {
            return hr;
        }
        uiTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        uiTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!monoTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Consolas",
            nullptr,
            DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            11.5f,
            L"en-US",
            &monoTextFormat_);
        if (FAILED(hr)) {
            return hr;
        }
        monoTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        monoTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!badgeTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            11.0f,
            L"en-US",
            &badgeTextFormat_);
        if (FAILED(hr)) {
            return hr;
        }
        badgeTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        badgeTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        badgeTextFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }

    if (!centerTextFormat_) {
        HRESULT hr = dwriteFactory_->CreateTextFormat(
            L"Segoe UI",
            nullptr,
            DWRITE_FONT_WEIGHT_NORMAL,
            DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL,
            13.0f,
            L"en-US",
            &centerTextFormat_);
        if (FAILED(hr)) {
            return hr;
        }
        centerTextFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        centerTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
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

WaveformWindow::LayoutMetrics WaveformWindow::ComputeLayout() const noexcept {
    LayoutMetrics m{};
    RECT rc{};
    if (hwnd_ != nullptr) {
        ::GetClientRect(hwnd_, &rc);
    }
    const float w = std::max(1.0f, PxToDip(rc.right - rc.left));
    const float h = std::max(1.0f, PxToDip(rc.bottom - rc.top));

    constexpr float kPad = 8.0f;
    const float toolbarH = compactPreviewMode_ ? 36.0f : 42.0f;
    constexpr float kRulerH = 20.0f;

    m.clientRect = D2D1::RectF(0.0f, 0.0f, w, h);
    m.toolbarRect = D2D1::RectF(0.0f, 0.0f, w, toolbarH);

    const float btnH = toolbarH - 12.0f;
    const float btnTop = 6.0f;
    m.playBtnRect = D2D1::RectF(kPad, btnTop, kPad + 58.0f, btnTop + btnH);
    m.loopBtnRect = D2D1::RectF(m.playBtnRect.right + 6.0f, btnTop, m.playBtnRect.right + 58.0f, btnTop + btnH);

    m.timeTextRect = D2D1::RectF(m.loopBtnRect.right + 12.0f, 0.0f, m.loopBtnRect.right + 150.0f, toolbarH);
    m.specTextRect = D2D1::RectF(std::min(m.timeTextRect.right + 8.0f, w - kPad), 0.0f, w - kPad, toolbarH);

    const float contentTop = toolbarH + kPad;
    const float contentBottom = std::max(contentTop + kRulerH + 16.0f, h - kPad);

    m.rulerRect = D2D1::RectF(kPad, contentTop, std::max(kPad + 1.0f, w - kPad), contentTop + kRulerH);
    m.canvasRect = D2D1::RectF(kPad, m.rulerRect.bottom, std::max(kPad + 1.0f, w - kPad), contentBottom);
    return m;
}

WaveformWindow::HitTarget WaveformWindow::HitTest(
    float dipX,
    float dipY,
    const LayoutMetrics& layout) const noexcept {
    if (PointInRect(dipX, dipY, layout.playBtnRect)) {
        return HitTarget::PlayButton;
    }
    if (PointInRect(dipX, dipY, layout.loopBtnRect)) {
        return HitTarget::LoopButton;
    }
    if (PointInRect(dipX, dipY, layout.canvasRect) || PointInRect(dipX, dipY, layout.rulerRect)) {
        return HitTarget::WaveformCanvas;
    }
    return HitTarget::None;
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

    DrawToolbar(layout);

    // Draw outer container for ruler + waveform canvas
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
    } else if (loadState_ == LoadState::Loading) {
        DrawCenterMessage(outerBox, statusMessage_, false);
    } else if (loadState_ == LoadState::Error) {
        DrawCenterMessage(outerBox, statusMessage_, true);
    } else {
        DrawCenterMessage(outerBox, L"Select a WAV, FLAC, AIFF, or MP3 sample to inspect and audition.", false);
    }

    brush_->SetColor(theme_.border);
    renderTarget_->DrawRectangle(outerBox, brush_.Get(), 1.0f);

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
    }
}

void WaveformWindow::DrawToolbar(const LayoutMetrics& layout) {
    brush_->SetColor(theme_.toolbarBg);
    renderTarget_->FillRectangle(layout.toolbarRect, brush_.Get());

    brush_->SetColor(theme_.border);
    renderTarget_->DrawLine(
        D2D1::Point2F(layout.toolbarRect.left, layout.toolbarRect.bottom - 0.5f),
        D2D1::Point2F(layout.toolbarRect.right, layout.toolbarRect.bottom - 0.5f),
        brush_.Get(),
        1.0f);

    const bool isPlaying = player_.IsPlaying();
    const bool isLooping = player_.IsLoopEnabled();

    // Play / Pause pill button
    {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(layout.playBtnRect, 4.0f, 4.0f);
        D2D1_COLOR_F bg = isPlaying
            ? theme_.buttonActive
            : (hoveredTarget_ == HitTarget::PlayButton ? theme_.buttonHover : theme_.buttonBg);
        brush_->SetColor(bg);
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());

        brush_->SetColor(isPlaying ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        const std::wstring label = isPlaying ? L"PAUSE" : L"PLAY";
        uiTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            label.c_str(),
            static_cast<UINT32>(label.size()),
            uiTextFormat_.Get(),
            layout.playBtnRect,
            brush_.Get());
    }

    // Loop toggle pill button
    {
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(layout.loopBtnRect, 4.0f, 4.0f);
        D2D1_COLOR_F bg = isLooping
            ? theme_.buttonActive
            : (hoveredTarget_ == HitTarget::LoopButton ? theme_.buttonHover : theme_.buttonBg);
        brush_->SetColor(bg);
        renderTarget_->FillRoundedRectangle(rr, brush_.Get());

        brush_->SetColor(isLooping ? D2D1::ColorF(D2D1::ColorF::White) : theme_.textPrimary);
        constexpr wchar_t kLoopLabel[] = L"LOOP";
        uiTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        renderTarget_->DrawTextW(
            kLoopLabel,
            static_cast<UINT32>(std::wcslen(kLoopLabel)),
            uiTextFormat_.Get(),
            layout.loopBtnRect,
            brush_.Get());
    }

    // Timecode and audio specs when ready
    if (loadState_ == LoadState::Ready && audioBuffer_) {
        const double curSec = static_cast<double>(player_.GetPlayheadFrame()) /
                              static_cast<double>(audioBuffer_->sampleRate);
        const std::wstring timeStr = FormatTimecode(curSec) + L" / " + FormatTimecode(audioBuffer_->durationSeconds);

        brush_->SetColor(theme_.textPrimary);
        monoTextFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        renderTarget_->DrawTextW(
            timeStr.c_str(),
            static_cast<UINT32>(timeStr.size()),
            monoTextFormat_.Get(),
            layout.timeTextRect,
            brush_.Get());

        if (layout.specTextRect.right - layout.specTextRect.left > 80.0f) {
            const double kHz = static_cast<double>(audioBuffer_->sampleRate) / 1000.0;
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

        // Ruler tick + subtle vertical grid line through canvas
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

        // Channel separator for stereo
        if (ch > 0) {
            brush_->SetColor(theme_.border);
            renderTarget_->DrawLine(
                D2D1::Point2F(canvas.left, laneTop),
                D2D1::Point2F(canvas.right, laneTop),
                brush_.Get(),
                1.0f);
        }

        // Zero-amplitude center axis
        brush_->SetColor(theme_.centerLine);
        renderTarget_->DrawLine(
            D2D1::Point2F(canvas.left, midY),
            D2D1::Point2F(canvas.right, midY),
            brush_.Get(),
            1.0f);

        // Draw peak envelope and brighter RMS core per DIP column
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

            // Peak bar (minVal..maxVal)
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

            // Inner RMS bar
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

        // Subtle L / R badge for stereo tracks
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

    // Playhead cursor line + top caret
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

void WaveformWindow::DrawCenterMessage(const D2D1_RECT_F& rect, std::wstring_view text, bool isError) {
    brush_->SetColor(isError ? theme_.clipWarning : theme_.textSecondary);
    renderTarget_->DrawTextW(
        text.data(),
        static_cast<UINT32>(text.size()),
        centerTextFormat_.Get(),
        rect,
        brush_.Get());
}

} // namespace viewer
