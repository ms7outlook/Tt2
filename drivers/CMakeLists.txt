# Driver plugins.
#
# Each driver is a shared module implementing otgate::driver::IDriver and
# exporting otgate_driver_entry(). The Connector dlopen()s them, either into its
# own process or into a separate driver-host process - see docs/licensing.md,
# because for the copyleft stacks (IEC 61850, IEC 60870-5-104, BACnet) the
# out-of-process host is a licensing requirement and not a tuning knob.
#
# Guarded by existence so the tree stays buildable while drivers are added one
# at a time; the SPI freeze in task 4 is what unblocks writing them.

function(otgate_add_driver_subdir dir)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${dir}/CMakeLists.txt")
        add_subdirectory(${dir})
    else()
        message(STATUS "otgate driver: ${dir} not implemented yet, skipping")
    endif()
endfunction()

# Tier 1 - implemented first, proves the SPI against one self-describing and
# one non-self-describing protocol.
if(OTGATE_DRIVER_OPCUA_CLIENT)
    otgate_add_driver_subdir(opcua-client)
endif()
if(OTGATE_DRIVER_MODBUS)
    otgate_add_driver_subdir(modbus)
endif()
