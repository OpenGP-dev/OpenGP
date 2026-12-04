# SHA-256 on its own, for the games' online client too (runtime/online).
add_library(opengp_sha256 STATIC sha256.cpp)
target_include_directories(opengp_sha256 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(opengp_sha256 PRIVATE opengp_utf8 opengp_warnings)

# The installer: builds the games on the player's machine (see installer.h).
# A library, which the launcher (OpenGP-dev/opengp-launcher) uses too, and the
# command-line program, opengp-cli. In a package, OpenGP is the launcher.
add_library(opengp_installer_lib STATIC installer.cpp process.cpp)
# Included as "installer/installer.h" (this folder's process.h must not hide
# the system's <process.h>).
target_include_directories(opengp_installer_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)
target_link_libraries(opengp_installer_lib
  PUBLIC opengp_settings opengp_sha256
  PRIVATE gekkorecomp_lib tomlplusplus opengp_warnings)

add_executable(opengp_installer main.cpp)
target_link_libraries(opengp_installer PRIVATE opengp_installer_lib opengp_warnings)
set_target_properties(opengp_installer PROPERTIES OUTPUT_NAME opengp-cli)
