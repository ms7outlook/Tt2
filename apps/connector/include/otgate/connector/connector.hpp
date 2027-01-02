// The Connector service.
//
// A zero-configuration driver host placed next to the equipment. It knows
// nothing until the Core connects and pushes it a configuration; everything it
// does after that follows from that configuration.
//
// The loop, end to end:
//
//   Core connects -> Hello/Welcome -> ApplyConfig arrives
//     -> one DatasourceWorker per Datasource object
//       -> each loads its driver from the registry and connects
//       -> subscribes where the driver declares it, polls where it does not
//       -> normalises everything to VQT and hands it to the service
//     -> the service batches VQTs, spools them, and forwards them
//     -> the Core acknowledges once they are durable, and the spool releases
//
// Everything above the driver layer is protocol-agnostic: by the time a value
// reaches the batcher it is a VQT keyed by ObjectId, whether it came from
// Modbus, OPC UA or a file drop. That is what makes adding a protocol never
// touch the Core.
//
// WHY THIS IS A LIBRARY AND NOT JUST main(). The integration test runs a real
// Connector against a stub Core in one process - including killing the Core
// mid-stream and restarting it to prove the spool backfills with no gaps. A
// service body that only exists inside main() can be tested by spawning
// processes and reading logs, which is slow, flaky and cannot assert on
// internal state like the spool watermark.

#ifndef OTGATE_CONNECTOR_CONNECTOR_HPP
#define OTGATE_CONNECTOR_CONNECTOR_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/driver/registry.hpp"
#include "otgate/wire/session.hpp"
#include "otgate/wire/spool.hpp"

namespace otgate::connector {

struct ConnectorConfig {
    /// Stable across restarts. Without it the Core treats every reconnect as a
    /// new Connector and the whole spool is re-sent.
    std::string connectorId;
    std::string connectorName;
    std::string hostname;

    /// Where the Core dials in. The Connector listens; see session.hpp for why
    /// that is the right way round for a plant firewall.
    std::string listenHost{"0.0.0.0"};
    std::uint16_t listenPort{6510};

    /// Driver modules are loaded from here at startup.
    std::filesystem::path driverDirectory;

    /// Where drivers resolve `driver.credentialRef` from. Set once here, on the
    /// CONNECTOR, rather than per datasource in the model.
    ///
    /// This is the whole point of the indirection: a plant password must never
    /// be written to MongoDB or sent over the Core<->Connector link, which is
    /// plaintext until step 18. The model carries only a name; the secret lives
    /// in a 0600 file on the Connector's own filesystem, next to the equipment
    /// it belongs to.
    ///
    /// A datasource may still override it with `driver.credentialsFile` - an
    /// engineer with two plants on one Connector needs that - but the default
    /// means the common case needs no per-datasource property at all.
    ///
    /// Empty leaves drivers to their own fallback, which is the
    /// `OTGATE_CREDENTIAL_<ref>` environment variable.
    std::filesystem::path credentialsFile;

    wire::SpoolConfig spool;

    /// Batching. Bounded by BOTH size and time: size alone starves a slow
    /// datasource, whose values would sit in the batcher until enough
    /// accumulated - which on a tag that changes twice an hour is hours of
    /// latency.
    std::size_t batchMaxSamples{2000};
    std::chrono::milliseconds batchLinger{250};

    /// Default poll interval for a driver with no subscribe capability, when
    /// the Datasource does not set one.
    std::chrono::milliseconds defaultPollInterval{1000};
};

struct ConnectorStats {
    std::uint64_t datasources{0};
    std::uint64_t connectedDatasources{0};
    std::uint64_t sourceItems{0};
    std::uint64_t valuesReceived{0};
    std::uint64_t valuesSpooled{0};
    std::uint64_t valuesDropped{0};
    std::uint64_t batchesSent{0};
    std::uint64_t configsApplied{0};
    std::uint64_t writesHandled{0};
    std::uint64_t writesFailed{0};
    std::uint64_t configVersion{0};
};

class ConnectorService {
public:
    ConnectorService(wire::IoContext& io, ConnectorConfig config);
    ~ConnectorService();

    ConnectorService(const ConnectorService&) = delete;
    ConnectorService& operator=(const ConnectorService&) = delete;
    ConnectorService(ConnectorService&&) = delete;
    ConnectorService& operator=(ConnectorService&&) = delete;

    /// Load drivers, open the spool, start listening. Does not block.
    [[nodiscard]] Status start();

    /// Stop every worker and close the session.
    void stop();

    /// Move values from the workers into the spool and the spool onto the
    /// wire. Called from the service's main loop, and from a test between
    /// io_context turns.
    ///
    /// Separate from the io_context on purpose: a worker thread must never
    /// touch the session, so everything crosses into the network on one known
    /// thread instead of wherever a driver's callback happened to run.
    void pump();

    [[nodiscard]] ConnectorStats stats() const;
    [[nodiscard]] wire::SpoolStats spoolStats() const;
    [[nodiscard]] wire::SessionState sessionState() const;
    [[nodiscard]] std::uint16_t boundPort() const;

    /// For tests and for the CLI's `otgate drivers`.
    [[nodiscard]] driver::DriverRegistry& registry();

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace otgate::connector

#endif  // OTGATE_CONNECTOR_CONNECTOR_HPP
