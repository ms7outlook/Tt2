add_executable(otgate-relay main.cpp)
target_link_libraries(otgate-relay PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-relay RUNTIME DESTINATION bin)
