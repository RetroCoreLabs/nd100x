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
    # the dump of an ended program; the version and the commit it names (VERS block)
    target_sources(nd100_run PRIVATE nd100_dump.c nd100_dump_load.c)
    # the registers of a dump are JSON; the parent's cjson_objects when there is one (mon is linked with it)
    target_include_directories(nd100_run PRIVATE $<TARGET_PROPERTY:cjson_objects,INTERFACE_INCLUDE_DIRECTORIES>)
    # The commit the dump names is taken on every build by cmake/git_stamp.cmake (as nd100x --version),
    # not when CMake is run: a build folder set up once kept naming the commit of that moment (sintranx m32,
    # a dump naming nd100x 4c60d59-dirty from a binary built at 3ee6d32). tests/test_git_stamp.py.
    set(ND100X_DUMP_STAMP ${CMAKE_CURRENT_BINARY_DIR}/dump_stamp/nd100x_version.h)
    add_custom_target(nd100_dump_stamp
        COMMAND ${CMAKE_COMMAND}
            -DOUT=${ND100X_DUMP_STAMP}
            -DSRC_DIR=${ND100X_SOURCE_DIR}
            -DVERSION=${nd100x_VERSION}
            -P ${ND100X_SOURCE_DIR}/cmake/git_stamp.cmake
        BYPRODUCTS ${ND100X_DUMP_STAMP}
        COMMENT "Stamping the commit a dump names (git describe at build time)")
    add_dependencies(nd100_run nd100_dump_stamp)
    target_include_directories(nd100_run PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/dump_stamp)
endif()
