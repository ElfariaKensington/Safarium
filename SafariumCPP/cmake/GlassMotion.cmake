# Upstream tests verify the stock drag physics. Keep them and their library
# together in the original source tree, separate from Safarium's motion policy.
set(LG_BUILD_DEMO OFF)
if(LG_BUILD_TESTS)
    # Visual Studio needs the test projects in the top-level solution.
    add_subdirectory("${LG_SOURCE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/LiquidGlassCPP")
endif()

# Build the app, its platform library and Safarium tests with identical inline
# definitions. Give the private library its own target on every platform.
set(_glass_dir "${CMAKE_CURRENT_BINARY_DIR}/safarium-glass")
file(READ "${LG_SOURCE_DIR}/CMakeLists.txt" source_text)
string(REPLACE "LiquidGlass" "SafariumGlass" source_text "${source_text}")
file(CONFIGURE OUTPUT "${_glass_dir}/CMakeLists.txt" CONTENT "@source_text@" @ONLY)
file(GLOB _glass_files RELATIVE "${LG_SOURCE_DIR}" "${LG_SOURCE_DIR}/src/*")
foreach(source IN LISTS _glass_files)
    if(NOT source MATCHES "/(control_elements|presentation)[.]inl$")
        configure_file("${LG_SOURCE_DIR}/${source}" "${_glass_dir}/${source}" COPYONLY)
    endif()
endforeach()

function(safarium_glass_setting original replacement)
    string(REPLACE "${original}" "${replacement}" result "${source_text}")
    if(result STREQUAL source_text)
        message(FATAL_ERROR "Review Safarium drag motion for the new LiquidGlassCPP revision: ${original}")
    endif()
    set(source_text "${result}" PARENT_SCOPE)
endfunction()

file(READ "${LG_SOURCE_DIR}/src/control_elements.inl" source_text)
safarium_glass_setting("liquidPressScale = 1.2f" "liquidPressScale = 1.f")
safarium_glass_setting("return detail::directionalStretch(offset / liquidTravel, .15f, .09f);" "return {1.f, 1.f};")
file(CONFIGURE OUTPUT "${_glass_dir}/src/control_elements.inl" CONTENT "@source_text@" @ONLY)

file(READ "${LG_SOURCE_DIR}/src/presentation.inl" source_text)
safarium_glass_setting("float maxStretch = 0.032f" "float maxStretch = 0.f")
file(CONFIGURE OUTPUT "${_glass_dir}/src/presentation.inl" CONTENT "@source_text@" @ONLY)
unset(source_text)

function(safarium_add_private_glass)
    # The original subdirectory above owns the upstream test executables.
    set(LG_BUILD_TESTS OFF)
    set(LG_BUILD_STARTER OFF)
    add_subdirectory("${_glass_dir}" "${CMAKE_CURRENT_BINARY_DIR}/SafariumGlass" EXCLUDE_FROM_ALL)
endfunction()
safarium_add_private_glass()
