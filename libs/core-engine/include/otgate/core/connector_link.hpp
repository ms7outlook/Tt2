// One Connector, as the Core sees it.
//
// Holds the session (the Core dials; see wire/session.hpp for why it is this way
// round), pushes configuration, receives values, tracks what is durable, and
// carries northbound writes down. One of these per Connector object in the
// model, all sharing the Core's io_context.
//
// THE LINK OWNS THE ACK DECISION. Values arrive here, are filtered, are handed
// to the shared HistoryWriter, and the resulting watermark is recorded in this
// link's own AckTracker. Nothing else may ack: the spool watermark is per
// session, and a Core that acked from a central place would have to reconstruct
// which session each batch came from anyway.
//
// WHAT HAPPENS WHEN THE LINK DROPS. The Connector keeps producing into its
// spool, so no data is lost, but two things here must be right:
//
//   1. In-flight batches are forgotten. The Connector never saw an ack, so it
//      will re-send them, and its sequence numbering restarts with the session.
//      Keeping the old pending entries would ack NEW sequences against OLD
//      offsets - acking data that has not been written.
//   2. Every tag behind this Connector goes uncertain in the value cache. A
//      northbound client must not keep reading Good from a device that has been
//      unreachable for an hour; that is the single most dangerous thing a
//      gateway can do, because an operator trusts a Good quality.

#ifndef OTGATE_CORE_CONNECTOR_LINK_HPP
#define OTGATE_CORE_CONNECTOR_LINK_HPP

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/core/deadband.hpp"
#include "otgate/core/ingest.hpp"
#include "otgate/core/value_cache.hpp"
#include "otgate/core/write_router.hpp"
#include "otgate/model/object.hpp"
#include "otgate/repository/history_writer.hpp"
#include "otgate/wire/compression.hpp"
#include "otgate/wire/session.hpp"

namespace otgate::core {

/// What the link needs from the Core. Passed in rather than reached for, so a
/// link can be driven by a test with no Core at all.
struct LinkContext {
    repository::HistoryWriter* writer{nullptr};
    ValueCache* cache{nullptr};

    /// Called when an object's runtime state should be persisted. Deliberately
    /// a callback: ModelStore::watch forbids calling back into the store from
    /// its own callback thread, and the link must not care which thread it is
    /// on.
    std::function<void(ObjectId, ObjectState, std::string)> setState;
};

struct LinkStats {
    wire::SessionState state{wire::SessionState::Idle};
    std::uint64_t batchesReceived{0};
    std::uint64_t batchesRefused{0};
    std::uint64_t samplesReceived{0};
    std::uint64_t samplesArchived{0};
    std::uint64_t samplesSuppressed{0};
    std::uint64_t acksIssued{0};
    std::uint64_t highestAcked{0};
    std::uint64_t samplesInFlight{0};
    std::uint64_t configPushes{0};
    std::uint64_t configRejections{0};
    std::uint64_t writesSent{0};
    std::uint64_t reconnects{0};

    /// Drivers the Connector reported in Hello. Empty until it connects, which
    /// is itself the answer to "why was my configuration refused?"
    std::vector<std::string> drivers;

    std::uint64_t connectorConfigVersion{0};
};

class ConnectorLink {
public:
    ConnectorLink(wire::IoContext& io, const Object& connector, LinkContext context);
    ~ConnectorLink();

    ConnectorLink(const ConnectorLink&) = delete;
    ConnectorLink& operator=(const ConnectorLink&) = delete;
    ConnectorLink(ConnectorLink&&) = delete;
    ConnectorLink& operator=(ConnectorLink&&) = delete;

    [[nodiscard]] Status start();
    void stop();

    [[nodiscard]] ObjectId connectorId() const noexcept;
    [[nodiscard]] const std::string& host() const noexcept;
    [[nodiscard]] std::uint16_t port() const noexcept;

    /// Replace the configuration this Connector should be running.
    ///
    /// Always the complete set for this Connector. Stored whether or not the
    /// link is up: a Connector that is down gets it on connect, which is what
    /// makes the Connector zero-configuration.
    void setConfiguration(std::uint64_t configVersion, std::vector<Object> objects);

    /// Push the stored configuration now, if connected. Safe to call when there
    /// is nothing new; it skips a push that would change nothing.
    void pushConfiguration();

    /// Turn the writer's durability count into an ack, if anything retired.
    /// Called from the Core's pump, not from the ingestion path: acking is not
    /// urgent and doing it inline would put a stats() lock on the hot path.
    void serviceAcks();

    /// Write items to this Connector and wait for its per-item answer.
    ///
    /// Blocking by design - see write_router.hpp. Called from a northbound
    /// thread, never from the io thread, which would deadlock.
    [[nodiscard]] Result<std::vector<Status>> write(std::span<const WriteTarget> items,
                                                    std::chrono::milliseconds timeout);

    [[nodiscard]] LinkStats stats() const;
    [[nodiscard]] wire::SessionState state() const;

    /// Objects this link is currently responsible for, for cache invalidation.
    [[nodiscard]] std::vector<ObjectId> itemIds() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_CONNECTOR_LINK_HPP
