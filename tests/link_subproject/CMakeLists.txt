# A parent project that uses nd100x the way sintranx does: its own `mon` target (ndmonlib),
# nd100x added below it with the debugger off, and an executable that calls
# nd100_run_machine_start and nd100_run_program, linked against nd100_run alone. Built by the
# ctest link_subproject (tests/CMakeLists.txt). Until 2026-12-01 this did not link: the octobus
# card (devices) called the MFbus bridge (machine) by name, and machine.c's load_aout
# (libsymbols) was linked only into the nd100x front end.
cmake_minimum_required(VERSION 3.16)
project(nd100x_link_subproject C)

if(NOT ND100X_DIR)
    message(FATAL_ERROR "ND100X_DIR: the nd100x checkout")
endif()
if(NOT NDMONLIB_DIR)
    set(NDMONLIB_DIR ${ND100X_DIR}/external/ndmonlib)
endif()

set(NDMONLIB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${NDMONLIB_DIR} ndmonlib EXCLUDE_FROM_ALL)
set(DEBUGGER_ENABLED OFF CACHE BOOL "" FORCE)
add_subdirectory(${ND100X_DIR} nd100x EXCLUDE_FROM_ALL)

add_executable(link_subproject main.c)
target_link_libraries(link_subproject PRIVATE nd100_run)
