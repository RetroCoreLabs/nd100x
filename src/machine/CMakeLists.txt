# Machine Module
project(machine)

# Find source files
file(GLOB SOURCES "*.c")
file(GLOB HEADERS "*.h")

# Explicitly list source files
set(MACHINE_SOURCE_FILES
    machine.c
    io.c
)

# Generate prototypes with mkptypes.
# The generated header is NOT listed as a source of add_library — ninja's
# dep analysis would otherwise tangle on Windows because machine PUBLIC-
# links cpu and cpu.c also includes machine_protos.h, producing a cycle:
#   machine_protos.h -> libcpu.a -> cpu.c.obj -> machine_protos.h
# Using add_custom_target + add_dependencies gives a clean target-level
# ordering without the header appearing in any library's source list.
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_SOURCE_DIR}/machine_protos.h
    COMMAND ${CMAKE_COMMAND} -E echo "/* AUTO-GENERATED FILE. DO NOT EDIT! */" > ${CMAKE_CURRENT_SOURCE_DIR}/machine_protos.h
    COMMAND ${ND100X_SOURCE_DIR}/tools/mkptypes/mkptypes ${CMAKE_CURRENT_SOURCE_DIR}/machine.c >> ${CMAKE_CURRENT_SOURCE_DIR}/machine_protos.h
    COMMAND ${ND100X_SOURCE_DIR}/tools/mkptypes/mkptypes ${CMAKE_CURRENT_SOURCE_DIR}/io.c >> ${CMAKE_CURRENT_SOURCE_DIR}/machine_protos.h
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/machine.c ${CMAKE_CURRENT_SOURCE_DIR}/io.c
    COMMENT "Generating prototypes for machine"
    VERBATIM
)
add_custom_target(machine_protos_gen
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/machine_protos.h
)

# Create library
add_library(machine STATIC ${SOURCES})
nd100x_apply_house_standard(machine)
add_dependencies(machine machine_protos_gen)

# Include directories
target_include_directories(machine
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE ${ND100X_SOURCE_DIR}/src/ndlib
    PRIVATE ${ND100X_SOURCE_DIR}/src/cpu
    PRIVATE ${ND100X_SOURCE_DIR}/src/devices
)

# Link dependencies
target_link_libraries(machine
    PUBLIC ndlib
    PUBLIC cpu
    PUBLIC devices
)

# machine.c loads an a.out image with load_aout() from libsymbols (--boot=aout), so the machine
# library carries libsymbols itself, debugger on or off. Before 2026-12-01 only the nd100x front
# end linked it, and only a program that also linked the front end got load_aout; nd100_run in
# another project (sintranx, DEBUGGER_ENABLED=OFF) did not link. libsymbols is added in the top
# CMakeLists before this directory; on Windows it is not built and machine.c has no call.
if(TARGET symbols_objects)
    target_link_libraries(machine PRIVATE symbols_objects)
endif()

# NOTE: the MFbus bridge's compile definition and its nd500::ndbus link are
# applied in the TOP-LEVEL CMakeLists, not here. This directory is added before
# nd500x is detected, so ND100X_WITH_ND500 is still OFF at this point - testing
# it here silently never fires.

# Set properties
set_target_properties(machine PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)
