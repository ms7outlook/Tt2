# The Connector.
#
# Split into a library and a thin main() on purpose: the integration suite runs
# a real Connector against a stub Core in one process, including killing the
# Core mid-stream to prove the spool backfills with no gaps. A service body that
# lives only inside main() can only be tested by spawning processes and reading
# logs, which is slow, flaky, and cannot assert on the spool watermark.

add_library(otgate_connector_lib STATIC src/connector.cpp)
add_library(otgate::otgate_connector_lib ALIAS otgate_connector_lib)

target_include_directories(otgate_connector_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(otgate_connector_lib
    PUBLIC
        otgate::otgate_common
        otgate::otgate_core_model
        otgate::otgate_driver_sdk
        otgate::otgate_wire
    PRIVATE
        otgate::warnings
)

add_executable(otgate-connector main.cpp)
target_link_libraries(otgate-connector PRIVATE
    otgate::otgate_connector_lib
    otgate::warnings
)
install(TARGETS otgate-connector RUNTIME DESTINATION bin)
