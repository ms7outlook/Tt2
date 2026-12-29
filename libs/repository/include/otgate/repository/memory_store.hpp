// In-memory ModelStore and HistoryStore.
//
// These are not test doubles that imitate the real thing badly. They are the
// reference implementations of both contracts: every rule the MongoDB backends
// must enforce - the containment rules, path uniqueness, configVersion
// semantics, idempotent history writes - is implemented here once, in code that
// runs in microseconds under a unit test. The MongoDB backends are then checked
// against the same suite, so a divergence shows up as a failing test rather
// than as a subtly wrong archive six months later.
//
// They are also genuinely useful at runtime: a small gateway serving a single
// panel has no business running a MongoDB replica set, and `otgate-core` can
// use these with history retained only in RAM.

#ifndef OTGATE_REPOSITORY_MEMORY_STORE_HPP
#define OTGATE_REPOSITORY_MEMORY_STORE_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "otgate/repository/history_store.hpp"
#include "otgate/repository/model_store.hpp"

namespace otgate::repository {

class MemoryModelStore final : public ModelStore {
public:
    [[nodiscard]] Result<ObjectId> create(const Object& object) override;
    [[nodiscard]] Status update(const Object& object) override;
    [[nodiscard]] Status remove(ObjectId objectId, bool recursive) override;
    [[nodiscard]] Status move(ObjectId objectId, const ObjectPath& newPath) override;
    [[nodiscard]] Status setState(ObjectId objectId, ObjectState state,
                                  std::string_view detail) override;

    [[nodiscard]] Result<Object> get(ObjectId objectId) override;
    [[nodiscard]] Result<Object> getByPath(const ObjectPath& path) override;
    [[nodiscard]] Result<std::vector<Object>> children(ObjectId parent) override;
    [[nodiscard]] Result<std::vector<Object>> subtree(const ObjectPath& path) override;
    [[nodiscard]] Result<std::vector<Object>> query(const ModelQuery& query) override;
    [[nodiscard]] Result<bool> exists(const ObjectPath& path) override;
    [[nodiscard]] Result<std::uint64_t> currentConfigVersion() override;

    [[nodiscard]] Status watch(ChangeCallback callback) override;
    [[nodiscard]] Status unwatch() override;

    /// Number of objects held. Diagnostics and tests.
    [[nodiscard]] std::size_t size() const;

private:
    /// Collect @p root and all its descendants, deepest last.
    [[nodiscard]] std::vector<ObjectId> collectSubtree(ObjectId root) const;

    /// Queue a notification. Callbacks are invoked by the caller AFTER the lock
    /// is released: the contract says a callback must not re-enter the store,
    /// but holding the lock across arbitrary user code would also serialise the
    /// entire model behind the slowest watcher.
    void dispatch(const std::vector<ModelChange>& changes) const;

    mutable std::mutex mutex_;
    std::unordered_map<ObjectId, Object> objects_;
    std::unordered_map<ObjectPath, ObjectId> byPath_;
    ObjectId::value_type nextId_{1};
    std::uint64_t configVersion_{0};
    ChangeCallback callback_;
};

class MemoryHistoryStore final : public HistoryStore {
public:
    [[nodiscard]] Status write(std::span<const HistorySample> samples) override;
    [[nodiscard]] Result<HistoryPage> readRaw(const RawQuery& query) override;
    [[nodiscard]] Result<std::vector<AggregateBin>> readAggregate(
        const AggregateQuery& query) override;
    [[nodiscard]] Result<std::optional<HistorySample>> readValueAt(ObjectId objectId,
                                                                   Timestamp at) override;
    [[nodiscard]] Result<SeriesInfo> seriesInfo(ObjectId objectId) override;
    [[nodiscard]] Status erase(ObjectId objectId, TimeRange range) override;
    [[nodiscard]] Status flush() override;

    /// Total samples across all series. Capacity checks in tests.
    [[nodiscard]] std::size_t sampleCount() const;

    /// Drop everything.
    void clear();

private:
    /// Keyed by sourceTime, which is what makes write() idempotent for free:
    /// a replayed store-and-forward batch overwrites rather than duplicates.
    using Series = std::map<Timestamp, VQT>;

    mutable std::mutex mutex_;
    std::map<ObjectId, Series> series_;
};

}  // namespace otgate::repository

#endif  // OTGATE_REPOSITORY_MEMORY_STORE_HPP
