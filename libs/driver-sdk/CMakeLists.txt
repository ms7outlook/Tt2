# The driver SPI.
#
# Linked by the host (the Connector, the CLI, tests) AND by every driver module.
# A module links it PRIVATE and statically, so each module carries its own copy
# of the Variant and Status code rather than resolving it from the host. That is
# not waste: it is what makes the C boundary meaningful, because it means a
# module genuinely does not depend on the host's C++ runtime.

otgate_add_library(otgate_driver_sdk
    SOURCES
        src/abi_convert.cpp
        src/driver.cpp
        src/registry.cpp
    PUBLIC_DEPS
        otgate::otgate_core_model
)

# dlopen/dlsym. On glibc >= 2.34 these are in libc, but the target is still the
# portable way to ask and is a no-op where it is not needed.
target_link_libraries(otgate_driver_sdk PUBLIC ${CMAKE_DL_LIBS})

# Position-independent, because driver modules link this and a shared module
# cannot contain non-PIC objects.
set_target_properties(otgate_driver_sdk PROPERTIES POSITION_INDEPENDENT_CODE ON)

# ---------------------------------------------------------------------------
# otgate_add_driver(<name> ID <driver-id> SOURCES ... [LIBS ...])
#
# Builds a driver as a loadable MODULE (not a shared library): no SONAME, no
# symlinks, never linked against - only dlopen'd. Output goes to
# <build>/drivers so a Connector can point at one directory.
# ---------------------------------------------------------------------------
function(otgate_add_driver name)
    cmake_parse_arguments(ARG "" "ID" "SOURCES;LIBS" ${ARGN})

    if(NOT ARG_SOURCES)
        message(FATAL_ERROR "otgate_add_driver(${name}): SOURCES is required")
    endif()
    if(NOT ARG_ID)
        message(FATAL_ERROR "otgate_add_driver(${name}): ID is required")
    endif()

    add_library(${name} MODULE ${ARG_SOURCES})
    target_link_libraries(${name} PRIVATE
        otgate::otgate_driver_sdk
        otgate::warnings
        ${ARG_LIBS}
    )

    set_target_properties(${name} PROPERTIES
        # otgate_driver_<id>.so - the id is in the filename so an operator can
        # tell from `ls` which protocol a module speaks.
        OUTPUT_NAME "otgate_driver_${ARG_ID}"
        PREFIX "lib"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/drivers"
    )

    # Fail at link time on an unresolved symbol rather than at dlopen time on a
    # plant floor. RTLD_NOW catches it either way, but a link error names the
    # symbol and the object file.
    #
    # NOT under a sanitizer. A dlopen'd module under ASan, UBSan or TSan has to
    # leave the runtime's symbols (__asan_report_load1, __ubsan_handle_*, ...)
    # unresolved: they are satisfied by the host process, which links the
    # runtime, at load time. Demanding they resolve while linking the module
    # fails outright - and linking the runtime INTO the module instead gives two
    # copies in one process, which is worse than no checking at all. So the
    # link-time guarantee is traded for the sanitizer on exactly the builds that
    # have a sanitizer, and RTLD_NOW still refuses a genuinely incomplete module
    # at load.
    if(NOT APPLE AND NOT MSVC AND NOT OTGATE_ENABLE_ASAN AND NOT OTGATE_ENABLE_UBSAN
       AND NOT OTGATE_ENABLE_TSAN)
        target_link_options(${name} PRIVATE "LINKER:--no-undefined")
    endif()
endfunction()
