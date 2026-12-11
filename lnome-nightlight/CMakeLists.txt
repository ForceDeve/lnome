cmake_minimum_required(VERSION 3.21)
project(lnome-nightlight C)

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
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET wayland-client gio-2.0 gio-unix-2.0)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(xml "${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-gamma-control-unstable-v1.xml")
add_custom_command(
	OUTPUT gamma-client-protocol.h gamma-protocol.c
	COMMAND ${WAYLAND_SCANNER} client-header ${xml} gamma-client-protocol.h
	COMMAND ${WAYLAND_SCANNER} private-code ${xml} gamma-protocol.c
	DEPENDS ${xml})

add_executable(lnome-nightlight main.c ${CMAKE_CURRENT_BINARY_DIR}/gamma-protocol.c ${CMAKE_CURRENT_BINARY_DIR}/gamma-client-protocol.h)
target_include_directories(lnome-nightlight PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_options(lnome-nightlight PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-nightlight PRIVATE PkgConfig::DEPS m)
install(TARGETS lnome-nightlight RUNTIME DESTINATION bin)
