<img width="366" height="509" alt="image" src="https://github.com/user-attachments/assets/3ccca55e-d361-4034-a1a6-11b06fa35068" />

# DOpus Sound Editor for Ableton v1.1.4 (Windows x64)

Production-grade **Viewer Plugin DLL**, **companion CLI helper**, and **JScript Add-in** for **Directory Opus 13** (**Windows 10 / Windows 11 x64 only**) tailored to **Ableton Live 12**.

- **Author:** Berkeley Goodloe — contact via GitHub ([@HedleyLamaar](https://github.com/HedleyLamaar/dopus-sound-editor/issues))
- **License / Use Policy:** Free to use untouched, provided **AS-IS** with no warranty. Modified versions may not be attributed to Berkeley Goodloe. See [`LICENSE.md`](LICENSE.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
- **Platform:** Windows 10 / Windows 11 **64-bit (x64) only**.

---

## Install (End Users)

1. Download the latest **`DOpusSoundEditorForAbleton-Setup-x64-v1.1.4.exe`** from the [GitHub Releases](https://github.com/HedleyLamaar/dopus-sound-editor/releases) page.
2. Run the setup wizard (requires Administrator privileges to install into `C:\Program Files\GPSoftware\Directory Opus\Viewers\`).
   - Automatically detects your Directory Opus 13 install folder from the registry.
   - Removes any legacy `%AppData%\GPSoftware\Directory Opus\Viewers\dopus_ableton_viewer.dll` copy to prevent duplicates.
   - Safely closes and relaunches Directory Opus (unelevated) if it is running.
   - Checks for the **Microsoft Visual C++ 2015–2022 Redistributable (x64)** and prompts if missing.
3. Optional components during setup:
   - **Viewer Plugin DLL (`dopus_ableton_viewer.dll`)** — required core waveform/X-Ray viewer.
   - **Script Add-in & CLI Helper (`AbletonSuite.js` + `ableton_cli.exe`)** — custom columns, `.asd` sidecar sync, and batch silence slicing.

To uninstall, use **Windows Settings → Apps → Installed apps → DOpus Sound Editor for Ableton**.

---

## Key Features

- **Zero File Locking:** Audio files and `.als` sets are read via `CreateFileW` (`FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`) and closed immediately before decoding—never blocking renames, deletes, or drags into Ableton Live 12.
- **Interactive Direct2D Waveform Viewer (`.wav`, `.flac`, `.aiff`, `.mp3`, `.ogg`):**
  - Multi-level mipmapped peak + RMS waveform with **Filled**, **Outline**, and **Both** (`Filled + Outline`) styles, independent **Show Peak** / **Show RMS** visibility toggles, and mode-aware color customization (**Peak Line**, **Peak Fill**, **RMS Line**, **RMS Fill** — showing only applicable rows, each with a single clickable current-color rectangle — plus always-visible **Playhead**, **Selection Edges**, and **Selection Fill** color rows).
  - Spectrogram heatmap / overlay modes, stereo L/R split lanes, DPI scaling, overall **UI Zoom** (`Ctrl +/-/0`), and Windows dark/light theme matching.
  - **WASAPI Shared-Mode** event-driven playback (`AUDCLNT_SHAREMODE_SHARED`) on an MMCSS `"Pro Audio"` thread—never conflicts with Ableton's ASIO interface. Automatically reverts `PAUSE` back to `PLAY` when non-looped playback finishes.
  - **Autoplay on Select (`AUTO`, `A`):** Optional persistent toggle in the transport bar and **Settings → General** that automatically plays each audio sample as soon as it finishes loading (saved in `settings.ini`).
  - **Zoomed Playhead Follow (`FOLLOW`, `F`):** Persistent toggle (on by default) in the transport bar and **Settings → General**. When zoomed into a sample or selection, starting playback snaps the playhead to the left edge, scrolls smoothly once it reaches the center until reaching the end of the sample/selection, then releases the playhead to the right edge. Manual panning or scrolling pauses following (Ableton Live style) until playback stops/restarts or you click **`FOLLOW`** / press **`F`** to resume.
  - **Persistent Audition Mixer (`MIXER ▴/▾`, bottom-left):** Expandable floating card with smooth **Volume** (`-∞` to `0.0 dB` quadratic taper) and **Pan** (`50L`–`C`–`50R`) audition-only controls saved across sessions in `settings.ini`.
  - **Region Selection & Audio / Zero-Crossing Snap (`Z`):** Click-and-drag selection, resizable edges, tight snapping to non-silent audio bounds plus clean zero-crossings (preserving attack transients and release tails), seamless looping (`L`), varispeed pitch badge, and optional `-14 LUFS` loudness matching.
  - **Interactive Cue Markers & Dedicated Marker Bar (`M` / `Del` / `Ctrl+Shift+M`):** When a sample contains markers, a dedicated 22 DIP **Marker Bar** appears underneath the timeline ruler so marker tags never overlap tick labels. Click+hold on any segment (including before the first marker or after the last) to momentarily loop it, **`Alt + Drag`** a segment to bounce and drop it directly into Ableton Live 12, double-click pills to rename, drag to move, or use the blue **`SLICES`** button to export or drag numbered WAV slices. Configurable **Minimum Marker Loop Length** (**Settings → General**, default `0.4 s`, `0` disables): segments shorter than the minimum play as a clean one-shot instead of looping/oscillating and replay when re-clicked.
  - **Direct Drag-and-Drop to Ableton Live 12:** Hold & drag **`DRAG -> LIVE`** (or **`Alt + Drag`** inside a selection or marker segment) to bounce a clean 24-bit `.wav` slice via OLE `DoDragDrop` (`CF_HDROP`). Hold & drag the blue **`SLICES`** button (no modifier) for context-aware copy-only multi-slice drops: sequential pads in Drum Racks (e.g., `C1, C#1, D1, D#1`), clips in Arrangement/Session View, or WAV copies in Explorer/DOpus folders. **L-click** **`SLICES`** (or `Ctrl+Shift+M`) saves to the source folder with an optional confirmation popup; **R-click** opens a Save As folder picker.
  - **Quick DSP Toolbar & Real-Time `GAIN` Control:** `TRIM`, `STRIP`, **`GAIN`** (floating popover between `STRIP` and `NORM` with ±24 dB real-time audition preview, live projected peak/clip readout, `-0.5`/`+0.5`/`0 dB` controls, `Enter` to apply, `Esc` to cancel), `NORM` (`Shift`/right-click = `-3 dB`), `DC`, `SPLIT L/R`, `MONO`, `REV`, `FADE`, `UNDO` (`Ctrl+Z`), atomic `SAVE` (`Ctrl+S`).
  - **Hardware-Style Live Clip Indicator:** Positioned immediately left of the bottom-footer file info summary (which always stays neutral gray). Features a momentary live LED dot (dark off, glowing red during active playback clipping) and an outlined **`CLIP`** button (gray/regular when off, red fill/white bold when latched). Defaults to off, activates only during live playback if output clips (≥ 0 dBFS), and resets to off when clicked or whenever Gain/Mixer volume is changed.
  - **Audio Converter Overlay (`CONVERT`, `Ctrl+Shift+C`):** Convert or re-export to **WAV, FLAC, AIFF, MP3, or OGG** with customizable sample rate (windowed-sinc resampler), bit depth/compression/bitrate, channels, default save directory set to the current folder, and option to load the converted file afterward.
  - **Responsive Layout & Overflow Menus:** Toolbar buttons collapse cleanly into Row 1 (`▾`) and Row 2 (`MORE ▾`) dropdown menus on narrow panes; `SETTINGS` switches responsively to a vector gear icon; the active timecode relocates into a compact bottom-right waveform badge; the expandable **Info Card** (`INFO ▾/▴`) is right-aligned along the bottom footer with resizable text.
  - **Hover Tooltips & 4-Tab Settings Popover (`General` | `DSP & Colors` | `Split` | `About`):** Persistent INI settings in `%LocalAppData%\DOpusAbletonSuite\settings.ini` including waveform styles, Peak/RMS visibility toggles, mode-aware single-swatch waveform color pickers, lossless auto-save BPM/Key metadata tags, the **Split** save-in-place confirmation toggle and drop guide, Mixer state, and update controls.
- **GitHub Update Checker & Banner:** Automatically checks GitHub Releases (`releases/latest`, falling back to `version.json` on `main`) every 24 hours via WinHTTP (non-blocking). Displays a yellow/black **`Update Available`** banner top-center of the waveform editor when a newer release exists; clicking opens the download page. Manual **Check for Update** and version info live in **Settings → About**.
- **`.als` Project X-Ray:** Click any Ableton `.als` set to inspect Live version, BPM, root scale, track counts, VST3/VST2/AU plugins, and missing sample references inside the Viewer Pane.
- **SQLite WAL Cache & `ableton_cli.exe`:** Caches BPM, Key/Camelot, EBU R128 LUFS, Peak dBFS, format, `.asd` status, and `.als` summaries at `%LocalAppData%\DOpusAbletonSuite\cache.db`, plus batch silence slicing.
- **DOpus 13 Script Add-in (`AbletonSuite.js`):**
  - Sortable custom columns under **Ableton Live**: `BPM`, `Key / Camelot`, `LUFS`, `Peak`, `Rate / Depth`, `.asd Sidecar`, `.als Info`.
  - Auto-renames paired `.asd` sidecars on rename (`OnFileOperationComplete`).
  - Script commands: `AbletonSlice`, `AbletonAnalyzeFolder`, `AbletonCopyWithAsd`, `AbletonMoveWithAsd`, `AbletonDeleteWithAsd`, `AbletonCleanOrphanAsd`.

---

## Build from Source & Package Installer (Windows 10/11 x64)

Prerequisites:
- Visual Studio 2022 / Build Tools with **Desktop development with C++** (x64) + **CMake** + **vcpkg**
- Official GPSoftware Directory Opus Plugin SDK headers (`viewer plugins.h` and `plugin support.h`) copied into `third_party\dopus_sdk\`
- **Inno Setup 6** (automatically installed via `winget` by `scripts\build_installer.ps1` if absent)

Open **x64 Native Tools Command Prompt for VS**:
```bat
cd /d "<repo-path>"
git pull
cmake --preset x64-release
cmake --build --preset x64-release
powershell -ExecutionPolicy Bypass -File "scripts\deploy_plugin.ps1" -SkipBuild
```

To build the distributable x64 installer (`dist\DOpusSoundEditorForAbleton-Setup-x64-v1.1.4.exe`):
```bat
powershell -ExecutionPolicy Bypass -File "scripts\build_installer.ps1" -SkipBuild
```

### Publishing Updates
When releasing a new version:
1. Update the version constants in `viewer_plugin\include\viewer\app_info.h`, `CMakeLists.txt`, `script_addin\AbletonSuite.js`, and `version.json`.
2. Build and generate `dist\DOpusSoundEditorForAbleton-Setup-x64-vX.Y.Z.exe`.
3. Create a GitHub Release tagged **`vX.Y.Z`** and attach the installer `.exe` (existing plugins automatically detect the newer release and show the **Update Available** banner).

---

## Deployed Locations
- `dopus_ableton_viewer.dll` → `C:\Program Files\GPSoftware\Directory Opus\Viewers\`
- `ableton_cli.exe` → `%AppData%\GPSoftware\Directory Opus\Script AddIns\bin\`
- `AbletonSuite.js` → `%AppData%\GPSoftware\Directory Opus\Script AddIns\`
- Settings & cache → `%LocalAppData%\DOpusAbletonSuite\` (`settings.ini`, `cache.db`)
