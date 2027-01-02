# Share the shell's icon, usage descriptions and document types, but keep
# the C++ and Swift applications distinct in Launch Services.
set(shell "${CMAKE_CURRENT_SOURCE_DIR}/../SafariShell")
set(core "${CMAKE_CURRENT_SOURCE_DIR}/../BrowserCore")
set(framework "${SAFARIUM_CEF_ROOT}/Release/Chromium Embedded Framework.framework")
# Use the same codec-enabled runtime as the Swift shell for the bundled SDK.
set(custom_framework "${core}/third_party/custom-chromium/Chromium Embedded Framework.framework")
if("${SAFARIUM_CEF_ROOT}" STREQUAL "${core}/third_party/cef" AND EXISTS "${custom_framework}/Chromium Embedded Framework")
    set(framework "${custom_framework}")
endif()
message(STATUS "Safarium macOS runtime: ${framework}")
if(NOT EXISTS "${framework}/Chromium Embedded Framework")
    message(FATAL_ERROR "Missing macOS CEF framework: ${framework}")
endif()
set(SAFARIUM_MACOS_BUNDLE_ID "com.safarium.browser" CACHE STRING "macOS bundle identifier for SafariumCPP")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${shell}/Info.plist")
file(READ "${shell}/Info.plist" plist)
if(NOT SAFARIUM_MACOS_BUNDLE_ID STREQUAL "com.safarium.browser")
    string(REPLACE "<string>com.safarium.browser</string>" "<string>${SAFARIUM_MACOS_BUNDLE_ID}</string>" plist "${plist}")
endif()
set(bundle_plist "${CMAKE_CURRENT_BINARY_DIR}/SafariumCPP-Info.plist.in")
set(branding_script "${CMAKE_CURRENT_LIST_DIR}/mac-branding.sh")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${branding_script}")
file(CONFIGURE OUTPUT "${bundle_plist}.tmp" CONTENT "${plist}" @ONLY)
execute_process(COMMAND /bin/bash "${branding_script}" "${bundle_plist}.tmp"
    "${CMAKE_CURRENT_BINARY_DIR}/Safarium.app/Contents/Resources"
    OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
configure_file("${bundle_plist}.tmp" "${bundle_plist}" COPYONLY)
set_target_properties(SafariumCPP PROPERTIES
    MACOSX_BUNDLE TRUE OUTPUT_NAME Safarium
    MACOSX_BUNDLE_INFO_PLIST "${bundle_plist}"
    XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED NO)

add_executable(SafariumCPPHelper "${core}/src/SXHelperMain.mm")
target_include_directories(SafariumCPPHelper PRIVATE "${SAFARIUM_CEF_ROOT}" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(SafariumCPPHelper PRIVATE -fobjc-arc -Wno-deprecated-declarations)
target_link_libraries(SafariumCPPHelper PRIVATE "${_safarium_cef_wrapper_target}"
    "-framework AppKit" "-framework Cocoa" "-framework Foundation" "-framework IOSurface")
add_dependencies(SafariumCPP SafariumCPPHelper)

# Use the shell and BrowserCore minimum instead of the build machine's SDK version.
if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    foreach(product IN ITEMS SafariumCPP SafariumCPPHelper SafariumAIClient)
        target_link_options(${product} PRIVATE -mmacosx-version-min=26.0)
    endforeach()
    target_compile_options(SafariumCPPHelper PRIVATE -mmacosx-version-min=26.0)
    target_compile_options(SafariumAIClient PRIVATE -mmacosx-version-min=26.0)
endif()

set(package_script "${CMAKE_CURRENT_LIST_DIR}/package-macos.sh")
set_property(TARGET SafariumCPP APPEND PROPERTY LINK_DEPENDS
    "${package_script}" "${branding_script}" "${CMAKE_CURRENT_LIST_DIR}/stage-stock-safari-icon.py" "${core}/scripts/make-helper-bundles.sh"
    "${core}/../scripts/macos-signing.sh"
    "${framework}/Chromium Embedded Framework" "${SAFARIUM_SHADER_FILE}"
    "${bundle_plist}" "${shell}/Resources/AppIcon.icns" "${core}/Safarium.entitlements"
    "$<TARGET_FILE:SafariumCPPHelper>" "$<TARGET_FILE:SafariumAIClient>")
add_custom_command(TARGET SafariumCPP POST_BUILD
    # The prior bundle may have been moved into Applications after testing.
    # Ninja recreates the executable directory but CMake only writes Info.plist
    # at configure time. Restore the configured metadata before signing.
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${bundle_plist}"
        "$<TARGET_BUNDLE_DIR:SafariumCPP>/Contents/Info.plist"
    COMMAND /bin/bash "${package_script}" "$<TARGET_BUNDLE_DIR:SafariumCPP>"
        "${SAFARIUM_CEF_ROOT}" "$<TARGET_FILE:SafariumCPPHelper>"
        "$<TARGET_FILE:SafariumAIClient>" "${SAFARIUM_SHADER_FILE}" "${framework}"
    COMMENT "Bundling and signing Safarium.app" VERBATIM)
install(TARGETS SafariumCPP BUNDLE DESTINATION .)
