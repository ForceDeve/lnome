cmake_minimum_required(VERSION 3.21)
project(lnome-widgets C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release) # lnome: -O3
endif()
# lnome: whole-program optimisation (LTO) too, where the compiler can.
include(CheckIPOSupported)
check_ipo_supported(RESULT lnome_ipo)
if(lnome_ipo)
	set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET wayland-client gio-unix-2.0 gmodule-no-export-2.0 cairo pangocairo)
pkg_get_variable(WL_PROTOCOLS wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# Protocol glue (layer-shell refers to xdg-shell, cursor-shape to the tablets' protocol).
set(PROTOS
	"${CMAKE_CURRENT_SOURCE_DIR}/../lnome-wallpaper/protocols/wlr-layer-shell-unstable-v1.xml"
	"${CMAKE_CURRENT_SOURCE_DIR}/protocols/cursor-shape-v1.xml" # newer than Debian 12's wayland-protocols
	"${WL_PROTOCOLS}/stable/xdg-shell/xdg-shell.xml"
	"${WL_PROTOCOLS}/unstable/xdg-output/xdg-output-unstable-v1.xml"
	"${WL_PROTOCOLS}/unstable/tablet/tablet-unstable-v2.xml")
set(PROTO_SRCS)
foreach(xml ${PROTOS})
	get_filename_component(name ${xml} NAME_WE)
	add_custom_command(
		OUTPUT ${name}-client-protocol.h ${name}-protocol.c
		COMMAND ${WAYLAND_SCANNER} client-header ${xml} ${name}-client-protocol.h
		COMMAND ${WAYLAND_SCANNER} private-code ${xml} ${name}-protocol.c
		DEPENDS ${xml})
	list(APPEND PROTO_SRCS ${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c
		${CMAKE_CURRENT_BINARY_DIR}/${name}-client-protocol.h)
endforeach()

add_executable(lnome-widgets main.c ${PROTO_SRCS})
set_target_properties(lnome-widgets PROPERTIES ENABLE_EXPORTS ON) # widgets use its functions (widget.h)
target_include_directories(lnome-widgets PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(lnome-widgets PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-widgets PRIVATE PkgConfig::DEPS m)
install(TARGETS lnome-widgets RUNTIME DESTINATION bin)
