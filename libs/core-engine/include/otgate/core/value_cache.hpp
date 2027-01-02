// The current value of every tag.
//
// Exists so that a northbound read does not become a database query. An OPC UA
// client with 5,000 monitored items polling at one second is 5,000 reads a
// second; served from MongoDB that is a load the database should never see, and
// the answer would be wrong anyway - the archive holds what was STORED, and with
// a deadband configured the newest stored sample can be minutes behind the
// newest observed one. A live read must answer with what the device last said,
// not with what the historian last kept.
//
// So this is the authority for "now" and the historian is the authority for
// "then", and they are deliberately different stores with different contents.
// Both the UA server (step 7) and the REST API (step 11) read here, which is
// also what stops those two from disagreeing with each other.
//
// THREADING: written from the ingestion path, read from northbound threads that
// are not the same threads. Guarded by a shared_mutex - many concurrent readers
// and a single writer is exactly the access pattern, and readers must never
// block each other or a UA server's publish cycle stalls behind a value update.

#ifndef OTGATE_CORE_VALUE_CACHE_HPP
#define OTGATE_CORE_VALUE_CACHE_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include "otgate/model/object.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate::core {

class ValueCache {
public:
    /// Store a value, unconditionally. Called for every sample that arrives,
    /// including ones the deadband will refuse to archive: a suppressed sample
    /// is still the current value, and a northbound client asking for it must
    /// get the fresh number rather than the last one that happened to be
    /// interesting enough to store.
    void set(ObjectId objectId, const VQT& value);

    void setMany(std::span<const std::pair<ObjectId, VQT>> values);

    [[nodiscard]] std::optional<VQT> get(ObjectId objectId) const;

    /// Read many at once, in request order, so a northbound read of 500 tags
    /// takes one lock rather than 500. Absent objects come back as nullopt
    /// rather than being omitted - a caller matching results to requests by
    /// position cannot tolerate a short answer.
    [[nodiscard]] std::vector<std::optional<VQT>> getMany(
        std::span<const ObjectId> objectIds) const;

    void forget(ObjectId objectId);
    void clear();

    [[nodiscard]] std::size_t size() const;

    /// Mark every cached value as stale with the given quality, keeping the
    /// value itself.
    ///
    /// What a Connector going offline means for its tags. The alternative -
    /// leaving them Good - tells a northbound client a number is live when its
    /// source has been unreachable for an hour, which is the single most
    /// dangerous thing a gateway can do: an operator trusts a Good quality.
    /// The value is kept rather than nulled because "last known 21.5, uncertain"
    /// is more useful to a control room than "unknown".
    void markStale(std::span<const ObjectId> objectIds, StatusCode quality);

private:
    mutable std::shared_mutex mutex_;
    std::unordered_map<ObjectId, VQT> values_;
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_VALUE_CACHE_HPP
