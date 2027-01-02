# The Core's logic, as a library.
#
# Same split as apps/connector and for the same reason: the integration suite
# drives the real service in-process rather than a reimplementation of it, so
# what the tests prove is what production runs. A service body that lives only
# inside main() can be tested only by starting a process and poking it from
# outside, which is how a test suite ends up asserting on log lines.

otgate_add_library(otgate_core_engine
    SOURCES
        src/deadband.cpp
        src/ingest.cpp
        src/value_cache.cpp
        src/write_router.cpp
        src/connector_link.cpp
        src/core_service.cpp
    PUBLIC_DEPS
        otgate::otgate_core_model
        otgate::otgate_repository
        otgate::otgate_wire
)
