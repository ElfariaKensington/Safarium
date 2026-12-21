# Extract verbatim web HTML UI, Liquid Glass <video> player, fullscreen, and
# audible-tracker scripts from BrowserCore/src/SXHelperMain.mm so macOS, Windows,
# and Linux run byte-for-byte identical web element and media player overrides.
set(_sx_helper_source "${CMAKE_CURRENT_SOURCE_DIR}/../BrowserCore/src/SXHelperMain.mm")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_sx_helper_source}")
file(READ "${_sx_helper_source}" _sx_helper_text)

function(_sx_extract_between text start_marker end_marker include_start out_var)
    string(FIND "${text}" "${start_marker}" _start)
    if(_start LESS 0)
        message(FATAL_ERROR "WebElements.cmake: missing start marker: ${start_marker}")
    endif()
    if(NOT include_start)
        string(LENGTH "${start_marker}" _start_len)
        math(EXPR _start "${_start} + ${_start_len}")
    endif()
    string(SUBSTRING "${text}" ${_start} -1 _tail)
    string(FIND "${_tail}" "${end_marker}" _end)
    if(_end LESS 0)
        message(FATAL_ERROR "WebElements.cmake: missing end marker: ${end_marker}")
    endif()
    string(SUBSTRING "${_tail}" 0 ${_end} _chunk)
    set(${out_var} "${_chunk}" PARENT_SCOPE)
endfunction()

# Split into <=8192-byte raw string chunks so MSVC never hits C2026 string length limits.
function(_sx_emit_chunked_js fn_name body out_var)
    string(LENGTH "${body}" _len)
    set(_pos 0)
    set(_step 8192)
    set(_code "inline std::string ${fn_name}() {\n    std::string out;\n    out.reserve(${_len});\n")
    while(_pos LESS _len)
        math(EXPR _rem "${_len} - ${_pos}")
        if(_rem GREATER _step)
            set(_take ${_step})
        else()
            set(_take ${_rem})
        endif()
        string(SUBSTRING "${body}" ${_pos} ${_take} _part)
        string(APPEND _code "    out.append(R\"SXWEB(${_part})SXWEB\");\n")
        math(EXPR _pos "${_pos} + ${_take}")
    endwhile()
    string(APPEND _code "    return out;\n}\n")
    set(${out_var} "${_code}" PARENT_SCOPE)
endfunction()

_sx_extract_between("${_sx_helper_text}" "const char* kAudibleJS = R\"JS(\n" "    )JS\";" FALSE _js_audible)
_sx_extract_between("${_sx_helper_text}" "const char* kFullscreenHookJS = R\"JS(\n" "    )JS\";" FALSE _js_fullscreen)
_sx_extract_between("${_sx_helper_text}" "        (function installRootScrollbarAndOverscrollStyle() {" "        // Read-only detector:" TRUE _js_scrollbar)
# The Swift overlay replaces Chromium's scrollbar on macOS. Other platforms
# retain Chromium's own root scrollbar and the shared overscroll rules.
string(REPLACE "html{scrollbar-width:none !important;}" "" _js_scrollbar "${_js_scrollbar}")
_sx_extract_between("${_sx_helper_text}" "        (function installNativeMacWebElements() {" "        let lastPtrX = -1, lastPtrY = -1;" TRUE _js_web_elements)

string(CONCAT _js_web_ui_wrapper
    "(function(reportNativeVideo) {\n"
    "  if (window.__sxWebElementsInstalled) return;\n"
    "  window.__sxWebElementsInstalled = true;\n"
    "  let sxEnsureVideoFullscreenHost = null;\n"
    "  const sxTopInset = {\n"
    "    px: 0, lastScrollAt: -1e9,\n"
    "    noteScroll: function() { this.lastScrollAt = performance.now(); },\n"
    "    isScrolling: function() { return (performance.now() - this.lastScrollAt) < 100; },\n"
    "    onDomChildMutation: null, probeNow: null, forgetReported: null\n"
    "  };\n"
    "${_js_scrollbar}\n"
    "${_js_web_elements}\n"
    "})"
)

_sx_emit_chunked_js(audibleTrackerScript "${_js_audible}" _code_audible)
_sx_emit_chunked_js(fullscreenHooksScript "${_js_fullscreen}" _code_fullscreen)
_sx_emit_chunked_js(webElementsScript "${_js_web_ui_wrapper}" _code_web_elements)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/web_elements_scripts.hpp"
    "#pragma once\n"
    "#include <string>\n"
    "namespace safarium {\n"
    "${_code_audible}\n"
    "${_code_fullscreen}\n"
    "${_code_web_elements}\n"
    "} // namespace safarium\n")
