# ---------------------------------------------------------------------------
# Shared source selection for both CMake projects (host + Switch).
#
# Every runtime module that exists at configure time is picked up with a
# CONFIGURE_DEPENDS glob, so parallel work on the runtime core does not need
# edits here.  The platform backend is selected by the calling project.
# ---------------------------------------------------------------------------

if(NOT DEFINED IOSRT_ROOT)
  get_filename_component(IOSRT_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
endif()

set(IOSRT_INCLUDE_DIR "${IOSRT_ROOT}/iosruntime/include")
set(IOSRT_SRC_DIR "${IOSRT_ROOT}/iosruntime/src")
# Per-game layer. Override with -DIOSRT_GAME_DIR=<path> to build a game whose
# repository lives outside this tree (see zombieInfection_nx).
set(IOSRT_GAME_DIR "${IOSRT_ROOT}/game/zombieinfection" CACHE PATH "Directory with the per-game glue (main_*.c, hooks)")
set(IOSRT_TEST_DIR "${IOSRT_ROOT}/tests")
set(IOSRT_ASSET_DIR "${IOSRT_GAME_DIR}/assets")

set(IOSRT_ICON "${IOSRT_ASSET_DIR}/icon.jpg")

# The runtime core: every iosruntime/src/*.c except the two platform backends.
file(GLOB IOSRT_CORE_SOURCES CONFIGURE_DEPENDS "${IOSRT_SRC_DIR}/*.c")
list(FILTER IOSRT_CORE_SOURCES EXCLUDE REGEX "platform_(host|nx|posix)\\.c$")

set(IOSRT_PLATFORM_HOST_SOURCE "${IOSRT_SRC_DIR}/platform_host.c")
set(IOSRT_PLATFORM_NX_SOURCE "${IOSRT_SRC_DIR}/platform_nx.c")
set(IOSRT_LOG_SOURCE "${IOSRT_SRC_DIR}/log.c")

# The game/HLE glue (created by the runtime agents as they go).
file(GLOB IOSRT_GAME_SOURCES CONFIGURE_DEPENDS "${IOSRT_GAME_DIR}/*.c")
# Entry points are per target (host vs Switch) and must not be globbed together.
list(FILTER IOSRT_GAME_SOURCES EXCLUDE REGEX "main_.*\\.c$")
file(GLOB IOSRT_GAME_MAIN_SOURCES CONFIGURE_DEPENDS "${IOSRT_GAME_DIR}/main_*.c")
set(IOSRT_HOST_MAIN "${IOSRT_GAME_DIR}/main_host.c")
set(IOSRT_NX_MAIN "${IOSRT_GAME_DIR}/main_nx.c")

# Helper: common warnings/flags for every target we own.
function(iosrt_set_common_flags target)
  target_compile_options(${target} PRIVATE
    -O2
    -g
    -Wall
    -Wextra
    -Wno-unused-parameter
  )
  # C11 language level (C_STANDARD 11) with GNU extensions: devkitPro builds
  # with -std=gnu11 by default, and strict -std=c11 hides the POSIX/GNU
  # declarations the runtime core relies on (strdup, strnlen) on both newlib
  # and mingw-w64.
  set_target_properties(${target} PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON
  )
endfunction()

# Helper: list what a project is going to build.
function(iosrt_report_targets)
  if(IOSRT_BUILD_SMOKE)
    message(STATUS "iosrt: smoke test ................................ enabled")
  else()
    message(STATUS "iosrt: smoke test ................................ disabled")
  endif()
  if(NOT IOSRT_BUILD_FULL)
    message(STATUS "iosrt: full runtime ............................... disabled (IOSRT_BUILD_FULL=OFF)")
  elseif(IOSRT_GAME_MAIN_SOURCES)
    message(STATUS "iosrt: full runtime ............................... enabled (game/zombieinfection/main_*.c found)")
  else()
    message(STATUS "iosrt: full runtime ............................... SKIPPED "
                   "(game/zombieinfection/main_*.c does not exist yet)")
  endif()
endfunction()
