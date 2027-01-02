// DriverRegistry - loading driver modules and handing out IDriver instances.
//
// The host side of the plugin boundary. A loaded module is presented as an
// ordinary IDriver, so the Connector is written against one interface whether a
// driver is statically linked, dlopen'd, or (later) hosted out of process.
//
// UNLOAD ORDERING IS THE HAZARD HERE. A module's code is unmapped by dlclose,
// so every instance it created must be destroyed first - otherwise a destructor
// runs in freed text, which presents as a crash with a garbage backtrace that
// looks nothing like its cause. The registry therefore owns the modules,
// instances hold a shared reference to the module they came from, and a module
// is closed only once its last instance is gone.

#ifndef OTGATE_DRIVER_REGISTRY_HPP
#define OTGATE_DRIVER_REGISTRY_HPP

#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/driver/driver.hpp"

namespace otgate::driver {

/// What a module advertises, without instantiating anything.
struct ModuleInfo {
    std::string id;
    std::string name;
    std::string version;
    DriverCapabilities capabilities;
    std::filesystem::path path;  ///< empty for a built-in registration
};

/// Factory for a driver compiled into this binary, used for first-party
/// drivers and for tests. Registered under the same id namespace as a module,
/// so the Connector cannot tell the difference.
using DriverFactory = std::function<std::unique_ptr<IDriver>()>;

class DriverRegistry {
public:
    DriverRegistry();
    ~DriverRegistry();

    DriverRegistry(const DriverRegistry&) = delete;
    DriverRegistry& operator=(const DriverRegistry&) = delete;
    DriverRegistry(DriverRegistry&&) = delete;
    DriverRegistry& operator=(DriverRegistry&&) = delete;

    /// Load one module. Validates the ABI version and that every declared
    /// capability has an implementation before the module is kept.
    ///
    /// Refusing here, with a Status naming the mismatch, is the entire reason
    /// the boundary is C: a module built against a different header is rejected
    /// rather than called into.
    [[nodiscard]] Status loadModule(const std::filesystem::path& path);

    /// Load every shared module in @p directory. Returns the number loaded; a
    /// module that fails to load is logged and skipped rather than failing the
    /// whole scan, because one bad vendor plugin must not stop a Connector from
    /// serving the other forty devices.
    [[nodiscard]] Result<std::size_t> loadDirectory(
        const std::filesystem::path& directory);

    /// Register a driver compiled into this binary.
    [[nodiscard]] Status registerBuiltin(ModuleInfo info, DriverFactory factory);

    /// Create an instance of the driver with this id.
    [[nodiscard]] Result<std::unique_ptr<IDriver>> create(std::string_view driverId);

    [[nodiscard]] std::vector<ModuleInfo> drivers() const;
    [[nodiscard]] std::optional<ModuleInfo> find(std::string_view driverId) const;
    [[nodiscard]] bool contains(std::string_view driverId) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::driver

#endif  // OTGATE_DRIVER_REGISTRY_HPP
