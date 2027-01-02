# Internal libraries, in dependency order.
#
#   common      - status, logging, config; depended on by everything
#   core-model  - the inmation-style object model and VQT         (task 2)
#   repository  - MongoDB model store and history store           (task 3)
#   driver-sdk  - the IDriver contract plugins implement          (task 4)
#   wire        - Core<->Connector<->Relay protocol               (task 4)
#   access      - permissions, effective permissions, audit trail  (task 7)
#   opcua       - UA conversion + RAII, shared by client and server (task 6)
#   scripting   - embedded Lua host                               (task 10)
#   discovery   - network sweep, probe, classify, auto-browse     (task 9)

add_subdirectory(common)
add_subdirectory(core-model)
add_subdirectory(repository)
add_subdirectory(driver-sdk)
add_subdirectory(wire)
add_subdirectory(access)
add_subdirectory(core-engine)

# Gated: open62541 is a source build, so a configuration without OPC UA should
# not pay for it.
if(OTGATE_WITH_OPCUA)
    add_subdirectory(opcua)
endif()
