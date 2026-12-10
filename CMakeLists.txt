cmake_minimum_required(VERSION 3.16)

if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment target")
endif()

project(HoverDict VERSION 1.0.0 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(APPLE)
    set(CMAKE_OBJCXX_STANDARD 17)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
    set(CMAKE_OBJCXX_EXTENSIONS OFF)
endif()

option(HOVERDICT_BUILD_APP "Build the HoverDict GUI application" ON)
option(HOVERDICT_BUILD_TESTS "Build the HoverDict unit test suite" ON)

include(CTest)

# Tiny miniz inflate/deflate static lib (no archive/stdio bloat)
add_library(miniz_core STATIC
    third_party/miniz/miniz.c
)
target_include_directories(miniz_core SYSTEM PUBLIC third_party/miniz)
target_compile_definitions(miniz_core PUBLIC
    MINIZ_NO_ARCHIVE_APIS
    MINIZ_NO_ARCHIVE_WRITING_APIS
    MINIZ_NO_STDIO
    MINIZ_NO_TIME
)

# ---------------------------------------------------------------------------
# Cross-platform core library (shared between Windows app, macOS app, & tests)
# ---------------------------------------------------------------------------
set(HOVERDICT_CORE_SHARED_SOURCES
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
    src/dict/system_dict_parser.cpp
    src/dict/dict_catalog.cpp
    src/dict/hdict_builder.cpp
    src/dict/dict_downloader.cpp
    src/input/hotkey_state.cpp
    src/input/touchpad_gesture.cpp
    src/ocr/ocr_tokenizer.cpp
    src/ocr/ocr_quality.cpp
    src/ocr/ocr_paragraph.cpp
    src/ocr/sentence_extractor.cpp
    src/ocr/cjk_glyph_matcher.cpp
    src/capture/vlm_image_encoder.cpp
    src/ai/highlight_matcher.cpp
    src/ai/highlight_reconcile.cpp
    src/ai/word_alignment.cpp
    src/ai/dict_alignment.cpp
    src/ai/ai_prompts.cpp
    src/ai/ai_protocol.cpp
    src/ai/ai_connectors.cpp
    src/ai/ai_transport.cpp
    src/ai/ai_client.cpp
    src/ai/hardware_probe.cpp
    src/ai/local_runtime.cpp
    src/ai/model_catalog.cpp
    src/ai/model_manager.cpp
    src/ai/model_downloader.cpp
    src/app/lookup_history.cpp
    src/app/lookup_orchestrator.cpp
    src/app/app_services.cpp
    src/ui/dict_view_model.cpp
    src/ui/popup_layout.cpp
    src/ui/word_highlight_core.cpp
    src/ui/word_locator.cpp
)

if(WIN32)
    set(HOVERDICT_CORE_PLATFORM_SOURCES
        src/platform/win/platform_win.cpp
        src/platform/win/mapped_file_win.cpp
        src/platform/win/process_win.cpp
        src/platform/win/net_win.cpp
        src/platform/win/image_codec_win.cpp
        src/platform/win/glyph_rasterizer_win.cpp
        src/platform/win/startup_win.cpp
        src/platform/win/display_win.cpp
        src/ai/win/http_client_win.cpp
        src/input/win/touchpad_input_win.cpp
        src/input/win/hotkey_monitor_win.cpp
    )
elseif(APPLE)
    set(HOVERDICT_CORE_PLATFORM_SOURCES
        src/platform/macos/platform_mac.mm
        src/platform/macos/mapped_file_mac.cpp
        src/platform/macos/process_mac.cpp
        src/platform/macos/net_mac.cpp
        src/platform/macos/image_codec_mac.mm
        src/platform/macos/glyph_rasterizer_mac.mm
        src/platform/macos/startup_mac.mm
        src/platform/macos/display_mac.mm
        src/dict/macos/system_dict_mac.mm
        src/ai/macos/http_client_mac.mm
        src/input/macos/hotkey_monitor_mac.mm
    )
else()
    message(FATAL_ERROR "HoverDict currently supports Windows and macOS platforms.")
endif()

add_library(hoverdict_core STATIC
    ${HOVERDICT_CORE_SHARED_SOURCES}
    ${HOVERDICT_CORE_PLATFORM_SOURCES}
)
target_include_directories(hoverdict_core PUBLIC src)
target_link_libraries(hoverdict_core PUBLIC miniz_core)

if(WIN32)
    target_compile_definitions(hoverdict_core PUBLIC
        UNICODE
        _UNICODE
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
    target_link_libraries(hoverdict_core PUBLIC
        advapi32
        dwmapi
        gdi32
        hid
        iphlpapi
        ole32
        setupapi
        shell32
        shlwapi
        user32
        windowscodecs
        winhttp
    )
elseif(APPLE)
    set_source_files_properties(
        src/platform/macos/platform_mac.mm
        src/platform/macos/image_codec_mac.mm
        src/platform/macos/glyph_rasterizer_mac.mm
        src/platform/macos/startup_mac.mm
        src/platform/macos/display_mac.mm
        src/dict/macos/system_dict_mac.mm
        src/ai/macos/http_client_mac.mm
        src/input/macos/hotkey_monitor_mac.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
    target_link_libraries(hoverdict_core PUBLIC
        "-framework Foundation"
        "-framework AppKit"
        "-framework CoreServices"
        "-framework CoreGraphics"
        "-framework CoreText"
        "-framework ImageIO"
        "-framework IOKit"
        "-framework Carbon"
        "-framework ApplicationServices"
        "-framework ServiceManagement"
    )
endif()

# ---------------------------------------------------------------------------
# GUI Application target (Windows Win32/D2D1 or macOS .app bundle)
# ---------------------------------------------------------------------------
if(HOVERDICT_BUILD_APP)
    if(WIN32)
        add_executable(HoverDict WIN32
            src/app/win/main_win.cpp
            src/qa/win/qa_helpers.cpp
            src/qa/win/qa_ocr_vision.cpp
            src/qa/win/qa_ui_runner.cpp
            src/capture/win/screen_context_win.cpp
            src/capture/win/screen_capture_win.cpp
            src/ocr/win/winrt_ocr.cpp
            src/audio/win/tts_engine_win.cpp
            src/ui/win/design_system.cpp
            src/ui/win/d2d_surface.cpp
            src/ui/win/d2d_widgets.cpp
            src/ui/win/dict_card_primitives.cpp
            src/ui/win/bilingual_sentence_block.cpp
            src/ui/win/window_chrome.cpp
            src/ui/win/popup_window.cpp
            src/ui/win/popup_render.cpp
            src/ui/win/word_highlight_watcher.cpp
            src/ui/win/word_highlight_renderer.cpp
            src/ui/win/word_highlight_overlay.cpp
            src/ui/win/region_selection_overlay.cpp
            src/ui/win/main_window.cpp
            src/ui/win/main_window_render.cpp
            src/ui/win/onboarding_window.cpp
            src/ui/win/onboarding_steps.cpp
            src/ui/win/tray_icon.cpp
            src/ui/win/settings/settings_widgets.cpp
            src/ui/win/settings/native_modal_dialog.cpp
            src/ui/win/settings/dict_catalog_dialog.cpp
            src/ui/win/settings/model_dialogs.cpp
            src/ui/win/settings/model_library_dialog.cpp
            src/ui/win/settings/model_library_render.cpp
            src/ui/win/settings/settings_window.cpp
            src/ui/win/settings/settings_chrome.cpp
            src/ui/win/settings/settings_config.cpp
            src/ui/win/settings/settings_async.cpp
            src/ui/win/settings/settings_tab_ai.cpp
            src/ui/win/settings/settings_tab_general.cpp
            resources/win/app.rc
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

        if(MSVC)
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

            set_source_files_properties(
                src/ocr/win/winrt_ocr.cpp
                src/audio/win/tts_engine_win.cpp
                PROPERTIES COMPILE_OPTIONS "/bigobj"
            )

            target_link_options(HoverDict PRIVATE
                /MANIFEST:NO
                $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>
            )
        endif()
    elseif(APPLE)
        set(HOVERDICT_MAC_RESOURCES
            resources/macos/AppIcon.icns
            resources/macos/tray-template.png
        )
        set_source_files_properties(${HOVERDICT_MAC_RESOURCES} PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources"
        )

        add_executable(HoverDict MACOSX_BUNDLE
            src/app/macos/main_mac.mm
            src/capture/macos/screen_capture_mac.mm
            src/ocr/macos/ax_word_picker.mm
            src/ocr/macos/vision_ocr.mm
            src/audio/macos/tts_engine_mac.mm
            src/ui/macos/macos_popup_panel.mm
            src/ui/macos/macos_word_highlight.mm
            src/ui/macos/macos_region_overlay.mm
            src/ui/macos/macos_main_window.mm
            src/ui/macos/macos_settings_window.mm
            src/ui/macos/macos_onboarding_window.mm
            ${HOVERDICT_MAC_RESOURCES}
        )

        set_source_files_properties(
            src/app/macos/main_mac.mm
            src/capture/macos/screen_capture_mac.mm
            src/ocr/macos/ax_word_picker.mm
            src/ocr/macos/vision_ocr.mm
            src/audio/macos/tts_engine_mac.mm
            src/ui/macos/macos_popup_panel.mm
            src/ui/macos/macos_word_highlight.mm
            src/ui/macos/macos_region_overlay.mm
            src/ui/macos/macos_main_window.mm
            src/ui/macos/macos_settings_window.mm
            src/ui/macos/macos_onboarding_window.mm
            PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
        )

        set_target_properties(HoverDict PROPERTIES
            MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/resources/macos/Info.plist.in"
            MACOSX_BUNDLE_BUNDLE_NAME "HoverDict"
            MACOSX_BUNDLE_EXECUTABLE_NAME "HoverDict"
            MACOSX_BUNDLE_GUI_IDENTIFIER "com.hoverdict.app"
        )

        target_link_libraries(HoverDict PRIVATE
            hoverdict_core
            "-framework AppKit"
            "-framework Foundation"
            "-framework CoreGraphics"
            "-framework CoreMedia"
            "-framework CoreVideo"
            "-framework QuartzCore"
            "-framework ScreenCaptureKit"
            "-framework Vision"
            "-framework AVFoundation"
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Compiler flags shared across targets
# ---------------------------------------------------------------------------
if(MSVC)
    set(HOVERDICT_OPT_TARGETS miniz_core hoverdict_core)
    if(TARGET HoverDict)
        list(APPEND HOVERDICT_OPT_TARGETS HoverDict)
    endif()
    foreach(tgt ${HOVERDICT_OPT_TARGETS})
        target_compile_options(${tgt} PRIVATE
            /W3 /EHsc /utf-8 /permissive-
            $<$<CONFIG:Release>:/O2 /Os /GL /Gw /Gy>
        )
    endforeach()
elseif(APPLE)
    foreach(tgt miniz_core hoverdict_core)
        target_compile_options(${tgt} PRIVATE
            -Wall -Wextra -Wno-unused-parameter
            $<$<CONFIG:Release>:-O2>
        )
    endforeach()
    if(TARGET HoverDict)
        target_compile_options(HoverDict PRIVATE
            -Wall -Wextra -Wno-unused-parameter
            $<$<CONFIG:Release>:-O2>
        )
    endif()
endif()

# ---------------------------------------------------------------------------
# Unit tests (cross-platform, registered with CTest)
# ---------------------------------------------------------------------------
if(HOVERDICT_BUILD_TESTS AND BUILD_TESTING)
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
    target_link_libraries(hoverdict_tests PRIVATE hoverdict_core)
    if(WIN32)
        target_link_libraries(hoverdict_tests PRIVATE ws2_32)
    endif()
    target_compile_definitions(hoverdict_tests PRIVATE
        HOVERDICT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    if(MSVC)
        target_compile_options(hoverdict_tests PRIVATE /W3 /EHsc /utf-8 /permissive-)
        target_link_options(hoverdict_tests PRIVATE $<$<CONFIG:Release>:/LTCG>)
    elseif(APPLE)
        target_compile_options(hoverdict_tests PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
    endif()

    add_test(NAME hoverdict_core_tests COMMAND hoverdict_tests)
endif()
