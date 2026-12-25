#pragma once

#include "ableton_core/audio_buffer.h"
#include "viewer/theme.h"
#include "viewer/wasapi_player.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace viewer {

// Hardware-accelerated Direct2D / DirectWrite child HWND hosting an interactive zoomable
// waveform display and Shared-Mode WASAPI transport controls.
// Instantiated per-HWND so multiple DOpus Viewer Panes and Standalone Viewers never collide.
class WaveformWindow {
public:
    // Optional hook for host-specific messages (e.g., Directory Opus DVPLUGINMSG_*).
    // Return true if the message was handled and set outResult.
    using CustomMessageHook = std::function<bool(
        WaveformWindow& self,
        UINT msg,
        WPARAM wParam,
        LPARAM lParam,
        LRESULT& outResult)>;

    // Registers the Win32 window class (idempotent, safe to call multiple times).
    static bool RegisterWindowClass(HINSTANCE instance) noexcept;
    static void UnregisterWindowClass(HINSTANCE instance) noexcept;

    // Creates a child HWND inside parentWindow and binds a WaveformWindow instance to it.
    static HWND Create(
        HINSTANCE instance,
        HWND parentWindow,
        const RECT& initialRect,
        bool compactPreviewMode,
        CustomMessageHook customHook = nullptr);

    // Passkey restricting direct construction to WaveformWindow::Create while enabling std::make_unique.
    struct CreateKey {
    private:
        friend class WaveformWindow;
        explicit CreateKey() = default;
    };

    WaveformWindow(CreateKey, bool compactPreviewMode, CustomMessageHook customHook);
    ~WaveformWindow();

    WaveformWindow(const WaveformWindow&) = delete;
    WaveformWindow& operator=(const WaveformWindow&) = delete;

    // Begins an asynchronous, non-locking load of an audio file.
    void LoadFileAsync(std::wstring_view filePath);

    // Stops playback and clears the current waveform cleanly (idempotent).
    void Clear();

    // Updates dark/light palette explicitly (also responds automatically to WM_SETTINGCHANGE).
    void SetDarkMode(bool dark);

    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsCompactPreview() const noexcept { return compactPreviewMode_; }

private:
    enum class LoadState {
        Empty,
        Loading,
        Ready,
        Error
    };

    enum class HitTarget {
        None,
        PlayButton,
        LoopButton,
        WaveformCanvas
    };

    struct PendingLoadDelivery {
        uint64_t generation = 0;
        ableton_core::AudioLoadResult result;
    };

    struct LayoutMetrics {
        D2D1_RECT_F clientRect{};
        D2D1_RECT_F toolbarRect{};
        D2D1_RECT_F playBtnRect{};
        D2D1_RECT_F loopBtnRect{};
        D2D1_RECT_F timeTextRect{};
        D2D1_RECT_F specTextRect{};
        D2D1_RECT_F rulerRect{};
        D2D1_RECT_F canvasRect{};
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Direct2D / DirectWrite lifecycle
    HRESULT EnsureDeviceIndependentResources();
    HRESULT EnsureDeviceResources();
    void DiscardDeviceResources() noexcept;
    void UpdateDpi(UINT newDpi) noexcept;

    // Layout & hit testing
    [[nodiscard]] LayoutMetrics ComputeLayout() const noexcept;
    [[nodiscard]] HitTarget HitTest(float dipX, float dipY, const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] float PxToDip(int px) const noexcept { return static_cast<float>(px) * 96.0f / dpi_; }

    // View-window math (horizontal zoom & pan in frames)
    void ResetViewRange() noexcept;
    void ZoomAroundDipX(float dipX, double zoomFactor) noexcept;
    void PanByDipDelta(float dipDeltaX) noexcept;
    [[nodiscard]] uint64_t DipXToFrame(float dipX, const D2D1_RECT_F& canvas) const noexcept;
    [[nodiscard]] float FrameToDipX(uint64_t frame, const D2D1_RECT_F& canvas) const noexcept;

    // Rendering
    void Render();
    void DrawToolbar(const LayoutMetrics& layout);
    void DrawRuler(const LayoutMetrics& layout);
    void DrawWaveform(const LayoutMetrics& layout);
    void DrawCenterMessage(const D2D1_RECT_F& rect, std::wstring_view text, bool isError);

    // Async load coordination
    void CancelActiveLoad();
    void ApplyPendingLoadResult();
    void SyncPlaybackTimer(bool playing);

    static constexpr UINT kMsgLoadComplete = WM_APP + 0x410;
    static constexpr UINT kMsgPlaybackState = WM_APP + 0x411;
    static constexpr UINT_PTR kPlayheadTimerId = 1;

    HWND hwnd_ = nullptr;
    bool compactPreviewMode_ = true;
    CustomMessageHook customHook_;

    float dpi_ = 96.0f;
    ViewerTheme theme_{};

    // Direct2D / DirectWrite resources (RAII ComPtr)
    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> uiTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> monoTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> badgeTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centerTextFormat_;

    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;

    // Audio data & playback engine
    LoadState loadState_ = LoadState::Empty;
    std::wstring currentPath_;
    std::wstring statusMessage_;
    std::shared_ptr<const ableton_core::AudioBuffer> audioBuffer_;
    WasapiPlayer player_;

    // Viewport state (frame range visible across canvas width)
    double viewStartFrame_ = 0.0;
    double viewEndFrame_ = 0.0;

    // Pointer interaction state
    HitTarget hoveredTarget_ = HitTarget::None;
    bool scrubbing_ = false;
    bool panning_ = false;
    int lastPanX_ = 0;

    // Background load worker synchronization
    std::atomic<uint64_t> loadGeneration_{0};
    std::shared_ptr<std::atomic<bool>> activeCancelFlag_;
    std::jthread loadThread_;
    std::mutex pendingMutex_;
    std::unique_ptr<PendingLoadDelivery> pendingDelivery_;
};

} // namespace viewer
