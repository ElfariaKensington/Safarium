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
    if((APPLE AND source STREQUAL "src/platform_macos.mm") OR
       (UNIX AND NOT APPLE AND source STREQUAL "src/renderer_gl.cpp"))
        continue()
    endif()
    if(NOT source MATCHES "/(control_elements|presentation)[.]inl$" AND NOT source STREQUAL "src/elements.hpp")
        configure_file("${LG_SOURCE_DIR}/${source}" "${_glass_dir}/${source}" COPYONLY)
    endif()
endforeach()

function(safarium_glass_setting original replacement)
    string(REPLACE "${original}" "${replacement}" result "${source_text}")
    if(result STREQUAL source_text)
        message(FATAL_ERROR "Review Safarium overrides for the new LiquidGlassCPP revision: ${original}")
    endif()
    set(source_text "${result}" PARENT_SCOPE)
endfunction()

if(APPLE)
    # Let AppKit consume the activation click before Glass can track or replay it.
    file(READ "${LG_SOURCE_DIR}/src/platform_macos.mm" source_text)
    safarium_glass_setting([=[- (BOOL)acceptsFirstMouse:(NSEvent*)event { return YES; }]=]
[=[- (BOOL)acceptsFirstMouse:(NSEvent*)event {
    if (event.type != NSEventTypeLeftMouseDown || (event.modifierFlags & NSEventModifierFlagControl)) return YES;
    if (!self.app || !self.app->windowConfig().movableByTitlebar) return NO;
    const auto point = [self ptFromEvent:event];
    return self.app->isEmptyTitlebar(point.x, point.y);
}]=])
    # When the whole application is inactive, the normal pointerDown activation
    # path no longer runs. Bring the clicked window forward without queuing a press.
    safarium_glass_setting([=[            } else if (event.type == NSEventTypeMouseMoved && NSEvent.pressedMouseButtons == 0) {]=]
[=[                if (!NSApp.isActive && !overBtn && ![view acceptsFirstMouse:event]) {
                    [NSApp activateIgnoringOtherApps:YES];
                    [self makeKeyAndOrderFront:nil];
                    return;
                }
            } else if (event.type == NSEventTypeMouseMoved && NSEvent.pressedMouseButtons == 0) {]=])
    string(REPLACE "// Keep our click-through behavior on the actual first responder.\n" "" source_text "${source_text}")
    file(CONFIGURE OUTPUT "${_glass_dir}/src/platform_macos.mm" CONTENT "@source_text@" @ONLY)
elseif(UNIX)
    # Match the D3D11 width estimate for layout before renderer initialization.
    # init() clears the metrics cache before loading the actual FreeType faces.
    file(READ "${LG_SOURCE_DIR}/src/renderer_gl.cpp" source_text)
    safarium_glass_setting([=[        return impl_->getOrRasterizeText(text, sizePt, weight).advancePt;]=]
[=[        if (!impl_->ftLib) return float(text.size()) * sizePt * 0.52f;
        return impl_->getOrRasterizeText(text, sizePt, weight).advancePt;]=])
    file(CONFIGURE OUTPUT "${_glass_dir}/src/renderer_gl.cpp" CONTENT "@source_text@" @ONLY)
endif()

file(READ "${LG_SOURCE_DIR}/src/control_elements.inl" source_text)
safarium_glass_setting("liquidPressScale = 1.2f" "liquidPressScale = 1.f")
safarium_glass_setting("return detail::directionalStretch(offset / liquidTravel, .15f, .09f);" "return {1.f, 1.f};")
file(CONFIGURE OUTPUT "${_glass_dir}/src/control_elements.inl" CONTENT "@source_text@" @ONLY)

file(READ "${LG_SOURCE_DIR}/src/presentation.inl" source_text)
safarium_glass_setting("float maxStretch = 0.032f" "float maxStretch = 0.f")
file(CONFIGURE OUTPUT "${_glass_dir}/src/presentation.inl" CONTENT "@source_text@" @ONLY)

# Backport distant shine tracking until the pinned library includes it.
file(READ "${LG_SOURCE_DIR}/src/elements.hpp" source_text)
safarium_glass_setting([=[    } else {
        // The closest point on the inner box is the origin of the rounded cap.]=]
[=[    } else {
        // Keep short drags direct, then ease travel along flat edges with distance.
        const Vec2 center{s.cx, s.cy};
        const Vec2 offset = p - center;
        const float ox = std::max(0.f, std::abs(offset.x) - w);
        const float oy = std::max(0.f, std::abs(offset.y) - h);
        constexpr float direct = 24.f;
        if (ox * ox + oy * oy > direct * direct) {
            const float beyond = std::hypot(ox, oy) - direct;
            // The half-diagonal keeps the shortened ray outside the box.
            const float reach = std::hypot(w, h);
            p = center + offset * (reach / std::hypot(reach, beyond));
        }

        // The closest point on the inner box is the origin of the rounded cap.]=])
file(CONFIGURE OUTPUT "${_glass_dir}/src/elements.hpp" CONTENT "@source_text@" @ONLY)
unset(source_text)

function(safarium_add_private_glass)
    # The original subdirectory above owns the upstream test executables.
    set(LG_BUILD_TESTS OFF)
    set(LG_BUILD_STARTER OFF)
    add_subdirectory("${_glass_dir}" "${CMAKE_CURRENT_BINARY_DIR}/SafariumGlass" EXCLUDE_FROM_ALL)
endfunction()
safarium_add_private_glass()
