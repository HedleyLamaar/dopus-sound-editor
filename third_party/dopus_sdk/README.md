# Directory Opus 13 Plugin SDK Headers

Place GPSoftware's official **Directory Opus Plugin SDK** headers in this folder before building `dopus_ableton_viewer.dll`:

1. Download the **Plugin SDK** archive from GPSoftware:  
   https://www.gpsoft.com.au/DScripts/download.asp
2. Extract at least these header files into `third_party/dopus_sdk/`:
   - `viewer plugins.h`
   - `plugin support.h`
3. Re-run CMake (`cmake --preset x64-release`). CMake automatically detects `viewer plugins.h` and enables the `dopus_ableton_viewer` DLL target.

> **Why aren't these headers committed here?**  
> They are copyrighted by GP Software and define the exact binary ABI (`VIEWERPLUGININFOW`, `VIEWERPLUGINFILEINFOW`, `DVPLUGINMSG_*`) expected by `dopus.exe`. Using the official headers directly guarantees zero ABI drift or crashes inside Directory Opus 13.
>
> You can still build and run `waveform_sandbox.exe` immediately without the SDK to test Direct2D waveform rendering and WASAPI Shared-Mode playback.
