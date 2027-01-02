# The OPC UA conversion and RAII layer.
#
# Its own library, shared by the client driver (step 6) and the northbound
# server (step 8), precisely so the two cannot disagree about a type mapping.
# A UA Int16 that the driver reads as Int16 and the server republishes as Int32
# would be a bug nobody notices until a client rejects the write - and there is
# no way to have that bug if there is only one mapping.
#
# open62541's headers come in as SYSTEM (otgate_require sets that), so its own
# warnings do not become our -Werror failures.

otgate_add_library(otgate_opcua
    SOURCES
        src/convert.cpp
        src/logger.cpp
    PUBLIC_DEPS
        otgate::otgate_core_model
        open62541::open62541
    PRIVATE_DEPS
        otgate::otgate_common
)
