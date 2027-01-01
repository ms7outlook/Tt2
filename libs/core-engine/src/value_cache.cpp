#include "otgate/core/value_cache.hpp"

#include <mutex>
#include <shared_mutex>

namespace otgate::core {

void ValueCache::set(ObjectId objectId, const VQT& value) {
    const std::unique_lock lock{mutex_};
    values_[objectId] = value;
}

void ValueCache::setMany(std::span<const std::pair<ObjectId, VQT>> values) {
    // One lock for the whole batch. A value batch carrying 1,000 samples would
    // otherwise take and release the writer lock 1,000 times, and every one of
    // those excludes every northbound reader.
    const std::unique_lock lock{mutex_};
    for (const auto& [objectId, value] : values) {
        values_[objectId] = value;
    }
}

std::optional<VQT> ValueCache::get(ObjectId objectId) const {
    const std::shared_lock lock{mutex_};
    const auto entry = values_.find(objectId);
    if (entry == values_.end()) {
        return std::nullopt;
    }
    return entry->second;
}

std::vector<std::optional<VQT>> ValueCache::getMany(
    std::span<const ObjectId> objectIds) const {
    std::vector<std::optional<VQT>> result;
    result.reserve(objectIds.size());

    const std::shared_lock lock{mutex_};
    for (const ObjectId objectId : objectIds) {
        const auto entry = values_.find(objectId);
        result.push_back(entry == values_.end() ? std::nullopt
                                                : std::optional<VQT>{entry->second});
    }
    return result;
}

void ValueCache::forget(ObjectId objectId) {
    const std::unique_lock lock{mutex_};
    values_.erase(objectId);
}

void ValueCache::clear() {
    const std::unique_lock lock{mutex_};
    values_.clear();
}

std::size_t ValueCache::size() const {
    const std::shared_lock lock{mutex_};
    return values_.size();
}

void ValueCache::markStale(std::span<const ObjectId> objectIds, StatusCode quality) {
    const std::unique_lock lock{mutex_};
    for (const ObjectId objectId : objectIds) {
        const auto entry = values_.find(objectId);
        if (entry == values_.end()) {
            // Nothing cached yet. Inserting a bad-quality placeholder would
            // invent a reading for a tag that has never reported, and a
            // northbound client cannot tell that from a real one.
            continue;
        }
        // The value is kept and only the quality is downgraded: "last known
        // 21.5, uncertain" beats "unknown" for anyone watching a control room
        // screen. serverTime is left alone too - the gateway did not observe
        // anything new, and moving it would make a stale value look fresh to
        // anything that measures age from serverTime.
        entry->second.quality = quality;
    }
}

}  // namespace otgate::core
