// The Modbus driver as a loadable module.
//
// One include and one macro, as every driver should be. See
// drivers/mock/src/module.cpp for why the NOLINT sits here rather than inside
// the macro definition.

#include "otgate/driver/export.hpp"
#include "otgate/drivers/modbus_driver.hpp"

// NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
OTGATE_DRIVER_EXPORT(::otgate::drivers::modbus::ModbusDriver)
