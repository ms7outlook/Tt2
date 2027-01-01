#include "otgate/core/core_service.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "otgate/common/log.hpp"
#include "otgate/core/connector_link.hpp"
#include "otgate/model/object_path.hpp"
#include "otgate/model/properties.hpp"
#include "otgate/wire/session.hpp"

namespace otgate::core {

struct CoreService::Impl {
    repository::ModelStore& model;
    repository::HistoryStore* history{nullptr};
    CoreConfig config;

    std::shared_ptr<spdlog::logger> log;

    std::unique_ptr<repository::HistoryWriter> writer;
    wire::IoContext io;
    ValueCache cache;
    std::unique_ptr<WriteRouter> router;

    ObjectId rootId;

    mutable std::mutex mutex;
    std::map<ObjectId, std::unique_ptr<ConnectorLink>> links;

    /// Set by the change-stream watcher, read by the pump.
    ///
    /// ModelStore::watch forbids calling back into the store from its callback
    /// thread - the MongoDB backend runs it off a change-stream cursor that has
    /// to keep draining, and the in-memory one may hold a lock. So the watcher
    /// does the one thing that is always safe, and the pump does the work.
    std::atomic<bool> modelDirty{true};

    std::atomic<bool> running{false};
    std::vector<std::thread> ioThreads;

    /// State changes queued by link callbacks, drained by the pump for the same
    /// reason: a link callback runs on an io thread, and a ModelStore write
    /// there would put a database round trip in the middle of the value path.
    std::mutex stateMutex;
    std::vector<std::tuple<ObjectId, ObjectState, std::string>> pendingStates;

    CoreStats stats;

    Impl(repository::ModelStore& modelStore, repository::HistoryStore* historyStore,
         CoreConfig serviceConfig)
        : model(modelStore),
          history(historyStore),
          config(std::move(serviceConfig)),
          log(log::get("core")) {
        if (history != nullptr) {
            writer = std::make_unique<repository::HistoryWriter>(*history, config.writer);
        }
    }

    [[nodiscard]] Status ensureRoot();
    void reconcile();
    void drainStates();
    [[nodiscard]] LinkContext linkContext();
};

namespace {

/// Objects a Connector needs: itself, its datasources and their items.
///
/// ModelQuery::connector was added in step 3 for exactly this - "what the Core
/// sends to one Connector on connect" - so the filtering is the store's job and
/// not a subtree walk here.
[[nodiscard]] repository::ModelQuery queryFor(ObjectId connectorId) {
    repository::ModelQuery query;
    query.connector = connectorId;
    return query;
}

}  // namespace

Status CoreService::Impl::ensureRoot() {
    const auto path = ObjectPath::parse(fmt::format("/{}", config.name));
    if (!path) {
        return Status{StatusCode::BadConfigurationError,
                      fmt::format("core name '{}' is not a valid path segment: {}",
                                  config.name, path.status().toString())};
    }

    if (auto existing = model.getByPath(*path)) {
        rootId = existing->id;
        return Status::ok();
    }

    Object root;
    root.kind = ObjectKind::Core;
    root.path = *path;
    root.description = "otgate Core";
    root.state = ObjectState::Operational;

    auto created = model.create(root);
    if (!created) {
        return created.status();
    }
    rootId = *created;
    log->info("created Core root object at {}", path->toString());
    return Status::ok();
}

LinkContext CoreService::Impl::linkContext() {
    LinkContext context;
    context.writer = writer.get();
    context.cache = &cache;
    context.setState = [this](ObjectId objectId, ObjectState state, std::string detail) {
        const std::lock_guard lock{stateMutex};
        pendingStates.emplace_back(objectId, state, std::move(detail));
    };
    return context;
}

void CoreService::Impl::drainStates() {
    std::vector<std::tuple<ObjectId, ObjectState, std::string>> batch;
    {
        const std::lock_guard lock{stateMutex};
        batch.swap(pendingStates);
    }
    for (const auto& [objectId, state, detail] : batch) {
        if (const auto status = model.setState(objectId, state, detail); !status) {
            // An object that vanished between the link reporting on it and the
            // pump persisting it. Not an error worth raising: the object is
            // gone, which is a stronger statement than any state it could hold.
            log->debug("could not record state for object {}: {}", objectId.value(),
                       status.toString());
        }
    }
}

void CoreService::Impl::reconcile() {
    auto connectors = model.query([] {
        repository::ModelQuery query;
        query.kind = ObjectKind::Connector;
        return query;
    }());

    if (!connectors) {
        log->error("could not read connectors from the model: {}",
                   connectors.status().toString());
        return;
    }

    const std::lock_guard lock{mutex};
    ++stats.modelReconciliations;

    std::unordered_set<ObjectId> seen;
    std::uint64_t items = 0;

    for (const auto& connector : *connectors) {
        seen.insert(connector.id);

        auto entry = links.find(connector.id);
        if (entry == links.end()) {
            auto link = std::make_unique<ConnectorLink>(io, connector, linkContext());
            if (const auto started = link->start(); !started) {
                log->error("could not start link to connector {}: {}",
                           connector.path.toString(), started.toString());
                continue;
            }
            log->info("connector {} at {}:{} added", connector.path.toString(),
                      link->host(), link->port());
            entry = links.emplace(connector.id, std::move(link)).first;
        }

        auto configured = model.query(queryFor(connector.id));
        if (!configured) {
            log->error("could not read configuration for connector {}: {}",
                       connector.path.toString(), configured.status().toString());
            continue;
        }

        // The Connector's own object is not part of its configuration: it
        // describes where the Core dials, which the Connector already knows,
        // and including it would have the Connector try to validate a kind it
        // has no handling for.
        std::erase_if(*configured, [&connector](const Object& object) {
            return object.id == connector.id;
        });

        for (const auto& object : *configured) {
            if (object.kind == ObjectKind::SourceItem) {
                ++items;
                router->setOwner(object.id, connector.id);
            }
        }

        const auto version = model.currentConfigVersion();
        entry->second->setConfiguration(version ? *version : 0, std::move(*configured));
    }

    // Connectors that left the model. Their links are torn down and their items
    // forgotten, which also drops their cached values: a tag that is no longer
    // configured must not keep answering northbound reads from a stale cache.
    for (auto entry = links.begin(); entry != links.end();) {
        if (seen.contains(entry->first)) {
            ++entry;
            continue;
        }
        log->info("connector {} removed from the model", entry->first.value());
        for (const ObjectId itemId : entry->second->itemIds()) {
            cache.forget(itemId);
        }
        router->forgetConnector(entry->first);
        entry->second->stop();
        entry = links.erase(entry);
    }

    stats.configuredItems = items;
    if (const auto version = model.currentConfigVersion()) {
        stats.configVersion = *version;
    }
}

// ---------------------------------------------------------------------------

CoreService::CoreService(repository::ModelStore& model, repository::HistoryStore* history,
                         CoreConfig config)
    : impl_(std::make_unique<Impl>(model, history, std::move(config))) {
    impl_->router = std::make_unique<WriteRouter>(
        [this](ObjectId connectorId, std::span<const WriteTarget> items,
               std::chrono::milliseconds timeout) -> Result<std::vector<Status>> {
            ConnectorLink* link = nullptr;
            {
                const std::lock_guard lock{impl_->mutex};
                const auto entry = impl_->links.find(connectorId);
                if (entry == impl_->links.end()) {
                    return Status{StatusCode::BadNotConnected,
                                  "connector is no longer configured"};
                }
                link = entry->second.get();
            }
            // Deliberately outside the lock: the write blocks until the
            // Connector answers, and holding the link map for seconds would
            // stall reconciliation and every other write in the Core.
            return link->write(items, timeout);
        });
}

CoreService::~CoreService() {
    stop();
}

Status CoreService::start() {
    if (impl_->running.exchange(true)) {
        return Status{StatusCode::BadInvalidState, "core is already running"};
    }

    if (const auto status = impl_->ensureRoot(); !status) {
        impl_->running.store(false);
        return status;
    }

    // Watch before the first reconcile, so a change landing between the two is
    // not missed. The cost is a possible redundant reconcile, which is cheap
    // and idempotent; the cost the other way round is running stale until the
    // next unrelated change.
    if (const auto status = impl_->model.watch(
            [this](const repository::ModelChange&) { impl_->modelDirty.store(true); });
        !status) {
        // Not fatal. The pump reconciles on its own interval regardless, so a
        // store without change streams converges a little later instead of not
        // at all - and a single-node MongoDB with no replica set is a real
        // configuration people run.
        impl_->log->warn(
            "model change notifications unavailable ({}); relying on the {} ms pump",
            status.toString(), impl_->config.pumpInterval.count());
    }

    impl_->reconcile();
    impl_->modelDirty.store(false);

    const int threads = std::max(1, impl_->config.ioThreads);
    impl_->ioThreads.reserve(static_cast<std::size_t>(threads));
    for (int index = 0; index < threads; ++index) {
        impl_->ioThreads.emplace_back([this] { impl_->io.run(); });
    }

    impl_->log->info("core '{}' started with {} connector(s)", impl_->config.name,
                     impl_->links.size());
    return Status::ok();
}

void CoreService::stop() {
    if (!impl_->running.exchange(false)) {
        return;
    }

    if (const auto status = impl_->model.unwatch(); !status) {
        impl_->log->debug("unwatch: {}", status.toString());
    }

    // ORDER MATTERS. Say goodbye first, then stop the io threads, and only
    // then destroy the sessions.
    //
    // Sending Bye needs the io_context still running, or the peer sees a
    // dropped link and retries. Destroying a session needs the io threads
    // already joined, because a socket is not thread-safe and an io thread may
    // be inside a handler that touches it - TSan caught precisely that race
    // here, against the session teardown. Both halves of wire::Session now post
    // their teardown onto the io_context, which makes this safe either way, but
    // getting the order right means the library's safety net is not the thing
    // holding shutdown together.
    {
        const std::lock_guard lock{impl_->mutex};
        for (auto& [id, link] : impl_->links) {
            link->stop();
        }
    }

    impl_->io.stop();
    for (auto& thread : impl_->ioThreads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    impl_->ioThreads.clear();

    {
        const std::lock_guard lock{impl_->mutex};
        impl_->links.clear();
    }

    if (impl_->writer) {
        // Flush before the writer is destroyed so anything accepted but not yet
        // written gets one last chance. Whatever does not make it is reported by
        // lostOnShutdown rather than hidden - and was never acked, so the
        // Connector still has it.
        if (const auto status = impl_->writer->flush(std::chrono::seconds{10}); !status) {
            impl_->log->warn("history flush on shutdown: {}", status.toString());
        }
        const auto writerStats = impl_->writer->stats();
        if (writerStats.lostOnShutdown > 0) {
            impl_->log->error(
                "{} sample(s) were still unwritten at shutdown; they were never "
                "acknowledged, so the connectors that produced them still hold them",
                writerStats.lostOnShutdown);
        }
    }

    impl_->log->info("core '{}' stopped", impl_->config.name);
}

void CoreService::pump() {
    if (impl_->modelDirty.exchange(false)) {
        impl_->reconcile();
    }

    impl_->drainStates();

    const std::lock_guard lock{impl_->mutex};
    for (auto& [id, link] : impl_->links) {
        link->pushConfiguration();
        link->serviceAcks();
    }
}

void CoreService::run() {
    while (impl_->running.load()) {
        pump();
        std::this_thread::sleep_for(impl_->config.pumpInterval);
    }
}

std::vector<Status> CoreService::write(std::span<const WriteTarget> items,
                                       std::chrono::milliseconds timeout) {
    return impl_->router->write(items, timeout);
}

ValueCache& CoreService::values() noexcept {
    return impl_->cache;
}

CoreStats CoreService::stats() const {
    const std::lock_guard lock{impl_->mutex};
    CoreStats copy = impl_->stats;
    copy.connectors = impl_->links.size();
    copy.connectorsUp = 0;
    copy.samplesReceived = 0;
    copy.samplesArchived = 0;
    copy.samplesSuppressed = 0;
    copy.samplesInFlight = 0;
    copy.batchesRefused = 0;
    copy.acksIssued = 0;

    for (const auto& [id, link] : impl_->links) {
        const auto linkStats = link->stats();
        if (linkStats.state == wire::SessionState::Established) {
            ++copy.connectorsUp;
        }
        copy.samplesReceived += linkStats.samplesReceived;
        copy.samplesArchived += linkStats.samplesArchived;
        copy.samplesSuppressed += linkStats.samplesSuppressed;
        copy.samplesInFlight += linkStats.samplesInFlight;
        copy.batchesRefused += linkStats.batchesRefused;
        copy.acksIssued += linkStats.acksIssued;
    }

    if (impl_->writer) {
        copy.writer = impl_->writer->stats();
    }
    return copy;
}

std::optional<std::uint16_t> CoreService::connectorPort(ObjectId connectorId) const {
    const std::lock_guard lock{impl_->mutex};
    const auto entry = impl_->links.find(connectorId);
    if (entry == impl_->links.end()) {
        return std::nullopt;
    }
    return entry->second->port();
}

}  // namespace otgate::core
