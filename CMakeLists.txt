# ---------------------------------------------------------------------------
# Root project: host build by default, Switch build when IOSRT_TARGET=nx.
#
#   host  : tools/build_host.ps1            (or the cmake command in docs/build.md)
#   switch: tools/build_nx.ps1              (adds the devkitPro toolchain)
#
# The Switch project itself lives in CMakeLists.nx.txt so that both projects
# stay readable and share cmake/sources.cmake.
# ---------------------------------------------------------------------------
cmake_minimum_required(VERSION 3.20)

project(zombieinfection_nx VERSION 1.0.0 LANGUAGES C)

set(IOSRT_TARGET "host" CACHE STRING "Build target: host (Windows .exe) or nx (Switch .nro)")

# The devkitPro toolchain sets CMAKE_SYSTEM_NAME before project() runs, so a
# plain `-DCMAKE_TOOLCHAIN_FILE=.../Switch.cmake` is enough to select nx.
if(CMAKE_SYSTEM_NAME STREQUAL "NintendoSwitch")
  set(IOSRT_TARGET "nx" CACHE STRING "" FORCE)
endif()

if(IOSRT_TARGET STREQUAL "nx")
  include("${CMAKE_CURRENT_LIST_DIR}/CMakeLists.nx.txt")
  return()
elseif(NOT IOSRT_TARGET STREQUAL "host")
  message(FATAL_ERROR "IOSRT_TARGET must be 'host' or 'nx' (got '${IOSRT_TARGET}')")
endif()

# ---------------------------------------------------------------------------
# Host (Windows) project
# ---------------------------------------------------------------------------
include("${CMAKE_CURRENT_LIST_DIR}/cmake/sources.cmake")

option(IOSRT_BUILD_FULL "Build the full runtime executable (needs game/zombieinfection/main_*.c)" ON)
option(IOSRT_BUILD_SMOKE "Build the platform smoke test" ON)

message(STATUS "iosrt: host build with ${CMAKE_C_COMPILER}")
iosrt_report_targets()

if(IOSRT_BUILD_SMOKE)
  add_executable(iosrt_host_smoke
    "${IOSRT_TEST_DIR}/host_smoke.c"
    "${IOSRT_PLATFORM_HOST_SOURCE}"
    "${IOSRT_LOG_SOURCE}"
  )
  set_target_properties(iosrt_host_smoke PROPERTIES OUTPUT_NAME "smoke")
  target_include_directories(iosrt_host_smoke PRIVATE "${IOSRT_INCLUDE_DIR}")
  iosrt_set_common_flags(iosrt_host_smoke)
  target_link_libraries(iosrt_host_smoke PRIVATE m)
  set_target_properties(iosrt_host_smoke PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

  # plat_path() mapping checks (fast, no game data needed).
  add_executable(iosrt_path_smoke
    "${IOSRT_TEST_DIR}/path_smoke.c"
    "${IOSRT_PLATFORM_HOST_SOURCE}"
    "${IOSRT_LOG_SOURCE}"
  )
  set_target_properties(iosrt_path_smoke PROPERTIES OUTPUT_NAME "path_smoke")
  target_include_directories(iosrt_path_smoke PRIVATE "${IOSRT_INCLUDE_DIR}")
  iosrt_set_common_flags(iosrt_path_smoke)
  target_link_libraries(iosrt_path_smoke PRIVATE m)
  set_target_properties(iosrt_path_smoke PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

  # PVRTC decoder regression vectors (no platform code, no game data needed).
  add_executable(iosrt_pvrtc_smoke
    "${IOSRT_TEST_DIR}/pvrtc_smoke.c"
    "${IOSRT_SRC_DIR}/pvrtc.c"
  )
  set_target_properties(iosrt_pvrtc_smoke PROPERTIES OUTPUT_NAME "pvrtc_smoke")
  target_include_directories(iosrt_pvrtc_smoke PRIVATE "${IOSRT_INCLUDE_DIR}")
  iosrt_set_common_flags(iosrt_pvrtc_smoke)
  set_target_properties(iosrt_pvrtc_smoke PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

if(IOSRT_BUILD_FULL AND IOSRT_GAME_MAIN_SOURCES)
  add_executable(zombieinfection_host
    ${IOSRT_CORE_SOURCES}
    ${IOSRT_GAME_SOURCES}
    "${IOSRT_HOST_MAIN}"
    "${IOSRT_PLATFORM_HOST_SOURCE}"
  )
  target_include_directories(zombieinfection_host PRIVATE "${IOSRT_INCLUDE_DIR}")
  iosrt_set_common_flags(zombieinfection_host)
  # winmm is only needed if the runtime starts using timeBeginPeriod/midi;
  # QueryPerformanceCounter (used by platform_host.c) lives in kernel32.
  target_link_libraries(zombieinfection_host PRIVATE m)
  set_target_properties(zombieinfection_host PROPERTIES
    OUTPUT_NAME "zombieinfection_host"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()
