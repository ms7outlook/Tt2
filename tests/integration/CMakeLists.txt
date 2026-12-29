# Integration tests. These need live services, so they are labelled
# `integration` and excluded from the default unit run - a contributor without
# docker still gets a green `ctest -L unit`.

if(OTGATE_WITH_MONGODB)
    otgate_add_test(otgate_integration_mongo
        SOURCES
            test_mongo_repository.cpp
            ${OTGATE_TESTS_ROOT}/contract/store_contract.cpp
        LIBS
            otgate::otgate_common
            otgate::otgate_core_model
            otgate::otgate_repository
        LABELS
            integration
    )
else()
    message(STATUS
        "otgate tests: MongoDB backend is off, skipping the repository integration suite")
endif()
