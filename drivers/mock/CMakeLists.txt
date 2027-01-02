# The mock driver, built twice on purpose.
#
#   otgate_driver_mock_lib - a static library the tests link directly, so they
#                            can script it through its own API.
#   otgate_driver_mock     - a real loadable module built through the same
#                            macro a third party would use.
#
# Both matter. The static library is how the driver contract suite drives it;
# the module is the only way to prove the C ABI round-trips, because a test that
# only ever links the driver never exercises a single line of the shim.

add_library(otgate_driver_mock_lib STATIC src/mock_driver.cpp)
add_library(otgate::otgate_driver_mock_lib ALIAS otgate_driver_mock_lib)

target_include_directories(otgate_driver_mock_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_driver_mock_lib
    PUBLIC otgate::otgate_driver_sdk
    PRIVATE otgate::warnings
)
set_target_properties(otgate_driver_mock_lib PROPERTIES POSITION_INDEPENDENT_CODE ON)

otgate_add_driver(otgate_driver_mock
    ID mock
    SOURCES
        src/mock_driver.cpp
        src/module.cpp
)
target_include_directories(otgate_driver_mock PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
