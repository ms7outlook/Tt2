#include "otgate/driver/registry.hpp"

#include <cstddef>

#include <algorithm>
#include <map>
#include <utility>

#include <dlfcn.h>

#include "otgate/common/log.hpp"
#include "otgate/driver/abi_convert.hpp"

namespace otgate::driver {
namespace {

/// A dlopen'd module. Shared, and every instance created from it keeps one,
/// so the library is never unmapped while code from it can still run.
class Module {
public:
    Module(void* handle, const otgate_driver_descriptor* descriptor,
           std::filesystem::path path)
        : handle_(handle), descriptor_(descriptor), path_(std::move(path)) {}

    ~Module() {
        if (handle_ != nullptr) {
            // Under a sanitizer the module stays mapped: unmapping it discards
            // the symbols ASan needs to attribute a leak or a use-after-free to
            // a driver, turning an actionable report into hex addresses.
#if !defined(__SANITIZE_ADDRESS__) && !defined(OTGATE_KEEP_MODULES_MAPPED)
            dlclose(handle_);
#endif
        }
    }

    Module(const Module&) = delete;
    Module& operator=(const Module&) = delete;
    Module(Module&&) = delete;
    Module& operator=(Module&&) = delete;

    [[nodiscard]] const otgate_driver_descriptor& descriptor() const noexcept {
        return *descriptor_;
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    void* handle_{nullptr};
    const otgate_driver_descriptor* descriptor_{nullptr};
    std::filesystem::path path_;
};

/// Presents a C-ABI driver instance as an ordinary IDriver.
///
/// Every method is the mirror image of the shim in export.hpp. The two must
/// agree exactly; they are tested against each other by loading the mock driver
/// through this class, which is the only way to prove the round trip.
class LoadedDriver final : public IDriver {
public:
    LoadedDriver(std::shared_ptr<Module> module, otgate_driver_handle handle)
        : module_(std::move(module)), handle_(handle) {
        const auto& d = module_->descriptor();
        info_ = DriverInfo{d.id, d.name, d.version,
                           DriverCapabilities::fromBits(d.capabilities)};
    }

    ~LoadedDriver() override {
        if (handle_ != nullptr) {
            vtable().destroy(handle_);
        }
        // module_ released after the instance, which is the whole point.
    }

    LoadedDriver(const LoadedDriver&) = delete;
    LoadedDriver& operator=(const LoadedDriver&) = delete;
    LoadedDriver(LoadedDriver&&) = delete;
    LoadedDriver& operator=(LoadedDriver&&) = delete;

    [[nodiscard]] DriverInfo info() const override { return info_; }

    [[nodiscard]] Status connect(const ConnectionConfig& config) override {
        abi::ConnectionConfigStorage storage;
        const auto encoded = storage.encode(config);
        return abi::toStatus(vtable().connect(handle_, &encoded));
    }

    [[nodiscard]] Status disconnect() override {
        return abi::toStatus(vtable().disconnect(handle_));
    }

    [[nodiscard]] ConnectionState state() const noexcept override {
        return abi::toConnectionState(vtable().state(handle_));
    }

    [[nodiscard]] Result<BrowsePage> browse(const NodeRef& parent,
                                            const BrowseCursor& cursor) override {
        if (vtable().browse == nullptr) {
            return Status{StatusCode::BadNotSupported,
                          info_.id + " does not support browsing"};
        }
        const otgate_node_ref parentRef{abi::view(parent.address), parent.handle};
        otgate_browse_page page{};
        const auto status =
            abi::toStatus(vtable().browse(handle_, &parentRef, abi::view(cursor), &page));
        if (!status) {
            return status;
        }
        // Decoded (copied) before release, because release invalidates the views.
        BrowsePage result = abi::decode(page);
        if (vtable().release_browse_page != nullptr) {
            vtable().release_browse_page(handle_);
        }
        return result;
    }

    [[nodiscard]] Result<std::vector<VQT>> read(std::span<const NodeRef> nodes) override {
        if (vtable().read == nullptr) {
            return Status{StatusCode::BadNotSupported,
                          info_.id + " does not support polling"};
        }
        if (nodes.empty()) {
            return std::vector<VQT>{};
        }
        abi::NodeRefStorage refs;
        const auto encoded = refs.encode(nodes);
        std::vector<otgate_vqt> out(nodes.size());
        const auto status = abi::toStatus(
            vtable().read(handle_, encoded.data(), encoded.size(), out.data()));
        if (!status) {
            return status;
        }
        std::vector<VQT> values;
        values.reserve(out.size());
        for (const auto& vqt : out) {
            values.push_back(abi::decode(vqt));
        }
        return values;
    }

    [[nodiscard]] Result<std::vector<Status>> write(
        std::span<const WriteRequest> requests) override {
        if (vtable().write == nullptr) {
            return Status{StatusCode::BadNotSupported,
                          info_.id + " does not support writing"};
        }
        if (requests.empty()) {
            return std::vector<Status>{};
        }
        abi::WriteRequestStorage storage;
        const auto encoded = storage.encode(requests);
        std::vector<otgate_status> out(requests.size());
        const auto status = abi::toStatus(
            vtable().write(handle_, encoded.data(), encoded.size(), out.data()));
        if (!status) {
            return status;
        }
        std::vector<Status> statuses;
        statuses.reserve(out.size());
        for (const auto& entry : out) {
            statuses.push_back(abi::toStatus(entry));
        }
        return statuses;
    }

    [[nodiscard]] Status subscribe(std::span<const NodeRef> nodes,
                                   const SubscribeOptions& options,
                                   DataCallback callback) override {
        if (vtable().subscribe == nullptr) {
            return Status{StatusCode::BadNotSupported,
                          info_.id + " does not support subscriptions"};
        }
        callback_ = std::move(callback);
        abi::NodeRefStorage refs;
        const auto encoded = refs.encode(nodes);
        const auto encodedOptions = abi::encode(options);
        return abi::toStatus(vtable().subscribe(handle_, encoded.data(), encoded.size(),
                                                &encodedOptions, &onData, this));
    }

    [[nodiscard]] Status unsubscribeAll() override {
        if (vtable().unsubscribe_all == nullptr) {
            return Status::ok();
        }
        const auto status = abi::toStatus(vtable().unsubscribe_all(handle_));
        callback_ = {};
        return status;
    }

    [[nodiscard]] Status setStateCallback(StateCallback callback) override {
        if (vtable().set_state_callback == nullptr) {
            return Status{StatusCode::BadNotSupported,
                          info_.id + " does not report state changes"};
        }
        stateCallback_ = std::move(callback);
        return abi::toStatus(vtable().set_state_callback(handle_, &onState, this));
    }

    [[nodiscard]] Status service(std::chrono::milliseconds budget) override {
        // Guarded by vtable_size, not just by the null check: a module built
        // against an older abi.h has a shorter table, and reading this pointer
        // from it would read whatever follows the allocation.
        if (module_->descriptor().vtable->vtable_size <
                offsetof(otgate_driver_vtable, service) + sizeof(void*) ||
            vtable().service == nullptr) {
            return Status::ok();
        }
        return abi::toStatus(vtable().service(
            handle_, static_cast<uint32_t>(std::max<std::int64_t>(0, budget.count()))));
    }

private:
    [[nodiscard]] const otgate_driver_vtable& vtable() const noexcept {
        return *module_->descriptor().vtable;
    }

    /// Trampoline from C back into the std::function. Must not throw: it is
    /// called from driver code, so an exception here would unwind through C.
    static void onData(void* userData, const otgate_node_ref* nodes,
                       const otgate_vqt* values, size_t count) noexcept {
        auto* self = static_cast<LoadedDriver*>(userData);
        if (self == nullptr || !self->callback_) {
            return;
        }
        try {
            std::vector<NodeRef> decodedNodes;
            std::vector<VQT> decodedValues;
            decodedNodes.reserve(count);
            decodedValues.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                decodedNodes.push_back(abi::decode(nodes[i]));
                decodedValues.push_back(abi::decode(values[i]));
            }
            self->callback_(decodedNodes, decodedValues);
        } catch (const std::exception& error) {
            log::get("driver.registry")
                ->error("{}: data callback threw: {}", self->info_.id, error.what());
        } catch (...) {
            log::get("driver.registry")
                ->error("{}: data callback threw a non-exception", self->info_.id);
        }
    }

    static void onState(void* userData, otgate_connection_state state, uint32_t status,
                        otgate_str detail) noexcept {
        auto* self = static_cast<LoadedDriver*>(userData);
        if (self == nullptr || !self->stateCallback_) {
            return;
        }
        try {
            const auto text = abi::toStringView(detail);
            Status const reason =
                text.empty() ? Status{static_cast<StatusCode>(status)}
                             : Status{static_cast<StatusCode>(status), std::string{text}};
            self->stateCallback_(abi::toConnectionState(state), reason);
        } catch (...) {
            log::get("driver.registry")
                ->error("{}: state callback threw", self->info_.id);
        }
    }

    std::shared_ptr<Module> module_;
    otgate_driver_handle handle_{nullptr};
    DriverInfo info_;
    DataCallback callback_;
    StateCallback stateCallback_;
};

/// Whether a filename looks like a loadable module on this platform.
[[nodiscard]] bool looksLikeModule(const std::filesystem::path& path) {
    const auto ext = path.extension().string();
#if defined(_WIN32)
    return ext == ".dll";
#elif defined(__APPLE__)
    return ext == ".dylib" || ext == ".so";
#else
    return ext == ".so";
#endif
}

}  // namespace

// ---------------------------------------------------------------------------
// DriverRegistry
// ---------------------------------------------------------------------------

struct DriverRegistry::Impl {
    mutable std::mutex mutex;

    struct Entry {
        ModuleInfo info;
        std::shared_ptr<Module> module;  ///< null for a builtin
        DriverFactory factory;           ///< set for a builtin
    };

    // Ordered, so drivers() and the UI list them deterministically rather than
    // in whatever order the filesystem returned.
    std::map<std::string, Entry, std::less<>> entries;
};

DriverRegistry::DriverRegistry() : impl_(std::make_unique<Impl>()) {}
DriverRegistry::~DriverRegistry() = default;

namespace {

/// dlerror() as an owned string, taken at once.
///
/// POSIX lets any later call into the dl API invalidate what dlerror()
/// returned, and glibc really does free it inside dlclose(). Every caller here
/// therefore copies before doing anything else; there is no safe way to hold
/// the pointer.
[[nodiscard]] std::string lastDlError() {
    // There is no thread-safe dlerror; the registry serializes every load under
    // one mutex instead, which is the whole reason loadModule takes it first.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    const char* error = dlerror();
    return error != nullptr ? std::string{error} : std::string{"no error reported"};
}

}  // namespace

Status DriverRegistry::loadModule(const std::filesystem::path& path) {
    // Held across the whole load, not just the registration at the end.
    //
    // dlerror() is read in a clear-then-check pairing that only holds if
    // nothing else in this registry calls into the dl API in between, and the
    // duplicate-id check below has to see the same table the insert writes to.
    // Loads happen at startup, so serializing them costs nothing.
    const std::lock_guard lock{impl_->mutex};

    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return Status{StatusCode::BadNotFound, "no such driver module: " + path.string()};
    }

    // RTLD_LOCAL so one driver's symbols cannot satisfy another's undefined
    // references: two protocol stacks that both vendor a copy of, say, a CRC
    // helper would otherwise silently share one implementation.
    void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        return Status{StatusCode::BadConfigurationError,
                      "cannot load " + path.string() + ": " + lastDlError()};
    }

    // dlerror() is cleared before the lookup so a stale message from an earlier
    // failure is not reported against this symbol. See lastDlError for the
    // thread-safety note.
    // NOLINTNEXTLINE(concurrency-mt-unsafe)
    dlerror();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) - the POSIX
    // dlsym contract returns void* for a function pointer; there is no
    // conforming alternative.
    auto entry = reinterpret_cast<otgate_driver_entry_fn>(
        dlsym(handle, OTGATE_DRIVER_ENTRY_SYMBOL));
    if (entry == nullptr) {
        // Copied BEFORE the dlclose. dlclose() runs dlerror()'s own machinery
        // and frees the buffer the previous dlerror() returned, so holding the
        // pointer across it and formatting afterwards reads freed memory -
        // which is what ASan caught here, and what a plant would have seen as a
        // garbled message or a crash while reporting a bad plugin.
        const std::string error = lastDlError();
        dlclose(handle);
        return Status{
            StatusCode::BadConfigurationError,
            path.string() + " exports no " + OTGATE_DRIVER_ENTRY_SYMBOL + ": " + error};
    }

    const otgate_driver_descriptor* descriptor = entry();
    if (descriptor == nullptr) {
        dlclose(handle);
        return Status{StatusCode::BadConfigurationError,
                      path.string() + ": entry point returned no descriptor"};
    }

    // The check the C boundary exists for. A module built against a different
    // header is refused here instead of being called into.
    if (const auto valid = abi::validateDescriptor(*descriptor); !valid) {
        dlclose(handle);
        return valid.withDetail(path.string() + ": " + std::string{valid.detail()});
    }

    const std::string id{descriptor->id};
    if (const auto existing = impl_->entries.find(id); existing != impl_->entries.end()) {
        dlclose(handle);
        return Status{StatusCode::BadAlreadyExists,
                      "driver id '" + id + "' is already registered from " +
                          existing->second.info.path.string()};
    }

    ModuleInfo info{id, descriptor->name, descriptor->version,
                    DriverCapabilities::fromBits(descriptor->capabilities), path};
    impl_->entries.emplace(
        id, Impl::Entry{std::move(info),
                        std::make_shared<Module>(handle, descriptor, path), nullptr});

    log::get("driver.registry")
        ->info("loaded driver '{}' v{} from {}", id, descriptor->version, path.string());
    return Status::ok();
}

Result<std::size_t> DriverRegistry::loadDirectory(
    const std::filesystem::path& directory) {
    std::error_code ec;
    if (!std::filesystem::is_directory(directory, ec)) {
        return Status{StatusCode::BadNotFound, "not a directory: " + directory.string()};
    }

    auto log = log::get("driver.registry");
    std::size_t loaded = 0;
    std::vector<std::filesystem::path> candidates;
    for (const auto& item : std::filesystem::directory_iterator{directory, ec}) {
        if (item.is_regular_file(ec) && looksLikeModule(item.path())) {
            candidates.push_back(item.path());
        }
    }
    // Sorted so a directory's load order does not depend on the filesystem,
    // which matters when two modules claim the same driver id: the same one
    // wins every time rather than whichever readdir happened to return first.
    std::ranges::sort(candidates);

    for (const auto& candidate : candidates) {
        // One bad vendor plugin must not stop a Connector from serving the
        // other forty devices, so a failure is logged and skipped.
        if (const auto status = loadModule(candidate); status) {
            ++loaded;
        } else {
            log->warn("skipping {}: {}", candidate.string(), status.toString());
        }
    }
    return loaded;
}

Status DriverRegistry::registerBuiltin(ModuleInfo info, DriverFactory factory) {
    if (info.id.empty()) {
        return Status{StatusCode::BadInvalidArgument, "builtin driver has no id"};
    }
    if (!factory) {
        return Status{StatusCode::BadInvalidArgument,
                      "builtin driver '" + info.id + "' has no factory"};
    }

    const std::lock_guard lock{impl_->mutex};
    const std::string id = info.id;
    if (impl_->entries.contains(id)) {
        return Status{StatusCode::BadAlreadyExists,
                      "driver id '" + id + "' is already registered"};
    }
    impl_->entries.emplace(id, Impl::Entry{std::move(info), nullptr, std::move(factory)});
    return Status::ok();
}

Result<std::unique_ptr<IDriver>> DriverRegistry::create(std::string_view driverId) {
    std::shared_ptr<Module> module;
    DriverFactory factory;
    {
        const std::lock_guard lock{impl_->mutex};
        const auto it = impl_->entries.find(driverId);
        if (it == impl_->entries.end()) {
            return Status{StatusCode::BadNotFound,
                          "no driver with id '" + std::string{driverId} + "'"};
        }
        module = it->second.module;
        factory = it->second.factory;
    }

    if (factory) {
        auto instance = factory();
        if (!instance) {
            return Status{StatusCode::BadInternalError, "builtin driver '" +
                                                            std::string{driverId} +
                                                            "' factory returned nothing"};
        }
        return instance;
    }

    otgate_driver_handle handle = module->descriptor().vtable->create();
    if (handle == nullptr) {
        return Status{
            StatusCode::BadResourceUnavailable,
            "driver '" + std::string{driverId} + "' failed to create an instance"};
    }
    return std::unique_ptr<IDriver>{
        std::make_unique<LoadedDriver>(std::move(module), handle)};
}

std::vector<ModuleInfo> DriverRegistry::drivers() const {
    const std::lock_guard lock{impl_->mutex};
    std::vector<ModuleInfo> out;
    out.reserve(impl_->entries.size());
    for (const auto& [id, entry] : impl_->entries) {
        out.push_back(entry.info);
    }
    return out;
}

std::optional<ModuleInfo> DriverRegistry::find(std::string_view driverId) const {
    const std::lock_guard lock{impl_->mutex};
    const auto it = impl_->entries.find(driverId);
    if (it == impl_->entries.end()) {
        return std::nullopt;
    }
    return it->second.info;
}

bool DriverRegistry::contains(std::string_view driverId) const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->entries.contains(driverId);
}

}  // namespace otgate::driver
