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
