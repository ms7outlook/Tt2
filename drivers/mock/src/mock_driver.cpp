#include "otgate/drivers/mock_driver.hpp"

#include <algorithm>
#include <charconv>
#include <thread>
#include <utility>

namespace otgate::drivers {
namespace {

using driver::BrowseCursor;
using driver::BrowseEntry;
using driver::BrowsePage;
using driver::ConnectionConfig;
using driver::ConnectionState;
using driver::DataCallback;
using driver::DriverCapabilities;
using driver::DriverInfo;
using driver::NodeRef;
using driver::SubscribeOptions;
using driver::WriteRequest;

constexpr std::size_t kBrowsePageSize = 4;

[[nodiscard]] DriverInfo mockInfo() {
    DriverCapabilities caps;
    caps.browse = true;
    caps.subscribe = true;
    caps.poll = true;
    caps.write = true;
    // Deliberately false: a driver must not advertise what it cannot do, and
    // the contract suite checks that readHistory on this driver refuses rather
    // than returning an empty page that a caller would read as "no data".
    caps.historyRead = false;
    caps.discovery = false;
    caps.structuredTypes = false;
    return DriverInfo{"mock", "Mock Driver", "1.0.0", caps};
}

/// The parent prefix a browse of @p parent should match. The mock's addresses
/// are paths, so browsing is a prefix match one level deep.
[[nodiscard]] std::string parentPrefix(const NodeRef& parent) {
    if (parent.address.empty() || parent.address == "/") {
        return "/";
    }
    return parent.address.ends_with('/') ? parent.address : parent.address + "/";
}

}  // namespace

struct MockDriver::Impl {
    mutable std::mutex mutex;

    std::vector<MockNode> nodes;
    MockBehaviour behaviour;
    int connectAttempts{0};
    int ticks{0};
    std::chrono::steady_clock::time_point lastAutoTick;

    std::vector<NodeRef> subscribed;
    SubscribeOptions options;
    DataCallback callback;

    /// Last published value per node, for the deadband check.
    std::map<std::string, Variant, std::less<>> lastPublished;

    [[nodiscard]] MockNode* findNode(std::string_view path) {
        const auto it = std::ranges::find(nodes, path, &MockNode::path);
        return it == nodes.end() ? nullptr : &*it;
    }
};

MockDriver::MockDriver() : DriverBase(mockInfo()), impl_(std::make_unique<Impl>()) {
    impl_->nodes = defaultNodes();
}

MockDriver::~MockDriver() = default;

std::vector<MockNode> MockDriver::defaultNodes() {
    return {
        MockNode{"/Plant/Line1/Temperature", Variant::fromDouble(20.5), StatusCode::Good,
                 true, 0.5},
        MockNode{"/Plant/Line1/Pressure", Variant::fromDouble(1.013), StatusCode::Good,
                 true, 0.0},
        MockNode{"/Plant/Line1/Running", Variant::fromBool(true), StatusCode::Good, true,
                 0.0},
        MockNode{"/Plant/Line1/Counter", Variant::fromUInt32(0), StatusCode::Good, false,
                 1.0},
        MockNode{"/Plant/Line2/Temperature", Variant::fromDouble(18.0), StatusCode::Good,
                 true, -0.25},
        MockNode{"/Plant/Setpoint", Variant::fromDouble(22.0), StatusCode::Good, true,
                 0.0},
    };
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

Status MockDriver::connect(const ConnectionConfig& config) {
    // Behaviour comes from connection settings, so a test configures the mock
    // the way an operator configures a real driver - through the model.
    MockBehaviour behaviour;

    // Whether the configuration said anything at all about behaviour.
    //
    // Tracked as presence rather than by comparing each field against its
    // default: a field-by-field comparison has to be extended for every new
    // setting, and when it is not, a configuration that sets ONLY the new one
    // is silently discarded - which is exactly the bug the Connector's
    // integration suite caught here.
    bool configured = false;
    {
        const auto intSetting = [&](std::string_view key,
                                    std::int64_t fallback) -> Result<std::int64_t> {
            if (config.setting(key).has_value()) {
                configured = true;
            }
            return config.intSetting(key, fallback);
        };

        const auto failConnects = intSetting("mock.failConnects", 0);
        if (!failConnects) {
            return failConnects.status();
        }
        behaviour.failConnects = static_cast<int>(*failConnects);

        const auto latency = intSetting("mock.latencyMs", 0);
        if (!latency) {
            return latency.status();
        }
        behaviour.latency = std::chrono::milliseconds{*latency};

        const auto faultAfter = intSetting("mock.faultAfterTicks", 0);
        if (!faultAfter) {
            return faultAfter.status();
        }
        behaviour.faultAfterTicks = static_cast<int>(*faultAfter);

        const auto autoTick = intSetting("mock.autoTickMs", 0);
        if (!autoTick) {
            return autoTick.status();
        }
        behaviour.autoTick = std::chrono::milliseconds{*autoTick};

        if (const auto failWith = config.setting("mock.failOperations")) {
            const auto code = parseStatusCode(*failWith);
            if (!code) {
                return Status{StatusCode::BadConfigurationError,
                              "mock.failOperations is not a status code: " +
                                  std::string{*failWith}};
            }
            behaviour.failOperations = code;
            configured = true;
        }
    }

    int attempt = 0;
    {
        const std::lock_guard lock{impl_->mutex};
        // Settings only override behaviour when the configuration actually said
        // something, so a test that called setBehaviour() directly is not
        // silently reset by a connect.
        if (configured) {
            impl_->behaviour = behaviour;
        }
        attempt = ++impl_->connectAttempts;
    }

    setState(ConnectionState::Connecting);

    const auto latency = [this] {
        const std::lock_guard lock{impl_->mutex};
        return impl_->behaviour.latency;
    }();
    if (latency.count() > 0) {
        std::this_thread::sleep_for(latency);
    }

    const int failConnects = [this] {
        const std::lock_guard lock{impl_->mutex};
        return impl_->behaviour.failConnects;
    }();
    if (attempt <= failConnects) {
        const Status reason{StatusCode::BadConnectionRejected,
                            "mock: refusing connect attempt " + std::to_string(attempt) +
                                " of " + std::to_string(failConnects)};
        setState(ConnectionState::Faulted, reason);
        return reason;
    }

    if (config.endpoint.empty()) {
        const Status reason{StatusCode::BadConfigurationError,
                            "mock: no endpoint configured"};
        setState(ConnectionState::Faulted, reason);
        return reason;
    }

    setState(ConnectionState::Connected);
    return Status::ok();
}

Status MockDriver::disconnect() {
    {
        const std::lock_guard lock{impl_->mutex};
        impl_->subscribed.clear();
        impl_->callback = {};
        impl_->lastPublished.clear();
    }
    // Always succeeds, including from Faulted: this is the cleanup path, and a
    // driver that refuses to disconnect when broken leaks what it is broken on.
    setState(ConnectionState::Disconnected);
    return Status::ok();
}

// ---------------------------------------------------------------------------
// Operations
// ---------------------------------------------------------------------------

Result<BrowsePage> MockDriver::browse(const NodeRef& parent, const BrowseCursor& cursor) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (const auto forced =
            [this] {
                const std::lock_guard lock{impl_->mutex};
                return impl_->behaviour.failOperations;
            }();
        forced.has_value()) {
        return Status{*forced, "mock: browse failed by configuration"};
    }

    // The cursor is the index of the next entry to return. Opaque to the host,
    // which is the contract - it only ever passes back what it was given.
    std::size_t offset = 0;
    if (!cursor.empty()) {
        const char* begin = cursor.data();
        const char* end = begin + cursor.size();
        if (std::from_chars(begin, end, offset).ec != std::errc{}) {
            return Status{StatusCode::BadInvalidArgument,
                          "mock: malformed browse cursor '" + cursor + "'"};
        }
    }

    const std::string prefix = parentPrefix(parent);

    // Children one level below the prefix: everything matching, de-duplicated
    // on the next segment, so a folder appears once rather than per descendant.
    std::vector<BrowseEntry> all;
    std::vector<std::string> seenFolders;
    {
        const std::lock_guard lock{impl_->mutex};
        for (const auto& node : impl_->nodes) {
            if (!node.path.starts_with(prefix)) {
                continue;
            }
            const std::string_view rest{node.path.data() + prefix.size(),
                                        node.path.size() - prefix.size()};
            if (rest.empty()) {
                continue;
            }
            const auto slash = rest.find('/');
            if (slash == std::string_view::npos) {
                all.push_back(BrowseEntry{NodeRef{node.path, 0}, std::string{rest},
                                          node.value.type(), false, true, node.writable});
            } else {
                const std::string folder{rest.substr(0, slash)};
                if (std::ranges::find(seenFolders, folder) != seenFolders.end()) {
                    continue;
                }
                seenFolders.push_back(folder);
                all.push_back(BrowseEntry{NodeRef{prefix + folder, 0}, folder,
                                          DataType::Null, true, false, false});
            }
        }
    }

    std::ranges::sort(all, {}, [](const BrowseEntry& e) { return e.name; });

    if (offset > all.size()) {
        return Status{StatusCode::BadInvalidArgument, "mock: browse cursor past the end"};
    }

    BrowsePage page;
    const std::size_t count = std::min(kBrowsePageSize, all.size() - offset);
    page.entries.assign(all.begin() + static_cast<std::ptrdiff_t>(offset),
                        all.begin() + static_cast<std::ptrdiff_t>(offset + count));
    if (offset + count < all.size()) {
        page.nextCursor = std::to_string(offset + count);
    }
    return page;
}

Result<std::vector<VQT>> MockDriver::read(std::span<const NodeRef> nodes) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }

    const std::lock_guard lock{impl_->mutex};
    if (const auto failure = impl_->behaviour.failOperations) {
        return Status{*failure, "mock: read failed by configuration"};
    }

    // Exactly one VQT per node, in order. A node the endpoint does not have
    // gets a Bad quality rather than being omitted: a shifted result array
    // would put one tag's value on another tag, silently.
    std::vector<VQT> values;
    values.reserve(nodes.size());
    for (const auto& node : nodes) {
        const MockNode* found = impl_->findNode(node.address);
        if (found == nullptr) {
            values.push_back(VQT::bad(StatusCode::BadNodeIdUnknown));
            continue;
        }
        if (isBad(found->quality)) {
            values.push_back(VQT::bad(found->quality));
            continue;
        }
        values.push_back(
            VQT{found->value, found->quality, Timestamp::now(), Timestamp::now()});
    }
    return values;
}

Result<std::vector<Status>> MockDriver::write(std::span<const WriteRequest> requests) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }

    std::vector<Status> statuses;
    int ticksRequested = 0;

    {
        const std::lock_guard lock{impl_->mutex};
        if (const auto failure = impl_->behaviour.failOperations) {
            return Status{*failure, "mock: write failed by configuration"};
        }

        // One status per request. A partial failure is normal - a batch writing
        // four setpoints where one register is read-only must say which one - and
        // collapsing it into a single error loses exactly that.
        statuses.reserve(requests.size());
        for (const auto& request : requests) {
            if (request.node.address == kTickNode) {
                ++ticksRequested;
                statuses.emplace_back(StatusCode::Good);
                continue;
            }
            MockNode* found = impl_->findNode(request.node.address);
            if (found == nullptr) {
                statuses.emplace_back(StatusCode::BadNodeIdUnknown,
                                      "mock: no node at " + request.node.address);
                continue;
            }
            if (!found->writable) {
                statuses.emplace_back(StatusCode::BadNotWritable,
                                      "mock: " + found->path + " is read-only");
                continue;
            }
            if (request.value.isNull()) {
                statuses.emplace_back(StatusCode::BadTypeMismatch,
                                      "mock: cannot write a null value");
                continue;
            }
            // Type is enforced, because a real device does: writing a string to a
            // float register fails there too, and a mock that accepted it would let
            // a bug through to the first real driver.
            if (request.value.type() != found->value.type()) {
                statuses.emplace_back(
                    StatusCode::BadTypeMismatch,
                    "mock: " + found->path + " is " +
                        std::string{dataTypeName(found->value.type())} + ", not " +
                        std::string{dataTypeName(request.value.type())});
                continue;
            }
            found->value = request.value;
            statuses.emplace_back(StatusCode::Good);
        }
    }

    // Ticked after the lock is released, because tick() takes it and publishes
    // to the subscriber - and a subscriber handler routinely writes back.
    for (int i = 0; i < ticksRequested; ++i) {
        static_cast<void>(tick());
    }
    return statuses;
}

Status MockDriver::subscribe(std::span<const NodeRef> nodes,
                             const SubscribeOptions& options, DataCallback callback) {
    if (const auto ready = requireConnected(); !ready) {
        return ready;
    }
    if (!callback) {
        return Status{StatusCode::BadInvalidArgument, "mock: subscribe needs a callback"};
    }

    std::vector<NodeRef> accepted;
    {
        const std::lock_guard lock{impl_->mutex};
        if (const auto failure = impl_->behaviour.failOperations) {
            return Status{*failure, "mock: subscribe failed by configuration"};
        }
        for (const auto& node : nodes) {
            if (impl_->findNode(node.address) == nullptr) {
                return Status{StatusCode::BadNodeIdUnknown,
                              "mock: cannot subscribe to unknown node " + node.address};
            }
            accepted.push_back(node);
        }
        // Replaces any previous subscription, as the interface requires: a
        // driver that unioned old and new node sets would keep polling tags the
        // operator deleted.
        impl_->subscribed = std::move(accepted);
        impl_->options = options;
        impl_->callback = std::move(callback);
        impl_->lastPublished.clear();
    }

    if (options.reportInitialValue) {
        tick();
    }
    return Status::ok();
}

Status MockDriver::unsubscribeAll() {
    const std::lock_guard lock{impl_->mutex};
    impl_->subscribed.clear();
    impl_->callback = {};
    impl_->lastPublished.clear();
    return Status::ok();
}

// ---------------------------------------------------------------------------
// Test control
// ---------------------------------------------------------------------------

void MockDriver::setNodes(std::vector<MockNode> nodes) {
    const std::lock_guard lock{impl_->mutex};
    impl_->nodes = std::move(nodes);
}

void MockDriver::setBehaviour(MockBehaviour behaviour) {
    const std::lock_guard lock{impl_->mutex};
    impl_->behaviour = behaviour;
}

void MockDriver::setQuality(std::string_view path, StatusCode quality) {
    const std::lock_guard lock{impl_->mutex};
    if (MockNode* node = impl_->findNode(path); node != nullptr) {
        node->quality = quality;
    }
}

int MockDriver::connectAttempts() const noexcept {
    const std::lock_guard lock{impl_->mutex};
    return impl_->connectAttempts;
}

std::size_t MockDriver::tick() {
    std::vector<NodeRef> changedNodes;
    std::vector<VQT> changedValues;
    DataCallback callback;
    bool shouldFault = false;

    {
        const std::lock_guard lock{impl_->mutex};
        ++impl_->ticks;
        if (impl_->behaviour.faultAfterTicks > 0 &&
            impl_->ticks > impl_->behaviour.faultAfterTicks) {
            shouldFault = true;
        }

        // Apply every increment, whether or not anyone is subscribed: a polled
        // tag must move too.
        for (auto& node : impl_->nodes) {
            if (node.increment == 0.0) {
                continue;
            }
            if (const auto current = node.value.numericValue()) {
                const double next = *current + node.increment;
                switch (node.value.type()) {
                    case DataType::Double: node.value = Variant::fromDouble(next); break;
                    case DataType::Float:
                        node.value = Variant::fromFloat(static_cast<float>(next));
                        break;
                    case DataType::UInt32:
                        node.value =
                            Variant::fromUInt32(static_cast<std::uint32_t>(next));
                        break;
                    case DataType::Int32:
                        node.value = Variant::fromInt32(static_cast<std::int32_t>(next));
                        break;
                    default:
                        // A non-numeric or unhandled type simply holds still.
                        break;
                }
            }
        }

        if (!shouldFault && impl_->callback) {
            for (const auto& ref : impl_->subscribed) {
                const MockNode* node = impl_->findNode(ref.address);
                if (node == nullptr) {
                    continue;
                }
                const VQT sample = isBad(node->quality)
                                       ? VQT::bad(node->quality)
                                       : VQT{node->value, node->quality, Timestamp::now(),
                                             Timestamp::now()};

                // Exception reporting: suppress a change inside the deadband,
                // which is what a real subscription does and what makes the
                // Connector's archive affordable.
                const auto previous = impl_->lastPublished.find(ref.address);
                if (previous != impl_->lastPublished.end() &&
                    impl_->options.deadbandAbsolute > 0.0 &&
                    !sample.value.exceedsDeadband(previous->second,
                                                  Variant::DeadbandMode::Absolute,
                                                  impl_->options.deadbandAbsolute)) {
                    continue;
                }
                impl_->lastPublished[ref.address] = sample.value;
                changedNodes.push_back(ref);
                changedValues.push_back(sample);
            }
            callback = impl_->callback;
        }
    }

    if (shouldFault) {
        setState(ConnectionState::Faulted,
                 Status{StatusCode::BadNoCommunication,
                        "mock: faulted by configuration after " +
                            std::to_string(impl_->behaviour.faultAfterTicks) + " ticks"});
        return 0;
    }

    // Delivered outside the lock: the host's handler routinely calls back into
    // the driver, and holding the lock across it would deadlock the first time
    // a Connector reacted to a value by writing one.
    if (callback && !changedValues.empty()) {
        callback(changedNodes, changedValues);
    }
    return changedValues.size();
}

Status MockDriver::service(std::chrono::milliseconds /*budget*/) {
    // What an asynchronous driver does with the datasource thread, in
    // miniature: check whether there is work, do it, deliver from here.
    // open62541 calls UA_Client_run_iterate in exactly this spot.
    std::chrono::milliseconds interval{0};
    {
        const std::lock_guard lock{impl_->mutex};
        interval = impl_->behaviour.autoTick;
        if (interval.count() <= 0) {
            return Status::ok();
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - impl_->lastAutoTick < interval) {
            return Status::ok();
        }
        impl_->lastAutoTick = now;
    }
    // Ticked outside the lock: tick() takes it, and publishes to a subscriber
    // whose handler routinely writes back.
    static_cast<void>(tick());
    return Status::ok();
}

}  // namespace otgate::drivers
