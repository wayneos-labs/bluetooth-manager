cmake_minimum_required(VERSION 3.20)
project(bluetooth-manager VERSION 0.1.0 LANGUAGES C)
set(APP_VERSION "${PROJECT_VERSION}-alpha")

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0 notcurses-core)

add_executable(bluetooth-manager
  src/main.c
  src/bluez.c
  src/agent.c
  src/audio.c
  src/smart.c
  src/ui.c
  src/config.c
  src/info.c
  src/identify.c
  src/hci.c
  src/tray.c
  src/gamepad.c
  src/dsu.c
  src/switchctl.c)
target_link_libraries(bluetooth-manager PRIVATE PkgConfig::DEPS m)
target_compile_definitions(bluetooth-manager PRIVATE APP_VERSION="${APP_VERSION}")
target_compile_options(bluetooth-manager PRIVATE -Wall -Wextra)

include(GNUInstallDirs)
install(TARGETS bluetooth-manager)

install(DIRECTORY data/icons/ DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)
install(DIRECTORY gnome-shell-extension/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/gnome-shell/extensions/bluetooth-manager@wayneos-labs.github.io)

# App-drawer entry; Exec gets the install-time prefix (works with --prefix)
install(CODE "
  file(READ \"${CMAKE_CURRENT_SOURCE_DIR}/data/bluetooth-manager.desktop.in\" desktop)
  string(REPLACE \"@BINDIR@\" \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\" desktop \"\${desktop}\")
  set(dest \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/applications\")
  message(STATUS \"Installing: \${dest}/bluetooth-manager.desktop\")
  file(WRITE \"\${dest}/bluetooth-manager.desktop\" \"\${desktop}\")
")

# Ubuntu package: cd build && cpack -G DEB
set(CPACK_PACKAGE_NAME bluetooth-manager)
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Terminal Bluetooth manager for BlueZ")
set(CPACK_PACKAGE_CONTACT "wayneos-labs <370196518+wayneos-labs@users.noreply.github.com>")
set(CPACK_PACKAGING_INSTALL_PREFIX /usr)
string(REPLACE "-" "~" CPACK_DEBIAN_PACKAGE_VERSION "${APP_VERSION}")
set(CPACK_DEBIAN_PACKAGE_SECTION utils)
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE https://github.com/wayneos-labs/bluetooth-manager)
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_DEPENDS "bluez, curl, pulseaudio-utils, rfkill")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
include(CPack)
