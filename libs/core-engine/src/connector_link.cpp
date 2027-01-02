#include "otgate/core/connector_link.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "otgate/common/log.hpp"
#include "otgate/common/version.hpp"
#include "otgate/model/properties.hpp"
#include "otgate/repository/history_store.hpp"
#include "otgate/wire/compression.hpp"

namespace otgate::core {

namespace {

/// What a tag's quality becomes when its Connector goes away.
///
/// Uncertain rather than Bad, and the last value is kept: a control room
/// reading "21.5, last known" can reason about it, where "unknown" just hides
/// the fact that the signal was fine until the link dropped. Never Good - a
/// northbound client trusts Good, and a value from an unreachable device is not
/// something to be trusted.
constexpr StatusCode kStaleQuality = StatusCode::UncertainLastUsableValue;

constexpr std::chrono::milliseconds kDefaultWriteTimeout{10'000};

}  // namespace

struct ConnectorLink::Impl {
    wire::IoContext& io;
    ObjectId id;
    std::string name;
    std::string host;
    std::uint16_t port{0};
    LinkContext context;

    std::shared_ptr<spdlog::logger> log;

    mutable std::mutex mutex;

    std::unique_ptr<wire::Session> session;

    // --- configuration -----------------------------------------------------
    std::uint64_t configVersion{0};
    std::vector<Object> objects;

    /// configVersion the Connector last acknowledged. Distinct from
    /// configVersion: a push that has not been acked has not been applied, and
    /// re-pushing on reconnect must compare against what was ACKED, not against
    /// what was last sent to a socket that then died.
    std::uint64_t ackedConfigVersion{0};

    /// What the Connector itself reported holding, from Hello.
    std::uint64_t reportedConfigVersion{0};
    std::vector<std::string> drivers;

    // --- value path --------------------------------------------------------
    DeadbandFilter filter;
    AckTracker acks;

    /// Items this link is responsible for. Kept so the cache can be invalidated
    /// on disconnect without walking the model.
    std::vector<ObjectId> items;

    // --- pending northbound write -------------------------------------------
    //
    // One at a time per link. A Core issuing concurrent writes to one Connector
    // would need request-id demultiplexing, and the northbound surface does not
    // generate that load: a UA write is a handful of items, and serialising
    // them per Connector costs a few milliseconds and removes a whole class of
    // correlation bug.
    std::mutex writeMutex;
    std::condition_variable writeDone;
    std::uint64_t nextRequestId{1};
    std::uint64_t awaitingRequestId{0};
    std::optional<wire::WriteResponseMessage> writeResponse;

    LinkStats stats;

    Impl(wire::IoContext& ioContext, const Object& connector, LinkContext linkContext)
        : io(ioContext),
          id(connector.id),
          name(std::string{connector.name()}),
          context(std::move(linkContext)) {
        host =
            connector.stringProperty(std::string{prop::kHostname}).value_or("127.0.0.1");
        const auto configured = connector.intProperty(std::string{prop::kPort});
        port = configured.has_value() && *configured > 0 && *configured <= 65535
                   ? static_cast<std::uint16_t>(*configured)
                   : std::uint16_t{6510};
        log = log::get("core.link");
    }

    /// Hand a batch's samples to the writer and record what it will take to
    /// make them durable. Returns the status sent back on the wire.
    [[nodiscard]] Status ingest(const wire::ValueBatchMessage& batch);

    void onDisconnected();

    [[nodiscard]] std::uint64_t writtenSoFar() const;
};

namespace {

/// Samples the archive should keep, in wire order.
[[nodiscard]] std::vector<repository::HistorySample> filterForArchive(
    DeadbandFilter& filter, const wire::ValueBatchMessage& batch,
    std::uint64_t& suppressed) {
    std::vector<repository::HistorySample> keep;
    keep.reserve(batch.samples.size());
    for (const auto& sample : batch.samples) {
        if (filter.shouldArchive(sample.objectId, sample.value)) {
            keep.push_back(repository::HistorySample{sample.objectId, sample.value});
        } else {
            ++suppressed;
        }
    }
    return keep;
}

}  // namespace

std::uint64_t ConnectorLink::Impl::writtenSoFar() const {
    return context.writer != nullptr ? context.writer->stats().written : 0;
}

Status ConnectorLink::Impl::ingest(const wire::ValueBatchMessage& batch) {
    // The live value is updated for EVERY sample, including ones the deadband
    // will refuse to archive. A suppressed sample is still the current reading,
    // and a northbound client asking for it must get the fresh number rather
    // than the last one that happened to be interesting enough to store.
    if (context.cache != nullptr) {
        std::vector<std::pair<ObjectId, VQT>> live;
        live.reserve(batch.samples.size());
        for (const auto& sample : batch.samples) {
            live.emplace_back(sample.objectId, sample.value);
        }
        context.cache->setMany(live);
    }

    const std::lock_guard lock{mutex};

    stats.samplesReceived += batch.samples.size();

    std::uint64_t suppressed = 0;
    auto keep = filterForArchive(filter, batch, suppressed);
    stats.samplesSuppressed += suppressed;

    if (context.writer == nullptr) {
        // No archive configured. Acking is still correct: there is nothing that
        // could lose the data because nothing was asked to store it. A Core run
        // without a historian is a live-only gateway, which is a legitimate
        // deployment and must not wedge every Connector's spool.
        ++stats.batchesReceived;
        acks.track(batch.sequence, 0, 0);
        return Status::ok();
    }

    if (keep.empty()) {
        // Everything was suppressed. The batch still has to be acked - the
        // Connector is holding those samples in its spool and nothing else will
        // ever release them - and its watermark is wherever the writer already
        // is, so it retires as soon as its predecessors do.
        ++stats.batchesReceived;
        acks.track(batch.sequence, writtenSoFar(), 0);
        return Status::ok();
    }

    // Not const: this is returned below, and const would force a copy.
    auto accepted = context.writer->enqueue(keep);
    if (!accepted) {
        // The queue is full, all-or-nothing. NOT acking is the whole mechanism:
        // it leaves the batch in the Connector's crash-safe spool, which spills
        // to disk. Reporting the failure lets the Connector log why it is
        // buffering rather than guessing.
        ++stats.batchesRefused;

        // Roll the deadband back. Those samples were recorded as "stored" by the
        // filter, so if they are re-sent after a spill they would be compared
        // against themselves and suppressed - losing them for good. Forgetting
        // the affected tags makes the next sample a first sample, which is
        // stored unconditionally.
        for (const auto& sample : keep) {
            filter.forget(sample.objectId);
        }

        log->warn("connector {} batch {} refused: {}", name, batch.sequence,
                  accepted.toString());
        return accepted;
    }

    ++stats.batchesReceived;
    stats.samplesArchived += keep.size();

    // The watermark: this batch is durable once the writer has confirmed this
    // many samples in total. See ingest.hpp for why a cumulative count is the
    // right representation.
    const std::uint64_t durableAt = writtenSoFar() + keep.size();
    acks.track(batch.sequence, durableAt, keep.size());

    return Status::ok();
}

void ConnectorLink::Impl::onDisconnected() {
    std::vector<ObjectId> stale;
    {
        const std::lock_guard lock{mutex};

        // In-flight batches are forgotten: the Connector never saw an ack and
        // will re-send them, with sequence numbering that restarts alongside
        // the session. Keeping them would ack new sequences against old offsets.
        acks.reset();

        // The deadband state goes too. A tag whose last stored value was
        // recorded before the drop would suppress the first sample after it,
        // and that first sample is the one that says what the device is doing
        // now - the single most valuable sample in the series.
        filter.clear();
        for (const auto& object : objects) {
            if (object.isArchivable() || object.kind == ObjectKind::SourceItem) {
                filter.setPolicy(object.id, archivePolicyOf(object));
            }
        }

        // The Connector has to be re-told its configuration: it may have
        // restarted and lost it. Comparing against what it reports in Hello is
        // what avoids a pointless push.
        ackedConfigVersion = 0;
        stale = items;
    }

    if (context.cache != nullptr) {
        context.cache->markStale(stale, kStaleQuality);
    }
}

// ---------------------------------------------------------------------------

ConnectorLink::ConnectorLink(wire::IoContext& io, const Object& connector,
                             LinkContext context)
    : impl_(std::make_shared<Impl>(io, connector, std::move(context))) {}

ConnectorLink::~ConnectorLink() {
    stop();
}

ObjectId ConnectorLink::connectorId() const noexcept {
    return impl_->id;
}
const std::string& ConnectorLink::host() const noexcept {
    return impl_->host;
}
std::uint16_t ConnectorLink::port() const noexcept {
    return impl_->port;
}

Status ConnectorLink::start() {
    wire::SessionConfig config;
    config.role = wire::SessionRole::Consumer;  // the Core dials
    config.host = impl_->host;
    config.port = impl_->port;

    wire::SessionHandlers handlers;

    // Handlers capture a weak_ptr, never a shared_ptr: Impl owns the Session,
    // which owns the handlers, so a strong capture is a cycle that leaks the
    // whole link. Step 4 shipped exactly that bug in the Connector and ASan
    // found it; the same shape here would have the same result.
    const std::weak_ptr<Impl> weak = impl_;

    handlers.onHello = [weak](const wire::Hello& hello) -> wire::Welcome {
        wire::Welcome welcome;
        welcome.coreVersion = std::string{otgate::kVersion};
        welcome.sessionId =
            fmt::format("{}-{}", hello.connectorId, Timestamp::now().nanoseconds());

        const auto impl = weak.lock();
        if (!impl) {
            welcome.accepted = Status{StatusCode::BadShutdown, "core is shutting down"};
            return welcome;
        }

        {
            const std::lock_guard lock{impl->mutex};
            impl->reportedConfigVersion = hello.configVersion;
            impl->drivers = hello.drivers;
            impl->stats.drivers = hello.drivers;
            impl->stats.connectorConfigVersion = hello.configVersion;
        }

        impl->log->info(
            "connector {} connected: {} driver(s), configVersion {}, {} sample(s) "
            "spooled",
            impl->name, hello.drivers.size(), hello.configVersion, hello.spooledSamples);

        if (hello.spooledSamples > 0) {
            // Worth its own line. A backfill burst looks like a load spike in
            // every metric the Core exposes, and an operator who cannot tell it
            // from a genuine one will go looking in the wrong place.
            impl->log->info("connector {} has {} spooled sample(s): expect a backfill",
                            impl->name, hello.spooledSamples);
        }

        // Negotiated, not just "the Connector's first choice": a Connector built
        // with zstd talking to a Core built without it must agree on something
        // both can actually decode, and negotiateCodec is the one place that
        // knows what this build supports.
        welcome.codec = wire::negotiateCodec(hello.codecs);
        return welcome;
    };

    handlers.onValueBatch = [weak](const wire::ValueBatchMessage& batch) -> Status {
        const auto impl = weak.lock();
        if (!impl) {
            // Not acking is the safe answer while shutting down: the Connector
            // keeps the batch and re-sends it to whoever comes back.
            return Status{StatusCode::BadShutdown, "core is shutting down"};
        }
        return impl->ingest(batch);
    };

    handlers.onConfigAck = [weak](const wire::ConfigAck& ack) {
        const auto impl = weak.lock();
        if (!impl) {
            return;
        }

        std::vector<std::pair<ObjectId, Status>> rejected;
        {
            const std::lock_guard lock{impl->mutex};
            if (ack.status.isGood() && ack.rejected.empty()) {
                impl->ackedConfigVersion = ack.configVersion;
            }
            rejected = ack.rejected;
            impl->stats.configRejections += rejected.size();
        }

        if (!rejected.empty()) {
            // Per-object, not a single global failure. A Connector that refuses
            // one datasource out of forty and reports only "failed" leaves an
            // operator with nothing to act on - which is why ConfigAck carries
            // the object ids in the first place.
            for (const auto& [objectId, status] : rejected) {
                impl->log->error("connector {} rejected object {}: {}", impl->name,
                                 objectId.value(), status.toString());
                if (impl->context.setState) {
                    impl->context.setState(objectId, ObjectState::Faulted,
                                           std::string{status.toString()});
                }
            }
        } else if (!ack.status.isGood()) {
            impl->log->error("connector {} rejected configuration {}: {}", impl->name,
                             ack.configVersion, ack.status.toString());
            if (impl->context.setState) {
                impl->context.setState(impl->id, ObjectState::Faulted,
                                       std::string{ack.status.toString()});
            }
        } else {
            impl->log->info("connector {} applied configuration {}", impl->name,
                            ack.configVersion);
            if (impl->context.setState) {
                impl->context.setState(impl->id, ObjectState::Operational, "");
            }
        }
    };

    handlers.onWriteResponse = [weak](const wire::WriteResponseMessage& response) {
        const auto impl = weak.lock();
        if (!impl) {
            return;
        }
        {
            const std::lock_guard lock{impl->writeMutex};
            if (response.requestId != impl->awaitingRequestId) {
                // A late answer to a request that already timed out. Dropping it
                // is right: the caller has been told it timed out, and matching
                // it to the CURRENT request would report one write's result as
                // another's.
                return;
            }
            impl->writeResponse = response;
        }
        impl->writeDone.notify_all();
    };

    handlers.onStateChanged = [weak](wire::SessionState state, const Status& status) {
        const auto impl = weak.lock();
        if (!impl) {
            return;
        }
        {
            const std::lock_guard lock{impl->mutex};
            impl->stats.state = state;
        }

        if (state == wire::SessionState::Established) {
            impl->log->info("link to connector {} established", impl->name);
            // Push on connect, not on a later timer: a Connector is
            // zero-configuration and has nothing to run until the Core tells it
            // what to run.
            if (impl->context.setState) {
                impl->context.setState(impl->id, ObjectState::Initialising, "");
            }
        } else if (state == wire::SessionState::Closed ||
                   state == wire::SessionState::Connecting) {
            if (!status.isGood()) {
                impl->log->warn("link to connector {}: {}", impl->name,
                                status.toString());
            }
            impl->onDisconnected();
            if (impl->context.setState) {
                impl->context.setState(impl->id, ObjectState::Faulted,
                                       status.isGood() ? "connector unreachable"
                                                       : std::string{status.toString()});
            }
        }
    };

    handlers.onBye = [weak](const wire::Bye& bye, bool peerInitiated) {
        const auto impl = weak.lock();
        if (!impl) {
            return;
        }
        impl->log->info("connector {} said goodbye ({}): {}", impl->name,
                        peerInitiated ? "peer" : "local", bye.reason.toString());
    };

    impl_->session = std::make_unique<wire::Session>(impl_->io, std::move(config),
                                                     std::move(handlers));
    return impl_->session->start();
}

void ConnectorLink::stop() {
    // Says goodbye; does NOT destroy the session. Destruction has to happen
    // after the io threads are joined (see CoreService::stop), and the Bye has
    // to go out while they are still running. Those are opposite requirements,
    // so they are two separate steps rather than one call.
    if (impl_->session) {
        impl_->session->stop(Status{StatusCode::GoodShutdownEvent, "core stopping"});
    }
}

void ConnectorLink::setConfiguration(std::uint64_t configVersion,
                                     std::vector<Object> objects) {
    {
        const std::lock_guard lock{impl_->mutex};
        impl_->configVersion = configVersion;
        impl_->objects = std::move(objects);

        // Resolve every archiving policy now, once, rather than per sample. At
        // 100,000 tags the difference between a hash lookup and a property-map
        // lookup on the ingestion path is the whole design.
        impl_->filter.clear();
        impl_->items.clear();
        for (const auto& object : impl_->objects) {
            if (object.kind == ObjectKind::SourceItem || object.isArchivable()) {
                impl_->filter.setPolicy(object.id, archivePolicyOf(object));
                impl_->items.push_back(object.id);
            }
        }
    }
    pushConfiguration();
}

void ConnectorLink::pushConfiguration() {
    if (!impl_->session || impl_->session->state() != wire::SessionState::Established) {
        return;  // it will be pushed on connect
    }

    wire::ApplyConfig message;
    {
        const std::lock_guard lock{impl_->mutex};

        // Skip a push that would change nothing. Both comparisons matter: the
        // Connector may already hold this version (it restarted with its
        // configuration intact), or it may have acked it on this session.
        if (impl_->configVersion != 0 &&
            (impl_->ackedConfigVersion == impl_->configVersion ||
             impl_->reportedConfigVersion == impl_->configVersion)) {
            return;
        }

        message.configVersion = impl_->configVersion;
        message.objects = impl_->objects;
        message.authoritative = true;  // always the complete set; see messages.hpp
        ++impl_->stats.configPushes;
    }

    if (const auto sent = impl_->session->send(message); !sent) {
        impl_->log->error("failed to push configuration to connector {}: {}", impl_->name,
                          sent.toString());
    } else {
        impl_->log->info("pushed configuration {} ({} object(s)) to connector {}",
                         message.configVersion, message.objects.size(), impl_->name);
    }
}

void ConnectorLink::serviceAcks() {
    if (!impl_->session) {
        return;
    }

    std::optional<std::uint64_t> acked;
    {
        const std::lock_guard lock{impl_->mutex};
        acked = impl_->acks.advance(impl_->writtenSoFar());
        impl_->stats.samplesInFlight = impl_->acks.samplesInFlight();
        if (acked.has_value()) {
            impl_->stats.highestAcked = *acked;
            ++impl_->stats.acksIssued;
        }
    }

    if (!acked.has_value()) {
        return;
    }

    wire::ValueBatchAck ack;
    ack.throughSequence = *acked;
    if (const auto sent = impl_->session->send(ack); !sent) {
        // The ack did not reach the Connector, so it will re-send. That is a
        // duplicate, which the archive's composite _id absorbs, and never a
        // gap - the asymmetry the whole store-and-forward design is built on.
        impl_->log->warn("failed to ack through sequence {} to connector {}: {}", *acked,
                         impl_->name, sent.toString());
    }
}

Result<std::vector<Status>> ConnectorLink::write(std::span<const WriteTarget> items,
                                                 std::chrono::milliseconds timeout) {
    if (items.empty()) {
        return std::vector<Status>{};
    }
    if (!impl_->session || impl_->session->state() != wire::SessionState::Established) {
        return Status{StatusCode::BadNotConnected,
                      fmt::format("connector {} is not connected", impl_->name)};
    }

    const auto effectiveTimeout = timeout.count() > 0 ? timeout : kDefaultWriteTimeout;

    wire::WriteRequestMessage request;
    request.items.reserve(items.size());
    for (const auto& item : items) {
        request.items.push_back(wire::WriteItem{item.objectId, item.value});
    }

    std::unique_lock lock{impl_->writeMutex};
    request.requestId = impl_->nextRequestId++;
    impl_->awaitingRequestId = request.requestId;
    impl_->writeResponse.reset();

    if (const auto sent = impl_->session->send(request); !sent) {
        impl_->awaitingRequestId = 0;
        return sent;
    }
    {
        const std::lock_guard statsLock{impl_->mutex};
        ++impl_->stats.writesSent;
    }

    const bool answered = impl_->writeDone.wait_for(
        lock, effectiveTimeout, [&] { return impl_->writeResponse.has_value(); });

    if (!answered) {
        impl_->awaitingRequestId = 0;
        // A timeout is reported AS a timeout, never as success and never as a
        // generic failure. The distinction is operational: BadTimeout means the
        // device may still apply the value, so an ERP must not retry blindly,
        // where BadNotConnected means it certainly did not.
        return Status{
            StatusCode::BadTimeout,
            fmt::format("connector {} did not answer write {} within {} ms", impl_->name,
                        request.requestId, effectiveTimeout.count())};
    }

    // `answered` is wait_for's return over the predicate
    // `writeResponse.has_value()`, and !answered returned above, so the optional
    // is engaged here. clang-tidy cannot see through a condition_variable
    // predicate, which is why the suppression is needed rather than a check.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    auto response = *impl_->writeResponse;
    impl_->awaitingRequestId = 0;
    impl_->writeResponse.reset();
    lock.unlock();

    if (response.statuses.size() != items.size()) {
        return Status{StatusCode::BadInternalError,
                      fmt::format("connector {} answered {} status(es) for {} item(s)",
                                  impl_->name, response.statuses.size(), items.size())};
    }
    return response.statuses;
}

LinkStats ConnectorLink::stats() const {
    const std::lock_guard lock{impl_->mutex};
    LinkStats copy = impl_->stats;
    copy.state = impl_->session ? impl_->session->state() : wire::SessionState::Idle;
    copy.samplesInFlight = impl_->acks.samplesInFlight();
    copy.highestAcked = impl_->acks.highestAcked();
    if (impl_->session) {
        copy.reconnects = impl_->session->stats().reconnects;
    }
    return copy;
}

wire::SessionState ConnectorLink::state() const {
    return impl_->session ? impl_->session->state() : wire::SessionState::Idle;
}

std::vector<ObjectId> ConnectorLink::itemIds() const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->items;
}

}  // namespace otgate::core
