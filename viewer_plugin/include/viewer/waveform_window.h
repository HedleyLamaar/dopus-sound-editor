#pragma once

#include "ableton_core/als_parser.h"
#include "ableton_core/audio_buffer.h"
#include "ableton_core/audio_converter.h"
#include "ableton_core/audio_dsp.h"
#include "ableton_core/spectrogram.h"
#include "viewer/app_info.h"
#include "viewer/settings.h"
#include "viewer/theme.h"
#include "viewer/update_checker.h"
#include "viewer/wasapi_player.h"

#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace viewer {

// Hardware-accelerated Direct2D / DirectWrite child HWND hosting an interactive zoomable
// waveform display, STFT spectrogram overlay, zero-crossing region selection, interactive
// cue markers (rename/move/delete/split), OLE drag-and-drop to Ableton Live 12,
// quick DSP actions, .als X-Ray actions, and Shared-Mode WASAPI transport controls.
class WaveformWindow {
public:
    using CustomMessageHook = std::function<bool(
        WaveformWindow& self,
        UINT msg,
        WPARAM wParam,
        LPARAM lParam,
        LRESULT& outResult)>;

    static bool RegisterWindowClass(HINSTANCE instance) noexcept;
    static void UnregisterWindowClass(HINSTANCE instance) noexcept;

    static HWND Create(
        HINSTANCE instance,
        HWND parentWindow,
        const RECT& initialRect,
        bool compactPreviewMode,
        CustomMessageHook customHook = nullptr);

    struct CreateKey {
    private:
        friend class WaveformWindow;
        explicit CreateKey() = default;
    };

    WaveformWindow(CreateKey, bool compactPreviewMode, CustomMessageHook customHook);
    ~WaveformWindow();

    WaveformWindow(const WaveformWindow&) = delete;
    WaveformWindow& operator=(const WaveformWindow&) = delete;

    void LoadFileAsync(std::wstring_view filePath);
    void Clear();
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

    enum class ViewMode {
        Audio,
        AlsProject
    };

    enum class ButtonId {
        None,
        Play,
        Loop,
        AutoPlay,
        Follow,
        Snap,
        PitchBadge,
        LoudnessMatch,
        ClipBadge,
        DragToLive,
        DspTrim,
        DspStrip,
        DspGain,
        DspNormalize,
        DspDcOffset,
        DspSplitLR,
        DspMono,
        DspReverse,
        DspMicroFade,
        MarkerAdd,
        MarkerDel,
        MarkerSplit,
        Undo,
        Save,
        Convert,
        Row1Overflow,
        Row2Overflow,
        Row3Overflow,
        Settings,
        MixerBadge,
        InfoBadge,
        UpdateBanner,
        AlsOpenLive,
        AlsMissingDir,
        AlsCopyList,
        AlsSaveTxt
    };

    enum class ConvertHitId {
        None,
        Close,
        FormatWav,
        FormatFlac,
        FormatAiff,
        FormatMp3,
        FormatOgg,
        Bit16,
        Bit24,
        Bit32,
        Bit32f,
        FlacLevelDec,
        FlacLevelInc,
        Mp3ModeCbr,
        Mp3ModeVbr,
        Mp3Rate128,
        Mp3Rate192,
        Mp3Rate256,
        Mp3Rate320,
        Mp3Vbr0,
        Mp3Vbr2,
        Mp3Vbr4,
        Mp3Vbr6,
        Mp3Vbr8,
        OggQ02,
        OggQ04,
        OggQ06,
        OggQ08,
        OggQ10,
        SrKeep,
        Sr441,
        Sr480,
        Sr882,
        Sr960,
        Sr192,
        ChKeep,
        ChMono,
        ChStereo,
        RangeFull,
        RangeSel,
        NormOff,
        Norm01,
        Norm10,
        Norm30,
        Norm60,
        ToggleMarkers,
        ToggleTags,
        ToggleOverwrite,
        ToggleLoadAfter,
        BrowsePath,
        StartConvert,
        CancelConvert
    };

    enum class SettingsTab {
        General = 0,
        ColorsAndDsp = 1,
        Split = 2,
        About = 3
    };

    enum class WaveformColorSlot {
        PeakFill,
        RmsFill,
        PeakOutline,
        RmsOutline,
        Playhead,
        SelectionEdge,
        SelectionFill
    };

    enum class SettingsHitId {
        None,
        TabGeneral,
        TabColors,
        TabSplit,
        TabAbout,
        ToggleTooltips,
        ToggleShortcutHints,
        ToggleAutoPlay,
        ToggleFollowPlayhead,
        ToggleDefaultSnap,
        ToggleDragFades,
        ToggleLoudnessMatch,
        ToggleAutoSaveTags,
        ToggleConfirmSliceSave,
        CycleThemeMode,
        MarkerMinLoopDec,
        MarkerMinLoopInc,
        InfoFontDec,
        InfoFontInc,
        UiScaleDec,
        UiScaleInc,
        UiScaleReset,
        CycleNormTarget,
        CycleStripThresh,
        CycleStripPad,
        CycleFadeMs,
        ViewModeWave,
        ViewModeOverlay,
        ViewModeSpec,
        WaveStyleFilled,
        WaveStyleOutline,
        WaveStyleBoth,
        ToggleShowWavePeak,
        ToggleShowWaveRms,
        PickPrimaryColor,
        PickSecondaryColor,
        PickPeakOutlineColor,
        PickRmsOutlineColor,
        PickPlayheadColor,
        PickSelectionEdgeColor,
        PickSelectionFillColor,
        ResetColors,
        AboutOpenGitHub,
        AboutOpenUsePolicy,
        AboutCheckUpdate,
        AboutDownloadUpdate
    };

    enum class PointerMode {
        None,
        PendingSelectOrSeek,
        Selecting,
        DraggingSelStart,
        DraggingSelEnd,
        DraggingMarker,
        DraggingMixerVolume,
        DraggingMixerPan,
        DraggingGainSlider,
        LoopingMarkerSegment,
        PendingDragMarkerSegmentToLive,
        PendingDragToLive,
        PendingDragSlices,
        Panning
    };

    enum class GainHitId {
        None,
        Slider,
        StepDown,
        StepUp,
        Reset,
        Apply,
        Cancel
    };

    struct GainHitZone {
        GainHitId id = GainHitId::None;
        D2D1_RECT_F rect{};
    };

    enum class MixerHitId {
        None,
        VolumeSlider,
        PanSlider,
        Reset
    };

    struct MixerHitZone {
        MixerHitId id = MixerHitId::None;
        D2D1_RECT_F rect{};
    };

    struct MarkerSegment {
        int segmentIndex = -1;
        uint64_t startFrame = 0;
        uint64_t endFrame = 0;
        std::wstring label;
        bool valid = false;
    };

    struct MarkerHoldLoopState {
        bool active = false;
        bool isOneShot = false;
        bool wasLoopEnabled = false;
        uint64_t prevPlayhead = 0;
        uint64_t segStart = 0;
        uint64_t segEnd = 0;
        int segIndex = -1;
    };

    struct ToolbarButton {
        ButtonId id = ButtonId::None;
        D2D1_RECT_F rect{};
        std::wstring label;
        bool active = false;
        bool enabled = true;
        bool isDragPill = false;
        bool isAccentAction = false;
        bool isAlert = false;
    };

    struct SettingsHitZone {
        SettingsHitId id = SettingsHitId::None;
        D2D1_RECT_F rect{};
    };

    enum class OverflowMenuKind {
        None,
        Row1,
        Row2,
        Row3
    };

    struct OverflowMenuItem {
        ButtonId id = ButtonId::None;
        std::wstring label;
        std::wstring shortcut;
        bool active = false;
        bool enabled = true;
        bool isDragPill = false;
        bool isAccentAction = false;
        bool separatorBefore = false;
    };

    struct OverflowHitZone {
        ButtonId id = ButtonId::None;
        D2D1_RECT_F rect{};
        bool enabled = true;
    };

    struct ConvertHitZone {
        ConvertHitId id = ConvertHitId::None;
        D2D1_RECT_F rect{};
        bool enabled = true;
    };

    struct PendingLoadDelivery {
        uint64_t generation = 0;
        ViewMode mode = ViewMode::Audio;
        ableton_core::AudioLoadResult audioResult;
        ableton_core::BufferLoudnessStats loudnessStats{};
        std::wstring metadataTagMessage;
        ableton_core::AlsLoadResult alsResult;
    };

    struct LayoutMetrics {
        D2D1_RECT_F clientRect{};
        D2D1_RECT_F transportBarRect{};
        D2D1_RECT_F dspBarRect{};
        D2D1_RECT_F row3BarRect{};
        D2D1_RECT_F bottomBarRect{};
        D2D1_RECT_F timeTextRect{};
        D2D1_RECT_F toastTextRect{};
        D2D1_RECT_F rulerRect{};
        D2D1_RECT_F markerBarRect{};
        bool hasMarkerBar = false;
        D2D1_RECT_F canvasRect{};
        D2D1_RECT_F mixerBadgeRect{};
        D2D1_RECT_F dspGainBtnRect{};
        D2D1_RECT_F clipIndicatorRect{};
        D2D1_RECT_F clipDotRect{};
        D2D1_RECT_F clipPillRect{};
        D2D1_RECT_F infoBadgeRect{};
        D2D1_RECT_F infoSummaryRect{};
        std::wstring infoSummaryText;
        D2D1_RECT_F infoFontDecRect{};
        D2D1_RECT_F infoFontIncRect{};
        D2D1_RECT_F row1OverflowBtnRect{};
        D2D1_RECT_F row2OverflowBtnRect{};
        D2D1_RECT_F row3OverflowBtnRect{};
        D2D1_RECT_F canvasTimeRect{};
        bool timeInCanvasBottomRight = false;
        D2D1_RECT_F updateBannerRect{};
        std::vector<OverflowMenuItem> row1Overflow;
        std::vector<OverflowMenuItem> row2Overflow;
        std::vector<OverflowMenuItem> row3Overflow;
        std::vector<ToolbarButton> buttons;
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK RenameEditSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Direct2D / DirectWrite lifecycle
    HRESULT EnsureDeviceIndependentResources();
    HRESULT EnsureDeviceResources();
    HRESULT RecreateInfoTextFormats();
    void DiscardDeviceResources() noexcept;
    void UpdateDpi(UINT newDpi) noexcept;
    void ApplyEffectiveDpi() noexcept;
    void ApplyCurrentTheme() noexcept;
    void AdjustUiScale(int direction, bool reset = false);
    void AdjustInfoFontSize(float deltaDip);

    // Spectrogram bitmap cache
    void InvalidateSpectrogram() noexcept;
    void EnsureSpectrogramBitmap();

    // Layout & hit testing
    [[nodiscard]] LayoutMetrics ComputeLayout() const;
    [[nodiscard]] std::vector<ToolbarButton> ComputeAlsHeaderButtons(float widthDip) const;
    [[nodiscard]] ButtonId HitTestButton(float dipX, float dipY, const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] D2D1_RECT_F ComputeSettingsPopoverRect(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::vector<SettingsHitZone> BuildSettingsHitZones(const D2D1_RECT_F& popRect) const;
    [[nodiscard]] SettingsHitId HitTestSettings(float dipX, float dipY, const D2D1_RECT_F& popRect) const;
    [[nodiscard]] D2D1_RECT_F ComputeMixerCardRect(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::vector<MixerHitZone> BuildMixerHitZones(
        const D2D1_RECT_F& cardRect,
        D2D1_RECT_F& outVolTrack,
        D2D1_RECT_F& outPanTrack) const;
    [[nodiscard]] MixerHitId HitTestMixer(float dipX, float dipY, const D2D1_RECT_F& cardRect) const;
    void UpdateMixerVolumeFromDipX(float dipX, const D2D1_RECT_F& cardRect) noexcept;
    void UpdateMixerPanFromDipX(float dipX, const D2D1_RECT_F& cardRect) noexcept;
    void OpenGainPopover();
    void CloseGainPopover(bool restoreAudition = true) noexcept;
    void ApplyGainPopover();
    [[nodiscard]] D2D1_RECT_F ComputeGainPopoverRect(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::vector<GainHitZone> BuildGainHitZones(
        const D2D1_RECT_F& popRect,
        D2D1_RECT_F& outSliderTrack) const;
    [[nodiscard]] GainHitId HitTestGain(float dipX, float dipY, const D2D1_RECT_F& popRect) const;
    void UpdateGainDbFromDipX(float dipX, const D2D1_RECT_F& popRect) noexcept;
    [[nodiscard]] float MeasureTextWidthDip(
        std::wstring_view text,
        IDWriteTextFormat* format,
        float maxWidthDip) const noexcept;
    [[nodiscard]] std::wstring FormatFooterSummary(float availWidthDip) const;
    [[nodiscard]] D2D1_RECT_F ComputeMarkerFlagRect(size_t markerIdx, const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] int HitTestMarker(float dipX, float dipY, const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::wstring FormatActiveTimecode() const;
    [[nodiscard]] std::wstring GetTooltipTextForButton(ButtonId id) const;
    [[nodiscard]] bool IsNearSelectionEdge(float dipX, const D2D1_RECT_F& canvas, bool& outIsStart) const noexcept;
    [[nodiscard]] float EffectiveDpi() const noexcept { return dpi_ * settings_.uiScale; }
    [[nodiscard]] float PxToDip(int px) const noexcept { return static_cast<float>(px) * 96.0f / EffectiveDpi(); }
    [[nodiscard]] int DipToPx(float dip) const noexcept { return static_cast<int>(dip * EffectiveDpi() / 96.0f + 0.5f); }

    // Selection & viewport math
    [[nodiscard]] bool HasSelection() const noexcept { return hasSelection_ && selEndFrame_ > selStartFrame_; }
    void ClearSelection() noexcept;
    void SetSelectionFrames(uint64_t a, uint64_t b, bool applyZeroCrossingSnap) noexcept;
    void SyncPlayerRegion() noexcept;
    void SyncAuditionGain() noexcept;
    void RefreshLoudnessStats();
    [[nodiscard]] bool IsClipHoldActive() const noexcept;
    void ResetViewRange() noexcept;
    void ZoomAroundDipX(float dipX, double zoomFactor) noexcept;
    void PanByDipDelta(float dipDeltaX) noexcept;
    void TogglePlaybackWithFollow();
    void ComputeFollowBounds(double& outMaxStart, uint64_t& outRegionStart) const noexcept;
    void SnapViewPlayheadToLeft(uint64_t playFrame) noexcept;
    void OnPlaybackStartedForFollow() noexcept;
    void UpdateFollowPlayhead() noexcept;
    [[nodiscard]] uint64_t DipXToFrame(float dipX, const D2D1_RECT_F& canvas) const noexcept;
    [[nodiscard]] float FrameToDipX(uint64_t frame, const D2D1_RECT_F& canvas) const noexcept;

    // Markers (WAV RIFF cue/labl + SQLite cache fallback)
    void LoadCachedMarkersIfNeeded();
    void PersistMarkersToCache();
    void PushUndoSnapshot();
    void AddMarkerAtFrame(uint64_t frame);
    void DeleteSelectedMarker();
    void DeleteMarkerAtIndex(size_t idx);
    void MoveMarker(size_t idx, uint64_t newFrame, bool applySnap);
    void JumpToMarker(bool next);
    bool SelectAndLoopMarkerSegmentAtFrame(uint64_t frame);
    [[nodiscard]] MarkerSegment ComputeMarkerSegmentAtFrame(uint64_t frame) const noexcept;
    [[nodiscard]] bool ShouldLoopMarkerSegment(uint64_t startFrame, uint64_t endFrame) const noexcept;
    void AdjustMarkerMinLoop(int deltaTenths);
    void BeginMarkerSegmentHoldLoop(const MarkerSegment& seg);
    void UpdateMarkerSegmentHoldLoop(const MarkerSegment& seg);
    void EndMarkerSegmentHoldLoop() noexcept;
    void BeginInlineMarkerRename(size_t idx);
    void CommitInlineMarkerRename(bool cancel);
    void PerformExportSlicesFromMarkers(std::wstring_view targetDir = {}, bool confirmInPlace = false);
    [[nodiscard]] std::wstring PickSlicesDestinationFolder() const;

    // .als X-Ray actions
    void ExecuteAlsAction(ButtonId id);
    [[nodiscard]] std::wstring BuildAlsReportText() const;
    bool CopyTextToClipboard(std::wstring_view text) const;

    // DSP, Undo, Save, Color Picker, and OLE Drag-and-Drop
    void ExecuteButtonAction(ButtonId id, bool shiftHeld, bool rightClick = false);
    void ExecuteSettingsItem(SettingsHitId item);
    void OpenWaveformColorPicker(WaveformColorSlot slot);
    void ApplyDspResult(ableton_core::DspResult result, bool clearSelectionAfter);
    void PerformUndo();
    void PerformSaveAtomic();
    void PerformSplitStereo();
    void BeginDragSelectionToAbleton();
    void BeginDragAllSlices();
    void BeginDragRangeToAbleton(
        uint64_t startFrame,
        uint64_t endFrame,
        std::wstring_view tagSuffix,
        std::wstring_view toastLabel);
    void ShowToast(std::wstring message, bool isError = false);
    void ResetTooltipTimer(ButtonId hovered);
    void HideTooltip() noexcept;

    // Convert / Export overlay actions
    void OpenConvertDialog();
    void CloseConvertDialog() noexcept;
    void UpdateConvertOutputExtension();
    void BrowseConvertOutputPath();
    void StartConvertAsync();
    void CancelActiveConvert();
    void ApplyPendingConvertResult();
    [[nodiscard]] D2D1_RECT_F ComputeConvertDialogRect(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::vector<ConvertHitZone> BuildConvertHitZones(const D2D1_RECT_F& dlg) const;
    [[nodiscard]] ConvertHitId HitTestConvert(float dipX, float dipY, const D2D1_RECT_F& dlg) const;
    void ExecuteConvertItem(ConvertHitId item);

    // Rendering
    void Render();
    void DrawToolbarBars(const LayoutMetrics& layout);
    void DrawButton(const ToolbarButton& btn);
    void DrawGearIcon(const D2D1_RECT_F& rect, const D2D1_COLOR_F& strokeColor, const D2D1_COLOR_F& holeColor);
    void DrawRuler(const LayoutMetrics& layout);
    void DrawWaveform(const LayoutMetrics& layout);
    void DrawMarkers(const LayoutMetrics& layout);
    void DrawBottomFooterAndInfoCard(const LayoutMetrics& layout);
    void DrawMixerCard(const LayoutMetrics& layout);
    void DrawGainPopover(const LayoutMetrics& layout);
    void DrawCenterMessage(const D2D1_RECT_F& rect, std::wstring_view text, bool isError);
    void DrawAlsXRayView();
    void DrawTooltipOverlay(const LayoutMetrics& layout);
    void DrawSelectionTooltipOverlay(const LayoutMetrics& layout);
    void DrawMarkerSegmentTooltipOverlay(const LayoutMetrics& layout);
    void DrawSettingsPopover(const LayoutMetrics& layout);
    void DrawConvertOverlay(const LayoutMetrics& layout);
    void CloseOverflowMenu() noexcept;
    [[nodiscard]] const std::vector<OverflowMenuItem>& ActiveOverflowItems(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] D2D1_RECT_F ComputeOverflowMenuRect(const LayoutMetrics& layout) const noexcept;
    [[nodiscard]] std::vector<OverflowHitZone> BuildOverflowHitZones(const D2D1_RECT_F& menuRect, const std::vector<OverflowMenuItem>& items) const;
    [[nodiscard]] ButtonId HitTestOverflowMenu(float dipX, float dipY, const LayoutMetrics& layout, bool& outInsideMenu) const;
    void DrawOverflowMenu(const LayoutMetrics& layout);
    void DrawUpdateBanner(const LayoutMetrics& layout);

    // Async update checking & browser helper
    void StartUpdateCheckAsync(bool manual);
    void CancelActiveUpdateCheck();
    void ApplyPendingUpdateResult();
    void OpenUrlInBrowser(std::wstring_view url) const;

    // Async load coordination
    void CancelActiveLoad();
    void ApplyPendingLoadResult();
    void SyncPlaybackTimer(bool playing);

    static constexpr UINT kMsgLoadComplete = WM_APP + 0x410;
    static constexpr UINT kMsgPlaybackState = WM_APP + 0x411;
    static constexpr UINT kMsgConvertComplete = WM_APP + 0x412;
    static constexpr UINT kMsgUpdateCheckComplete = WM_APP + 0x413;
    static constexpr UINT_PTR kPlayheadTimerId = 1;
    static constexpr UINT_PTR kToastTimerId = 2;
    static constexpr UINT_PTR kTooltipTimerId = 3;

    HWND hwnd_ = nullptr;
    HWND renameEditHwnd_ = nullptr;
    int renamingMarkerIdx_ = -1;
    bool renameCommitting_ = false;
    bool compactPreviewMode_ = true;
    CustomMessageHook customHook_;

    float dpi_ = 96.0f;
    bool hostDarkHint_ = true;
    ViewerTheme theme_{};

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> uiTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> smallBtnFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> monoTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> badgeTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clipRegularFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> clipBoldFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> centerTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> headingTextFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> leftBodyFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> infoTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> infoBodyFormat_;

    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> spectrogramBitmap_;
    bool spectrogramDirty_ = false;

    // Audio / .als data, loudness stats, undo stack & playback engine
    LoadState loadState_ = LoadState::Empty;
    ViewMode viewMode_ = ViewMode::Audio;
    std::wstring currentPath_;
    std::wstring statusMessage_;
    std::shared_ptr<const ableton_core::AudioBuffer> audioBuffer_;
    ableton_core::BufferLoudnessStats loudnessStats_{};
    std::shared_ptr<const ableton_core::AlsProjectInfo> alsInfo_;
    float alsScrollDip_ = 0.0f;
    float alsMaxScrollDip_ = 0.0f;
    ButtonId hoveredAlsBtn_ = ButtonId::None;
    std::vector<std::shared_ptr<const ableton_core::AudioBuffer>> undoStack_;
    bool hasUnsavedEdits_ = false;
    WasapiPlayer player_;

    // Toast feedback banner
    std::wstring toastMessage_;
    bool toastIsError_ = false;

    // Viewport & selection state
    double viewStartFrame_ = 0.0;
    double viewEndFrame_ = 0.0;
    bool followPausedByUser_ = false;
    bool snapToZeroCrossing_ = true;
    bool hasSelection_ = false;
    uint64_t selStartFrame_ = 0;
    uint64_t selEndFrame_ = 0;

    // Marker interaction state
    int selectedMarkerIdx_ = -1;
    int hoveredMarkerIdx_ = -1;
    int draggingMarkerIdx_ = -1;
    bool markerDragDirty_ = false;
    int hoveredMarkerSegIdx_ = -1;
    uint64_t hoveredMarkerSegStart_ = 0;
    uint64_t hoveredMarkerSegEnd_ = 0;
    MarkerHoldLoopState markerHoldLoop_{};
    bool pendingDragSegValid_ = false;
    uint64_t pendingDragSegStart_ = 0;
    uint64_t pendingDragSegEnd_ = 0;
    std::wstring pendingDragSegLabel_;

    // Pointer, tooltip, info popup, mixer card & settings popover state
    ViewerSettings settings_{};
    bool settingsOpen_ = false;
    SettingsTab settingsTab_ = SettingsTab::General;
    OverflowMenuKind openOverflowMenu_ = OverflowMenuKind::None;
    ButtonId hoveredOverflowItem_ = ButtonId::None;
    bool mixerPopupOpen_ = false;
    MixerHitId hoveredMixerItem_ = MixerHitId::None;
    bool gainPopupOpen_ = false;
    float gainPreviewDb_ = 0.0f;
    GainHitId hoveredGainItem_ = GainHitId::None;
    bool infoPopupOpen_ = false;
    SettingsHitId hoveredSettingsItem_ = SettingsHitId::None;
    bool tooltipVisible_ = false;
    ButtonId tooltipButton_ = ButtonId::None;
    bool hoveringSelection_ = false;
    bool selectionTooltipVisible_ = false;
    bool hoveringMarkerSegment_ = false;
    bool markerSegmentTooltipVisible_ = false;
    D2D1_POINT_2F cursorPosDip_{0.0f, 0.0f};
    std::array<COLORREF, 16> customPalette_{};

    // Convert overlay state & background worker
    bool convertOpen_ = false;
    bool convertBusy_ = false;
    std::wstring convertStatusText_;
    bool convertStatusIsError_ = false;
    ableton_core::ConvertOptions convertOpts_{};
    ConvertHitId hoveredConvertItem_ = ConvertHitId::None;
    std::shared_ptr<std::atomic<bool>> convertCancelFlag_;
    std::jthread convertThread_;
    std::mutex pendingConvertMutex_;
    std::unique_ptr<ableton_core::ConvertResult> pendingConvertResult_;

    // GitHub update checker state & background worker
    bool updateAvailable_ = false;
    bool updateCheckBusy_ = false;
    std::wstring updateLatestVersion_;
    std::wstring updateDownloadUrl_{kGitHubReleasesUrl};
    std::wstring updateStatusText_;
    std::shared_ptr<CancelableWinHttp> updateCancelCtrl_;
    std::jthread updateThread_;
    std::mutex pendingUpdateMutex_;
    std::unique_ptr<UpdateCheckResult> pendingUpdateResult_;

    ButtonId hoveredButton_ = ButtonId::None;
    PointerMode pointerMode_ = PointerMode::None;
    POINT dragAnchorPx_{0, 0};
    uint64_t selectAnchorFrame_ = 0;
    int lastPanX_ = 0;

    // Background load worker synchronization
    std::atomic<uint64_t> loadGeneration_{0};
    std::shared_ptr<std::atomic<bool>> activeCancelFlag_;
    std::jthread loadThread_;
    std::mutex pendingMutex_;
    std::unique_ptr<PendingLoadDelivery> pendingDelivery_;
};

} // namespace viewer
