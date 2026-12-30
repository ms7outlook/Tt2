// The mock driver as a loadable module.
//
// This file is the entire boundary code for a driver: one include and one
// macro. If a driver author ever has to write more than this, the SDK has
// failed at its job.

#include "otgate/driver/export.hpp"
#include "otgate/drivers/mock_driver.hpp"

// The macro emits the C shim, which necessarily deletes through an opaque
// handle - that is what a C ABI is. A NOLINT inside a macro definition does not
// reach its expansion site, so it goes here, once, in the three-line file every
// driver has a copy of.
// NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
OTGATE_DRIVER_EXPORT(::otgate::drivers::MockDriver)
