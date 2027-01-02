# The OPC UA client driver, built twice - as the mock and Modbus drivers are:
# the static library lets the contract suite script it, and the loadable module
# is the only thing that proves the C ABI round-trips per driver rather than
# once for the mock and assumed thereafter.
#
# open62541 is MPL-2.0 (file-level copyleft), statically included here. That is
# fine: linking it imposes nothing on our own files. What MPL-2.0 does require
# is that modifications to ITS files stay MPL - which is why docs/licensing.md
# says not to vendor-patch it.

add_library(otgate_driver_opcua_client_lib STATIC
    src/opcua_client_driver.cpp
)
add_library(otgate::otgate_driver_opcua_client_lib ALIAS otgate_driver_opcua_client_lib)

target_include_directories(otgate_driver_opcua_client_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_driver_opcua_client_lib
    PUBLIC  otgate::otgate_driver_sdk otgate::otgate_opcua
    PRIVATE otgate::warnings
)
set_target_properties(otgate_driver_opcua_client_lib PROPERTIES
    POSITION_INDEPENDENT_CODE ON
)

otgate_add_driver(otgate_driver_opcua_client
    ID opcua-client
    SOURCES
        src/opcua_client_driver.cpp
        src/module.cpp
)
target_include_directories(otgate_driver_opcua_client PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_driver_opcua_client PRIVATE otgate::otgate_opcua)
