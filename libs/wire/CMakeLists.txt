# The Core <-> Connector <-> Relay protocol.
#
# Deliberately has no dependency on libs/repository or libs/driver-sdk: the wire
# format is the contract between processes, and a process on either side of it
# should be able to link only this.

otgate_add_library(otgate_wire
    SOURCES
        src/frame.cpp
        src/compression.cpp
        src/codec_values.cpp
        src/messages.cpp
        src/spool.cpp
        src/session.cpp
    PUBLIC_DEPS
        otgate::otgate_core_model
    PRIVATE_DEPS
        nlohmann_json::nlohmann_json
)

target_link_libraries(otgate_wire PUBLIC otgate::asio)

# Compression is optional per codec and negotiated at run time, so the codec
# table has to know what this build actually has.
if(OTGATE_WITH_ZSTD)
    target_link_libraries(otgate_wire PRIVATE PkgConfig::ZSTD)
    target_compile_definitions(otgate_wire PRIVATE OTGATE_WIRE_HAVE_ZSTD=1)
else()
    target_compile_definitions(otgate_wire PRIVATE OTGATE_WIRE_HAVE_ZSTD=0)
endif()

if(OTGATE_WITH_ZLIB)
    target_link_libraries(otgate_wire PRIVATE ZLIB::ZLIB)
    target_compile_definitions(otgate_wire PRIVATE OTGATE_WIRE_HAVE_ZLIB=1)
else()
    target_compile_definitions(otgate_wire PRIVATE OTGATE_WIRE_HAVE_ZLIB=0)
endif()
