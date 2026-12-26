<img width="731" height="1018" alt="image" src="https://github.com/user-attachments/assets/3ccca55e-d361-4034-a1a6-11b06fa35068" />

# DOpus Sound Editor for Ableton v1.0.0 (Windows x64)

Production-grade **Viewer Plugin DLL**, **companion CLI helper**, and **JScript Add-in** for **Directory Opus 13** (**Windows 10 / Windows 11 x64 only**) tailored to **Ableton Live 12**.

- **Author:** Berkeley Goodloe — contact via GitHub ([@HedleyLamaar](https://github.com/HedleyLamaar/dopus-sound-editor/issues))
- **License / Use Policy:** Free to use untouched, provided **AS-IS** with no warranty. Modified versions may not be attributed to Berkeley Goodloe. See [`LICENSE.md`](LICENSE.md) and [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
- **Platform:** Windows 10 / Windows 11 **64-bit (x64) only**.

---

## Install (End Users)

1. Download the latest **`DOpusSoundEditorForAbleton-Setup-x64-v1.0.0.exe`** from the [GitHub Releases](https://github.com/HedleyLamaar/dopus-sound-editor/releases) page.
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
  - Multi-level mipmapped peak + RMS waveform, spectrogram heatmap / overlay modes, stereo L/R split lanes, DPI scaling, overall **UI Zoom** (`Ctrl +/-/0`), and Windows dark/light theme matching.
  - **WASAPI Shared-Mode** event-driven playback (`AUDCLNT_SHAREMODE_SHARED`) on an MMCSS `"Pro Audio"` thread—never conflicts with Ableton's ASIO interface.
  - **Region Selection & Zero-Crossing Snap (`Z`):** Click-and-drag selection, resizable edges, seamless looping (`L`), varispeed pitch badge, and optional `-14 LUFS` loudness matching.
  - **Interactive Cue Markers (`M` / `Del` / `Ctrl+Shift+M`):** Add, drag to move, double-click to rename, delete, embed in saved `.wav` files, or split into numbered WAV slices.
  - **Direct Drag-and-Drop to Ableton Live 12:** Hold & drag **`DRAG -> LIVE`** (or **`Alt + Drag`** inside a selection) to bounce a clean 24-bit `.wav` slice via OLE `DoDragDrop` (`CF_HDROP`).
  - **Quick DSP Toolbar:** `TRIM`, `STRIP`, `NORM` (`Shift`/right-click = `-3 dB`), `DC`, `SPLIT L/R`, `MONO`, `REV`, `FADE`, `UNDO` (`Ctrl+Z`), atomic `SAVE` (`Ctrl+S`).
  - **Audio Converter Overlay (`CONVERT`, `Ctrl+Shift+C`):** Convert or re-export to **WAV, FLAC, AIFF, MP3, or OGG** with customizable sample rate (windowed-sinc resampler), bit depth/compression/bitrate, channels, default save directory set to the current folder, and option to load the converted file afterward.
  - **Responsive Layout & Overflow Menus:** Toolbar buttons collapse cleanly into Row 1 (`▾`) and Row 2 (`MORE ▾`) dropdown menus on narrow panes; `SETTINGS` switches responsively to a vector gear icon; the active timecode relocates into a compact bottom-right waveform badge; the expandable **Info Card** (`INFO ▾/▴`) is right-aligned along the bottom footer with resizable text.
  - **Hover Tooltips & 3-Tab Settings Popover (`General` | `DSP & Colors` | `About`):** Persistent INI settings in `%LocalAppData%\DOpusAbletonSuite\settings.ini` including waveform primary/secondary color pickers, lossless auto-save BPM/Key metadata tags, and update controls.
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

To build the distributable x64 installer (`dist\DOpusSoundEditorForAbleton-Setup-x64-v1.0.0.exe`):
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
