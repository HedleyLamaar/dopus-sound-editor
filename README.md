# Directory Opus 13 + Ableton Live 12 C++20 Plugin Suite (Phase 1 MVP)

Hardware-accelerated **Direct2D/DirectWrite** audio waveform viewer and lock-free **WASAPI Shared-Mode** audition engine built for **Directory Opus 13** (Windows 11 x64) and **Ableton Live 12**.

## Phase 1 Features Included
- **Zero File Locking:** Audio files are read into memory via `CreateFileW` (`FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE`) and the OS handle is closed immediately before decoding—so renaming, deleting, or dragging samples into Ableton Live 12 never hits a sharing violation.
- **Unified Codec Support (`libsndfile[mpeg]`):** Decodes `.wav`, `.flac`, `.aiff`/`.aif`, and `.mp3` from memory via `sf_open_virtual`.
- **Direct2D / DirectWrite Waveform UI:** Multi-level mipmapped peak + RMS waveform rendering, stereo L/R split lanes, DPI scaling (`GetDpiForWindow` / `WM_DPICHANGED`), Windows 11 dark/light theme support, cursor-centered mouse-wheel zoom, horizontal pan (`Shift+Wheel` or middle-drag), click/drag scrubbing, and double-click zoom reset.
- **WASAPI Shared-Mode Auditioning:** Event-driven playback on a dedicated MMCSS `"Pro Audio"` thread (`AUDCLNT_SHAREMODE_SHARED | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM`) so auditioning never conflicts with Ableton Live's ASIO interface.
- **Standalone Sandbox (`waveform_sandbox.exe`):** Test Direct2D rendering and WASAPI playback immediately in Visual Studio without installing the DOpus SDK or restarting Directory Opus.

## Prerequisites (Windows 11 x64)
1. **Visual Studio 2022** (Desktop development with C++, MSVC x64, CMake & Ninja).
2. **vcpkg** with `VCPKG_ROOT` set in your environment variables.
3. **Directory Opus Plugin SDK** *(required only for `dopus_ableton_viewer.dll`; optional for `waveform_sandbox.exe`)*:
   - Download the official **Plugin SDK** from https://www.gpsoft.com.au/DScripts/download.asp
   - Copy `viewer plugins.h` (and `plugin support.h`) into `third_party/dopus_sdk/`.

## Quick Start (x64 Native Tools Command Prompt for VS 2022)
Open **x64 Native Tools Command Prompt for VS 2022** from the Windows Start Menu (this sets up the 64-bit C++ compiler automatically).

### 1. Build (Sandbox + DOpus DLL)
```powershell
cmake --preset x64-release
cmake --build --preset x64-release
```

### 2. Test Immediately in the Standalone Sandbox
```powershell
.\out\build\x64-release\waveform_sandbox.exe "C:\Path\To\Your\Sample.wav"
```
- Drag and drop any `.wav`, `.flac`, `.aiff`, or `.mp3` onto the window, or press `Ctrl+O`.
- Controls: `Space` = Play/Pause, `L` = Loop, `Home` = Rewind, `Mouse Wheel` = Zoom at cursor, `Shift+Wheel` / `Middle-Drag` = Pan, `Double-Click` / `0` = Reset Zoom.

### 3. Deploy to Directory Opus 13
Once `third_party/dopus_sdk/viewer plugins.h` is in place:
```powershell
.\scripts\deploy_plugin.ps1
```
This closes `dopus.exe` cleanly via `dopusrt.exe /cmd Close Program`, copies `dopus_ableton_viewer.dll` to `%AppData%\GPSoftware\Directory Opus\Viewers\`, and relaunches Directory Opus 13.

> **Tip:** In Directory Opus 13, verify the plugin appears under **Preferences → Viewer → Plugins** as **Ableton Waveform Viewer**, and ensure it is positioned above the built-in Movie/Sound plugin if you want it to handle `.wav`/`.flac`/`.aiff`/`.mp3` first.
