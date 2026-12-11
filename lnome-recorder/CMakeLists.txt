cmake_minimum_required(VERSION 3.21)
project(lnome-recorder C)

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
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-unix-2.0 gstreamer-1.0 gstreamer-app-1.0 wayland-client)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

# Frames come from niri over wlr-screencopy (shared memory), which every GStreamer can read.
set(PROTO ${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml)
add_custom_command(OUTPUT wlr-screencopy-client.h
	COMMAND ${WAYLAND_SCANNER} client-header ${PROTO} wlr-screencopy-client.h DEPENDS ${PROTO})
add_custom_command(OUTPUT wlr-screencopy-protocol.c
	COMMAND ${WAYLAND_SCANNER} private-code ${PROTO} wlr-screencopy-protocol.c DEPENDS ${PROTO})

add_executable(lnome-recorder main.c
	${CMAKE_CURRENT_BINARY_DIR}/wlr-screencopy-protocol.c
	${CMAKE_CURRENT_BINARY_DIR}/wlr-screencopy-client.h)
target_include_directories(lnome-recorder PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(lnome-recorder PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-recorder PRIVATE PkgConfig::DEPS)
install(TARGETS lnome-recorder RUNTIME DESTINATION bin)
