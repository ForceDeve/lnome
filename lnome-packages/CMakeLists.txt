# Optional parts of lnome, each a Debian package of its own. They add a page to lnome Settings
# (lnome-settings/page.h); installing or removing one shows or hides its page right away.
#
#   cmake -S lnome-packages -B target/lnome-packages -G Ninja && ninja -C target/lnome-packages
#   (cd target/lnome-packages && cpack)      # → lnome-<name>_<version>_<arch>.deb
cmake_minimum_required(VERSION 3.21)
project(lnome-packages VERSION 0.1.0 LANGUAGES C)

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
set(CMAKE_INSTALL_PREFIX /usr CACHE PATH "" FORCE)

find_package(PkgConfig REQUIRED)
pkg_check_modules(UI REQUIRED IMPORTED_TARGET gtk4 gmodule-no-export-2.0 json-glib-1.0)

set(CPACK_GENERATOR DEB)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_PACKAGE_CONTACT "lnome <noreply@example.invalid>")
set(CPACK_DEBIAN_PACKAGE_SECTION x11)
set(CPACK_STRIP_FILES ON)
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
set(CPACK_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

# lnome_package(<name> SOURCES <file>… SUMMARY <text> [DEPENDS <Debian packages>])
#   → <name>.so in lib/lnome/settings, in the package lnome-<name>
function(lnome_package name)
	cmake_parse_arguments(P "" "SUMMARY;DEPENDS" "SOURCES" ${ARGN})
	add_library(${name} MODULE ${P_SOURCES})
	set_target_properties(${name} PROPERTIES PREFIX "")
	target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../lnome-settings)
	target_compile_options(${name} PRIVATE -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
	target_link_libraries(${name} PRIVATE PkgConfig::UI)
	install(TARGETS ${name} LIBRARY DESTINATION lib/lnome/settings COMPONENT ${name})
	string(TOUPPER ${name} upper)
	set(depends "libgtk-4-1, libjson-glib-1.0-0")
	if(P_DEPENDS)
		string(APPEND depends ", ${P_DEPENDS}")
	endif()
	set(CPACK_DEBIAN_${upper}_PACKAGE_NAME lnome-${name} PARENT_SCOPE)
	set(CPACK_DEBIAN_${upper}_PACKAGE_DEPENDS "${depends}" PARENT_SCOPE)
	set(CPACK_COMPONENT_${upper}_DESCRIPTION "${P_SUMMARY}" PARENT_SCOPE)
endfunction()

lnome_package(tablet SOURCES tablet/tablet.c SUMMARY "Drawing tablets for lnome
 Adds a Drawing Tablet page to lnome Settings.")

get_cmake_property(CPACK_COMPONENTS_ALL COMPONENTS)
set(CPACK_COMPONENTS_GROUPING ONE_PER_GROUP)
include(CPack)
foreach(c ${CPACK_COMPONENTS_ALL})
	cpack_add_component(${c})
endforeach()
