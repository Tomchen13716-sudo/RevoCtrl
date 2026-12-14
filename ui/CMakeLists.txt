cmake_minimum_required(VERSION 3.16)
project(revo_ctrl_ui LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_CURSOR REQUIRED IMPORTED_TARGET wayland-cursor)
pkg_check_modules(XKBCOMMON      REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(CAIRO          REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(FREETYPE       REQUIRED IMPORTED_TARGET freetype2)
pkg_check_modules(HARFBUZZ       REQUIRED IMPORTED_TARGET harfbuzz)
pkg_check_modules(FONTCONFIG     REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(X11            REQUIRED IMPORTED_TARGET x11)
pkg_check_modules(RSVG           IMPORTED_TARGET librsvg-2.0)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
if(NOT WAYLAND_PROTOCOLS_DIR)
    message(FATAL_ERROR "wayland-protocols pkgdatadir not found via pkg-config")
endif()

set(WL_PROTO_DIR "${CMAKE_CURRENT_BINARY_DIR}/protocols")
file(MAKE_DIRECTORY "${WL_PROTO_DIR}")

set(WL_PROTO_SRCS "")
set(WL_PROTO_HDRS "")

function(generate_wl_protocol XML_REL OUT_NAME)
    set(XML_FILE "${WAYLAND_PROTOCOLS_DIR}/${XML_REL}")
    if(NOT EXISTS "${XML_FILE}")
        message(FATAL_ERROR "Missing Wayland protocol XML: ${XML_FILE}")
    endif()
    set(HDR_FILE "${WL_PROTO_DIR}/${OUT_NAME}-client-protocol.h")
    set(SRC_FILE "${WL_PROTO_DIR}/${OUT_NAME}-protocol.c")
    add_custom_command(
        OUTPUT "${HDR_FILE}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${XML_FILE}" "${HDR_FILE}"
        DEPENDS "${XML_FILE}"
        COMMENT "Generating ${OUT_NAME}-client-protocol.h"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${SRC_FILE}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${XML_FILE}" "${SRC_FILE}"
        DEPENDS "${XML_FILE}" "${HDR_FILE}"
        COMMENT "Generating ${OUT_NAME}-protocol.c"
        VERBATIM
    )
    set(WL_PROTO_HDRS ${WL_PROTO_HDRS} "${HDR_FILE}" PARENT_SCOPE)
    set(WL_PROTO_SRCS ${WL_PROTO_SRCS} "${SRC_FILE}" PARENT_SCOPE)
endfunction()

set(RC_WL_DEFS "")

generate_wl_protocol("stable/xdg-shell/xdg-shell.xml" "xdg-shell")
if(EXISTS "${WAYLAND_PROTOCOLS_DIR}/stable/viewporter/viewporter.xml")
    generate_wl_protocol("stable/viewporter/viewporter.xml" "viewporter")
    list(APPEND RC_WL_DEFS RC_HAVE_VIEWPORTER)
endif()
if(EXISTS "${WAYLAND_PROTOCOLS_DIR}/staging/fractional-scale/fractional-scale-v1.xml")
    generate_wl_protocol("staging/fractional-scale/fractional-scale-v1.xml" "fractional-scale-v1")
    list(APPEND RC_WL_DEFS RC_HAVE_FRACTIONAL_SCALE)
endif()

if(EXISTS "${WAYLAND_PROTOCOLS_DIR}/staging/cursor-shape/cursor-shape-v1.xml")
    # cursor-shape-v1 references zwp_tablet_tool_v2_interface from tablet-v2
    if(EXISTS "${WAYLAND_PROTOCOLS_DIR}/stable/tablet/tablet-v2.xml")
        generate_wl_protocol("stable/tablet/tablet-v2.xml" "tablet-v2")
    elseif(EXISTS "${WAYLAND_PROTOCOLS_DIR}/unstable/tablet/tablet-unstable-v2.xml")
        generate_wl_protocol("unstable/tablet/tablet-unstable-v2.xml" "tablet-v2")
    endif()
    generate_wl_protocol("staging/cursor-shape/cursor-shape-v1.xml" "cursor-shape-v1")
    list(APPEND RC_WL_DEFS RC_HAVE_CURSOR_SHAPE)
endif()

if(EXISTS "${WAYLAND_PROTOCOLS_DIR}/staging/xdg-activation/xdg-activation-v1.xml")
    generate_wl_protocol("staging/xdg-activation/xdg-activation-v1.xml" "xdg-activation-v1")
    list(APPEND RC_WL_DEFS RC_HAVE_XDG_ACTIVATION)
endif()

add_executable(revo-ctrl-ui
    src/main.cpp
    src/ipc.cpp
    src/backend_wayland.cpp
    src/backend_x11.cpp
    src/text.cpp
    src/theme.cpp
    src/ui.cpp
    src/charts.cpp
    src/compact_view.cpp
    src/full_view.cpp
    src/monitor_view.cpp
    src/sys_monitor.cpp
    ${WL_PROTO_SRCS}
    ${WL_PROTO_HDRS}
)

target_include_directories(revo-ctrl-ui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${WL_PROTO_DIR}"
)

target_link_libraries(revo-ctrl-ui PRIVATE
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::WAYLAND_CURSOR
    PkgConfig::XKBCOMMON
    PkgConfig::CAIRO
    PkgConfig::FREETYPE
    PkgConfig::HARFBUZZ
    PkgConfig::FONTCONFIG
    PkgConfig::X11
    $<$<BOOL:${RSVG_FOUND}>:PkgConfig::RSVG>
    ${CMAKE_DL_LIBS}
    pthread
)

target_compile_definitions(revo-ctrl-ui PRIVATE ${RC_WL_DEFS} $<$<BOOL:${RSVG_FOUND}>:RC_HAVE_RSVG>)

target_compile_options(revo-ctrl-ui PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -Wno-unused-parameter>
    $<$<NOT:$<CONFIG:Debug>>:-O2 -ffunction-sections -fdata-sections>
)

target_link_options(revo-ctrl-ui PRIVATE
    $<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections -Wl,--as-needed>
)

enable_testing()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/ui_tests.cpp")
    add_executable(revo-ctrl-ui-tests
        tests/ui_tests.cpp
        src/text.cpp
        src/theme.cpp
        src/ui.cpp
        src/charts.cpp
        src/ipc.cpp
        src/full_view.cpp
        src/monitor_view.cpp
        src/sys_monitor.cpp
    )
    target_include_directories(revo-ctrl-ui-tests PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )
    target_link_libraries(revo-ctrl-ui-tests PRIVATE
        PkgConfig::CAIRO
        PkgConfig::FREETYPE
        PkgConfig::HARFBUZZ
        PkgConfig::FONTCONFIG
        $<$<BOOL:${RSVG_FOUND}>:PkgConfig::RSVG>
        ${CMAKE_DL_LIBS}
        pthread
    )
    target_compile_definitions(revo-ctrl-ui-tests PRIVATE $<$<BOOL:${RSVG_FOUND}>:RC_HAVE_RSVG>)
    target_compile_options(revo-ctrl-ui-tests PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        $<$<NOT:$<CONFIG:Debug>>:-O2 -ffunction-sections -fdata-sections>
    )
    target_link_options(revo-ctrl-ui-tests PRIVATE
        $<$<NOT:$<CONFIG:Debug>>:-Wl,--gc-sections -Wl,--as-needed>
    )
    add_test(NAME ui_tests COMMAND revo-ctrl-ui-tests)
endif()
