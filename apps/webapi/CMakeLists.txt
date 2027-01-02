add_executable(otgate-webapi main.cpp)
target_link_libraries(otgate-webapi PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-webapi RUNTIME DESTINATION bin)
