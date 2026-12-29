add_executable(otgate-connector main.cpp)
target_link_libraries(otgate-connector PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-connector RUNTIME DESTINATION bin)
