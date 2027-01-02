# The access model: permissions, effective-permission resolution, and the audit
# trail.
#
# Its own library, below the repository rather than inside it, because the
# enforcement point wraps a ModelStore rather than living in one. There are two
# ModelStore backends and there will be more surfaces to guard (the UA server,
# the Web API, the Lua host); each of them getting its own copy of the rules is
# exactly how a security retrofit misses one.
#
# The resolver's purity is a property of the function, not of this list: it
# takes its access-control entries as a parameter and has no way to reach a
# store, which is what lets the multi-profile table in the tests be a table
# rather than a scenario. The guard beside it does need the repository, because
# being a ModelStore is the whole mechanism.

otgate_add_library(otgate_access
    SOURCES
        src/permission.cpp
        src/effective.cpp
        src/audit.cpp
        src/guarded_model_store.cpp
    PUBLIC_DEPS
        otgate::otgate_core_model
        otgate::otgate_common
        otgate::otgate_repository
)
