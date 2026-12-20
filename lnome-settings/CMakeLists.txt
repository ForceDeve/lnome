cmake_minimum_required(VERSION 3.21)
project(lnome-settings C)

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
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4 json-glib-1.0 gio-unix-2.0 gmodule-no-export-2.0)

add_executable(lnome-settings main.c wpcost.c settings.c displays.c power.c wifi.c bluetooth.c sound.c keyboard.c widgets.c desktop-widgets.c idle.c sidebar.c pages.c extras.c
	helpers.c apps.c terminal-apps.c notifications.c shortcuts.c network.c system.c users.c privacy.c apptheme.c)
# Packages' pages (page.h) use its functions.
set_target_properties(lnome-settings PROPERTIES ENABLE_EXPORTS ON)
target_compile_options(lnome-settings PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-settings PRIVATE PkgConfig::GTK4 m crypt)
install(TARGETS lnome-settings RUNTIME DESTINATION bin)
