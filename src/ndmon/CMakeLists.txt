# nd100_mon: the CPU's MON instruction answered by ndmonlib (the glue, nd100x_ndmon.c), and
# nd100_run: load and run one program to its end (nd100_run.c). Both were part of the nd100x
# front end until 2026-12-01; they are libraries so sintranx can use them too
# (docs/RUN-PROGRAM-LIBRARY.md). Without ndmonlib the glue stops every MON by name.
set(ND100_MON_INCLUDES
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${ND100X_SOURCE_DIR}/src/cpu
    ${ND100X_SOURCE_DIR}/src/ndlib
    ${ND100X_SOURCE_DIR}/src/machine
    ${ND100X_SOURCE_DIR}/src/devices
)

add_library(nd100_mon STATIC nd100x_ndmon.c)
nd100x_apply_house_standard(nd100_mon)
target_include_directories(nd100_mon PUBLIC ${ND100_MON_INCLUDES})
target_link_libraries(nd100_mon PUBLIC cpu)

add_library(nd100_run STATIC nd100_run.c) # the machine setup is in the machine library (machine_setup.c)
nd100x_apply_house_standard(nd100_run)
target_include_directories(nd100_run PUBLIC ${ND100_MON_INCLUDES})
target_link_libraries(nd100_run PUBLIC nd100_mon machine ndlib cpu)

if(ND100X_WITH_NDMON)
    target_link_libraries(nd100_mon PUBLIC mon)
    target_compile_definitions(nd100_mon PUBLIC ND100X_WITH_NDMON=1)
    target_link_libraries(nd100_run PUBLIC mon)
    # the dump of an ended program; the version and the commit it names (VERS block), the commit
    # taken when CMake is run
    target_sources(nd100_run PRIVATE nd100_dump.c nd100_dump_load.c)
    # the registers of a dump are JSON; the parent's cjson_objects when there is one (mon is linked with it)
    target_include_directories(nd100_run PRIVATE $<TARGET_PROPERTY:cjson_objects,INTERFACE_INCLUDE_DIRECTORIES>)
    execute_process(COMMAND git -C ${CMAKE_CURRENT_SOURCE_DIR} describe --always --dirty
                    OUTPUT_VARIABLE _nd100x_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_nd100x_commit)
        set_property(SOURCE nd100_dump.c APPEND PROPERTY COMPILE_DEFINITIONS
                     ND100X_DUMP_COMMIT="${_nd100x_commit}")
    endif()
    if(nd100x_VERSION)
        set_property(SOURCE nd100_dump.c APPEND PROPERTY COMPILE_DEFINITIONS
                     ND100X_DUMP_VERSION="${nd100x_VERSION}")
    endif()
endif()
