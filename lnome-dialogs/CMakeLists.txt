cmake_minimum_required(VERSION 3.21)
project(lnome-dialogs C)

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
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4 gio-unix-2.0 gmodule-2.0)

# The keyring's prompts; without it gcr's own prompter shows them.
pkg_check_modules(GCR IMPORTED_TARGET gcr-base-3)

add_executable(lnome-dialogs main.c ui.c polkit.c session.c battery.c awake.c popups.c ask.c hang.c usb.c events.c nmagent.c reopen.c)
target_compile_definitions(lnome-dialogs PRIVATE _GNU_SOURCE)
if(GCR_FOUND)
	target_sources(lnome-dialogs PRIVATE keyring.c)
	target_compile_definitions(lnome-dialogs PRIVATE HAVE_GCR)
	target_link_libraries(lnome-dialogs PRIVATE PkgConfig::GCR)
endif()
target_compile_options(lnome-dialogs PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-dialogs PRIVATE PkgConfig::GTK4)
install(TARGETS lnome-dialogs RUNTIME DESTINATION bin)
