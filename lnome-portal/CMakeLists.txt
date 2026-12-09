cmake_minimum_required(VERSION 3.21)
project(lnome-portal C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4 gtk4-wayland gio-unix-2.0)

add_executable(lnome-portal main.c ui.c chooser.c screen.c settings.c)
target_compile_options(lnome-portal PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-portal PRIVATE PkgConfig::GTK4)
install(TARGETS lnome-portal RUNTIME DESTINATION bin)
