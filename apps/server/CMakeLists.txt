add_executable(otgate-server main.cpp)
target_link_libraries(otgate-server PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-server RUNTIME DESTINATION bin)
