cmake_minimum_required(VERSION 3.16)

if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "Minimum macOS deployment target")
endif()

# Read single-source-of-truth version from VERSION file
set(HOVERDICT_VERSION_FILE "${CMAKE_SOURCE_DIR}/VERSION")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${HOVERDICT_VERSION_FILE}"
    "${CMAKE_SOURCE_DIR}/changelogs/releases.json"
)
file(STRINGS "${HOVERDICT_VERSION_FILE}" _hoverdict_ver_lines LIMIT_COUNT 1)
list(GET _hoverdict_ver_lines 0 HOVERDICT_VERSION_FULL)
string(STRIP "${HOVERDICT_VERSION_FULL}" HOVERDICT_VERSION_FULL)
if(HOVERDICT_VERSION_FULL MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)")
    set(HOVERDICT_VERSION_MAJOR "${CMAKE_MATCH_1}")
    set(HOVERDICT_VERSION_MINOR "${CMAKE_MATCH_2}")
    set(HOVERDICT_VERSION_PATCH "${CMAKE_MATCH_3}")
else()
    message(FATAL_ERROR "Invalid VERSION file contents: '${HOVERDICT_VERSION_FULL}'")
endif()

project(HoverDict VERSION "${HOVERDICT_VERSION_MAJOR}.${HOVERDICT_VERSION_MINOR}.${HOVERDICT_VERSION_PATCH}" LANGUAGES C CXX)

set(HOVERDICT_GITHUB_REPO "zhangcx93/HoverDict" CACHE STRING "GitHub owner/repo used for releases and update checks")

# Capture short git commit hash for About diagnostics (non-fatal if built from tarball)
set(HOVERDICT_GIT_COMMIT "dev")
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_short_hash
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _git_rc
    )
    if(_git_rc EQUAL 0 AND NOT _git_short_hash STREQUAL "")
        set(HOVERDICT_GIT_COMMIT "${_git_short_hash}")
    endif()
endif()

# Target platform identifier matching GitHub release manifest keys
if(WIN32)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _proc_low)
    if(_proc_low MATCHES "arm64|aarch64")
        set(HOVERDICT_PLATFORM_ID "win-arm64")
    else()
        set(HOVERDICT_PLATFORM_ID "win-x64")
    endif()
elseif(APPLE)
    set(_mac_arch "${CMAKE_OSX_ARCHITECTURES}")
    if(_mac_arch STREQUAL "")
        set(_mac_arch "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    string(TOLOWER "${_mac_arch}" _mac_arch_low)
    if(_mac_arch_low MATCHES "arm64|aarch64")
        set(HOVERDICT_PLATFORM_ID "macos-arm64")
    else()
        set(HOVERDICT_PLATFORM_ID "macos-x64")
    endif()
else()
    set(HOVERDICT_PLATFORM_ID "unknown")
endif()

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/common")
configure_file(
    "${CMAKE_SOURCE_DIR}/src/common/version_info.h.in"
    "${CMAKE_BINARY_DIR}/generated/common/version_info.h"
    @ONLY
)

# Embed changelogs/releases.json as raw UTF-8 bytes (avoids MSVC 16KB string-literal ceiling)
set(_changelog_json "${CMAKE_SOURCE_DIR}/changelogs/releases.json")
set(_embedded_changelog_hdr "${CMAKE_BINARY_DIR}/generated/common/embedded_changelog.h")
if(NOT EXISTS "${_embedded_changelog_hdr}" OR "${_changelog_json}" IS_NEWER_THAN "${_embedded_changelog_hdr}")
    file(READ "${_changelog_json}" _changelog_hex HEX)
    string(LENGTH "${_changelog_hex}" _changelog_hex_len)
    math(EXPR _changelog_byte_len "${_changelog_hex_len} / 2")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _changelog_c_bytes "${_changelog_hex}")
    file(WRITE "${_embedded_changelog_hdr}.tmp"
        "#pragma once\n"
        "#include <cstddef>\n"
        "namespace hoverdict {\n"
        "inline constexpr unsigned char kEmbeddedReleasesJsonBytes[] = { ${_changelog_c_bytes} 0x00 };\n"
        "inline constexpr size_t kEmbeddedReleasesJsonSize = ${_changelog_byte_len};\n"
        "} // namespace hoverdict\n"
    )
    configure_file("${_embedded_changelog_hdr}.tmp" "${_embedded_changelog_hdr}" COPYONLY)
    file(REMOVE "${_embedded_changelog_hdr}.tmp")
endif()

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
option(HOVERDICT_ENABLE_LTCG "Enable MSVC Whole-Program Optimization (/GL + /LTCG) for release packaging" OFF)

if(WIN32 AND MSVC)
    if(DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION AND NOT CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION STREQUAL "")
        set(HOVERDICT_WINSDK_VER "${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")
    elseif(DEFINED ENV{WindowsSDKVersion})
        string(REGEX REPLACE "\\\\$" "" HOVERDICT_WINSDK_VER "$ENV{WindowsSDKVersion}")
    else()
        set(HOVERDICT_WINSDK_VER "10.0.22621.0")
    endif()
    set(HOVERDICT_CPPWINRT_DIR "C:/Program Files (x86)/Windows Kits/10/Include/${HOVERDICT_WINSDK_VER}/cppwinrt")
endif()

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

# MIT-licensed CToon C99 TOON (Token-Oriented Object Notation) serializer & parser
add_library(ctoon_core STATIC
    third_party/ctoon/ctoon.c
)
target_include_directories(ctoon_core SYSTEM PUBLIC third_party/ctoon)
target_compile_definitions(ctoon_core PUBLIC
    CTOON_DISABLE_JSON=1
    CTOON_DISABLE_UTILS=1
    CTOON_DISABLE_INCR_READER=1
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
    src/common/toon.cpp
    src/common/startup.cpp
    src/common/version.cpp
    src/common/updater.cpp
    src/dict/lemmatizer.cpp
    src/dict/phonetic_utils.cpp
    src/dict/dict_html_dom.cpp
    src/dict/dict_html_parser.cpp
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
    src/ocr/ocr_game_preprocess.cpp
    src/ocr/ocr_sentence_boundary.cpp
    src/ocr/ocr_paragraph.cpp
    src/ocr/ocr_box_align.cpp
    src/ocr/sentence_extractor.cpp
    src/ocr/selectable_text_picker.cpp
    src/ocr/cjk_glyph_matcher.cpp
    src/capture/vlm_image_encoder.cpp
    src/ai/highlight_matcher.cpp
    src/ai/highlight_reconcile.cpp
    src/ai/word_alignment.cpp
    src/ai/ai_prompts.cpp
    src/ai/ai_protocol.cpp
    src/ai/ai_stream_toon.cpp
    src/ai/ai_endpoint_caps.cpp
    src/ai/ai_connectors.cpp
    src/ai/ai_hedge.cpp
    src/ai/ai_transport.cpp
    src/ai/ai_decision.cpp
    src/ai/ai_pipeline.cpp
    src/ai/ai_client.cpp
    src/ai/ai_paragraph_client.cpp
    src/audio/audio_codec.cpp
    src/audio/tts_lang.cpp
    src/audio/tts_voices.cpp
    src/audio/tts_cloud_cache.cpp
    src/audio/tts_cloud.cpp
    src/audio/tts_local.cpp
    src/caption/vad_chunker.cpp
    src/caption/caption_text_format.cpp
    src/caption/caption_protocol_parse.cpp
    src/caption/caption_stream_align.cpp
    src/caption/caption_piece.cpp
    src/caption/caption_turn.cpp
    src/caption/caption_center.cpp
    src/caption/caption_toon.cpp
    src/caption/speech_runtime.cpp
    src/caption/local_speech_window.cpp
    src/caption/local_speech_stream.cpp
    src/caption/realtime_interim_stabilizer.cpp
    src/caption/realtime_protocol.cpp
    src/caption/realtime_gemini_openai.cpp
    src/caption/realtime_bailian.cpp
    src/caption/realtime_caption_session.cpp
    src/caption/realtime_caption_connect.cpp
    src/caption/realtime_caption_loop.cpp
    src/caption/caption_context.cpp
    src/caption/caption_context_format.cpp
    src/caption/caption_stage2_coordinator.cpp
    src/caption/caption_translator.cpp
    src/caption/caption_client.cpp
    src/caption/caption_fallback_pipeline.cpp
    src/caption/caption_orchestrator.cpp
    src/ai/hardware_probe.cpp
    src/ai/local_runtime.cpp
    src/ai/runtime_downloader.cpp
    src/ai/model_catalog.cpp
    src/ai/model_manager.cpp
    src/ai/model_downloader.cpp
    src/app/lookup_history.cpp
    src/app/hover_lookup_pipeline.cpp
    src/app/lookup_orchestrator.cpp
    src/app/app_services.cpp
    src/ui/dict_view_model.cpp
    src/ui/dict_sense_match.cpp
    src/ui/caption_animator.cpp
    src/ui/caption_presentation.cpp
    src/ui/caption_layout.cpp
    src/ui/popup_layout.cpp
    src/ui/word_highlight_core.cpp
    src/ui/word_locator_hints.cpp
    src/ui/word_locator.cpp
)

if(WIN32)
    set(HOVERDICT_CORE_PLATFORM_SOURCES
        src/platform/win/platform_win.cpp
        src/platform/win/mapped_file_win.cpp
        src/platform/win/process_win.cpp
        src/platform/win/net_win.cpp
        src/platform/win/websocket_win.cpp
        src/platform/win/image_codec_win.cpp
        src/platform/win/glyph_rasterizer_win.cpp
        src/platform/win/startup_win.cpp
        src/platform/win/display_win.cpp
        src/ai/win/http_client_win.cpp
        src/audio/win/audio_capture_win.cpp
        src/audio/win/audio_encoder_win.cpp
        src/input/win/touchpad_input_win.cpp
        src/input/win/hotkey_monitor_win.cpp
        src/ocr/win/uia_word_picker.cpp
        src/ocr/win/winrt_ocr.cpp
    )
elseif(APPLE)
    set(HOVERDICT_CORE_PLATFORM_SOURCES
        src/platform/macos/platform_mac.mm
        src/platform/macos/mapped_file_mac.cpp
        src/platform/macos/process_mac.cpp
        src/platform/macos/net_mac.cpp
        src/platform/macos/websocket_mac.mm
        src/platform/macos/image_codec_mac.mm
        src/platform/macos/glyph_rasterizer_mac.mm
        src/platform/macos/startup_mac.mm
        src/platform/macos/display_mac.mm
        src/dict/macos/system_dict_mac.mm
        src/ai/macos/http_client_mac.mm
        src/audio/macos/audio_capture_mac.mm
        src/audio/macos/audio_encoder_mac.mm
        src/input/macos/hotkey_monitor_mac.mm
    )
else()
    message(FATAL_ERROR "HoverDict currently supports Windows and macOS platforms.")
endif()

add_library(hoverdict_core STATIC
    ${HOVERDICT_CORE_SHARED_SOURCES}
    ${HOVERDICT_CORE_PLATFORM_SOURCES}
)
target_include_directories(hoverdict_core PUBLIC src "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(hoverdict_core PUBLIC miniz_core ctoon_core)
target_precompile_headers(hoverdict_core PRIVATE
    "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/src/common/pch.h>"
)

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
        mmdevapi
        ole32
        oleacc
        oleaut32
        runtimeobject
        setupapi
        shell32
        shlwapi
        user32
        windowscodecs
        winhttp
    )
    if(MSVC)
        if(EXISTS "${HOVERDICT_CPPWINRT_DIR}")
            target_include_directories(hoverdict_core PRIVATE "${HOVERDICT_CPPWINRT_DIR}")
        endif()
        set_source_files_properties(src/ocr/win/winrt_ocr.cpp PROPERTIES
            SKIP_PRECOMPILE_HEADERS ON
            COMPILE_OPTIONS "/bigobj"
            COMPILE_DEFINITIONS "_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS"
        )
    endif()
elseif(APPLE)
    set_source_files_properties(
        src/platform/macos/platform_mac.mm
        src/platform/macos/websocket_mac.mm
        src/platform/macos/image_codec_mac.mm
        src/platform/macos/glyph_rasterizer_mac.mm
        src/platform/macos/startup_mac.mm
        src/platform/macos/display_mac.mm
        src/dict/macos/system_dict_mac.mm
        src/ai/macos/http_client_mac.mm
        src/audio/macos/audio_capture_mac.mm
        src/audio/macos/audio_encoder_mac.mm
        src/input/macos/hotkey_monitor_mac.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
    target_link_libraries(hoverdict_core PUBLIC
        "-framework Foundation"
        "-framework AppKit"
        "-framework AudioToolbox"
        "-framework AVFoundation"
        "-framework CoreMedia"
        "-framework ScreenCaptureKit"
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
            src/qa/win/qa_caption.cpp
            src/qa/win/qa_caption_live.cpp
            src/qa/win/qa_ui_runner.cpp
            src/capture/win/screen_context_win.cpp
            src/capture/win/screen_capture_win.cpp
            src/capture/win/wgc_capture_win.cpp
            src/audio/win/tts_engine_win.cpp
            src/ui/win/design_system.cpp
            src/ui/win/d2d_surface.cpp
            src/ui/win/d2d_widgets.cpp
            src/ui/win/dict_card_primitives.cpp
            src/ui/win/dict_sense_block.cpp
            src/ui/win/bilingual_sentence_block.cpp
            src/ui/win/window_chrome.cpp
            src/ui/win/popup_window.cpp
            src/ui/win/popup_render.cpp
            src/ui/win/caption_window.cpp
            src/ui/win/caption_glass.cpp
            src/ui/win/caption_text_layout_win.cpp
            src/ui/win/caption_render.cpp
            src/ui/win/word_highlight_watcher.cpp
            src/ui/win/word_highlight_renderer.cpp
            src/ui/win/word_highlight_overlay.cpp
            src/ui/win/region_selection_overlay.cpp
            src/ui/win/main_window.cpp
            src/ui/win/main_window_rail.cpp
            src/ui/win/main_window_render.cpp
            src/ui/win/onboarding_window.cpp
            src/ui/win/onboarding_steps.cpp
            src/ui/win/tray_icon.cpp
            src/ui/win/settings/dropdown_overlay.cpp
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
            src/ui/win/settings/settings_tab_about.cpp
            src/ui/win/settings/settings_voice_picker.cpp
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

        target_precompile_headers(HoverDict PRIVATE
            "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/src/common/pch.h>"
        )

        if(MSVC)
            if(EXISTS "${HOVERDICT_CPPWINRT_DIR}")
                target_include_directories(HoverDict PRIVATE "${HOVERDICT_CPPWINRT_DIR}")
            endif()

            set_source_files_properties(
                src/capture/win/wgc_capture_win.cpp
                src/audio/win/tts_engine_win.cpp
                PROPERTIES
                    SKIP_PRECOMPILE_HEADERS ON
                    COMPILE_OPTIONS "/bigobj"
                    COMPILE_DEFINITIONS "_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS"
            )

            target_link_options(HoverDict PRIVATE
                /MANIFEST:NO
                $<$<CONFIG:Release>:/OPT:REF /OPT:ICF>
                $<$<AND:$<CONFIG:Release>,$<BOOL:${HOVERDICT_ENABLE_LTCG}>>:/LTCG>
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
            src/ui/macos/macos_caption_panel.mm
            src/ui/macos/macos_word_highlight.mm
            src/ui/macos/macos_region_overlay.mm
            src/ui/macos/macos_main_window.mm
            src/ui/macos/macos_settings_window.mm
            src/ui/macos/macos_onboarding_window.mm
            src/ui/macos/macos_status_menu.mm
            src/ui/macos/macos_ui_common.mm
            ${HOVERDICT_MAC_RESOURCES}
        )

        set_source_files_properties(
            src/app/macos/main_mac.mm
            src/capture/macos/screen_capture_mac.mm
            src/ocr/macos/ax_word_picker.mm
            src/ocr/macos/vision_ocr.mm
            src/audio/macos/tts_engine_mac.mm
            src/ui/macos/macos_popup_panel.mm
            src/ui/macos/macos_caption_panel.mm
            src/ui/macos/macos_word_highlight.mm
            src/ui/macos/macos_region_overlay.mm
            src/ui/macos/macos_main_window.mm
            src/ui/macos/macos_settings_window.mm
            src/ui/macos/macos_onboarding_window.mm
            src/ui/macos/macos_status_menu.mm
            src/ui/macos/macos_ui_common.mm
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
    set(HOVERDICT_OPT_TARGETS miniz_core ctoon_core hoverdict_core)
    if(TARGET HoverDict)
        list(APPEND HOVERDICT_OPT_TARGETS HoverDict)
    endif()
    foreach(tgt ${HOVERDICT_OPT_TARGETS})
        target_compile_options(${tgt} PRIVATE
            /W3 /EHsc /utf-8 /permissive-
            $<$<CONFIG:Release>:/O2 /Os /Gw /Gy>
            $<$<AND:$<CONFIG:Release>,$<BOOL:${HOVERDICT_ENABLE_LTCG}>>:/GL>
        )
    endforeach()
elseif(APPLE)
    foreach(tgt miniz_core ctoon_core hoverdict_core)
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
        tests/test_net_mocks.cpp
        tests/test_codebase_invariants.cpp
        tests/test_common.cpp
        tests/test_dict.cpp
        tests/test_ocr.cpp
        tests/test_word_locator.cpp
        tests/test_input_audio.cpp
        tests/test_tts_audio.cpp
        tests/test_ui_core.cpp
        tests/test_lookup_orchestrator.cpp
        tests/test_ai_connectors.cpp
        tests/test_ai_transport.cpp
        tests/test_ai_pipeline.cpp
        tests/test_ai_highlight.cpp
        tests/test_ai_local_runtime.cpp
        tests/test_caption_protocol.cpp
        tests/test_caption_reconciler.cpp
        tests/test_caption_format_vad.cpp
        tests/test_caption_context.cpp
        tests/test_caption_ui.cpp
        tests/test_caption_realtime_ws.cpp
        tests/test_caption_translation_pool.cpp
    )
    target_link_libraries(hoverdict_tests PRIVATE hoverdict_core)
    target_precompile_headers(hoverdict_tests PRIVATE
        "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_SOURCE_DIR}/src/common/pch.h>"
    )
    if(WIN32)
        target_link_libraries(hoverdict_tests PRIVATE ws2_32)
    endif()
    target_compile_definitions(hoverdict_tests PRIVATE
        HOVERDICT_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
    )
    if(MSVC)
        target_compile_options(hoverdict_tests PRIVATE /W3 /EHsc /utf-8 /permissive-)
        target_link_options(hoverdict_tests PRIVATE
            $<$<AND:$<CONFIG:Release>,$<BOOL:${HOVERDICT_ENABLE_LTCG}>>:/LTCG>
        )
    elseif(APPLE)
        target_compile_options(hoverdict_tests PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
    endif()

    add_test(NAME hoverdict_core_tests COMMAND hoverdict_tests)
endif()
