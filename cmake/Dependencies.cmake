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
# Networking and compression, for libs/wire.
# ---------------------------------------------------------------------------
# Asio header-only, taken from Boost where Boost is present (Ubuntu packages it
# as part of libboost-dev) and from standalone asio otherwise. Declared rather
# than assumed: the headers happened to be installed here as a transitive
# dependency of something else, which is not a dependency - it is luck that
# breaks on the next machine.
#
# Only the header-only core is used. Boost.Asio needs boost_system linked on
# older Boosts; from 1.69 it is header-only, and Ubuntu 24.04 ships 1.83.
find_package(Boost 1.74 QUIET COMPONENTS system)
if(Boost_FOUND)
    message(STATUS "otgate dep: asio -> boost ${Boost_VERSION}")
    add_library(otgate_asio INTERFACE)
    target_link_libraries(otgate_asio INTERFACE Boost::headers)
    if(TARGET Boost::system)
        target_link_libraries(otgate_asio INTERFACE Boost::system)
    endif()
    target_compile_definitions(otgate_asio INTERFACE
        OTGATE_ASIO_BOOST=1
        # No Boost.Asio handler tracking or deprecated interfaces: the latter
        # compile but warn, and the warnings are errors here.
        BOOST_ASIO_NO_DEPRECATED=1
    )
else()
    otgate_require(asio
        PACKAGE asio
        TARGETS asio::asio
        GIT_REPOSITORY https://github.com/chriskohlhoff/asio.git
        GIT_TAG        asio-1-30-2
    )
    add_library(otgate_asio INTERFACE)
    target_link_libraries(otgate_asio INTERFACE asio::asio)
    target_compile_definitions(otgate_asio INTERFACE
        OTGATE_ASIO_BOOST=0
        ASIO_NO_DEPRECATED=1
    )
endif()
add_library(otgate::asio ALIAS otgate_asio)

# Compression for the wire protocol's value batches. Both are optional: the
# codec is negotiated in the handshake, so a Connector built without zstd still
# talks to a Core that has it - it just negotiates down. That is why these are
# find_package and not otgate_require.
find_package(PkgConfig QUIET)
set(OTGATE_WITH_ZSTD OFF)
if(PkgConfig_FOUND)
    pkg_check_modules(ZSTD QUIET IMPORTED_TARGET libzstd)
    if(TARGET PkgConfig::ZSTD)
        set(OTGATE_WITH_ZSTD ON)
        message(STATUS "otgate dep: zstd -> system ${ZSTD_VERSION}")
    endif()
endif()
if(NOT OTGATE_WITH_ZSTD)
    message(STATUS "otgate dep: zstd -> absent, wire negotiates deflate or none")
endif()

find_package(ZLIB QUIET)
if(TARGET ZLIB::ZLIB)
    set(OTGATE_WITH_ZLIB ON)
    message(STATUS "otgate dep: zlib -> system ${ZLIB_VERSION_STRING}")
else()
    set(OTGATE_WITH_ZLIB OFF)
    message(STATUS "otgate dep: zlib -> absent, wire negotiates zstd or none")
endif()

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

# ---------------------------------------------------------------------------
# open62541 - the OPC UA stack, for BOTH the client driver (step 6) and the
# northbound server (step 8).
#
# One dependency, not two: open62541pp was considered and rejected, because the
# conversion layer to otgate's own Variant has to be written either way and no
# wrapper knows our types. See docs/licensing.md - MPL-2.0 is file-level
# copyleft, so linking it (statically included) is fine; vendor-patching it is
# not.
#
# Not packaged on Ubuntu 24.04, so this is always a source build. Options below
# are deliberate rather than defaults:
#
#   ENCRYPTION=OPENSSL    Basic256Sha256 needs it, and "full security" was the
#                         explicit choice for step 6. OpenSSL 3.0 is present.
#   SUBSCRIPTIONS_EVENTS  Alarms & Conditions ride on event monitored items.
#                         Off by default upstream, and the A&E half of the
#                         driver cannot be written without it.
#   HISTORIZING           Cheap to enable now; the client's history read lands
#                         in step 11 with HistoryTransporter, and the server's
#                         HA surface needs it in step 8.
#   METHODCALLS           inmation exposes ExecFunction as a UA method; parity
#                         needs the server side, and plant servers expose
#                         methods the client must be able to call.
#   BUILD_EXAMPLES/TESTS  Off: their warnings are not ours and their tests are
#                         not ours to run.
# ---------------------------------------------------------------------------
if(OTGATE_WITH_OPCUA)
    otgate_require(open62541
        PACKAGE open62541
        TARGETS open62541::open62541
        GIT_REPOSITORY https://github.com/open62541/open62541.git
        GIT_TAG        v1.4.23
        OPTIONS
            UA_ENABLE_ENCRYPTION=OPENSSL
            UA_ENABLE_SUBSCRIPTIONS=ON
            UA_ENABLE_SUBSCRIPTIONS_EVENTS=ON
            UA_ENABLE_HISTORIZING=ON
            UA_ENABLE_METHODCALLS=ON
            UA_ENABLE_NODEMANAGEMENT=ON
            UA_BUILD_EXAMPLES=OFF
            UA_BUILD_UNIT_TESTS=OFF
            UA_BUILD_TOOLS=OFF
            UA_FORCE_WERROR=OFF
            BUILD_SHARED_LIBS=OFF
            # NOT a performance choice - a link-correctness one.
            #
            # open62541's CMakeLists turns LTO on by itself, but only
            # "if(NOT DEFINED CMAKE_INTERPROCEDURAL_OPTIMIZATION)", so defining
            # it is the supported way to say no. Left on, its archive members
            # are LLVM bitcode rather than objects, and the clang builds
            # (asan/tsan/ubsan) fail to link with "plugin needed to handle lto
            # object" from GNU ld - while the gcc build links, because gcc's
            # driver wires up its own LTO plugin. That asymmetry cost an hour to
            # find and would cost it again.
            #
            # Nothing is lost: LTO across a third-party C library boundary buys
            # us nothing, and an LTO'd dependency would make the sanitizer
            # builds behave differently from the release build for reasons
            # unrelated to our code.
            CMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF
    )

    # Turn off ONE UBSan check inside open62541, and only inside open62541.
    #
    # `ua_services_attribute.c` calls memcpy(dst, NULL, 0) when writing a value
    # whose array has no dimensions - a zero-length copy from a null pointer.
    # Every real implementation does nothing, but C declares memcpy's arguments
    # non-null whatever the length, so UBSan is technically right and
    # practically reporting nothing. It reaches us only through
    # `UA_Server_writeValue`, which the test server uses to change a value the
    # way a plant process would; the driver under test never calls it.
    #
    # Done here rather than in tools/ubsan.supp because open62541 is STATICALLY
    # archived into our binaries, so at runtime there is no separate module for
    # a suppression to name - the finding is attributed to the test executable
    # itself and a `src:` entry never matches. And not by patching open62541:
    # its MPL-2.0 file-level copyleft makes a vendor patch a publication
    # obligation, which docs/licensing.md says to avoid by depending on it
    # unmodified.
    #
    # PRIVATE and check-specific on purpose: every other UBSan check stays on,
    # for open62541 as for everything else.
    # Applied to open62541-object, not open62541: the library target is
    # assembled from object libraries, so the .c files are compiled under those
    # and an option on `open62541` reaches none of them. Every name is tried
    # because which ones exist depends on open62541's own build options.
    if(OTGATE_ENABLE_UBSAN)
        foreach(_ua_target open62541 open62541-object open62541-plugins)
            if(TARGET ${_ua_target})
                target_compile_options(${_ua_target}
                    PRIVATE -fno-sanitize=nonnull-attribute)
            endif()
        endforeach()
    endif()
endif()

# ---------------------------------------------------------------------------
# libmodbus - Modbus TCP and RTU.
#
# DYNAMIC LINKING ONLY. libmodbus is LGPL-2.1+, and static linking would impose
# relinking obligations on the whole product (docs/licensing.md). The Ubuntu
# package is a shared library, which satisfies that; there is deliberately no
# FetchContent fallback, because a source build here would default to static and
# quietly create a licensing problem no test would catch.
# ---------------------------------------------------------------------------
if(OTGATE_DRIVER_MODBUS)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(MODBUS IMPORTED_TARGET libmodbus)
    endif()
    if(TARGET PkgConfig::MODBUS)
        message(STATUS "otgate dep: libmodbus -> system (shared, ${MODBUS_VERSION})")
    else()
        message(WARNING
            "otgate dep: libmodbus not found; the Modbus driver will not be "
            "built. Install libmodbus-dev, or pass -DOTGATE_DRIVER_MODBUS=OFF "
            "to silence this. It is NOT fetched from source: LGPL-2.1 requires "
            "dynamic linking and a source build would default to static.")
        set(OTGATE_DRIVER_MODBUS OFF CACHE BOOL "" FORCE)
    endif()
endif()
