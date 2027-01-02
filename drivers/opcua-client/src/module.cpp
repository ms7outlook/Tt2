// The OPC UA client driver as a loadable module.

#include "otgate/driver/export.hpp"
#include "otgate/drivers/opcua_client_driver.hpp"

// NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
OTGATE_DRIVER_EXPORT(::otgate::drivers::opcua::OpcUaClientDriver)
