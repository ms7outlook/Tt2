# Capture the git revision at configure time. Not fatal when absent - the
# project must still build from an exported tarball.
set(OTGATE_GIT_REVISION "unknown")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
        WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
        OUTPUT_VARIABLE OTGATE_GIT_REVISION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(NOT OTGATE_GIT_REVISION)
        set(OTGATE_GIT_REVISION "unknown")
    endif()
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/otgate/common/version.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/include/otgate/common/version.hpp"
    @ONLY
)

otgate_add_library(otgate_common
    SOURCES
        src/status.cpp
        src/log.cpp
        src/service.cpp
        src/version.cpp
    PUBLIC_DEPS
        spdlog::spdlog
        fmt::fmt
        Threads::Threads
)

# The generated version.hpp lives in the build tree.
target_include_directories(otgate_common
    PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>")

# Compile out trace/debug macros in release builds; keep them in debug.
target_compile_definitions(otgate_common PUBLIC
    $<$<CONFIG:Debug>:SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE>
    $<$<NOT:$<CONFIG:Debug>>:SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO>
)
