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

add_library(nd100_run STATIC nd100_run.c nd100_run_machine.c)
nd100x_apply_house_standard(nd100_run)
target_include_directories(nd100_run PUBLIC ${ND100_MON_INCLUDES})
target_link_libraries(nd100_run PUBLIC nd100_mon machine ndlib cpu)

if(ND100X_WITH_NDMON)
    target_link_libraries(nd100_mon PUBLIC mon)
    target_compile_definitions(nd100_mon PUBLIC ND100X_WITH_NDMON=1)
    target_link_libraries(nd100_run PUBLIC mon)
endif()
