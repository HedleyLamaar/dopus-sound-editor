# Directory Opus 13 + Ableton Live 12 C++20 Plugin Suite

Production-grade **Viewer Plugin DLL**, **companion CLI helper**, and **JScript Add-in** for **Directory Opus 13** (Windows 11 x64) tailored to **Ableton Live 12**.

## Features (Phases 1–4 Complete)
- **Zero File Locking:** Audio files and `.als` sets are read via `CreateFileW` (`FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`) and closed immediately before decoding—never blocking renames, deletes, or drags into Ableton Live 12.
- **Interactive Direct2D Waveform Viewer (`.wav`, `.flac`, `.aiff`, `.mp3`):**
  - Multi-level mipmapped peak + RMS waveform display, stereo L/R split lanes, DPI scaling, Windows 11 dark/light themes.
  - **WASAPI Shared-Mode** event-driven playback (`AUDCLNT_SHAREMODE_SHARED`) running on an MMCSS `"Pro Audio"` thread so auditioning never conflicts with Ableton's ASIO interface.
  - **Region Selection & Zero-Crossing Snap (`Z`):** Click-and-drag selection, resizable edges, seamless selection looping (`L`).
  - **Direct Drag-and-Drop to Ableton Live 12:** Drag **`DRAG -> LIVE`** (or **`Alt + Drag`** inside a selection) to bounce a clean 24-bit `.wav` slice and trigger OLE `DoDragDrop` (`CF_HDROP`).
  - **Quick DSP Toolbar:** `TRIM`, `STRIP`, `NORM` (`Shift`/right-click = -3 dB), `DC`, `SPLIT L/R`, `MONO`, `REV`, `FADE`, `UNDO` (`Ctrl+Z`), atomic `SAVE` (`Ctrl+S`).
  - **Hover Tooltips & Settings Popover (`OPT`):** Persistent INI settings in `%LocalAppData%\DOpusAbletonSuite\settings.ini` to toggle tooltips, default zero-crossing snap, drag micro-fades, and normalize target.
- **`.als` Project X-Ray:** Click any Ableton `.als` set to view Live version, BPM, root scale, track counts, VST3/VST2/AU plugins, and missing sample references inside the Viewer Pane.
- **SQLite WAL Cache & `ableton_cli.exe`:** Caches BPM, Key/Camelot, EBU R128 LUFS, Peak dBFS, format, `.asd` status, and `.als` summaries at `%LocalAppData%\DOpusAbletonSuite\cache.db`, plus batch silence slicing.
- **DOpus 13 Script Add-in (`AbletonSuite.js`):**
  - Sortable custom columns under **Ableton Live**: `BPM`, `Key / Camelot`, `LUFS`, `Peak`, `Rate / Depth`, `.asd Sidecar`, `.als Info`.
  - Auto-renames paired `.asd` sidecars on rename (`OnFileOperationComplete`).
  - Script commands: `AbletonSlice`, `AbletonAnalyzeFolder`, `AbletonCopyWithAsd`, `AbletonMoveWithAsd`, `AbletonDeleteWithAsd`, `AbletonCleanOrphanAsd`.

## Build & Deploy (Windows 11 x64)
Open **x64 Native Tools Command Prompt for VS 2022**:
```bat
cd /d "<repo-path>"
git pull
cmake --preset x64-release
cmake --build --preset x64-release
powershell -ExecutionPolicy Bypass -File "scripts\deploy_plugin.ps1" -SkipBuild
```
Deploys:
- `dopus_ableton_viewer.dll` → `C:\Program Files\GPSoftware\Directory Opus\Viewers\`
- `ableton_cli.exe` → `%AppData%\GPSoftware\Directory Opus\Script AddIns\bin\`
- `AbletonSuite.js` → `%AppData%\GPSoftware\Directory Opus\Script AddIns\`
