cmake_minimum_required(VERSION 3.25)

# Read version from a single source of truth.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" OTGATE_VERSION_RAW)
string(STRIP "${OTGATE_VERSION_RAW}" OTGATE_VERSION_RAW)

project(otgate
    VERSION ${OTGATE_VERSION_RAW}
    DESCRIPTION "OT Data Gateway - industrial vertical integration gateway"
    HOMEPAGE_URL "https://github.com/ms7outlook/Tt2"
    LANGUAGES CXX
)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

# ---------------------------------------------------------------------------
# Global settings
# ---------------------------------------------------------------------------
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

# Drivers are loaded with dlopen(); keep the layout predictable.
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()

# Plugins resolve their SONAME-less deps relative to the install tree.
set(CMAKE_INSTALL_RPATH "$ORIGIN/../lib")
set(CMAKE_BUILD_WITH_INSTALL_RPATH OFF)
set(CMAKE_SKIP_BUILD_RPATH OFF)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
include(CMakeDependentOption)

option(OTGATE_BUILD_TESTS       "Build the test suites"            ON)
option(OTGATE_BUILD_APPS        "Build the service executables"    ON)
option(OTGATE_BUILD_DRIVERS     "Build driver plugins"             ON)
option(OTGATE_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(OTGATE_ENABLE_ASAN       "Enable AddressSanitizer"          OFF)
option(OTGATE_ENABLE_UBSAN      "Enable UndefinedBehaviorSanitizer" OFF)
option(OTGATE_ENABLE_TSAN       "Enable ThreadSanitizer"           OFF)
option(OTGATE_ENABLE_COVERAGE   "Enable coverage instrumentation"  OFF)
option(OTGATE_CLANG_TIDY        "Run clang-tidy during the build"  OFF)

# MongoDB is the production repository backend, but the aggregate maths and the
# in-memory stores are deliberately free of it, so the model and history
# contracts can be tested - and a small single-panel gateway shipped - without a
# database. Defaults on where mongo-cxx-driver is installed; see
# tools/install_mongocxx.sh.
option(OTGATE_WITH_MONGODB      "Build the MongoDB repository backend" ON)

# Per-driver switches. Tier 1 defaults on; the rest are enabled as they land.
# Copyleft stacks (iec61850, iec104, bacnet) are built as out-of-process hosts
# only - see docs/licensing.md before flipping any of them on.
# One switch for the whole OPC UA stack: the client driver (step 6) and the
# northbound server (step 8) share libs/opcua and therefore open62541.
option(OTGATE_WITH_OPCUA         "Build against open62541 (UA client + server)" ON)
option(OTGATE_DRIVER_OPCUA_CLIENT "Build the OPC UA client driver" ON)
option(OTGATE_DRIVER_MODBUS       "Build the Modbus driver"        ON)

include(CompilerWarnings)
include(Sanitizers)
include(Dependencies)

# ---------------------------------------------------------------------------
# clang-tidy
# ---------------------------------------------------------------------------
if(OTGATE_CLANG_TIDY)
    find_program(CLANG_TIDY_EXE NAMES clang-tidy clang-tidy-18 REQUIRED)
    set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXE}")
    message(STATUS "otgate: clang-tidy enabled (${CLANG_TIDY_EXE})")
endif()

# ---------------------------------------------------------------------------
# Subdirectories
# ---------------------------------------------------------------------------
add_subdirectory(libs)

if(OTGATE_BUILD_DRIVERS)
    add_subdirectory(drivers)
endif()

if(OTGATE_BUILD_APPS)
    add_subdirectory(apps)
endif()

if(OTGATE_BUILD_TESTS)
    include(CTest)
    add_subdirectory(tests)
endif()

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "otgate ${PROJECT_VERSION}")
message(STATUS "  build type ....... ${CMAKE_BUILD_TYPE}")
message(STATUS "  compiler ......... ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  tests ............ ${OTGATE_BUILD_TESTS}")
message(STATUS "  apps ............. ${OTGATE_BUILD_APPS}")
message(STATUS "  drivers .......... ${OTGATE_BUILD_DRIVERS}")
message(STATUS "  asan/ubsan/tsan .. ${OTGATE_ENABLE_ASAN}/${OTGATE_ENABLE_UBSAN}/${OTGATE_ENABLE_TSAN}")
message(STATUS "")
