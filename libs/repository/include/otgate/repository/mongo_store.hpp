// The MongoDB repository backend.
//
// One database holds both the configuration model and the archive, as
// inmation's does. The public surface here is deliberately narrow and free of
// any mongocxx type: a Core, a web API or a test links against this without
// pulling the driver's headers into its own translation units, and swapping the
// backend later touches one factory call rather than every call site.
//
// Collections
// -----------
//   model.objects     one document per object, _id = ObjectId
//   model.counters    the ObjectId and configVersion allocators
//   history.samples   one document per archived value
//
// Why history.samples is NOT a time-series collection
// ---------------------------------------------------
// Time-series collections give roughly an order of magnitude better storage
// density, which for a historian is a large prize. They also forbid unique
// indexes. Idempotent writes per (objectId, sourceTime) are not optional here:
// store-and-forward replays after a reconnect and the Connector cannot know how
// much of its last batch landed, so without uniqueness a backfill silently
// duplicates samples and every aggregate over that window is wrong - in a way
// that looks entirely plausible on a trend.
//
// A wrong archive is worse than a large one, so this uses a regular collection
// whose _id is the composite {o, t, ns}. Uniqueness then comes free from the
// mandatory _id index, and a replayed sample is a no-op rather than a duplicate.

#ifndef OTGATE_REPOSITORY_MONGO_STORE_HPP
#define OTGATE_REPOSITORY_MONGO_STORE_HPP

#include <chrono>
#include <memory>
#include <string>

#include "otgate/repository/history_store.hpp"
#include "otgate/repository/model_store.hpp"

namespace otgate::repository {

struct MongoConfig {
    /// Connection string. A replica set is required for watch(): change streams
    /// read the oplog, and a standalone mongod has none. Without it the stores
    /// still work and watch() reports why it cannot.
    std::string uri{"mongodb://127.0.0.1:27017/?replicaSet=rs0"};

    std::string database{"otgate"};

    /// Applied at open() time. Short on purpose: a Core that cannot reach its
    /// repository should say so at startup rather than appear to hang.
    std::chrono::milliseconds connectTimeout{5'000};

    /// Create the collections and indexes if they are absent. Off for a
    /// read-only consumer connecting with restricted credentials.
    bool manageSchema{true};

    /// Drop archived samples older than this. Zero keeps everything, which is
    /// the default because silently deleting a plant's history is not a thing to
    /// do by default.
    std::chrono::seconds retention{0};
};

/// Owns the client pool and vends the two stores over it.
///
/// Both stores remain valid for the lifetime of the repository and no longer;
/// a Core holds the repository for the life of the process.
class MongoRepository {
public:
    /// Connects, verifies the server is reachable, and - when manageSchema is
    /// set - creates the collections and indexes.
    ///
    /// Connecting is verified here rather than lazily on first use, so a
    /// misconfigured URI surfaces at startup instead of as a confusing failure
    /// during the first plant read.
    [[nodiscard]] static Result<std::unique_ptr<MongoRepository>> open(
        const MongoConfig& config);

    ~MongoRepository();

    MongoRepository(const MongoRepository&) = delete;
    MongoRepository& operator=(const MongoRepository&) = delete;
    MongoRepository(MongoRepository&&) = delete;
    MongoRepository& operator=(MongoRepository&&) = delete;

    [[nodiscard]] ModelStore& model() noexcept;
    [[nodiscard]] HistoryStore& history() noexcept;

    /// Round-trip to the server. Used by the health endpoint.
    [[nodiscard]] Status ping();

    /// True when the deployment is a replica set, and therefore when watch()
    /// can deliver model changes. Reported rather than assumed, because the
    /// difference decides whether Connectors get live config pushes or have to
    /// poll configVersion.
    [[nodiscard]] bool supportsChangeStreams() const noexcept;

    /// Delete everything in both collections. Test fixtures and a deliberate
    /// operator-initiated reset only.
    [[nodiscard]] Status dropAll();

private:
    MongoRepository();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::repository

#endif  // OTGATE_REPOSITORY_MONGO_STORE_HPP
