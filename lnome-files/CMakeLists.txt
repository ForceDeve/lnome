cmake_minimum_required(VERSION 3.21)
project(lnome-files C)

set(CMAKE_C_STANDARD 23)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-2.0)

add_executable(lnome-files main.c)
target_compile_options(lnome-files PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(lnome-files PRIVATE PkgConfig::DEPS)
install(TARGETS lnome-files RUNTIME DESTINATION bin)
