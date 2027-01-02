# Integration tests. These need live services, so they are labelled
# `integration` and excluded from the default unit run - a contributor without
# docker still gets a green `ctest -L unit`.

if(OTGATE_WITH_MONGODB)
    otgate_add_test(otgate_integration_mongo
        SOURCES
            test_mongo_repository.cpp
            ${OTGATE_TESTS_ROOT}/contract/store_contract.cpp
        LIBS
            otgate::otgate_common
            otgate::otgate_core_model
            otgate::otgate_repository
        LABELS
            integration
    )
else()
    message(STATUS
        "otgate tests: MongoDB backend is off, skipping the repository integration suite")
endif()

# Connector <-> Core over a real TCP socket. Needs no external service: the
# stub Core is in-process and the mock driver is a module this build produces,
# so it runs anywhere - but it is labelled `integration` because it binds a
# socket, spawns threads and takes seconds rather than milliseconds.
otgate_add_test(otgate_integration_connector
    SOURCES
        test_connector_session.cpp
    LIBS
        otgate::otgate_common
        otgate::otgate_core_model
        otgate::otgate_connector_lib
    LABELS
        integration
)
target_compile_definitions(otgate_integration_connector PRIVATE
    OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
)
# A dependency the linker cannot infer, because nothing links the module.
add_dependencies(otgate_integration_connector otgate_driver_mock)

# The real Core against the real Connector. Both halves of the wire protocol are
# production code here - step 4's suite still had a stub on one side - and the
# archive is a stallable in-memory store, so a database outage is reproducible
# without a database.
otgate_add_test(otgate_integration_core
    SOURCES
        test_core_connector.cpp
    LIBS
        otgate::otgate_common
        otgate::otgate_core_model
        otgate::otgate_core_engine
        otgate::otgate_connector_lib
    LABELS
        integration
)
target_compile_definitions(otgate_integration_core PRIVATE
    OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
)
add_dependencies(otgate_integration_core otgate_driver_mock)

# The Tier-1 drivers against real servers, in-process.
#
# No Docker and no external simulator: the Modbus slave is libmodbus's own
# server API on a loopback port, and the UA server is the open62541 we already
# depend on. That is a STRONGER claim than a third-party simulator would give -
# for UA it is the reference implementation - and it costs no CI infrastructure.
#
# Labelled `integration` rather than `unit` because they bind sockets, spawn
# threads and take seconds.
if(OTGATE_DRIVER_MODBUS)
    otgate_add_test(otgate_contract_modbus
        SOURCES
            ${OTGATE_TESTS_ROOT}/contract/modbus_contract.cpp
            ${OTGATE_TESTS_ROOT}/contract/modbus_server.cpp
            ${OTGATE_TESTS_ROOT}/contract/driver_contract.cpp
        LIBS
            otgate::otgate_common
            otgate::otgate_core_model
            otgate::otgate_driver_sdk
            otgate::otgate_driver_modbus_lib
        LABELS
            integration
    )
    target_include_directories(otgate_contract_modbus PRIVATE
        "${OTGATE_TESTS_ROOT}/contract"
    )
    target_link_libraries(otgate_contract_modbus PRIVATE PkgConfig::MODBUS)
    target_compile_definitions(otgate_contract_modbus PRIVATE
        OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
    )
    # The ABI half of the suite dlopens the module, a dependency the linker
    # cannot infer because nothing links it.
    add_dependencies(otgate_contract_modbus otgate_driver_modbus)
endif()

if(OTGATE_DRIVER_OPCUA_CLIENT AND OTGATE_WITH_OPCUA)
    otgate_add_test(otgate_contract_opcua
        SOURCES
            ${OTGATE_TESTS_ROOT}/contract/opcua_contract.cpp
            ${OTGATE_TESTS_ROOT}/contract/opcua_server.cpp
            ${OTGATE_TESTS_ROOT}/contract/driver_contract.cpp
        LIBS
            otgate::otgate_common
            otgate::otgate_core_model
            otgate::otgate_driver_sdk
            otgate::otgate_driver_opcua_client_lib
            otgate::otgate_opcua
        LABELS
            integration
    )
    target_include_directories(otgate_contract_opcua PRIVATE
        "${OTGATE_TESTS_ROOT}/contract"
    )
    target_compile_definitions(otgate_contract_opcua PRIVATE
        OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
    )
    add_dependencies(otgate_contract_opcua otgate_driver_opcua_client)
endif()

# The whole stack against real protocols: a Modbus register and a UA node
# reaching MongoDB's in-memory stand-in, and a northbound write reaching the
# actual device. Needs both Tier-1 drivers built.
if(OTGATE_DRIVER_MODBUS AND OTGATE_DRIVER_OPCUA_CLIENT AND OTGATE_WITH_OPCUA)
    otgate_add_test(otgate_integration_tier1
        SOURCES
            test_tier1_drivers.cpp
            ${OTGATE_TESTS_ROOT}/contract/modbus_server.cpp
            ${OTGATE_TESTS_ROOT}/contract/opcua_server.cpp
        LIBS
            otgate::otgate_common
            otgate::otgate_core_model
            otgate::otgate_repository
            otgate::otgate_core_engine
            otgate::otgate_connector_lib
            otgate::otgate_wire
            otgate::otgate_opcua
        LABELS
            integration
    )
    target_include_directories(otgate_integration_tier1 PRIVATE
        "${OTGATE_TESTS_ROOT}/contract"
    )
    target_link_libraries(otgate_integration_tier1 PRIVATE
        PkgConfig::MODBUS open62541::open62541)
    target_compile_definitions(otgate_integration_tier1 PRIVATE
        OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
    )
    # The Connector dlopens both modules, which the linker cannot infer.
    add_dependencies(otgate_integration_tier1
        otgate_driver_modbus otgate_driver_opcua_client)
endif()
