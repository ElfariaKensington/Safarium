# LiquidGlassCPP's Liquid and Classic modes both resize during a drag. Keep
# Liquid's translation and rim tracking. Build one private copy so the library,
# app and tests all see identical inline definitions, even with a local checkout.
set(_glass_dir "${CMAKE_CURRENT_BINARY_DIR}/safarium-glass")
configure_file("${LG_SOURCE_DIR}/CMakeLists.txt" "${_glass_dir}/CMakeLists.txt" COPYONLY)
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
set(LG_BUILD_DEMO OFF)
add_subdirectory("${_glass_dir}" "${CMAKE_CURRENT_BINARY_DIR}/LiquidGlassCPP" EXCLUDE_FROM_ALL)
