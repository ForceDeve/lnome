cmake_minimum_required(VERSION 3.21)
project(lnome-portal C)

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
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4 gtk4-wayland gtk4-unix-print gio-unix-2.0)

add_executable(lnome-portal main.c ui.c chooser.c screen.c settings.c cast.c apps.c session.c
	notify.c print.c)
target_compile_options(lnome-portal PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-portal PRIVATE PkgConfig::GTK4)
install(TARGETS lnome-portal RUNTIME DESTINATION bin)
