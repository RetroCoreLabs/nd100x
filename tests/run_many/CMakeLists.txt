# Several ND-100 programs at a time in one process: nd100x as a parent project without the debugger
# uses it (see tests/link_subproject), built with ND100X_CPU_LOCAL; with the debugger (RUN_MANY_DEBUGGER)
# the tests of a debugger on one of them are run too. Built and run by the ctests
# run_many and run_many_debugger (tests/CMakeLists.txt); the compiler flags given to nd100x (a sanitizer) are passed on.
cmake_minimum_required(VERSION 3.16)
project(nd100x_run_many C)

if(NOT ND100X_DIR)
    message(FATAL_ERROR "ND100X_DIR: the nd100x checkout")
endif()
find_package(Threads REQUIRED)

add_library(cjson_objects OBJECT ${ND100X_DIR}/external/cJSON/cJSON.c)
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/include/cjson)
configure_file(${ND100X_DIR}/external/cJSON/cJSON.h ${CMAKE_BINARY_DIR}/include/cjson/cJSON.h COPYONLY)
target_include_directories(cjson_objects PUBLIC ${ND100X_DIR}/external/cJSON ${CMAKE_BINARY_DIR}/include)

set(NDMONLIB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(${ND100X_DIR}/external/ndmonlib ndmonlib EXCLUDE_FROM_ALL)
if(NOT DEFINED RUN_MANY_DEBUGGER)
    set(RUN_MANY_DEBUGGER OFF)
endif()
set(DEBUGGER_ENABLED ${RUN_MANY_DEBUGGER} CACHE BOOL "" FORCE)
set(ND100X_CPU_LOCAL ON CACHE BOOL "" FORCE)
add_subdirectory(${ND100X_DIR} nd100x EXCLUDE_FROM_ALL)

add_executable(test_run_many test_run_many.c)
if(RUN_MANY_DEBUGGER)
    target_compile_definitions(test_run_many PRIVATE TEST_DEBUGGER=1)
    target_include_directories(test_run_many PRIVATE
        ${ND100X_DIR}/src/debugger
        ${ND100X_DIR}/external/libdap/libdap/include
        ${ND100X_DIR}/external/libsymbols/include)
    target_link_libraries(test_run_many PRIVATE debugger)
endif()
target_link_libraries(test_run_many PRIVATE nd100_run Threads::Threads)
# The speed of this form against the other (tools/speed-compare.sh)
add_executable(speed_run ${ND100X_DIR}/tests/speed_run.c)
target_link_libraries(speed_run PRIVATE nd100_run)
