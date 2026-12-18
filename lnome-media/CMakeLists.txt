cmake_minimum_required(VERSION 3.21)
project(lnome-media C)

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
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-unix-2.0 gdk-pixbuf-2.0 libpipewire-0.3)

add_executable(lnome-media main.c ../lnome-common/media.c ../lnome-common/spectrum.c)
target_include_directories(lnome-media PRIVATE ../lnome-common)
target_compile_options(lnome-media PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -fcx-limited-range)
target_link_libraries(lnome-media PRIVATE PkgConfig::DEPS m)
install(TARGETS lnome-media RUNTIME DESTINATION bin)
