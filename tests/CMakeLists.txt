# Test suites.
#
#   unit/        fast, no external services; run on every commit under sanitizers
#   contract/    assertions shared by several suites: the store contract both
#                repository backends must satisfy, and (task 4) the driver
#                contract every driver must satisfy. Not a suite of its own -
#                these files are compiled into whichever suite runs them.
#   integration/ needs docker-compose services; labelled so CI can select them

include(Catch)

# Captured here rather than read from CMAKE_CURRENT_SOURCE_DIR inside the
# function, which would be the *calling* subdirectory.
set(OTGATE_TESTS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

# otgate_add_test(<name> SOURCES ... [LIBS ...] [LABELS ...])
function(otgate_add_test name)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS;LABELS" ${ARGN})

    add_executable(${name} ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE
        Catch2::Catch2WithMain
        otgate::warnings
        ${ARG_LIBS}
    )

    # So shared assertions are included as "contract/store_contract.hpp" from
    # any suite, rather than by a chain of ../ that depends on where the
    # including file happens to live.
    target_include_directories(${name} PRIVATE "${OTGATE_TESTS_ROOT}")

    # Under TSan, hand every discovered test the suppression list for
    # uninstrumented third-party shared objects. catch_discover_tests creates
    # the tests at build time, so the environment has to be attached here rather
    # than set on an already-existing test.
    set(_otgate_test_env "")
    if(OTGATE_TSAN_SUPPRESSIONS)
        list(APPEND _otgate_test_env
            "TSAN_OPTIONS=suppressions=${OTGATE_TSAN_SUPPRESSIONS}:second_deadlock_stack=1")
    endif()
    if(OTGATE_UBSAN_SUPPRESSIONS)
        # halt_on_error so an unsuppressed finding FAILS the test rather than
        # printing a line nobody reads. A sanitizer that only warns is a
        # sanitizer that is off.
        list(APPEND _otgate_test_env
            "UBSAN_OPTIONS=suppressions=${OTGATE_UBSAN_SUPPRESSIONS}:print_stacktrace=1:halt_on_error=1")
    endif()

    catch_discover_tests(${name}
        PROPERTIES
            LABELS "${ARG_LABELS}"
            TIMEOUT 120
            ENVIRONMENT "${_otgate_test_env}"
    )
endfunction()

add_subdirectory(unit)

if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/contract/CMakeLists.txt")
    add_subdirectory(contract)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/integration/CMakeLists.txt")
    add_subdirectory(integration)
endif()
