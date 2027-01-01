cmake_minimum_required(VERSION 3.20)
project(SafariumCPP LANGUAGES CXX)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8)
endif()

# Desktop builds share a single, verified upstream release.
set(SAFARIUM_LIQUIDGLASS_REVISION d6f1df4225f02ebab9b3a602c011755ee181a9ab)
set(SAFARIUM_LIQUIDGLASS_DIR "" CACHE PATH "Optional clean checkout of the pinned LiquidGlassCPP revision")
if(SAFARIUM_LIQUIDGLASS_DIR)
    find_package(Git REQUIRED)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${SAFARIUM_LIQUIDGLASS_DIR}" rev-parse HEAD
        OUTPUT_VARIABLE _lg_head OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE _lg_result)
    if(_lg_result EQUAL 0 AND _lg_head STREQUAL SAFARIUM_LIQUIDGLASS_REVISION)
        execute_process(COMMAND "${GIT_EXECUTABLE}" --no-optional-locks -C "${SAFARIUM_LIQUIDGLASS_DIR}"
            status --porcelain -- src tests CMakeLists.txt
            OUTPUT_VARIABLE _lg_changes RESULT_VARIABLE _lg_result)
        if(_lg_result EQUAL 0 AND NOT _lg_changes)
            set(_lg_checkout "${SAFARIUM_LIQUIDGLASS_DIR}")
        endif()
    endif()
    if(NOT _lg_checkout)
        message(WARNING "Local LiquidGlassCPP differs from the pinned source. Using the verified upstream archive.")
    endif()
endif()

if(_lg_checkout)
    set(LG_SOURCE_DIR "${_lg_checkout}")
else()
    include(FetchContent)
    if(POLICY CMP0135)
        cmake_policy(SET CMP0135 NEW)
    endif()
    FetchContent_Declare(liquidglasscpp
        SOURCE_SUBDIR safarium_deferred_build
        URL "https://codeload.github.com/ElfariaKensington/LiquidGlassCPP/tar.gz/${SAFARIUM_LIQUIDGLASS_REVISION}"
        URL_HASH SHA256=c47e2cceb2d232b1a517ed363683d7d4af89cec2b19bb8d22d6993ed929c4e87)
    FetchContent_MakeAvailable(liquidglasscpp)
    set(LG_SOURCE_DIR "${liquidglasscpp_SOURCE_DIR}")
endif()
message(STATUS "SafariumCPP: LiquidGlassCPP ${SAFARIUM_LIQUIDGLASS_REVISION} at ${LG_SOURCE_DIR}")

include(cmake/GlassMotion.cmake)

set(_ui_font_dir "${CMAKE_CURRENT_SOURCE_DIR}/resources/fonts")
function(safarium_embed_fonts header)
    set(source "#pragma once\nnamespace safarium::embedded_font {\n")
    foreach(font IN LISTS ARGN)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ui_font_dir}/${font}")
        string(MAKE_C_IDENTIFIER "${font}" identifier)
        file(READ "${_ui_font_dir}/${font}" hex HEX)
        string(REGEX REPLACE "(................................)" "\\1\n" hex "${hex}")
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
        string(APPEND source "inline constexpr unsigned char ${identifier}[] = {\n${bytes}\n};\n")
    endforeach()
    string(APPEND source "}\n")
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/${header}" CONTENT "${source}" @ONLY)
endfunction()
safarium_embed_fonts(safarium_ui_fonts.hpp
    Inter-Regular.otf Inter-Medium.otf Inter-SemiBold.otf Inter-Bold.otf NotoSansSymbols2-Regular.ttf)
safarium_embed_fonts(safarium_web_fonts.hpp Inter-Regular.otf NotoSerif-Variable.ttf RobotoMono-Variable.ttf)

if(APPLE)
    set(SAFARIUM_SHADER_FILE "${LG_SOURCE_DIR}/src/shaders.metal")
elseif(WIN32)
    set(SAFARIUM_SHADER_FILE "${LG_SOURCE_DIR}/src/shaders.hlsl")
elseif(UNIX)
    set(SAFARIUM_SHADER_FILE "${LG_SOURCE_DIR}/src/shaders.glsl")
endif()

set(BROWSER_CORE "${CMAKE_CURRENT_SOURCE_DIR}/../BrowserCore/src")
set_source_files_properties("${BROWSER_CORE}/SXPrivacyEngine.mm" PROPERTIES LANGUAGE CXX)
if(WIN32)
    # CEF 158's sandbox bootstrap loads the matching client DLL by basename.
    add_library(SafariumCPP SHARED)
    set_target_properties(SafariumCPP PROPERTIES PREFIX "" OUTPUT_NAME "Safarium")
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/resources/safarium.rc")
        target_sources(SafariumCPP PRIVATE resources/safarium.rc)
    endif()
else()
    add_executable(SafariumCPP)
    if(UNIX AND NOT APPLE)
        set_target_properties(SafariumCPP PROPERTIES OUTPUT_NAME "Safarium")
    endif()
endif()
if(APPLE)
    set(_asset_dir "$<TARGET_BUNDLE_DIR:SafariumCPP>/Contents/Resources/Assets")
else()
    set(_asset_dir "$<TARGET_FILE_DIR:SafariumCPP>/Assets")
endif()
set(_font_license_dir "${_asset_dir}/FontLicenses")
set(_shared_assets "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell/Resources/Assets")
set(_welcome_assets welcome/intro.mjpg welcome/wordmark.png welcome/pearl.jpg)
list(TRANSFORM _welcome_assets PREPEND "${_shared_assets}/")
set_property(TARGET SafariumCPP APPEND PROPERTY LINK_DEPENDS ${_welcome_assets})
add_custom_command(TARGET SafariumCPP POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_asset_dir}/welcome"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_welcome_assets} "${_asset_dir}/welcome"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_font_license_dir}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${_ui_font_dir}/Inter-OFL.txt" "${_ui_font_dir}/NotoSansSymbols2-OFL.txt"
        "${_ui_font_dir}/NotoSerif-OFL.txt" "${_ui_font_dir}/RobotoMono-OFL.txt"
        "${_font_license_dir}")
# Local metadata client for the explicitly approved AI gate operations.
add_executable(SafariumAIClient src/ai_gate_client.cpp src/ai_gate_transport.cpp)
set_target_properties(SafariumAIClient PROPERTIES OUTPUT_NAME "safarium-ai")
target_include_directories(SafariumAIClient PRIVATE src)
find_package(Threads REQUIRED)
target_link_libraries(SafariumAIClient PRIVATE Threads::Threads)
if(WIN32)
    target_compile_definitions(SafariumAIClient PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(SafariumAIClient PRIVATE advapi32 bcrypt)
    if(MINGW)
        target_link_options(SafariumAIClient PRIVATE -static)
    endif()
endif()
add_dependencies(SafariumCPP SafariumAIClient)

set(SAFARIUM_RUNTIME_SOURCES
    "${BROWSER_CORE}/SXPrivacyEngine.mm"
    src/browser_toolbar.cpp
    src/separate_strip.cpp
    src/vertical_rail.cpp
    src/tab_layouts.cpp
    src/browser_settings.cpp
    src/settings_forms.cpp
    src/browsing_stores.cpp
    src/profile_store.cpp
    src/bookmark_import.cpp
    src/extension_compatibility.cpp
    src/extension_import_job.cpp
    src/local_extension_install.cpp
    src/extension_settings.cpp
    src/ai_provider.cpp
    src/cli_provider.cpp
    src/ai_workflow.cpp
    src/ai_settings.cpp
    src/profiles_settings.cpp
    src/ai_gate.cpp
    src/ai_gate_transport.cpp
    src/ai_gate_integration.cpp
    src/described_extension.cpp
    src/described_extension_installation.cpp
    src/trackpad_replay.cpp
    src/notify_plan.cpp
    src/notify_page.cpp
    src/notify_panel.cpp
    src/notify_banner.cpp
    src/notify_actions.cpp
    src/privacy_engine.cpp
    src/privacy_report.cpp
    src/web_engine_cef.cpp
    src/mock_browser.cpp
    src/site_data_cef.cpp
    src/website_data.cpp
    src/distraction_dust.cpp src/video_overlay.cpp src/pip_overlay.cpp
    src/page_translate_core.cpp src/page_translate.cpp src/reader_mode.cpp src/reader_session.cpp
    src/favorites_bar.cpp
    src/start_page.cpp
    src/touch_discovery.cpp
    src/touch_fetch.cpp
    src/touch_artwork.cpp
    src/favorite_icons.cpp
    src/page_pinch.cpp
    src/pull_refresh.cpp
    src/refresh_navigation.cpp
    src/elastic_scroll.cpp
    src/swipe_navigation.cpp
    src/page_gestures.cpp
    src/fullscreen_zoom.cpp
    src/page_failure.cpp
    src/customize_sheet.cpp
    src/app_welcome.cpp
    src/welcome.cpp
    src/welcome_film.cpp
    src/toolbar_customization.cpp
    src/toolbar_actions.cpp
    src/application_menu.cpp
    src/website_settings_pane.cpp
    src/private_lock.cpp
    src/history_page.cpp
    src/tab_thumbnail_cache.cpp
    src/safarium_app.cpp
)
if(APPLE)
    include(cmake/ExtensionConverter.cmake)
    link_safarium_converter(SafariumCPP)
    list(APPEND SAFARIUM_RUNTIME_SOURCES src/live_text_mac.cpp src/mac_credential_store.mm)
    list(APPEND SAFARIUM_RUNTIME_SOURCES src/cef_application_mac.mm src/external_open_mac.mm src/site_permission_mac.mm src/extension_runtime_mac.mm src/tab_drop_window_mac.mm src/fullscreen_mac.mm src/pip_window_mac.mm src/page_translate_mac.mm src/download_dock_mac.mm src/devtools_window_mac.mm)
    set_source_files_properties(src/site_permission_mac.mm src/external_open_mac.mm src/mac_credential_store.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_source_files_properties(src/extension_runtime_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wno-deprecated-declarations;-Wno-nullability-completeness" INCLUDE_DIRECTORIES "${BROWSER_CORE}/../include")
    set_source_files_properties(src/fullscreen_mac.mm src/pip_window_mac.mm src/page_translate_mac.mm src/download_dock_mac.mm src/devtools_window_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
else()
    list(APPEND SAFARIUM_RUNTIME_SOURCES src/tab_drop_window.cpp src/fullscreen_desktop.cpp src/pip_window_desktop.cpp src/download_dock_stub.cpp src/cef_render_process.cpp src/devtools_window.cpp src/app_link_desktop.cpp)
endif()
target_sources(SafariumCPP PRIVATE src/main.cpp ${SAFARIUM_RUNTIME_SOURCES})

target_include_directories(SafariumCPP PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${BROWSER_CORE}" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(SafariumCPP PRIVATE SafariumGlass)

# Opt in while the Windows Swift port is being developed. The existing CEF
# bootstrap and LiquidGlass host remain responsible for the native window.
option(SAFARIUM_SWIFT_BRIDGE "Build the shared Swift URL normalizer for Windows" OFF)
if(SAFARIUM_SWIFT_BRIDGE)
    if(NOT WIN32)
        message(FATAL_ERROR "SAFARIUM_SWIFT_BRIDGE requires a Windows Swift toolchain")
    endif()
    find_program(SAFARIUM_SWIFTC swiftc REQUIRED)
    set(SAFARIUM_SWIFT_LIBRARY_DIR "" CACHE PATH "Optional directory containing Swift Windows import libraries")
    set(SAFARIUM_SWIFT_RUNTIME_DIR "" CACHE PATH "Optional directory containing Swift Windows runtime DLLs")
    set(_swift_library_flags "")
    if(SAFARIUM_SWIFT_LIBRARY_DIR)
        list(APPEND _swift_library_flags -L "${SAFARIUM_SWIFT_LIBRARY_DIR}")
    endif()
    set(_swift_bridge_dir "${CMAKE_CURRENT_BINARY_DIR}/swift-bridge")
    set(_swift_bridge_dll "${_swift_bridge_dir}/SafariumSwift.dll")
    set(_swift_normalizer "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell/Sources/Safarium/Engine/URLInputNormalizer.swift")
    set(_swift_search "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell/Sources/Safarium/Engine/BrowserSearchEngine.swift")
    set(_swift_metrics "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell/Sources/Safarium/Engine/CompactTabMetrics.swift")
    set(_swift_bridge "${CMAKE_CURRENT_SOURCE_DIR}/swift/WindowsURLBridge.swift")
    add_custom_command(OUTPUT "${_swift_bridge_dll}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_swift_bridge_dir}"
        COMMAND "${SAFARIUM_SWIFTC}" -O -emit-library -module-name SafariumSwift ${_swift_library_flags}
            -Xlinker /EXPORT:safarium_normalize_url -Xlinker /EXPORT:safarium_compact_tab_metrics -Xlinker /EXPORT:safarium_compact_track_width
            "${_swift_normalizer}" "${_swift_search}" "${_swift_metrics}" "${_swift_bridge}" -o "${_swift_bridge_dll}"
        DEPENDS "${_swift_normalizer}" "${_swift_search}" "${_swift_metrics}" "${_swift_bridge}"
        VERBATIM)
    add_custom_target(SafariumSwiftBridge DEPENDS "${_swift_bridge_dll}")
    add_dependencies(SafariumCPP SafariumSwiftBridge)
    target_compile_definitions(SafariumCPP PRIVATE SAFARIUM_SWIFT_BRIDGE)
    add_custom_command(TARGET SafariumCPP POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_swift_bridge_dll}" "$<TARGET_FILE_DIR:SafariumCPP>/SafariumSwift.dll"
        VERBATIM)
    if(SAFARIUM_SWIFT_RUNTIME_DIR)
        file(GLOB _swift_runtime_dlls "${SAFARIUM_SWIFT_RUNTIME_DIR}/*.dll")
        if(NOT _swift_runtime_dlls)
            message(FATAL_ERROR "No Swift runtime DLLs found in SAFARIUM_SWIFT_RUNTIME_DIR")
        endif()
        add_custom_command(TARGET SafariumCPP POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_swift_runtime_dlls} "$<TARGET_FILE_DIR:SafariumCPP>/"
            VERBATIM)
    endif()
endif()


if(MINGW)
    # Use the SQLite implementation shipped with Windows. Only the header is needed.
    find_path(SQLite3_INCLUDE_DIR sqlite3.h REQUIRED)
    set(sqlite_def "${CMAKE_CURRENT_SOURCE_DIR}/cmake/winsqlite3.def")
    set(sqlite_import "${CMAKE_CURRENT_BINARY_DIR}/libwinsqlite3.a")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sqlite_def}")
    execute_process(COMMAND "${CMAKE_DLLTOOL}" -d "${sqlite_def}" -l "${sqlite_import}"
                    COMMAND_ERROR_IS_FATAL ANY)
    add_library(SQLite3::SQLite3 STATIC IMPORTED)
    set_target_properties(SQLite3::SQLite3 PROPERTIES IMPORTED_LOCATION "${sqlite_import}"
                          INTERFACE_INCLUDE_DIRECTORIES "${SQLite3_INCLUDE_DIR}")
else()
    find_package(SQLite3 REQUIRED)
    if(NOT TARGET SQLite3::SQLite3 AND TARGET SQLite::SQLite3)
        add_library(SQLite3::SQLite3 ALIAS SQLite::SQLite3)
    endif()
endif()
target_link_libraries(SafariumCPP PRIVATE SQLite3::SQLite3)
if(WIN32)
    target_link_libraries(SafariumCPP PRIVATE shlwapi bcrypt shell32 advapi32 comctl32 gdiplus)
    target_compile_definitions(SafariumCPP PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    if(MINGW)
        target_link_options(SafariumCPP PRIVATE -static)
    endif()
elseif(APPLE)
    target_link_libraries(SafariumCPP PRIVATE
        "-framework Security"
        "-framework Foundation"
        "-framework CoreImage"
        "-framework ImageIO"
        "-framework IOSurface"
        "-framework ApplicationServices"
        "-weak_framework ScreenCaptureKit")
elseif(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    find_package(X11 QUIET COMPONENTS Xrandr)
    if(TARGET X11::Xrandr)
        target_compile_definitions(SafariumCPP PRIVATE SAFARIUM_XRANDR=1)
        target_link_libraries(SafariumCPP PRIVATE X11::Xrandr)
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(SAFARIUM_GIO REQUIRED IMPORTED_TARGET gio-2.0)
    target_link_libraries(SafariumCPP PRIVATE PkgConfig::SAFARIUM_GIO)
    pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
    if(LIBSECRET_FOUND)
        target_compile_definitions(SafariumCPP PRIVATE SAFARIUM_HAVE_LIBSECRET=1)
        target_link_libraries(SafariumCPP PRIVATE PkgConfig::LIBSECRET)
    endif()
    find_package(OpenSSL REQUIRED)
    target_link_libraries(SafariumCPP PRIVATE Threads::Threads OpenSSL::Crypto)
endif()

# Cross-platform Chromium Embedded Framework (CEF) OSR engine integration (macOS, Windows, Linux)
set(SAFARIUM_CEF_ROOT "" CACHE PATH "Path to CEF binary distribution root (containing include/cef_app.h)")
set(SAFARIUM_CEF_WRAPPER "" CACHE FILEPATH "Path to prebuilt libcef_dll_wrapper static library")

if(NOT SAFARIUM_CEF_ROOT)
    if(APPLE)
        set(SAFARIUM_CEF_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../BrowserCore/third_party/cef")
    elseif(WIN32)
        file(GLOB _cef_win_candidates "${CMAKE_CURRENT_SOURCE_DIR}/../build/cef-prebuilt/*windows64*/include/cef_app.h")
        if(_cef_win_candidates)
            list(GET _cef_win_candidates 0 _cef_header)
            get_filename_component(SAFARIUM_CEF_ROOT "${_cef_header}/../.." ABSOLUTE)
        endif()
    elseif(UNIX)
        file(GLOB _cef_lin_candidates "${CMAKE_CURRENT_SOURCE_DIR}/../build/cef-prebuilt/*linux*")
        if(_cef_lin_candidates)
            list(GET _cef_lin_candidates 0 SAFARIUM_CEF_ROOT)
        endif()
    endif()
endif()

if(NOT SAFARIUM_CEF_WRAPPER AND SAFARIUM_CEF_ROOT)
    if(APPLE)
        set(SAFARIUM_CEF_WRAPPER "${CMAKE_CURRENT_SOURCE_DIR}/../BrowserCore/build/libcef_dll_wrapper/libcef_dll_wrapper.a")
    elseif(WIN32)
        if(EXISTS "${SAFARIUM_CEF_ROOT}/build/libcef_dll_wrapper/Release/libcef_dll_wrapper.lib")
            set(SAFARIUM_CEF_WRAPPER "${SAFARIUM_CEF_ROOT}/build/libcef_dll_wrapper/Release/libcef_dll_wrapper.lib")
        elseif(EXISTS "${SAFARIUM_CEF_ROOT}/Release/libcef_dll_wrapper.lib")
            set(SAFARIUM_CEF_WRAPPER "${SAFARIUM_CEF_ROOT}/Release/libcef_dll_wrapper.lib")
        elseif(EXISTS "${SAFARIUM_CEF_ROOT}/libcef_dll_wrapper/libcef_dll_wrapper.lib")
            set(SAFARIUM_CEF_WRAPPER "${SAFARIUM_CEF_ROOT}/libcef_dll_wrapper/libcef_dll_wrapper.lib")
        endif()
    elseif(UNIX)
        if(EXISTS "${SAFARIUM_CEF_ROOT}/build/libcef_dll_wrapper/libcef_dll_wrapper.a")
            set(SAFARIUM_CEF_WRAPPER "${SAFARIUM_CEF_ROOT}/build/libcef_dll_wrapper/libcef_dll_wrapper.a")
        elseif(EXISTS "${SAFARIUM_CEF_ROOT}/libcef_dll_wrapper/libcef_dll_wrapper.a")
            set(SAFARIUM_CEF_WRAPPER "${SAFARIUM_CEF_ROOT}/libcef_dll_wrapper/libcef_dll_wrapper.a")
        endif()
    endif()
endif()

set(_safarium_cef_wrapper_target "")
if(SAFARIUM_CEF_ROOT AND EXISTS "${SAFARIUM_CEF_ROOT}/include/cef_app.h")
    if(SAFARIUM_CEF_WRAPPER AND EXISTS "${SAFARIUM_CEF_WRAPPER}")
        set(_safarium_cef_wrapper_target "${SAFARIUM_CEF_WRAPPER}")
    elseif(EXISTS "${SAFARIUM_CEF_ROOT}/libcef_dll/wrapper/libcef_dll_wrapper.cc")
        # Build libcef_dll_wrapper directly from source when no prebuilt wrapper archive is present
        file(GLOB _cef_wrap_srcs
            "${SAFARIUM_CEF_ROOT}/libcef_dll/shutdown_checker.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/transfer_util.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/base/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/cpptoc/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/cpptoc/views/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/cpptoc/test/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/ctocpp/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/ctocpp/views/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/ctocpp/test/*.cc"
            "${SAFARIUM_CEF_ROOT}/libcef_dll/wrapper/*.cc"
        )
        list(FILTER _cef_wrap_srcs EXCLUDE REGEX "libcef_dll_dylib\.cc$")
        if(NOT WIN32)
            list(FILTER _cef_wrap_srcs EXCLUDE REGEX "_win\.cc$")
        endif()
        if(NOT APPLE)
            list(FILTER _cef_wrap_srcs EXCLUDE REGEX "_mac\.(cc|mm)$")
        endif()
        # Exclude DLL-side cpptoc/ctocpp stubs if libcef_dll was copied raw without make_distrib.py
        set(_cef_wrap_client_srcs "")
        foreach(_src ${_cef_wrap_srcs})
            string(REGEX REPLACE "\.cc$" ".h" _hdr "${_src}")
            set(_is_dll_only OFF)
            if(_src MATCHES "/(cpptoc|ctocpp)/" AND EXISTS "${_hdr}")
                file(READ "${_hdr}" _hdr_head LIMIT 1200)
                if(_hdr_head MATCHES "BUILDING_CEF_SHARED")
                    set(_is_dll_only ON)
                endif()
            endif()
            if(NOT _is_dll_only)
                list(APPEND _cef_wrap_client_srcs "${_src}")
            endif()
        endforeach()
        add_library(safarium_libcef_dll_wrapper STATIC ${_cef_wrap_client_srcs})
        target_compile_definitions(safarium_libcef_dll_wrapper PRIVATE WRAPPING_CEF_SHARED)
        if(WIN32)
            target_compile_definitions(safarium_libcef_dll_wrapper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
            target_compile_definitions(safarium_libcef_dll_wrapper PRIVATE UNICODE _UNICODE)
            if(MINGW)
                set_source_files_properties("${SAFARIUM_CEF_ROOT}/libcef_dll/base/cef_logging.cc" PROPERTIES COMPILE_OPTIONS "-include;cstdint")
            endif()
        endif()
        target_include_directories(safarium_libcef_dll_wrapper PUBLIC "${SAFARIUM_CEF_ROOT}")
        set(_safarium_cef_wrapper_target safarium_libcef_dll_wrapper)
    endif()
endif()

if(SAFARIUM_CEF_ROOT AND EXISTS "${SAFARIUM_CEF_ROOT}/include/cef_app.h" AND _safarium_cef_wrapper_target)
    message(STATUS "SafariumCPP: CEF OSR (${SAFARIUM_CEF_ROOT})")

    target_include_directories(SafariumCPP PRIVATE "${SAFARIUM_CEF_ROOT}")
    target_link_libraries(SafariumCPP PRIVATE "${_safarium_cef_wrapper_target}")
    if(WIN32)
        target_link_libraries(SafariumCPP PRIVATE wintrust crypt32)
        if(NOT EXISTS "${SAFARIUM_CEF_ROOT}/Release/libcef.dll" OR NOT EXISTS "${SAFARIUM_CEF_ROOT}/Resources/icudtl.dat")
            message(FATAL_ERROR "The Windows CEF distribution is missing libcef.dll or Resources/icudtl.dat")
        endif()
        if(EXISTS "${SAFARIUM_CEF_ROOT}/Release/libcef.dll.lib")
            set(_cef_windows_import_library "${SAFARIUM_CEF_ROOT}/Release/libcef.dll.lib")
        elseif(EXISTS "${SAFARIUM_CEF_ROOT}/Release/libcef.lib")
            set(_cef_windows_import_library "${SAFARIUM_CEF_ROOT}/Release/libcef.lib")
        else()
            message(FATAL_ERROR "CEF import library missing in ${SAFARIUM_CEF_ROOT}/Release")
        endif()
        target_link_libraries(SafariumCPP PRIVATE "${_cef_windows_import_library}")
        if(NOT EXISTS "${SAFARIUM_CEF_ROOT}/Release/bootstrap.exe")
            message(FATAL_ERROR "Windows requires the sandbox bootstrap from the matching CEF distribution")
        endif()
        add_custom_command(TARGET SafariumCPP POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SAFARIUM_CEF_ROOT}/Release/bootstrap.exe" "$<TARGET_FILE_DIR:SafariumCPP>/Safarium.exe")
        # Keep non-CEF UI, storage and graphics dependencies out of the sandboxed child.
        add_library(SafariumCEFHelper SHARED src/cef_subprocess_win.cpp src/cef_render_process.cpp)
        set_target_properties(SafariumCEFHelper PROPERTIES PREFIX "" OUTPUT_NAME "SafariumHelper")
        target_include_directories(SafariumCEFHelper PRIVATE "${SAFARIUM_CEF_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(SafariumCEFHelper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(SafariumCEFHelper PRIVATE "${_safarium_cef_wrapper_target}"
                              "${_cef_windows_import_library}" wintrust crypt32)
        if(MINGW)
            # The sandbox bootstrap loads this DLL without a compiler runtime on PATH.
            target_link_options(SafariumCEFHelper PRIVATE -static)
        endif()
        add_custom_command(TARGET SafariumCEFHelper POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SAFARIUM_CEF_ROOT}/Release/bootstrap.exe" "$<TARGET_FILE_DIR:SafariumCEFHelper>/SafariumHelper.exe")
        add_dependencies(SafariumCPP SafariumCEFHelper)
        foreach(notice LICENSE.txt CREDITS.html)
            if(EXISTS "${SAFARIUM_CEF_ROOT}/${notice}")
                add_custom_command(TARGET SafariumCPP POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${SAFARIUM_CEF_ROOT}/${notice}" "$<TARGET_FILE_DIR:SafariumCPP>/CEF-${notice}")
            endif()
        endforeach()
        # Copy CEF Windows runtime DLLs, V8/Vulkan assets, and Resources alongside SafariumCPP.exe
        file(GLOB _cef_win_runtime
            "${SAFARIUM_CEF_ROOT}/Release/*.dll"
            "${SAFARIUM_CEF_ROOT}/Release/*.bin"
            "${SAFARIUM_CEF_ROOT}/Release/*.json"
        )
        foreach(_f ${_cef_win_runtime})
            add_custom_command(TARGET SafariumCPP POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_f}" "$<TARGET_FILE_DIR:SafariumCPP>/"
            )
        endforeach()
        if(EXISTS "${SAFARIUM_CEF_ROOT}/Resources")
            add_custom_command(TARGET SafariumCPP POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${SAFARIUM_CEF_ROOT}/Resources" "$<TARGET_FILE_DIR:SafariumCPP>/"
                COMMENT "Copying CEF Resources alongside SafariumCPP"
            )
        endif()
    elseif(UNIX AND NOT APPLE AND EXISTS "${SAFARIUM_CEF_ROOT}/Release/libcef.so")
        target_link_libraries(SafariumCPP PRIVATE "${SAFARIUM_CEF_ROOT}/Release/libcef.so")
        set_target_properties(SafariumCPP PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
        file(GLOB _cef_lin_runtime
            "${SAFARIUM_CEF_ROOT}/Release/*.so*"
            "${SAFARIUM_CEF_ROOT}/Release/*.bin"
            "${SAFARIUM_CEF_ROOT}/Release/*.json"
        )
        foreach(_f ${_cef_lin_runtime})
            add_custom_command(TARGET SafariumCPP POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_f}" "$<TARGET_FILE_DIR:SafariumCPP>/"
            )
        endforeach()
        if(EXISTS "${SAFARIUM_CEF_ROOT}/Resources")
            add_custom_command(TARGET SafariumCPP POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_directory "${SAFARIUM_CEF_ROOT}/Resources" "$<TARGET_FILE_DIR:SafariumCPP>/"
                COMMENT "Copying CEF Resources alongside SafariumCPP"
            )
        endif()
    endif()
else()
    message(FATAL_ERROR "A working CEF distribution and wrapper are required. Set SAFARIUM_CEF_ROOT and optionally SAFARIUM_CEF_WRAPPER.")
endif()

if(APPLE)
    target_compile_options(SafariumCPP PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -mmacosx-version-min=14.0)
elseif(WIN32)
    if(MSVC)
        target_compile_options(SafariumCPP PRIVATE /W3 /utf-8 /EHsc)
    else()
        target_compile_options(SafariumCPP PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
    endif()
elseif(UNIX)
    target_compile_options(SafariumCPP PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

if(APPLE)
    include(cmake/MacBundle.cmake)
else()
    add_custom_command(TARGET SafariumCPP POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${SAFARIUM_SHADER_FILE}"
            "$<TARGET_FILE_DIR:SafariumCPP>/"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${_shared_assets}/Components"
            "$<TARGET_FILE_DIR:SafariumCPP>/Assets/Components"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell/Resources/AppIcon.icns"
            "$<TARGET_FILE_DIR:SafariumCPP>/Assets/AppIcon.icns"
        COMMENT "Copying LiquidGlass shader and SafariShell components"
    )
endif()
include(cmake/DistractionScripts.cmake)
include(cmake/FullscreenVideo.cmake)
include(cmake/NotifyPage.cmake)
include(cmake/Reader.cmake)
include(cmake/WebElements.cmake)

if(WIN32)
    set(launch_path "$<TARGET_FILE_DIR:SafariumCPP>/Safarium.exe")
else()
    set(launch_path "$<TARGET_FILE:SafariumCPP>")
endif()
add_custom_target(preview
    COMMAND "${launch_path}"
    DEPENDS SafariumCPP
    WORKING_DIRECTORY "$<TARGET_FILE_DIR:SafariumCPP>"
    USES_TERMINAL VERBATIM)

include(CTest)
if(BUILD_TESTING)
    if(APPLE)
        add_executable(SafariumMacCredentialTests tests/mac_credentials.cpp src/mac_credential_store.mm)
        target_include_directories(SafariumMacCredentialTests PRIVATE src)
        target_link_libraries(SafariumMacCredentialTests PRIVATE "-framework Foundation" "-framework Security")
        add_test(NAME SafariumMacCredentialTests COMMAND SafariumMacCredentialTests)
    endif()
    add_executable(SafariumAIGateTests tests/ai_gate.cpp src/ai_gate.cpp src/ai_gate_transport.cpp)
    target_include_directories(SafariumAIGateTests PRIVATE src)
    target_link_libraries(SafariumAIGateTests PRIVATE Threads::Threads)
    if(WIN32)
        target_compile_definitions(SafariumAIGateTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(SafariumAIGateTests PRIVATE bcrypt advapi32)
        if(MINGW)
            target_link_options(SafariumAIGateTests PRIVATE -static)
        endif()
    endif()
    add_test(NAME SafariumAIGateTests COMMAND SafariumAIGateTests)
    set_tests_properties(SafariumAIGateTests PROPERTIES TIMEOUT 20)

    add_executable(SafariumStoreTests tests/stores.cpp src/bookmark_import.cpp src/extension_compatibility.cpp src/described_extension.cpp src/notify_plan.cpp src/touch_discovery.cpp src/touch_artwork.cpp src/toolbar_customization.cpp src/browser_settings.cpp src/browsing_stores.cpp src/profile_store.cpp
        src/privacy_engine.cpp "${BROWSER_CORE}/SXPrivacyEngine.mm")
    target_include_directories(SafariumStoreTests PRIVATE src "${BROWSER_CORE}")
    target_link_libraries(SafariumStoreTests PRIVATE SQLite3::SQLite3)
    if(APPLE)
        target_link_libraries(SafariumStoreTests PRIVATE "-framework CoreFoundation" "-framework Foundation")
    endif()
    if(WIN32)
        target_compile_definitions(SafariumStoreTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(SafariumStoreTests PRIVATE bcrypt)
        if(MINGW)
            target_link_options(SafariumStoreTests PRIVATE -static)
        endif()
    endif()
    add_test(NAME SafariumStoreTests COMMAND SafariumStoreTests)
    add_test(NAME SafariumNotifyTests COMMAND SafariumStoreTests --notify)
    add_test(NAME SafariumDescribedExtensionTests COMMAND SafariumStoreTests --described-extension)

    add_executable(SafariumTabTests tests/tabs.cpp src/trackpad_replay.cpp src/website_data.cpp src/distraction_dust.cpp src/video_overlay.cpp src/pip_overlay.cpp src/page_translate_core.cpp src/reader_mode.cpp src/page_pinch.cpp src/pull_refresh.cpp src/elastic_scroll.cpp src/swipe_navigation.cpp src/fullscreen_zoom.cpp src/browser_toolbar.cpp src/separate_strip.cpp src/vertical_rail.cpp src/toolbar_customization.cpp src/tab_thumbnail_cache.cpp
        src/browser_settings.cpp src/welcome.cpp src/welcome_film.cpp "${BROWSER_CORE}/SXPrivacyEngine.mm")
    if(APPLE)
        target_sources(SafariumTabTests PRIVATE src/page_translate_mac.mm)
    endif()
    target_include_directories(SafariumTabTests PRIVATE src "${BROWSER_CORE}" "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(SafariumTabTests PRIVATE SafariumGlass)
    if(WIN32)
        target_compile_definitions(SafariumTabTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
        target_link_libraries(SafariumTabTests PRIVATE bcrypt)
        if(MINGW)
            target_link_options(SafariumTabTests PRIVATE -static)
        endif()
    endif()
    add_test(NAME SafariumTabTests COMMAND SafariumTabTests "${_shared_assets}")

    if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
        option(SAFARIUM_TEST_CEF "Run live CEF tests with the desktop renderer" OFF)
        if(SAFARIUM_TEST_CEF)
            if(WIN32)
                # Use the same sandbox bootstrap and helper as the browser.
                add_library(SafariumDesktopTests SHARED tests/desktop_cef.cpp ${SAFARIUM_RUNTIME_SOURCES})
                set_target_properties(SafariumDesktopTests PROPERTIES PREFIX "")
                set(desktop_test_binary "$<TARGET_FILE_DIR:SafariumDesktopTests>/SafariumDesktopTests.exe")
                add_custom_command(TARGET SafariumDesktopTests POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${SAFARIUM_CEF_ROOT}/Release/bootstrap.exe" "${desktop_test_binary}" VERBATIM)
                set(desktop_test_command "${CMAKE_COMMAND}" "-DTEST_BINARY=${desktop_test_binary}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/desktop_cef_win.cmake")
                if(MINGW)
                    target_link_options(SafariumDesktopTests PRIVATE -static)
                endif()
            else()
                add_executable(SafariumDesktopTests tests/desktop_cef.cpp ${SAFARIUM_RUNTIME_SOURCES})
                set_target_properties(SafariumDesktopTests PROPERTIES BUILD_RPATH "$ORIGIN")
                set(desktop_test_command "$<TARGET_FILE:SafariumDesktopTests>" --test-type)
            endif()
            target_include_directories(SafariumDesktopTests PRIVATE "$<TARGET_PROPERTY:SafariumCPP,INCLUDE_DIRECTORIES>")
            target_compile_definitions(SafariumDesktopTests PRIVATE "$<TARGET_PROPERTY:SafariumCPP,COMPILE_DEFINITIONS>"
                SAFARIUM_DESKTOP_TESTS=1)
            target_compile_options(SafariumDesktopTests PRIVATE "$<TARGET_PROPERTY:SafariumCPP,COMPILE_OPTIONS>")
            target_link_libraries(SafariumDesktopTests PRIVATE "$<TARGET_PROPERTY:SafariumCPP,LINK_LIBRARIES>")
            add_dependencies(SafariumDesktopTests SafariumCPP)
            add_test(NAME SafariumDesktopGestureTests COMMAND ${desktop_test_command})
            add_test(NAME SafariumPageFeedbackTests COMMAND ${desktop_test_command})
            set_tests_properties(SafariumPageFeedbackTests PROPERTIES ENVIRONMENT "SAFARIUM_TEST_PAGE_FEEDBACK=1")
            add_test(NAME SafariumRestoredHistoryTests COMMAND ${desktop_test_command})
            set_tests_properties(SafariumRestoredHistoryTests PROPERTIES ENVIRONMENT "SAFARIUM_TEST_RESTORED_HISTORY=1")
            add_test(NAME SafariumPipTests COMMAND ${desktop_test_command})
            add_test(NAME SafariumTranslateTests COMMAND ${desktop_test_command})
            set_tests_properties(SafariumPipTests PROPERTIES ENVIRONMENT "SAFARIUM_TEST_PIP_ONLY=1")
            set_tests_properties(SafariumTranslateTests PROPERTIES ENVIRONMENT "SAFARIUM_TEST_TRANSLATE_ONLY=1")
            set_tests_properties(SafariumDesktopGestureTests SafariumPageFeedbackTests SafariumRestoredHistoryTests SafariumPipTests SafariumTranslateTests
                PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated;FATAL:")
            find_package(Python3 COMPONENTS Interpreter QUIET)
            if(Python3_Interpreter_FOUND)
                add_test(NAME SafariumProfileDataTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py" ${desktop_test_command})
                set_tests_properties(SafariumProfileDataTests PROPERTIES TIMEOUT 240 RUN_SERIAL TRUE
                    ENVIRONMENT "SAFARIUM_TEST_PROFILE_DATA=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Cannot create profile at path;Safarium renderer terminated;FATAL:")
            endif()
        endif()
    endif()

    if(APPLE)
        option(SAFARIUM_TEST_CEF "Test live tabs with the local Safarium.app framework and helper" OFF)
        if(SAFARIUM_TEST_CEF)
            set(_live_text_test "${CMAKE_CURRENT_BINARY_DIR}/SafariumLiveTextTests")
            set(_live_text_cases "${CMAKE_CURRENT_SOURCE_DIR}/tests/live_text_cases.swift")
            add_custom_command(OUTPUT "${_live_text_test}"
                COMMAND "${SAFARIUM_SWIFTC}" -parse-as-library -target "${SX_SWIFT_TARGET}"
                    "${SX_LIVE_TEXT}" "${_live_text_cases}" -o "${_live_text_test}"
                DEPENDS "${SX_LIVE_TEXT}" "${_live_text_cases}" VERBATIM)
            add_custom_target(SafariumLiveTextChecks ALL DEPENDS "${_live_text_test}")
            add_test(NAME SafariumLiveTextTests COMMAND "${_live_text_test}")
            set_tests_properties(SafariumLiveTextTests PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
            add_executable(SafariumLiveTabTests tests/live_tabs.cpp tests/context_menu_mac.mm ${SAFARIUM_RUNTIME_SOURCES})
            set_source_files_properties(tests/context_menu_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            add_test(NAME SafariumWindowButtonTests COMMAND SafariumLiveTabTests --window-buttons)
            set_tests_properties(SafariumWindowButtonTests PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE
                PASS_REGULAR_EXPRESSION "Window button checks completed"
                FAIL_REGULAR_EXPRESSION "Window buttons failure")
            add_test(NAME SafariumNativeContextMenuTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumNativeContextMenuTests PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_CONTEXT_MENU=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;ObserverListReentrancyPolicy")
            add_test(NAME SafariumActivationClickTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumActivationClickTests PROPERTIES TIMEOUT 30 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_ACTIVATION_CLICK=1"
                PASS_REGULAR_EXPRESSION "Activation click checks completed")
            add_test(NAME SafariumSidebarSyncTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumSidebarSyncTests PROPERTIES TIMEOUT 35 RUN_SERIAL TRUE SKIP_RETURN_CODE 77
                ENVIRONMENT "SAFARIUM_TEST_SIDEBAR_SYNC=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumWindowOpacityTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumWindowOpacityTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_WINDOW_OPACITY=1"
                PASS_REGULAR_EXPRESSION "Window opacity and glass checks completed"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            target_compile_definitions(SafariumLiveTabTests PRIVATE SAFARIUM_HEADLESS_TESTS=1)
            target_include_directories(SafariumLiveTabTests PRIVATE src "${BROWSER_CORE}"
                "${SAFARIUM_CEF_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}")
            add_dependencies(SafariumLiveTabTests SafariumCPP)
            link_safarium_converter(SafariumLiveTabTests)
            add_custom_command(TARGET SafariumLiveTabTests POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different "${SAFARIUM_SHADER_FILE}"
                    "$<TARGET_FILE_DIR:SafariumLiveTabTests>/"
                VERBATIM)
            target_link_libraries(SafariumLiveTabTests PRIVATE SafariumGlass SQLite3::SQLite3 "${_safarium_cef_wrapper_target}"
                "-framework Security" "-framework Foundation" "-framework CoreImage" "-framework CoreMedia" "-framework ImageIO" "-framework IOSurface" "-framework ApplicationServices" "-weak_framework ScreenCaptureKit")
            # Use Chromium's test mode so CTest owns the timeout on a busy build host.
            add_test(NAME SafariumToolbarDragTests COMMAND SafariumLiveTabTests --toolbar-drags)
            add_test(NAME SafariumSelectedTextDragTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumSelectedTextDragTests PROPERTIES TIMEOUT 25 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=text-drag"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumImageDragTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumImageDragTests PROPERTIES TIMEOUT 35 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_IMAGE_DRAG=1" FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumProfileWindowTests COMMAND SafariumLiveTabTests --verify-profiles)
            add_test(NAME SafariumRecentDetailTests COMMAND SafariumLiveTabTests --verify-recent-details)
            add_test(NAME SafariumNotifyEditorTests COMMAND SafariumLiveTabTests --verify-notify-editor)
            add_test(NAME SafariumCustomizationTests COMMAND SafariumLiveTabTests --verify-described-editor)
            add_test(NAME SafariumExtensionDetailTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumExtensionDetailTests PROPERTIES ENVIRONMENT "SAFARIUM_TEST_EXTENSIONS_ONLY=1;SAFARIUM_TEST_EXTENSION_DETAILS=1" TIMEOUT 60)
            add_test(NAME SafariumSettingsPreviewTests COMMAND SafariumLiveTabTests --verify-settings-previews)
            add_test(NAME SafariumSegmentLensTests COMMAND SafariumLiveTabTests --verify-segment-lenses)
            add_test(NAME SafariumFavoriteMotionTests COMMAND SafariumLiveTabTests --verify-favorite-motion)
            add_test(NAME SafariumMenuDismissalTests COMMAND SafariumLiveTabTests --verify-menu-fade)
            add_test(NAME SafariumLiveTabTests COMMAND SafariumLiveTabTests --test-type)
            add_test(NAME SafariumLookUpTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumLookUpTests PROPERTIES TIMEOUT 35 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_LOOKUP_CARET=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumToolbarScrollTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumToolbarScrollTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=toolbar"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumToolbarMotionTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumToolbarMotionTests PROPERTIES TIMEOUT 45
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=toolbar-motion"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumKeyboardScrollTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumKeyboardScrollTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=keyboard"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumNativeTabColorTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumNativeTabColorTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=tab-colors"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumZoomScrollTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumZoomScrollTests PROPERTIES TIMEOUT 90
                ENVIRONMENT "SAFARIUM_TEST_ZOOM_SCROLL=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumNativeGestureTests COMMAND SafariumLiveTabTests --test-type)
            add_test(NAME SafariumPageFeedbackTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumPageFeedbackTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=feedback"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumRefreshNavigationTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumRefreshNavigationTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=refresh-navigation"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated")
            add_test(NAME SafariumRefreshFadeTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumRefreshFadeTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=refresh-fade"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated")
            add_test(NAME SafariumNativePageMotionTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumNativePageMotionTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=motion"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumTabPreviewTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumTabPreviewTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=previews"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumLightboxPinchTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumLightboxPinchTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=lightbox"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            set_tests_properties(SafariumNativeGestureTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumVideoScrollTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumVideoScrollTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=video"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumNativeHistoryTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumNativeHistoryTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=history"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumRestoredHistoryTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumRestoredHistoryTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=restored-history"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumPageTransitionTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumPageTransitionTests PROPERTIES TIMEOUT 35
                ENVIRONMENT "SAFARIUM_TEST_TRANSITIONS=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumNestedScrollTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumNestedScrollTests PROPERTIES TIMEOUT 30
                ENVIRONMENT "SAFARIUM_TEST_NESTED_SCROLL_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumIdleFrameTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumIdleFrameTests PROPERTIES TIMEOUT 30
                ENVIRONMENT "SAFARIUM_TEST_IDLE_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumPipTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumPipTests PROPERTIES TIMEOUT 45
                ENVIRONMENT "SAFARIUM_TEST_PIP_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumTranslateTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumTranslateTests PROPERTIES TIMEOUT 45
                ENVIRONMENT "SAFARIUM_TEST_TRANSLATE_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            add_test(NAME SafariumProgressBarTests COMMAND SafariumLiveTabTests --test-type)
            set_tests_properties(SafariumProgressBarTests PROPERTIES TIMEOUT 30
                ENVIRONMENT "SAFARIUM_TEST_PROGRESS_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            find_package(Python3 COMPONENTS Interpreter QUIET)
            if(Python3_Interpreter_FOUND)
                add_test(NAME SafariumInlineMenuTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumInlineMenuTests PROPERTIES TIMEOUT 40
                    ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=inline"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                add_test(NAME SafariumPasskeyScriptTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumPasskeyScriptTests PROPERTIES TIMEOUT 40
                    ENVIRONMENT "SAFARIUM_TEST_NATIVE_GESTURES=passkeys"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                add_test(NAME SafariumExtensionTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
            else()
                add_test(NAME SafariumExtensionTests COMMAND SafariumLiveTabTests --test-type)
            endif()
            set_tests_properties(SafariumExtensionTests PROPERTIES TIMEOUT 60
                ENVIRONMENT "SAFARIUM_TEST_EXTENSIONS_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            if(Python3_Interpreter_FOUND)
                add_test(NAME SafariumProfileDataTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumProfileDataTests PROPERTIES TIMEOUT 45
                    ENVIRONMENT "SAFARIUM_TEST_PROFILE_DATA=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Cannot create profile at path")
                add_test(NAME SafariumDownloadTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumDownloadTests PROPERTIES TIMEOUT 45
                    ENVIRONMENT "SAFARIUM_TEST_DOWNLOADS_ONLY=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                add_test(NAME SafariumDownloadNameTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumDownloadNameTests PROPERTIES TIMEOUT 45
                    ENVIRONMENT "SAFARIUM_TEST_DOWNLOADS_ONLY=1;SAFARIUM_TEST_DOWNLOAD_NAME=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                add_test(NAME SafariumDownloadSaveAsTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumDownloadSaveAsTests PROPERTIES TIMEOUT 45
                    ENVIRONMENT "SAFARIUM_TEST_DOWNLOAD_SAVE_AS=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                add_test(NAME SafariumDownloadWindowTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumDownloadWindowTests PROPERTIES TIMEOUT 45
                    ENVIRONMENT "SAFARIUM_TEST_DOWNLOAD_WINDOWS=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated")
                add_test(NAME SafariumNotifyLiveTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                add_test(NAME SafariumPageWorkflowTests COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py"
                    "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
                set_tests_properties(SafariumPageWorkflowTests PROPERTIES TIMEOUT 60
                    ENVIRONMENT "SAFARIUM_TEST_PAGE_WORKFLOWS=1"
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
                set_tests_properties(SafariumNotifyLiveTests PROPERTIES TIMEOUT 60
                    FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
            endif()
            set_tests_properties(SafariumLiveTabTests PROPERTIES TIMEOUT 60
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown")
        endif()
    endif()
    if(SAFARIUM_TEST_CEF AND Python3_Interpreter_FOUND)
        if(APPLE)
            set(desktop_test_command "$<TARGET_FILE:SafariumLiveTabTests>" --test-type)
        endif()
        if(desktop_test_command)
            add_test(NAME SafariumFaviconTests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py" ${desktop_test_command})
            set_tests_properties(SafariumFaviconTests PROPERTIES TIMEOUT 65 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_FAVICONS=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated;FATAL:")
            add_test(NAME SafariumReaderTests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py" ${desktop_test_command})
            set_tests_properties(SafariumReaderTests PROPERTIES TIMEOUT 65 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_READER_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated;FATAL:")
            add_test(NAME SafariumTranslatePreferenceTests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py" ${desktop_test_command})
            set_tests_properties(SafariumTranslatePreferenceTests PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_TRANSLATE_ONLY=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated;FATAL:")
            add_test(NAME SafariumAppLinkTests COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/notify_loopback.py" ${desktop_test_command})
            set_tests_properties(SafariumAppLinkTests PROPERTIES TIMEOUT 90 RUN_SERIAL TRUE
                ENVIRONMENT "SAFARIUM_TEST_APP_LINKS=1"
                FAIL_REGULAR_EXPRESSION "Skipping CefShutdown;Safarium renderer terminated;FATAL:")
        endif()
    endif()
endif()
