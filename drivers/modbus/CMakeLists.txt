# The Modbus driver, built twice - as the mock is, and for the same reason: the
# static library lets the contract suite script it, and the loadable module is
# the only thing that proves the C ABI round-trips.
#
# libmodbus is LGPL-2.1+ and linked DYNAMICALLY (PkgConfig::MODBUS is the shared
# system library). Static linking would impose relinking obligations on the
# whole product - see docs/licensing.md.

add_library(otgate_driver_modbus_lib STATIC
    src/modbus_address.cpp
    src/modbus_codec.cpp
    src/scan_plan.cpp
    src/modbus_driver.cpp
)
add_library(otgate::otgate_driver_modbus_lib ALIAS otgate_driver_modbus_lib)

target_include_directories(otgate_driver_modbus_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_driver_modbus_lib
    PUBLIC otgate::otgate_driver_sdk
    PRIVATE otgate::warnings PkgConfig::MODBUS
)
set_target_properties(otgate_driver_modbus_lib PROPERTIES POSITION_INDEPENDENT_CODE ON)

otgate_add_driver(otgate_driver_modbus
    ID modbus
    SOURCES
        src/modbus_address.cpp
        src/modbus_codec.cpp
        src/scan_plan.cpp
        src/modbus_driver.cpp
        src/module.cpp
)
target_include_directories(otgate_driver_modbus PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_driver_modbus PRIVATE PkgConfig::MODBUS)
