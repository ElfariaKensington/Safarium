# Keep the extraction, style and interaction sources editable. Separate raw
# literals stay below the per-literal size limit on Windows compilers.
set(reader_header "#pragma once\nnamespace safarium::reader {\n")
foreach(part article.js sheet.css sheet.js)
    set(reader_path "${CMAKE_CURRENT_SOURCE_DIR}/src/reader/${part}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${reader_path}")
    string(MAKE_C_IDENTIFIER "${part}" reader_name)
    file(READ "${reader_path}" reader_source)
    string(APPEND reader_header "inline constexpr char ${reader_name}[] = R\"SXREADER(${reader_source})SXREADER\";\n")
endforeach()
string(APPEND reader_header "}\n")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/reader_scripts.hpp" CONTENT "${reader_header}" @ONLY)
