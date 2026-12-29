add_executable(otgate-cli main.cpp)
# The binary is just `otgate` - it is what an engineer types.
set_target_properties(otgate-cli PROPERTIES OUTPUT_NAME otgate)
target_link_libraries(otgate-cli PRIVATE otgate::otgate_common otgate::warnings)
install(TARGETS otgate-cli RUNTIME DESTINATION bin)
