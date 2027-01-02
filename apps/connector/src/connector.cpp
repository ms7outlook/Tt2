#include "otgate/connector/connector.hpp"

#include <filesystem>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "otgate/common/log.hpp"
#include "otgate/common/version.hpp"
#include "otgate/wire/codec_values.hpp"
#include "otgate/wire/messages.hpp"

namespace otgate::connector {
namespace {

using driver::ConnectionConfig;
using driver::ConnectionState;
using driver::IDriver;
using driver::NodeRef;
using driver::SubscribeOptions;

/// Property keys. Named constants rather than literals at the use site, because
/// the same key is written by the Core, the UI and discovery and read here -
/// four places that have to agree, and a typo in any one of them produces a
/// datasource that silently does nothing.
constexpr std::string_view kPropDriver = "driver";
constexpr std::string_view kPropEndpoint = "endpoint";
constexpr std::string_view kPropAddress = "address";
constexpr std::string_view kPropPollInterval = "pollIntervalMs";
constexpr std::string_view kPropDeadband = "deadbandAbsolute";
constexpr std::string_view kPropEnabled = "enabled";

/// Settings the Core puts on a Datasource that are passed straight through to
/// the driver, by prefix. Anything the Connector does not understand is the
/// driver's business, which is what lets a new driver gain a setting without
/// the Connector being taught about it.
constexpr std::string_view kDriverSettingPrefix = "driver.";

/// One value as it leaves a worker. Keyed by ObjectId, not by address: the
/// protocol is gone by this point, which is what makes everything above here
/// protocol-agnostic.
struct Produced {
    ObjectId objectId;
    VQT value;
};

/// One northbound write, resolved to a driver address by the worker.
struct PendingWrite {
    ObjectId objectId;
    Variant value;
};

/// One Datasource: one driver instance, one thread.
///
/// The thread is the SPI's threading contract made real. Every IDriver call and
/// every DataCallback happens on it, so a driver needs no internal locking -
/// the single biggest reason a new driver is a couple of days rather than a
/// week of race-hunting.
class DatasourceWorker {
public:
    using Sink = std::function<void(std::span<const Produced>)>;

    DatasourceWorker(Object object, std::unique_ptr<IDriver> instance, Sink sink,
                     std::chrono::milliseconds defaultPoll,
                     std::filesystem::path credentialsFile)
        : object_(std::move(object)),
          driver_(std::move(instance)),
          sink_(std::move(sink)),
          defaultPoll_(defaultPoll),
          credentialsFile_(std::move(credentialsFile)) {}

    ~DatasourceWorker() { stop(); }

    DatasourceWorker(const DatasourceWorker&) = delete;
    DatasourceWorker& operator=(const DatasourceWorker&) = delete;
    DatasourceWorker(DatasourceWorker&&) = delete;
    DatasourceWorker& operator=(DatasourceWorker&&) = delete;

    void setItems(std::vector<Object> items) {
        const std::lock_guard lock{mutex_};
        pendingItems_ = std::move(items);
        itemsChanged_ = true;
        wake_.notify_all();
    }

    void start() {
        if (thread_.joinable()) {
            return;
        }
        running_.store(true);
        thread_ = std::thread{[this] { run(); }};
    }

    void stop() {
        running_.store(false);
        {
            const std::lock_guard lock{mutex_};
            wake_.notify_all();
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] ConnectionState state() const {
        // Safe from any thread: the SPI requires state() to read an atomic, and
        // this is the one place that relies on that being true.
        return driver_->state();
    }

    [[nodiscard]] ObjectId id() const { return object_.id; }

    [[nodiscard]] std::size_t itemCount() const {
        const std::lock_guard lock{mutex_};
        return addressOf_.size();
    }

    /// Write from another thread. Queued onto the worker thread and waited for,
    /// because a driver may only be touched from its own thread AND a
    /// northbound write has to return a real per-item status synchronously -
    /// SAP needs to know whether the setpoint landed, not that it was accepted
    /// for later delivery.
    [[nodiscard]] std::vector<Status> write(const std::vector<PendingWrite>& items,
                                            std::chrono::milliseconds timeout) {
        auto job = std::make_shared<WriteJob>();
        job->items = items;
        {
            std::unique_lock lock{mutex_};
            if (!running_.load()) {
                return std::vector<Status>(
                    items.size(),
                    Status{StatusCode::BadNotConnected, "datasource is not running"});
            }
            writeJobs_.push_back(job);
            wake_.notify_all();

            if (!job->finished.wait_for(lock, timeout, [&job] { return job->done; })) {
                // Timed out. The job is left in the queue deliberately: it
                // holds a shared_ptr, so the worker completing it later is safe
                // rather than a write into a destroyed frame.
                return std::vector<Status>(
                    items.size(),
                    Status{StatusCode::BadTimeout, "the datasource did not respond"});
            }
            return job->statuses;
        }
    }

private:
    struct WriteJob {
        std::vector<PendingWrite> items;
        std::vector<Status> statuses;
        std::condition_variable finished;
        bool done{false};
    };

    void run();
    void applyItems();
    void serviceWrites();
    void publish(std::span<const NodeRef> nodes, std::span<const VQT> values);

    [[nodiscard]] ConnectionConfig connectionConfig() const;

    Object object_;
    std::unique_ptr<IDriver> driver_;
    Sink sink_;
    std::chrono::milliseconds defaultPoll_;
    std::filesystem::path credentialsFile_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::atomic<bool> running_{false};
    std::thread thread_;

    std::vector<Object> pendingItems_;
    bool itemsChanged_{false};

    /// ObjectId <-> driver address, both ways: values arrive by address and
    /// have to become ObjectIds; writes arrive by ObjectId and have to become
    /// addresses.
    std::unordered_map<ObjectId, std::string> addressOf_;
    std::map<std::string, ObjectId, std::less<>> idOf_;
    std::vector<NodeRef> pollNodes_;
    bool subscribed_{false};

    std::deque<std::shared_ptr<WriteJob>> writeJobs_;
};

ConnectionConfig DatasourceWorker::connectionConfig() const {
    ConnectionConfig config;
    config.endpoint = object_.stringProperty(std::string{kPropEndpoint}).value_or("");

    // The Connector's credentials file, if one was configured. Added FIRST so
    // a `driver.credentialsFile` property on the datasource overrides it - an
    // engineer with two plants on one Connector needs that, and a driver reads
    // the last value for a key.
    //
    // This is what keeps secrets out of the model: the datasource carries only
    // `driver.credentialRef`, a name, and the file it names lives on this
    // machine. Nothing here reads the file; the driver does, locally.
    if (!credentialsFile_.empty()) {
        config.settings.emplace_back("credentialsFile", credentialsFile_.string());
    }

    // Every driver.* property is handed through with the prefix stripped. The
    // Connector deliberately does not interpret them: a driver gaining a
    // setting must not require a Connector change, or the SPI freeze would not
    // actually free driver work from Core work.
    for (const auto& [key, value] : object_.properties) {
        if (key.starts_with(kDriverSettingPrefix)) {
            config.settings.emplace_back(key.substr(kDriverSettingPrefix.size()),
                                         value.toString());
        }
    }
    return config;
}

void DatasourceWorker::applyItems() {
    std::vector<Object> items;
    {
        const std::lock_guard lock{mutex_};
        if (!itemsChanged_) {
            return;
        }
        items = std::move(pendingItems_);
        pendingItems_.clear();
        itemsChanged_ = false;
    }

    std::unordered_map<ObjectId, std::string> addressOf;
    std::map<std::string, ObjectId, std::less<>> idOf;
    std::vector<NodeRef> nodes;

    for (const auto& item : items) {
        if (!item.boolProperty(std::string{kPropEnabled}).value_or(true)) {
            continue;
        }
        const auto address = item.stringProperty(std::string{kPropAddress});
        if (!address || address->empty()) {
            continue;  // refused at config time; skipped here defensively
        }
        addressOf.emplace(item.id, *address);
        idOf.emplace(*address, item.id);
        nodes.push_back(NodeRef{*address, 0});
    }

    {
        const std::lock_guard lock{mutex_};
        addressOf_ = std::move(addressOf);
        idOf_ = std::move(idOf);
        pollNodes_ = nodes;
    }

    if (driver_->state() != ConnectionState::Connected) {
        return;
    }

    const auto caps = driver_->info().capabilities;
    if (caps.subscribe) {
        SubscribeOptions options;
        options.publishingInterval =
            std::chrono::milliseconds{object_.intProperty(std::string{kPropPollInterval})
                                          .value_or(defaultPoll_.count())};
        options.deadbandAbsolute =
            object_.doubleProperty(std::string{kPropDeadband}).value_or(0.0);
        options.reportInitialValue = true;

        // Resubscribing replaces the previous node set, which the driver
        // contract requires - so a removed SourceItem genuinely stops being
        // published rather than lingering.
        const auto status = driver_->subscribe(
            nodes, options,
            [this](std::span<const NodeRef> changed, std::span<const VQT> values) {
                publish(changed, values);
            });
        subscribed_ = static_cast<bool>(status);
        if (!status) {
            ::otgate::log::get("connector")
                ->warn("datasource {}: subscribe failed ({}); falling back to polling",
                       object_.path.toString(), status.toString());
        }
    }
}

void DatasourceWorker::publish(std::span<const NodeRef> nodes,
                               std::span<const VQT> values) {
    std::vector<Produced> produced;
    produced.reserve(values.size());
    {
        const std::lock_guard lock{mutex_};
        for (std::size_t i = 0; i < values.size() && i < nodes.size(); ++i) {
            const auto it = idOf_.find(nodes[i].address);
            if (it == idOf_.end()) {
                // A value for an address nobody configured. Dropped rather than
                // invented an id for: an archived sample under a made-up id is
                // unattributable forever.
                continue;
            }
            produced.push_back(Produced{it->second, values[i]});
        }
    }
    if (!produced.empty() && sink_) {
        sink_(produced);
    }
}

void DatasourceWorker::serviceWrites() {
    for (;;) {
        std::shared_ptr<WriteJob> job;
        {
            const std::lock_guard lock{mutex_};
            if (writeJobs_.empty()) {
                return;
            }
            job = writeJobs_.front();
            writeJobs_.pop_front();
        }

        std::vector<driver::WriteRequest> requests;
        std::vector<std::size_t> slots;
        std::vector<Status> statuses(
            job->items.size(),
            Status{StatusCode::BadNodeIdUnknown, "no source item with that id"});
        {
            const std::lock_guard lock{mutex_};
            for (std::size_t i = 0; i < job->items.size(); ++i) {
                const auto it = addressOf_.find(job->items[i].objectId);
                if (it == addressOf_.end()) {
                    continue;
                }
                requests.push_back(
                    driver::WriteRequest{NodeRef{it->second, 0}, job->items[i].value});
                slots.push_back(i);
            }
        }

        if (!requests.empty()) {
            auto result = driver_->write(requests);
            if (!result) {
                // A whole-call failure applies to every item in it; the caller
                // still needs one status per request to report back.
                for (const std::size_t slot : slots) {
                    statuses[slot] = result.status();
                }
            } else {
                for (std::size_t i = 0; i < slots.size() && i < result->size(); ++i) {
                    statuses[slots[i]] = (*result)[i];
                }
            }
        }

        {
            const std::lock_guard lock{mutex_};
            job->statuses = std::move(statuses);
            job->done = true;
        }
        job->finished.notify_all();
    }
}

void DatasourceWorker::run() {
    auto log = ::otgate::log::get("connector");
    const auto caps = driver_->info().capabilities;
    auto backoff = std::chrono::milliseconds{500};
    constexpr auto kMaxBackoff = std::chrono::seconds{30};

    while (running_.load()) {
        if (driver_->state() != ConnectionState::Connected) {
            const auto status = driver_->connect(connectionConfig());
            if (!status) {
                log->warn("datasource {}: connect failed: {}", object_.path.toString(),
                          status.toString());
                // Backs off rather than hammering a device that is down. A PLC
                // being rebooted does not benefit from a connect attempt every
                // 50 ms, and some of them refuse further connections after
                // enough rejected ones.
                std::unique_lock lock{mutex_};
                wake_.wait_for(lock, backoff, [this] { return !running_.load(); });
                backoff = std::min(
                    std::chrono::duration_cast<std::chrono::milliseconds>(kMaxBackoff),
                    backoff * 2);
                continue;
            }
            log->info("datasource {}: connected via driver '{}'", object_.path.toString(),
                      driver_->info().id);
            backoff = std::chrono::milliseconds{500};
            subscribed_ = false;
            {
                const std::lock_guard lock{mutex_};
                itemsChanged_ = !addressOf_.empty() || !pendingItems_.empty();
                if (pendingItems_.empty() && !addressOf_.empty()) {
                    // Re-apply the same item set after a reconnect: the driver
                    // instance lost its subscription with the connection.
                    pendingItems_.clear();
                }
            }
        }

        applyItems();
        serviceWrites();

        // The driver gets the thread. A driver with an asynchronous protocol
        // library pumps it here and delivers its callbacks from inside this
        // call; a synchronous one returns at once. Called before the poll, so a
        // subscription established inside it is live for this iteration.
        if (const auto serviced = driver_->service(std::chrono::milliseconds{50});
            !serviced) {
            log->debug("datasource {}: service: {}", object_.path.toString(),
                       serviced.toString());
        }

        std::vector<NodeRef> nodes;
        {
            const std::lock_guard lock{mutex_};
            nodes = pollNodes_;
        }

        const auto interval =
            std::chrono::milliseconds{object_.intProperty(std::string{kPropPollInterval})
                                          .value_or(defaultPoll_.count())};

        // Polled only where the driver cannot be subscribed to, or where the
        // subscription was refused. A driver that declares subscribe and got
        // one must not also be polled: that would double every sample in the
        // archive.
        if (!subscribed_ && caps.poll && !nodes.empty()) {
            auto values = driver_->read(nodes);
            if (values) {
                publish(nodes, *values);
            } else if (isBad(values.code())) {
                log->debug("datasource {}: poll failed: {}", object_.path.toString(),
                           values.status().toString());
            }
        }

        // How long to sleep. A subscribed driver is an asynchronous one, and
        // its service() is what moves its data, so the loop period becomes the
        // service period rather than the poll interval - a driver subscribed at
        // a 5-second publishing interval still needs its event loop pumped far
        // more often than every 5 seconds, or its own protocol timers expire.
        constexpr auto kServicePeriod = std::chrono::milliseconds{50};
        const auto period = subscribed_ ? std::min(interval, kServicePeriod) : interval;

        std::unique_lock lock{mutex_};
        wake_.wait_for(lock, period, [this] {
            return !running_.load() || itemsChanged_ || !writeJobs_.empty();
        });
    }

    static_cast<void>(driver_->unsubscribeAll());
    static_cast<void>(driver_->disconnect());
}

}  // namespace

// ---------------------------------------------------------------------------
// ConnectorService
// ---------------------------------------------------------------------------

struct ConnectorService::Impl {
    Impl(wire::IoContext& ioContext, ConnectorConfig cfg)
        : io(ioContext), config(std::move(cfg)), spool(config.spool) {}

    wire::IoContext& io;
    ConnectorConfig config;
    driver::DriverRegistry registry;
    wire::Spool spool;
    std::unique_ptr<wire::Session> session;

    mutable std::mutex mutex;
    std::map<ObjectId, std::unique_ptr<DatasourceWorker>> workers;

    /// Values from the workers, waiting to be batched. Bounded: the spool is
    /// the thing designed to absorb an outage, and letting this grow instead
    /// would move the outage into memory where there is no crash safety.
    std::deque<Produced> inbox;
    std::chrono::steady_clock::time_point lastFlush{std::chrono::steady_clock::now()};
    std::uint64_t configVersion{0};

    /// Which Datasource owns each SourceItem.
    ///
    /// Built from the configuration rather than discovered by asking every
    /// worker whether it recognises an id. Asking would be O(datasources) per
    /// write and - worse - would rely on every driver correctly refusing an
    /// address it does not own, which is one bug away from a setpoint landing
    /// on the wrong device.
    std::unordered_map<ObjectId, ObjectId> ownerOfItem;

    mutable std::mutex statsMutex;
    ConnectorStats stats;

    [[nodiscard]] static std::shared_ptr<spdlog::logger> log() {
        return ::otgate::log::get("connector");
    }

    [[nodiscard]] std::size_t inboxLimit() const {
        // Four batches' worth. Enough that a slow pump does not drop values,
        // small enough that a Core outage pushes data into the spool - which is
        // crash-safe - rather than piling up here, which is not.
        return config.batchMaxSamples * 4;
    }

    void receive(std::span<const Produced> produced) {
        std::size_t dropped = 0;
        {
            const std::lock_guard lock{mutex};
            for (const auto& item : produced) {
                if (inbox.size() >= inboxLimit()) {
                    ++dropped;
                    continue;
                }
                inbox.push_back(item);
            }
        }
        const std::lock_guard lock{statsMutex};
        stats.valuesReceived += produced.size() - dropped;
        stats.valuesDropped += dropped;
    }

    [[nodiscard]] wire::ConfigAck applyConfig(const wire::ApplyConfig& incoming);
    void drainInbox();
    void forward();
    [[nodiscard]] wire::WriteResponseMessage handleWrite(
        const wire::WriteRequestMessage& request);
    [[nodiscard]] static wire::BrowseResponseMessage handleBrowse(
        const wire::BrowseRequestMessage& request);
};

wire::ConfigAck ConnectorService::Impl::applyConfig(const wire::ApplyConfig& incoming) {
    wire::ConfigAck ack;
    ack.configVersion = incoming.configVersion;

    // Group by kind first. Datasources have to exist before their SourceItems
    // can be attached, and the Core does not promise an order.
    std::map<ObjectId, Object> datasources;
    std::map<ObjectId, std::vector<Object>> itemsByParent;
    for (const auto& object : incoming.objects) {
        switch (object.kind) {
            case ObjectKind::Datasource: datasources.emplace(object.id, object); break;
            case ObjectKind::SourceItem:
                itemsByParent[object.parent].push_back(object);
                break;
            default:
                // Folders and holders are the Core's business; a Connector only
                // needs the two kinds that map to a device.
                break;
        }
    }

    const std::lock_guard lock{mutex};

    // An authoritative push is the complete configuration, so anything not in
    // it is gone. That is what makes a full push self-correcting: a Connector
    // that missed an update converges on the next one rather than applying a
    // delta to the wrong base.
    if (incoming.authoritative) {
        for (auto it = workers.begin(); it != workers.end();) {
            if (!datasources.contains(it->first)) {
                log()->info("datasource {} removed by configuration",
                            it->first.toString());
                it->second->stop();
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
    }

    for (const auto& [id, object] : datasources) {
        const auto driverId = object.stringProperty(std::string{kPropDriver});
        if (!driverId || driverId->empty()) {
            ack.rejected.emplace_back(
                id, Status{StatusCode::BadConfigurationError,
                           object.path.toString() + ": no driver property"});
            continue;
        }
        if (!object.boolProperty(std::string{kPropEnabled}).value_or(true)) {
            if (const auto existing = workers.find(id); existing != workers.end()) {
                existing->second->stop();
                workers.erase(existing);
            }
            continue;
        }

        auto existing = workers.find(id);
        if (existing != workers.end()) {
            // Already running. Only its items are refreshed; tearing the driver
            // down and rebuilding it for an unchanged connection would drop
            // every subscription on the device for no reason.
            existing->second->setItems(itemsByParent[id]);
            continue;
        }

        auto instance = registry.create(*driverId);
        if (!instance) {
            // Named, not just counted: a Connector that refuses one datasource
            // out of forty and reports only "failed" leaves an operator with
            // nothing to act on.
            ack.rejected.emplace_back(
                id, Status{instance.code(), object.path.toString() + ": driver '" +
                                                *driverId + "' " +
                                                std::string{instance.status().detail()}});
            continue;
        }

        auto worker = std::make_unique<DatasourceWorker>(
            object, std::move(*instance),
            [this](std::span<const Produced> produced) { receive(produced); },
            config.defaultPollInterval, config.credentialsFile);
        worker->setItems(itemsByParent[id]);
        worker->start();
        workers.emplace(id, std::move(worker));
        log()->info("datasource {} started with driver '{}' and {} items",
                    object.path.toString(), *driverId, itemsByParent[id].size());
    }

    // Rebuilt from scratch on an authoritative push, so a SourceItem moved
    // between datasources does not keep its old owner.
    if (incoming.authoritative) {
        ownerOfItem.clear();
    }
    for (const auto& [parent, items] : itemsByParent) {
        if (!workers.contains(parent)) {
            continue;
        }
        for (const auto& item : items) {
            ownerOfItem[item.id] = parent;
        }
    }

    configVersion = incoming.configVersion;
    if (!ack.rejected.empty()) {
        ack.status =
            Status{StatusCode::BadConfigurationError,
                   std::to_string(ack.rejected.size()) + " of " +
                       std::to_string(datasources.size()) + " datasources were refused"};
    }

    {
        const std::lock_guard statsLock{statsMutex};
        ++stats.configsApplied;
        stats.configVersion = incoming.configVersion;
    }
    return ack;
}

void ConnectorService::Impl::drainInbox() {
    std::vector<Produced> taken;
    bool flushNow = false;
    {
        const std::lock_guard lock{mutex};
        if (inbox.empty()) {
            return;
        }
        const auto age = std::chrono::steady_clock::now() - lastFlush;
        // Bounded by size AND by time. Size alone starves a slow datasource,
        // whose values would sit here until enough accumulated - which on a tag
        // that changes twice an hour is hours of latency on a value an operator
        // is watching.
        flushNow = inbox.size() >= config.batchMaxSamples || age >= config.batchLinger;
        if (!flushNow) {
            return;
        }

        const std::size_t count = std::min(inbox.size(), config.batchMaxSamples);
        taken.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            taken.push_back(inbox.front());
            inbox.pop_front();
        }
        lastFlush = std::chrono::steady_clock::now();
    }

    wire::ValueBatchMessage batch;
    batch.sequence = spool.nextSequence();
    batch.samples.reserve(taken.size());
    for (const auto& item : taken) {
        batch.samples.push_back(wire::BatchSample{item.objectId, item.value});
    }

    if (const auto status = spool.append(batch); !status) {
        // The spool refused all-or-nothing, so these values are lost and that
        // is reported rather than hidden. A counter an operator can alarm on is
        // the whole reason the spool refuses instead of purging.
        const std::lock_guard lock{statsMutex};
        stats.valuesDropped += taken.size();
        log()->error("spool refused {} samples: {}", taken.size(), status.toString());
        return;
    }

    const std::lock_guard lock{statsMutex};
    stats.valuesSpooled += taken.size();
}

void ConnectorService::Impl::forward() {
    if (!session || session->state() != wire::SessionState::Established) {
        return;
    }

    // One batch per pump. Sending the whole backlog in one turn would starve
    // the read side, so the acks that release the spool would never be
    // processed - a backfill that cannot complete.
    auto pending = spool.peek(1);
    if (!pending || pending->empty()) {
        return;
    }

    for (const auto& batch : *pending) {
        if (batch.samples.size() > session->maxBatchSamples()) {
            log()->warn("batch {} has {} samples, over the core's limit of {}",
                        batch.sequence, batch.samples.size(), session->maxBatchSamples());
            continue;
        }
        if (const auto status = session->sendValueBatch(batch, true); !status) {
            log()->debug("value batch {} not sent: {}", batch.sequence,
                         status.toString());
            return;
        }
        const std::lock_guard lock{statsMutex};
        ++stats.batchesSent;
    }
}

wire::WriteResponseMessage ConnectorService::Impl::handleWrite(
    const wire::WriteRequestMessage& request) {
    wire::WriteResponseMessage response;
    response.requestId = request.requestId;
    response.statuses.assign(
        request.items.size(),
        Status{StatusCode::BadNodeIdUnknown, "no datasource owns that source item"});

    // Grouped by owning datasource: each driver may only be touched from its
    // own thread, and a batch of setpoints to one device should be one driver
    // call rather than one per item.
    std::map<ObjectId, std::vector<std::pair<std::size_t, PendingWrite>>> byDatasource;
    {
        const std::lock_guard lock{mutex};
        for (std::size_t i = 0; i < request.items.size(); ++i) {
            const auto owner = ownerOfItem.find(request.items[i].objectId);
            if (owner == ownerOfItem.end()) {
                continue;  // stays BadNodeIdUnknown
            }
            byDatasource[owner->second].emplace_back(
                i, PendingWrite{request.items[i].objectId, request.items[i].value});
        }
    }

    for (auto& [datasourceId, items] : byDatasource) {
        DatasourceWorker* worker = nullptr;
        {
            const std::lock_guard lock{mutex};
            const auto it = workers.find(datasourceId);
            if (it == workers.end()) {
                continue;
            }
            worker = it->second.get();
        }

        std::vector<PendingWrite> writes;
        writes.reserve(items.size());
        for (const auto& [slot, write] : items) {
            static_cast<void>(slot);
            writes.push_back(write);
        }

        // Bounded wait, so one unresponsive device cannot hold the session
        // thread - and therefore every other datasource's traffic - forever.
        const auto statuses = worker->write(writes, std::chrono::seconds{10});
        for (std::size_t i = 0; i < items.size() && i < statuses.size(); ++i) {
            response.statuses[items[i].first] = statuses[i];
        }
    }

    const std::lock_guard lock{statsMutex};
    for (const auto& status : response.statuses) {
        if (status) {
            ++stats.writesHandled;
        } else {
            ++stats.writesFailed;
        }
    }
    return response;
}

wire::BrowseResponseMessage ConnectorService::Impl::handleBrowse(
    const wire::BrowseRequestMessage& request) {
    wire::BrowseResponseMessage response;
    response.requestId = request.requestId;
    response.status =
        Status{StatusCode::BadNotFound,
               "no datasource " + request.datasourceId.toString() + " on this connector"};
    // Browse is answered in task 9, where discovery needs it; refused clearly
    // until then rather than returning an empty page, which a caller would read
    // as "this device has no tags".
    return response;
}

// ---------------------------------------------------------------------------

ConnectorService::ConnectorService(wire::IoContext& io, ConnectorConfig config)
    : impl_(std::make_shared<Impl>(io, std::move(config))) {}

ConnectorService::~ConnectorService() {
    stop();
    // After the owner has joined the io threads: releasing the session now
    // cannot race a handler. See stop() for why it is not released there.
    impl_->session.reset();
}

Status ConnectorService::start() {
    if (impl_->config.connectorId.empty()) {
        return Status{StatusCode::BadConfigurationError,
                      "a connector needs a stable connector id"};
    }

    if (!impl_->config.driverDirectory.empty()) {
        const auto loaded = impl_->registry.loadDirectory(impl_->config.driverDirectory);
        if (!loaded) {
            // Not fatal: a Connector with no drivers still connects and reports
            // what it has, which is how an operator finds out the directory is
            // wrong. Failing to start would leave them with a dead service and
            // no diagnostics.
            impl_->log()->warn("no driver modules loaded from {}: {}",
                               impl_->config.driverDirectory.string(),
                               loaded.status().toString());
        } else {
            impl_->log()->info("loaded {} driver modules from {}", *loaded,
                               impl_->config.driverDirectory.string());
        }
    }

    if (const auto opened = impl_->spool.open(); !opened) {
        return opened;
    }

    wire::SessionConfig sessionConfig;
    sessionConfig.role = wire::SessionRole::Producer;
    sessionConfig.host = impl_->config.listenHost;
    sessionConfig.port = impl_->config.listenPort;
    sessionConfig.connectorId = impl_->config.connectorId;
    sessionConfig.connectorName = impl_->config.connectorName;
    sessionConfig.hostname = impl_->config.hostname;
    for (const auto& module : impl_->registry.drivers()) {
        sessionConfig.drivers.push_back(module.id);
    }
    sessionConfig.spooledSamples = [impl = impl_.get()]() -> std::uint64_t {
        const auto spool = impl->spool.stats();
        // Batches on disk, not samples: the spool does not decode a disk record
        // to count its samples, and reading every segment to answer a field in
        // Hello would make a reconnect proportional to the backlog.
        return spool.memorySamples + spool.diskBatches;
    };

    // WEAK, not shared.
    //
    // Impl owns the Session, and the Session owns these handlers. A handler
    // that captured impl_ by value would close the loop - Impl -> Session ->
    // handler -> Impl - and nothing would ever be freed. ASan caught it as a
    // leak of the whole Connector state per instance, which in a process that
    // reconfigures Connectors is unbounded growth with no symptom until the
    // machine runs out of memory.
    //
    // Weak is also the right semantics on its own terms: a handler that fires
    // while the service is being torn down has nothing to do, and should find
    // that out rather than resurrect it.
    const std::weak_ptr<Impl> weak = impl_;

    wire::SessionHandlers handlers;
    handlers.onStateChanged = [weak](wire::SessionState state, const Status& reason) {
        if (const auto impl = weak.lock()) {
            impl->log()->info("core session: {}{}", wire::sessionStateName(state),
                              reason ? std::string{} : " (" + reason.toString() + ")");
        }
    };
    handlers.onWelcome = [weak](const wire::Welcome& welcome) {
        if (const auto impl = weak.lock()) {
            impl->log()->info("core {} accepted the session; codec {}, max batch {}",
                              welcome.coreVersion, wire::bodyCodecName(welcome.codec),
                              welcome.maxBatchSamples);
        }
    };
    handlers.onApplyConfig = [weak](const wire::ApplyConfig& config) {
        const auto impl = weak.lock();
        if (!impl) {
            wire::ConfigAck ack;
            ack.configVersion = config.configVersion;
            ack.status = Status{StatusCode::BadShutdown, "connector is shutting down"};
            return ack;
        }
        return impl->applyConfig(config);
    };
    handlers.onValueBatchAck = [weak](const wire::ValueBatchAck& ack) {
        const auto impl = weak.lock();
        if (!impl) {
            return;
        }
        if (!ack.status) {
            // The Core could not make it durable, so the spool keeps it. This
            // is the branch that turns a Core-side database outage into a delay
            // instead of a gap.
            impl->log()->warn("core refused batch through {}: {}", ack.throughSequence,
                              ack.status.toString());
            return;
        }
        if (const auto released = impl->spool.acknowledge(ack.throughSequence);
            !released) {
            impl->log()->error("spool refused the acknowledgement through {}: {}",
                               ack.throughSequence, released.toString());
        }
    };
    handlers.onWriteRequest = [weak](const wire::WriteRequestMessage& request) {
        const auto impl = weak.lock();
        if (!impl) {
            wire::WriteResponseMessage response;
            response.requestId = request.requestId;
            response.statuses.assign(
                request.items.size(),
                Status{StatusCode::BadShutdown, "connector is shutting down"});
            return response;
        }
        return impl->handleWrite(request);
    };
    handlers.onBrowseRequest = [weak](const wire::BrowseRequestMessage& request) {
        const auto impl = weak.lock();
        if (!impl) {
            wire::BrowseResponseMessage response;
            response.requestId = request.requestId;
            response.status =
                Status{StatusCode::BadShutdown, "connector is shutting down"};
            return response;
        }
        return impl->handleBrowse(request);
    };
    handlers.onBye = [weak](const wire::Bye& bye, bool peerInitiated) {
        if (const auto impl = weak.lock()) {
            impl->log()->info("core said goodbye ({}): {}",
                              peerInitiated ? "peer" : "local", bye.reason.toString());
        }
    };

    impl_->session =
        std::make_unique<wire::Session>(impl_->io, sessionConfig, std::move(handlers));
    if (const auto started = impl_->session->start(); !started) {
        return started;
    }

    impl_->log()->info("connector '{}' listening on {}:{}", impl_->config.connectorId,
                       impl_->config.listenHost, impl_->session->boundPort());
    return Status::ok();
}

void ConnectorService::stop() {
    std::map<ObjectId, std::unique_ptr<DatasourceWorker>> workers;
    {
        const std::lock_guard lock{impl_->mutex};
        workers = std::move(impl_->workers);
        impl_->workers.clear();
    }
    // Stopped outside the lock: a worker's final disconnect can publish, and
    // publishing takes the same lock.
    for (auto& [id, worker] : workers) {
        static_cast<void>(id);
        worker->stop();
    }

    if (impl_->session) {
        impl_->session->stop(Status{StatusCode::BadShutdown, "connector shutting down"});
        // Stopped, NOT destroyed. The Session owns the handlers and whatever
        // they captured, so it does have to go - but not here: an io thread may
        // be inside a handler touching its socket right now, and an Asio socket
        // is not thread-safe. TSan caught that race on exactly this line,
        // against an is_open() inside async_accept on the io thread.
        //
        // So the caller stops the io_context and joins its threads, and the
        // session is released in ~ConnectorService, by which point nothing can
        // be inside a handler. wire::Session also posts its own teardown onto
        // the io_context, so this is safe either way - but ordering it properly
        // here means that safety net is not what holds shutdown together.
    }

    // Everything still in memory goes to disk, so a planned restart resumes
    // with nothing lost rather than relying on the Core to notice a gap.
    if (const auto flushed = impl_->spool.flush(); !flushed) {
        impl_->log()->warn("spool flush on shutdown: {}", flushed.toString());
    }
}

void ConnectorService::pump() {
    impl_->drainInbox();
    impl_->forward();
}

ConnectorStats ConnectorService::stats() const {
    ConnectorStats out;
    {
        const std::lock_guard lock{impl_->statsMutex};
        out = impl_->stats;
    }
    const std::lock_guard lock{impl_->mutex};
    out.datasources = impl_->workers.size();
    for (const auto& [id, worker] : impl_->workers) {
        static_cast<void>(id);
        if (worker->state() == ConnectionState::Connected) {
            ++out.connectedDatasources;
        }
        out.sourceItems += worker->itemCount();
    }
    return out;
}

wire::SpoolStats ConnectorService::spoolStats() const {
    return impl_->spool.stats();
}

wire::SessionState ConnectorService::sessionState() const {
    return impl_->session ? impl_->session->state() : wire::SessionState::Idle;
}

std::uint16_t ConnectorService::boundPort() const {
    return impl_->session ? impl_->session->boundPort() : 0;
}

driver::DriverRegistry& ConnectorService::registry() {
    return impl_->registry;
}

}  // namespace otgate::connector
