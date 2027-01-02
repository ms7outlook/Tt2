otgate_add_test(otgate_unit_tests
    SOURCES
        test_status.cpp
        test_service.cpp
        test_timestamp.cpp
        test_variant.cpp
        test_model.cpp
        test_aggregate.cpp
        test_memory_store.cpp
        ${OTGATE_TESTS_ROOT}/contract/store_contract.cpp
        test_history_writer.cpp
        test_driver_sdk.cpp
        ${OTGATE_TESTS_ROOT}/contract/driver_contract.cpp
        test_wire.cpp
        test_core_engine.cpp
        test_access.cpp
        test_guarded_store.cpp
        test_modbus.cpp
        test_opcua_convert.cpp
    LIBS
        otgate::otgate_common
        otgate::otgate_access
        otgate::otgate_core_model
        otgate::otgate_repository
        otgate::otgate_driver_sdk
        otgate::otgate_driver_mock_lib
        otgate::otgate_wire
        otgate::otgate_core_engine
        otgate::otgate_driver_modbus_lib
        otgate::otgate_opcua
    LABELS
        unit
)

# Where the build put the loadable driver modules, so the ABI test can find the
# mock module rather than guessing a relative path from the test's working
# directory - which differs between a direct run and ctest.
target_compile_definitions(otgate_unit_tests PRIVATE
    OTGATE_DRIVER_MODULE_DIR="${CMAKE_BINARY_DIR}/drivers"
)

# The ABI test loads libotgate_driver_mock.so at run time, so the module has to
# exist before the test does - a dependency the linker cannot infer, because
# nothing links it.
add_dependencies(otgate_unit_tests otgate_driver_mock)
