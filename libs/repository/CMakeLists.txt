# The repository layer.
#
# The aggregate maths and the in-memory stores have no third-party dependency at
# all, deliberately: they are the reference implementations of both contracts
# and have to be testable - and shippable for a small single-panel gateway -
# without a database anywhere in sight. MongoDB support is additive.

set(OTGATE_REPOSITORY_SOURCES
    src/aggregate.cpp
    src/history_writer.cpp
    src/memory_store.cpp
)

if(OTGATE_WITH_MONGODB)
    list(APPEND OTGATE_REPOSITORY_SOURCES
        src/bson_codec.cpp
        src/mongo_store.cpp
    )
endif()

otgate_add_library(otgate_repository
    SOURCES
        ${OTGATE_REPOSITORY_SOURCES}
    PUBLIC_DEPS
        otgate::otgate_core_model
)

if(OTGATE_WITH_MONGODB)
    target_link_libraries(otgate_repository PRIVATE mongo::mongocxx mongo::bsoncxx)
    target_compile_definitions(otgate_repository PUBLIC OTGATE_WITH_MONGODB=1)
endif()
