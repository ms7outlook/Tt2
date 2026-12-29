# Test suites.
#
#   unit/        fast, no external services; run on every commit under sanitizers
#   contract/    the suite every driver must satisfy (task 4)
#   integration/ needs docker-compose services; labelled so CI can select them

include(Catch)

# otgate_add_test(<name> SOURCES ... [LIBS ...] [LABELS ...])
function(otgate_add_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;LABELS" ${ARGN})

    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE
        Catch2::Catch2WithMain
        otgate::warnings
        ${ARG_LIBS}
    )

    catch_discover_tests(${name}
        PROPERTIES
            LABELS "${ARG_LABELS}"
            TIMEOUT 120
    )
endfunction()

add_subdirectory(unit)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/contract/CMakeLists.txt")
    add_subdirectory(contract)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/integration/CMakeLists.txt")
    add_subdirectory(integration)
endif()
