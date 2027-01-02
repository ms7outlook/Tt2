# Service executables. One process per component, mirroring inmation's
# Core / Connector / Relay / Server split.

add_subdirectory(core)       # central authority
add_subdirectory(connector)  # driver host, placed next to the endpoint
add_subdirectory(relay)      # DMZ bridge
add_subdirectory(server)     # northbound OPC UA + Sparkplug
add_subdirectory(webapi)     # REST/WebSocket + browser UI
add_subdirectory(cli)        # `otgate` engineering CLI
