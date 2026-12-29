# Dependency resolution.
#
# Strategy: prefer what the platform already provides (fast - most of these are
# packaged on Ubuntu 24.04 and in vcpkg), and fall back to FetchContent only for
# the handful that are not packaged anywhere useful (open62541pp, sol2,
# mongo-cxx-driver). Building every dependency from source costs ~40 min on a
# 4-core box, which is not a sane default for an inner loop.
#
#   OTGATE_DEPS_MODE=auto    (default) find_package, then FetchContent
#   OTGATE_DEPS_MODE=system  find_package only; hard-fail if missing
#   OTGATE_DEPS_MODE=fetch   FetchContent only; ignore system packages
#
# With -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake the
# manifest in vcpkg.json is used and `system` mode resolves everything from it.

set(OTGATE_DEPS_MODE "auto" CACHE STRING "Dependency resolution mode")
set_property(CACHE OTGATE_DEPS_MODE PROPERTY STRINGS auto system fetch)

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

# otgate_require(<pretty-name>
#     PACKAGE  <find_package name>
#     TARGETS  <imported targets that must exist>
#     [VERSION <minimum>]
#     [GIT_REPOSITORY <url> GIT_TAG <tag>]
#     [OPTIONS <VAR=VALUE>...]   # cache vars set before FetchContent
# )
function(otgate_require name)
    cmake_parse_arguments(ARG "" "PACKAGE;VERSION;GIT_REPOSITORY;GIT_TAG"
                              "TARGETS;OPTIONS" ${ARGN})

    # Already satisfied by an earlier call or a parent project.
    set(_all_present TRUE)
    foreach(_t IN LISTS ARG_TARGETS)
        if(NOT TARGET ${_t})
            set(_all_present FALSE)
        endif()
    endforeach()
    if(_all_present AND ARG_TARGETS)
        return()
    endif()

    if(NOT OTGATE_DEPS_MODE STREQUAL "fetch")
        if(ARG_VERSION)
            find_package(${ARG_PACKAGE} ${ARG_VERSION} QUIET)
        else()
            find_package(${ARG_PACKAGE} QUIET)
        endif()

        set(_found TRUE)
        foreach(_t IN LISTS ARG_TARGETS)
            if(NOT TARGET ${_t})
                set(_found FALSE)
            endif()
        endforeach()

        if(_found)
            message(STATUS "otgate dep: ${name} -> system")
            # find_package() creates imported targets in the enclosing DIRECTORY
            # scope (functions do not introduce one), so those propagate on
            # their own. Variables do not: a config file that appends its own
            # module directory to CMAKE_MODULE_PATH - as Catch2 does, to ship
            # catch_discover_tests - would have that append discarded here.
            # Push it back out explicitly.
            set(CMAKE_MODULE_PATH "${CMAKE_MODULE_PATH}" PARENT_SCOPE)
            return()
        endif()

        if(OTGATE_DEPS_MODE STREQUAL "system")
            message(FATAL_ERROR
                "otgate dep: ${name} not found and OTGATE_DEPS_MODE=system.\n"
                "Install it, or switch to OTGATE_DEPS_MODE=auto.")
        endif()
    endif()

    if(NOT ARG_GIT_REPOSITORY)
        message(FATAL_ERROR
            "otgate dep: ${name} not found and no FetchContent source is "
            "configured for it. Install the system package.")
    endif()

    message(STATUS "otgate dep: ${name} -> FetchContent (${ARG_GIT_TAG})")

    foreach(_opt IN LISTS ARG_OPTIONS)
        string(REGEX MATCH "^([^=]+)=(.*)$" _m "${_opt}")
        set(${CMAKE_MATCH_1} "${CMAKE_MATCH_2}" CACHE INTERNAL "otgate dep option")
    endforeach()

    string(TOLOWER "${name}" _lower)
    FetchContent_Declare(${_lower}
        GIT_REPOSITORY "${ARG_GIT_REPOSITORY}"
        GIT_TAG        "${ARG_GIT_TAG}"
        GIT_SHALLOW    TRUE
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    FetchContent_MakeAvailable(${_lower})
endfunction()

# ---------------------------------------------------------------------------
# Core dependencies - needed by libs/common and therefore by everything.
# ---------------------------------------------------------------------------
find_package(Threads REQUIRED)

otgate_require(fmt
    PACKAGE fmt
    TARGETS fmt::fmt
    GIT_REPOSITORY https://github.com/fmtlib/fmt.git
    GIT_TAG        11.0.2
    OPTIONS        FMT_INSTALL=ON
)

otgate_require(spdlog
    PACKAGE spdlog
    TARGETS spdlog::spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.14.1
    OPTIONS        SPDLOG_FMT_EXTERNAL=ON SPDLOG_INSTALL=ON
)

otgate_require(nlohmann_json
    PACKAGE nlohmann_json
    TARGETS nlohmann_json::nlohmann_json
    GIT_REPOSITORY https://github.com/nlohmann/json.git
    GIT_TAG        v3.11.3
    OPTIONS        JSON_BuildTests=OFF
)

otgate_require(yaml-cpp
    PACKAGE yaml-cpp
    TARGETS yaml-cpp::yaml-cpp
    GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
    GIT_TAG        0.8.0
    OPTIONS        YAML_CPP_BUILD_TESTS=OFF YAML_CPP_BUILD_TOOLS=OFF
)

# ---------------------------------------------------------------------------
# Repository backend.
# ---------------------------------------------------------------------------
# mongo-cxx-driver is not packaged on Ubuntu (only the C driver, libmongoc, is),
# and building it through FetchContent inside this project fights its own
# install logic. tools/install_mongocxx.sh builds and installs a pinned release
# to /usr/local instead; this only looks for it. If it is absent the build still
# succeeds with the in-memory repository, which is why this is a soft failure
# rather than a FATAL_ERROR.
if(OTGATE_WITH_MONGODB)
    find_package(mongocxx QUIET)
    find_package(bsoncxx QUIET)
    if(TARGET mongo::mongocxx_shared AND TARGET mongo::bsoncxx_shared)
        # The config exports versioned target names; alias them so the rest of
        # the build does not care whether it got the shared or static variant.
        if(NOT TARGET mongo::mongocxx)
            add_library(mongo::mongocxx ALIAS mongo::mongocxx_shared)
        endif()
        if(NOT TARGET mongo::bsoncxx)
            add_library(mongo::bsoncxx ALIAS mongo::bsoncxx_shared)
        endif()
        message(STATUS "otgate dep: mongo-cxx-driver -> system")
    elseif(TARGET mongo::mongocxx_static AND TARGET mongo::bsoncxx_static)
        if(NOT TARGET mongo::mongocxx)
            add_library(mongo::mongocxx ALIAS mongo::mongocxx_static)
        endif()
        if(NOT TARGET mongo::bsoncxx)
            add_library(mongo::bsoncxx ALIAS mongo::bsoncxx_static)
        endif()
        message(STATUS "otgate dep: mongo-cxx-driver -> system (static)")
    else()
        message(WARNING
            "otgate dep: mongo-cxx-driver not found; building without the "
            "MongoDB repository backend. Run tools/install_mongocxx.sh to add "
            "it, or pass -DOTGATE_WITH_MONGODB=OFF to silence this.")
        set(OTGATE_WITH_MONGODB OFF CACHE BOOL "" FORCE)
    endif()
endif()

if(OTGATE_BUILD_TESTS)
    otgate_require(Catch2
        PACKAGE Catch2
        VERSION 3
        TARGETS Catch2::Catch2WithMain
        GIT_REPOSITORY https://github.com/catchorg/Catch2.git
        GIT_TAG        v3.7.1
    )
endif()
