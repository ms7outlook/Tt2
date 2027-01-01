# The Core binary. Thin: everything it does lives in libs/core-engine, so the
# integration suite drives the real service in-process rather than starting a
# process and asserting on its log lines.

add_executable(otgate-core main.cpp)
target_link_libraries(otgate-core
    PRIVATE
        otgate::otgate_common
        otgate::otgate_core_engine
        otgate::otgate_repository
        otgate::warnings
)
install(TARGETS otgate-core RUNTIME DESTINATION bin)
