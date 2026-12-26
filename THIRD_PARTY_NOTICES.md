# Third-Party Notices & Attributions

**DOpus Sound Editor for Ableton** (x64 Windows) builds upon and statically links the following third-party open-source libraries and platform SDKs. Their respective licenses apply to those components.

| Component | Purpose | License | Project / Notes |
|---|---|---|---|
| **libsndfile** | Audio decoding & encoding (`.wav`, `.flac`, `.aiff`, `.ogg`, `.mp3`) | LGPL-2.1-or-later | https://libsndfile.github.io/libsndfile/ — statically linked via vcpkg (`libsndfile[core,mpeg,external-libs]`). Source code and relinking instructions are available through vcpkg and the upstream repository. |
| **libFLAC** | FLAC lossless codec backend (via libsndfile) | BSD-3-Clause | https://xiph.org/flac/ |
| **libogg** | Ogg container framing (via libsndfile) | BSD-3-Clause | https://xiph.org/ogg/ |
| **libvorbis** | Ogg Vorbis codec (via libsndfile) | BSD-3-Clause | https://xiph.org/vorbis/ |
| **libopus** | Opus codec dependency (via libsndfile) | BSD-3-Clause | https://opus-codec.org/ |
| **LAME (mp3lame)** | MP3 encoding backend (via libsndfile) | LGPL-2.0-or-later | https://lame.sourceforge.io/ |
| **mpg123** | MP3 decoding backend (via libsndfile) | LGPL-2.1-or-later | https://www.mpg123.de/ |
| **zlib** | Gzip decompression for Ableton `.als` XML sets | zlib License | https://zlib.net/ |
| **SQLite3** | Local WAL metadata cache (`%LocalAppData%\DOpusAbletonSuite\cache.db`) | Public Domain | https://www.sqlite.org/ |
| **Directory Opus Plugin SDK** | Viewer Plugin C ABI headers (`viewer plugins.h`, `plugin support.h`) | GPSoftware SDK Terms | https://www.gpsoft.com.au/DScripts/download.asp — headers are not redistributed in this repository; users compiling from source download them directly from GPSoftware. |

### Windows System Libraries
Uses standard Windows 10/11 SDK components: Direct2D (`d2d1.lib`), DirectWrite (`dwrite.lib`), COM/OLE (`ole32.lib`), WASAPI/MMDevAPI (`mmdevapi.lib`), MMCSS (`avrt.lib`), Common Controls/Dialogs (`comdlg32.lib`), Shell/Path helpers (`shell32.lib`, `shlwapi.lib`), and WinHTTP (`winhttp.lib`).

### Trademarks
- *Directory Opus* is a trademark of GPSoftware.
- *Ableton* and *Ableton Live* are trademarks of Ableton AG.
- *DOpus Sound Editor for Ableton* is an independent community project by Berkeley Goodloe and is not affiliated with or endorsed by GPSoftware or Ableton AG.
