add_executable(otgate-core main.cpp)
target_link_libraries(otgate-core PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-core RUNTIME DESTINATION bin)
