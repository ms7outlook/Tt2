// The Core.
//
// Owns the model, hands each Connector its configuration, receives every value,
// archives what should be archived, routes writes back down, and keeps each
// object's runtime state. Everything northbound reads from here.
//
// A LIBRARY, NOT A main(). Same reason as apps/connector: the integration suite
// drives this exact class in-process against a real Connector over a real
// socket. A service body that lives inside main() can only be tested by
// starting a process and poking it from outside, and a suite reduced to
// asserting on log lines proves almost nothing.
//
// THE CORE STARTS WITH AN EMPTY MODEL AND THAT IS NORMAL. There is no settings
// file and no CLI that creates objects: the model is authored by discovery
// (step 9), and until then only a test writes it. So a Core with nothing
// configured is idle, dials nobody, archives nothing, and reports healthy - not
// an error, not a warning every ten seconds. Treating "nothing to do" as a
// fault would make the normal first-run state look broken.
//
// THREADING:
//   - one or more io threads run the shared io_context, where every session
//     callback and therefore every value batch is decoded;
//   - the HistoryWriter owns its own thread, inside the repository layer;
//   - ModelStore::watch delivers on its own thread, and its contract forbids
//     calling back into the store from there, so the watcher only sets a flag
//     and the pump does the work;
//   - pump() is called by whatever thread owns the service's lifecycle.
// Northbound writes arrive on northbound threads and block there, never on an
// io thread - which would deadlock, because the answer arrives on that thread.

#ifndef OTGATE_CORE_CORE_SERVICE_HPP
#define OTGATE_CORE_CORE_SERVICE_HPP

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/core/value_cache.hpp"
#include "otgate/core/write_router.hpp"
#include "otgate/model/object.hpp"
#include "otgate/repository/history_store.hpp"
#include "otgate/repository/history_writer.hpp"
#include "otgate/repository/model_store.hpp"

namespace otgate::core {

struct CoreConfig {
    /// This Core's name, which becomes its root object's path segment. Not
    /// configuration of the plant - a service knowing its own identity is a
    /// different thing from being told what to connect to.
    std::string name{"Core1"};

    repository::HistoryWriterConfig writer;

    /// How often the pump reconciles the model and issues acks. Acks are not
    /// urgent: they release spool space, and a Connector holds seconds of data
    /// comfortably. Reconciliation is bounded by this too, which is the
    /// fallback for a change stream that dropped without telling anyone.
    std::chrono::milliseconds pumpInterval{200};

    /// io threads. One is enough for a handful of Connectors; a Core holding
    /// hundreds benefits from more.
    int ioThreads{1};
};

struct CoreStats {
    std::uint64_t connectors{0};
    std::uint64_t connectorsUp{0};
    std::uint64_t configuredItems{0};
    std::uint64_t samplesReceived{0};
    std::uint64_t samplesArchived{0};
    std::uint64_t samplesSuppressed{0};
    std::uint64_t samplesInFlight{0};
    std::uint64_t batchesRefused{0};
    std::uint64_t acksIssued{0};
    std::uint64_t modelReconciliations{0};
    std::uint64_t configVersion{0};
    repository::HistoryWriterStats writer;
};

class CoreService {
public:
    /// @param model   must outlive the service
    /// @param history must outlive the service; may be null for a live-only
    ///                gateway, which is a legitimate deployment - a Connector's
    ///                spool must not wedge because no archive was configured.
    CoreService(repository::ModelStore& model, repository::HistoryStore* history,
                CoreConfig config = {});
    ~CoreService();

    CoreService(const CoreService&) = delete;
    CoreService& operator=(const CoreService&) = delete;
    CoreService(CoreService&&) = delete;
    CoreService& operator=(CoreService&&) = delete;

    /// Ensure the root object exists, start watching the model, bring up a link
    /// per configured Connector, and start the io threads.
    [[nodiscard]] Status start();

    void stop();

    /// Reconcile the model and service acks once. Called on a timer by run(),
    /// or directly by a test that drives its own clock.
    void pump();

    /// Run until stop(). For main().
    void run();

    /// Write northbound. Blocks until the owning Connectors answer or the
    /// deadline passes; one status per item, in request order.
    [[nodiscard]] std::vector<Status> write(
        std::span<const WriteTarget> items,
        std::chrono::milliseconds timeout = std::chrono::seconds{10});

    /// The live value of a tag. Served from memory, never from the archive -
    /// see value_cache.hpp for why those are deliberately different answers.
    [[nodiscard]] ValueCache& values() noexcept;

    [[nodiscard]] CoreStats stats() const;

    /// The port a given Connector link is dialling, for tests.
    [[nodiscard]] std::optional<std::uint16_t> connectorPort(ObjectId connectorId) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_CORE_SERVICE_HPP
