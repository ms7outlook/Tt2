# Warning set applied to otgate's own targets via the otgate::warnings
# INTERFACE target. Third-party code must not inherit these - link it normally.

add_library(otgate_warnings INTERFACE)
add_library(otgate::warnings ALIAS otgate_warnings)

set(_otgate_gcc_clang_warnings
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wnon-virtual-dtor
    -Wold-style-cast
    -Wcast-align
    -Wunused
    -Woverloaded-virtual
    -Wconversion
    -Wsign-conversion
    -Wnull-dereference
    -Wdouble-promotion
    -Wformat=2
    -Wimplicit-fallthrough
)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    list(APPEND _otgate_gcc_clang_warnings
        -Wmisleading-indentation
        -Wduplicated-cond
        -Wduplicated-branches
        -Wlogical-op
        -Wuseless-cast
    )

    # GCC 12-13 report a bogus -Warray-bounds inside fmt's Dragon4
    # float-formatting path (fmt::detail::bigint::assign -> memory_buffer::grow)
    # once it is inlined into one of our translation units at -O2. The
    # diagnostic is attributed to the inlining site, so neither -isystem nor a
    # pragma in our code suppresses it, and it fires in every TU that formats a
    # double - which, with spdlog, is most of them.
    #
    # Not a blanket suppression: it is scoped to optimised builds under affected
    # GCC only, so Debug (the inner loop) and clang keep the check, and it goes
    # away when the toolchain moves past fmt 9 / GCC 13.
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 14)
        list(APPEND _otgate_gcc_clang_warnings
            "$<$<NOT:$<CONFIG:Debug>>:-Wno-array-bounds>"
            "$<$<NOT:$<CONFIG:Debug>>:-Wno-stringop-overflow>"
            # Same shape, different header: GCC 13 reports
            # -Wnull-dereference inside Boost.Asio's
            # io_context::basic_executor_type::operator==, on a line that
            # compares two pointers and dereferences nothing
            # (io_context.hpp:994, `a.target_ == b.target_`). Like the fmt case
            # it is attributed to the inlining site, so -isystem on the Boost
            # include path does not silence it, and it fires in every optimised
            # TU that touches an io_context - libs/wire and anything hosting a
            # Connector.
            "$<$<NOT:$<CONFIG:Debug>>:-Wno-null-dereference>"
        )
    endif()
endif()

if(MSVC)
    target_compile_options(otgate_warnings INTERFACE /W4 /permissive-)
    if(OTGATE_WARNINGS_AS_ERRORS)
        target_compile_options(otgate_warnings INTERFACE /WX)
    endif()
else()
    target_compile_options(otgate_warnings INTERFACE ${_otgate_gcc_clang_warnings})
    if(OTGATE_WARNINGS_AS_ERRORS)
        target_compile_options(otgate_warnings INTERFACE -Werror)
    endif()
endif()

# ---------------------------------------------------------------------------
# otgate_add_library(<name> ... )
#
# Thin wrapper that applies the house style to every internal library:
# an otgate:: alias, the warning set, and the include convention of
# <dir>/include holding the public headers.
# ---------------------------------------------------------------------------
function(otgate_add_library name)
    cmake_parse_arguments(ARG "" "" "SOURCES;PUBLIC_DEPS;PRIVATE_DEPS" ${ARGN})

    if(NOT ARG_SOURCES)
        add_library(${name} INTERFACE)
        add_library(otgate::${name} ALIAS ${name})
        target_include_directories(${name} INTERFACE
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
        target_link_libraries(${name} INTERFACE ${ARG_PUBLIC_DEPS})
        return()
    endif()

    add_library(${name} ${ARG_SOURCES})
    add_library(otgate::${name} ALIAS ${name})

    target_include_directories(${name}
        PUBLIC  "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
        PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
    )

    target_link_libraries(${name}
        PUBLIC  ${ARG_PUBLIC_DEPS}
        PRIVATE ${ARG_PRIVATE_DEPS} otgate::warnings
    )

    set_target_properties(${name} PROPERTIES
        VERSION   ${PROJECT_VERSION}
        SOVERSION ${PROJECT_VERSION_MAJOR}
    )
endfunction()
