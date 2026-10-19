cmake_minimum_required(VERSION 3.20)
project(bluetooth-manager C)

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
  src/hci.c)
target_link_libraries(bluetooth-manager PRIVATE PkgConfig::DEPS)
target_compile_options(bluetooth-manager PRIVATE -Wall -Wextra)

install(TARGETS bluetooth-manager)
