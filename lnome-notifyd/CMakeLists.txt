cmake_minimum_required(VERSION 3.21)
project(lnome-notifyd C)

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
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-unix-2.0 gdk-pixbuf-2.0)

add_executable(lnome-notifyd main.c)
target_compile_options(lnome-notifyd PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-notifyd PRIVATE PkgConfig::DEPS)
install(TARGETS lnome-notifyd RUNTIME DESTINATION bin)
