cmake_minimum_required(VERSION 3.16)
project(HoverDict VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Tiny miniz inflate/deflate static lib (no archive/stdio bloat)
add_library(miniz_core STATIC
    third_party/miniz/miniz.c
)
target_include_directories(miniz_core PUBLIC third_party/miniz)
target_compile_definitions(miniz_core PUBLIC
    MINIZ_NO_ARCHIVE_APIS
    MINIZ_NO_ARCHIVE_WRITING_APIS
    MINIZ_NO_STDIO
    MINIZ_NO_TIME
)

# Core non-UI library (shared with unit tests)
add_library(hoverdict_core STATIC
    src/common/config.cpp
    src/common/i18n.cpp
    src/common/i18n_zh.cpp
    src/common/i18n_tr.cpp
    src/common/i18n_locales.cpp
    src/common/i18n_catalog.cpp
    src/common/startup.cpp
    src/dict/lemmatizer.cpp
    src/dict/phonetic_utils.cpp
    src/dict/hdict_reader.cpp
    src/dict/stardict_reader.cpp
    src/dict/mdx_reader.cpp
    src/dict/dict_manager.cpp
    src/dict/dict_catalog.cpp
    src/dict/hdict_builder.cpp
    src/dict/dict_downloader.cpp
    src/input/hotkey_state.cpp
    src/input/hotkey_monitor.cpp
    src/ocr/ocr_tokenizer.cpp
    src/ocr/ocr_quality.cpp
    src/ocr/ocr_paragraph.cpp
    src/ocr/sentence_extractor.cpp
    src/ocr/cjk_glyph_matcher.cpp
    src/ai/http_client.cpp
    src/ai/highlight_matcher.cpp
    src/ai/highlight_reconcile.cpp
    src/ai/ai_protocol.cpp
    src/ai/ai_connectors.cpp
    src/ai/ai_client.cpp
    src/ai/hardware_probe.cpp
    src/ai/local_runtime.cpp
    src/ai/model_catalog.cpp
    src/ai/model_manager.cpp
    src/ai/model_downloader.cpp
    src/ui/popup_layout.cpp
    src/ui/word_highlight_core.cpp
)
target_include_directories(hoverdict_core PUBLIC src)
target_link_libraries(hoverdict_core PUBLIC miniz_core advapi32 gdi32 shell32 winhttp shlwapi user32 setupapi iphlpapi)
target_compile_definitions(hoverdict_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)

# Main executable
add_executable(HoverDict WIN32
    src/main.cpp
    src/app/lookup_orchestrator.cpp
    src/qa/qa_helpers.cpp
    src/qa/qa_ocr_vision.cpp
    src/qa/qa_ui_runner.cpp
    src/capture/screen_context.cpp
    src/capture/vlm_image_encoder.cpp
    src/capture/screen_capture.cpp
    src/ocr/winrt_ocr.cpp
    src/audio/tts_engine.cpp
    src/ui/design_system.cpp
    src/ui/d2d_surface.cpp
    src/ui/d2d_widgets.cpp
    src/ui/dict_card_primitives.cpp
    src/ui/window_chrome.cpp
    src/ui/popup_window.cpp
    src/ui/popup_render.cpp
    src/ui/word_highlight_watcher.cpp
    src/ui/word_highlight_renderer.cpp
    src/ui/word_highlight_overlay.cpp
    src/ui/region_selection_overlay.cpp
    src/ui/main_window.cpp
    src/ui/main_window_render.cpp
    src/ui/onboarding_window.cpp
    src/ui/onboarding_steps.cpp
    src/ui/tray_icon.cpp
    src/ui/settings/settings_widgets.cpp
    src/ui/settings/native_modal_dialog.cpp
    src/ui/settings/advanced_settings_dialog.cpp
    src/ui/settings/dict_catalog_dialog.cpp
    src/ui/settings/model_dialogs.cpp
    src/ui/settings/settings_window.cpp
    src/ui/settings/settings_chrome.cpp
    src/ui/settings/settings_config.cpp
    src/ui/settings/settings_async.cpp
    src/ui/settings/settings_tab_ai.cpp
    src/ui/settings/settings_tab_library.cpp
    src/ui/settings/settings_tab_general.cpp
    resources/app.rc
)

target_link_libraries(HoverDict PRIVATE
    hoverdict_core
    d3d11
    dxgi
    d2d1
    dwrite
    windowscodecs
    winmm
    dwmapi
    shell32
    comctl32
    comdlg32
    uxtheme
    ole32
    oleaut32
    runtimeobject
    wtsapi32
)

# Enable cppwinrt include path from Windows SDK
if(MSVC)
    # Locate installed Windows SDK cppwinrt header dir
    if(DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION AND NOT CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION STREQUAL "")
        set(WINSDK_VER "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
    elseif(DEFINED ENV{WindowsSDKVersion})
        string(REGEX REPLACE "\\\\$" "" WINSDK_VER "$ENV{WindowsSDKVersion}")
    else()
        set(WINSDK_VER "10.0.22621.0")
    endif()
    set(CPPWINRT_DIR "C:/Program Files (x86)/Windows Kits/10/Include/${WINSDK_VER}/cppwinrt")
    if(EXISTS "${CPPWINRT_DIR}")
        target_include_directories(HoverDict PRIVATE "${CPPWINRT_DIR}")
    endif()

    # Optimize for minimal binary size + speed
    foreach(tgt miniz_core hoverdict_core HoverDict)
        target_compile_options(${tgt} PRIVATE
            /W3 /EHsc /utf-8 /permissive-
            $<$<CONFIG:Release>:/O2 /Os /GL /Gw /Gy>
        )
    endforeach()

    # WinRT TU needs /bigobj
    set_source_files_properties(
        src/ocr/winrt_ocr.cpp
        src/audio/tts_engine.cpp
        PROPERTIES COMPILE_OPTIONS "/bigobj"
    )

    target_link_options(HoverDict PRIVATE
        /MANIFEST:NO
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
    )
endif()

# Unit tests
add_executable(hoverdict_tests
    tests/test_main.cpp
    tests/test_common.cpp
    tests/test_dict.cpp
    tests/test_ocr.cpp
    tests/test_ocr_multilingual.cpp
    tests/test_ai_highlight.cpp
    tests/test_ai_runtime.cpp
    tests/test_ollama.cpp
    tests/test_input_audio.cpp
    tests/test_ui_core.cpp
)
target_link_libraries(hoverdict_tests PRIVATE hoverdict_core ws2_32)
target_compile_definitions(hoverdict_tests PRIVATE HOVERDICT_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
if(MSVC)
    target_compile_options(hoverdict_tests PRIVATE /W3 /EHsc /utf-8 /permissive-)
endif()
