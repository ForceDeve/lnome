cmake_minimum_required(VERSION 3.21)
project(lnome-wallpaper C)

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
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET wayland-client gio-2.0 gio-unix-2.0 cairo gstreamer-1.0
	gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-pbutils-1.0 zlib)
pkg_get_variable(WL_PROTOCOLS wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# Protocol glue: layer-shell (vendored; it references xdg-shell) and viewporter.
set(PROTOS
	"${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml"
	"${WL_PROTOCOLS}/stable/xdg-shell/xdg-shell.xml"
	"${WL_PROTOCOLS}/stable/viewporter/viewporter.xml"
	"${CMAKE_CURRENT_SOURCE_DIR}/../resources/lnome-wallpaper-v1.xml")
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

add_executable(lnome-wallpaper main.c video.c effects.c blackhole.c ${PROTO_SRCS})
target_include_directories(lnome-wallpaper PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_definitions(lnome-wallpaper PRIVATE LNOME_RESOURCES="${CMAKE_CURRENT_SOURCE_DIR}/../resources")
target_compile_options(lnome-wallpaper PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-wallpaper PRIVATE PkgConfig::DEPS m)
install(TARGETS lnome-wallpaper RUNTIME DESTINATION bin)
install(FILES ../resources/hands.png DESTINATION share/lnome)
