cmake_minimum_required(VERSION 3.25)

project(dopus_ableton_suite
    VERSION 1.0.0
    DESCRIPTION "DOpus Sound Editor for Ableton - Directory Opus 13 Viewer Plugin and Script Add-in (Windows 10/11 x64 only)"
    LANGUAGES CXX
)

if(NOT WIN32)
    message(FATAL_ERROR "dopus-ableton-suite targets Windows 10/11 x64 (MSVC / Win32 / Direct2D / WASAPI).")
endif()
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "dopus-ableton-suite supports 64-bit Windows (x64) only.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Official Directory Opus Plugin SDK location (user drops viewer plugins.h here).
set(DOPUS_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/dopus_sdk" CACHE PATH
    "Directory containing GPSoftware's official Directory Opus Plugin SDK headers ('viewer plugins.h').")

# Dependencies via vcpkg manifest mode
find_package(SndFile CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(unofficial-sqlite3 CONFIG REQUIRED)

# Common Windows 11 x64 + strict Unicode compile flags
add_library(ableton_project_options INTERFACE)
target_compile_features(ableton_project_options INTERFACE cxx_std_20)
target_compile_definitions(ableton_project_options INTERFACE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    STRICT
    _WIN32_WINNT=0x0A00
    NTDDI_VERSION=0x0A00000C
)
if(MSVC)
    target_compile_options(ableton_project_options INTERFACE
        /W4
        /permissive-
        /Zc:__cplusplus
        /utf-8
        /EHsc
        /MP
    )
endif()

# ---------------------------------------------------------------------------
# Target 1: ableton_core (STATIC)
# Lock-free audio I/O, DSP, .als gzip/XML parser, EBU R128/BPM/Key analysis,
# batch silence slicer, and SQLite3 WAL metadata cache.
# ---------------------------------------------------------------------------
add_library(ableton_core STATIC
    core/include/ableton_core/win32_raii.h
    core/include/ableton_core/audio_buffer.h
    core/include/ableton_core/audio_dsp.h
    core/include/ableton_core/als_parser.h
    core/include/ableton_core/audio_analysis.h
    core/include/ableton_core/silence_slicer.h
    core/include/ableton_core/cache_db.h
    core/include/ableton_core/spectrogram.h
    core/include/ableton_core/audio_metadata.h
    core/include/ableton_core/audio_converter.h
    core/src/audio_loader.cpp
    core/src/audio_dsp.cpp
    core/src/als_parser.cpp
    core/src/audio_analysis.cpp
    core/src/silence_slicer.cpp
    core/src/cache_db.cpp
    core/src/spectrogram.cpp
    core/src/audio_metadata.cpp
    core/src/audio_converter.cpp
)
target_include_directories(ableton_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/core/include"
)
target_link_libraries(ableton_core
    PUBLIC
        ableton_project_options
        SndFile::sndfile
        ZLIB::ZLIB
        unofficial::sqlite3::sqlite3
        shlwapi.lib
        shell32.lib
        ole32.lib
)

# ---------------------------------------------------------------------------
# Target 2: viewer_ui (STATIC)
# Shared Direct2D/DirectWrite waveform + .als X-Ray child HWND, Shared-Mode
# WASAPI engine, and OLE Drag-and-Drop (CF_HDROP) to Ableton Live 12.
# ---------------------------------------------------------------------------
add_library(viewer_ui STATIC
    viewer_plugin/include/viewer/app_info.h
    viewer_plugin/include/viewer/settings.h
    viewer_plugin/include/viewer/theme.h
    viewer_plugin/include/viewer/update_checker.h
    viewer_plugin/include/viewer/wasapi_player.h
    viewer_plugin/include/viewer/ole_drag_drop.h
    viewer_plugin/include/viewer/waveform_window.h
    viewer_plugin/src/update_checker.cpp
    viewer_plugin/src/wasapi_player.cpp
    viewer_plugin/src/ole_drag_drop.cpp
    viewer_plugin/src/waveform_window.cpp
)
target_include_directories(viewer_ui
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/viewer_plugin/include"
)
target_link_libraries(viewer_ui
    PUBLIC
        ableton_core
        d2d1.lib
        dwrite.lib
        ole32.lib
        mmdevapi.lib
        avrt.lib
        uxtheme.lib
        comdlg32.lib
        winhttp.lib
        shell32.lib
        user32.lib
        gdi32.lib
        advapi32.lib
        uuid.lib
)

# ---------------------------------------------------------------------------
# Target 3: ableton_cli (CONSOLE EXECUTABLE)
# Lightweight CLI companion for DOpus 13 JScript Add-ins (SQLite lookups,
# background folder analysis, .als X-Ray JSON, and batch silence slicing).
# ---------------------------------------------------------------------------
add_executable(ableton_cli
    cli_helper/main.cpp
)
target_link_libraries(ableton_cli
    PRIVATE
        ableton_core
)

# ---------------------------------------------------------------------------
# Target 4: waveform_sandbox (WIN32 EXECUTABLE)
# Standalone Win32 host to iterate on Direct2D + WASAPI without restarting DOpus
# or requiring the DOpus SDK headers first.
# ---------------------------------------------------------------------------
add_executable(waveform_sandbox WIN32
    sandbox/main.cpp
)
target_link_libraries(waveform_sandbox
    PRIVATE
        viewer_ui
        comdlg32.lib
)

# ---------------------------------------------------------------------------
# Target 5: dopus_ableton_viewer (SHARED DLL)
# Built automatically when GPSoftware's official 'viewer plugins.h' is present.
# ---------------------------------------------------------------------------
set(_dopus_viewer_header "")
if(EXISTS "${DOPUS_SDK_DIR}/viewer plugins.h")
    set(_dopus_viewer_header "${DOPUS_SDK_DIR}/viewer plugins.h")
elseif(EXISTS "${DOPUS_SDK_DIR}/viewer_plugins.h")
    set(_dopus_viewer_header "${DOPUS_SDK_DIR}/viewer_plugins.h")
endif()

if(_dopus_viewer_header)
    message(STATUS "Found Directory Opus Plugin SDK header: ${_dopus_viewer_header}")

    add_library(dopus_ableton_viewer SHARED
        viewer_plugin/src/dvp_exports.cpp
        viewer_plugin/dopus_ableton_viewer.def
    )
    target_include_directories(dopus_ableton_viewer
        PRIVATE
            "${DOPUS_SDK_DIR}"
    )
    target_link_libraries(dopus_ableton_viewer
        PRIVATE
            viewer_ui
    )
    set_target_properties(dopus_ableton_viewer PROPERTIES
        PREFIX ""
        OUTPUT_NAME "dopus_ableton_viewer"
    )
else()
    message(WARNING
        "Directory Opus Plugin SDK header ('viewer plugins.h') not found in '${DOPUS_SDK_DIR}'.\n"
        "Skipping 'dopus_ableton_viewer.dll'; building 'ableton_core', 'ableton_cli.exe', and 'waveform_sandbox.exe' only.\n"
        "Download the official SDK from https://www.gpsoft.com.au/DScripts/download.asp and copy\n"
        "'viewer plugins.h' (and 'plugin support.h') into '${DOPUS_SDK_DIR}', then re-run CMake."
    )
endif()
