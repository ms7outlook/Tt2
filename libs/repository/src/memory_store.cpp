#include "otgate/repository/memory_store.hpp"

#include <algorithm>
#include <iterator>
#include <limits>
#include <ranges>
#include <string>
#include <utility>

namespace otgate::repository {
namespace {

/// Queue a change for delivery after the lock is released.
///
/// Notifying under the lock would let a watcher call back into the store and
/// deadlock, so every mutator collects its changes and dispatches them on the
/// way out.
void enqueue(std::vector<ModelChange>& out, ChangeType type, const Object& object) {
    ModelChange change;
    change.type = type;
    change.objectId = object.id;
    change.path = object.path;
    change.configVersion = object.configVersion;
    if (type != ChangeType::Deleted) {
        change.object = object;
    }
    out.push_back(std::move(change));
}

}  // namespace

// ---------------------------------------------------------------------------
// MemoryModelStore
// ---------------------------------------------------------------------------

void MemoryModelStore::dispatch(const std::vector<ModelChange>& changes) const {
    ChangeCallback callback;
    {
        const std::lock_guard lock{mutex_};
        callback = callback_;
    }
    if (!callback) {
        return;
    }
    for (const auto& change : changes) {
        callback(change);
    }
}

Result<ObjectId> MemoryModelStore::create(const Object& object) {
    std::vector<ModelChange> changes;
    ObjectId assigned;
    {
        const std::lock_guard lock{mutex_};

        // Resolve the parent first: the containment rule and the path
        // relationship are both checked against it, and a child whose path does
        // not sit under its parent's would make the tree and the path index
        // disagree about where it lives.
        std::optional<ObjectKind> parentKind;
        if (object.parent.isValid()) {
            const auto parentIt = objects_.find(object.parent);
            if (parentIt == objects_.end()) {
                return Status{StatusCode::BadNodeIdUnknown,
                              "parent " + object.parent.toString() + " does not exist"};
            }
            parentKind = parentIt->second.kind;
            if (object.path.parent() != parentIt->second.path) {
                return Status{StatusCode::BadInvalidArgument,
                              "path " + object.path.toString() + " is not under parent " +
                                  parentIt->second.path.toString()};
            }
        } else if (object.path.depth() != 1) {
            // A root object owns exactly one segment. Anything deeper without a
            // parent id is a dangling subtree.
            return Status{StatusCode::BadInvalidArgument,
                          "object without a parent must be at the top level, got " +
                              object.path.toString()};
        }

        // Validate the object itself before checking where it is going. An
        // object missing a required property is a programming error - a UI would
        // never submit a Datasource with no driver - whereas an occupied path is
        // an ordinary user error, so the former is the more useful answer when
        // both are true. The MongoDB backend validates in the same order; the
        // shared contract suite holds them to it.
        if (const auto valid = object.validate(parentKind); !valid) {
            return valid;
        }

        if (byPath_.contains(object.path)) {
            return Status{StatusCode::BadAlreadyExists,
                          "an object already exists at " + object.path.toString()};
        }

        Object stored = object;
        stored.id = ObjectId{nextId_++};
        stored.children.clear();  // children are derived, never supplied
        stored.configVersion = ++configVersion_;

        if (object.parent.isValid()) {
            objects_.at(object.parent).children.push_back(stored.id);
        }

        assigned = stored.id;
        byPath_.emplace(stored.path, stored.id);
        const auto it = objects_.emplace(stored.id, std::move(stored)).first;
        enqueue(changes, ChangeType::Created, it->second);
    }
    dispatch(changes);
    return assigned;
}

Status MemoryModelStore::update(const Object& object) {
    std::vector<ModelChange> changes;
    {
        const std::lock_guard lock{mutex_};

        const auto it = objects_.find(object.id);
        if (it == objects_.end()) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + object.id.toString()};
        }
        Object& current = it->second;

        // Identity and position are not editable here. Changing a kind would
        // invalidate every containment decision already made about the subtree,
        // and changing a path has to rewrite descendants - that is move()'s job.
        if (object.kind != current.kind) {
            return Status{StatusCode::BadInvalidArgument,
                          "an object's kind cannot be changed after creation"};
        }
        if (!(object.path == current.path) || object.parent != current.parent) {
            return Status{StatusCode::BadInvalidArgument,
                          "use move() to change an object's path or parent"};
        }

        std::optional<ObjectKind> parentKind;
        if (current.parent.isValid()) {
            parentKind = objects_.at(current.parent).kind;
        }
        if (const auto valid = object.validate(parentKind); !valid) {
            return valid;
        }

        current.description = object.description;
        current.properties = object.properties;
        current.configVersion = ++configVersion_;
        enqueue(changes, ChangeType::Updated, current);
    }
    dispatch(changes);
    return Status::ok();
}

std::vector<ObjectId> MemoryModelStore::collectSubtree(ObjectId root) const {
    std::vector<ObjectId> order;
    std::vector<ObjectId> stack{root};
    while (!stack.empty()) {
        const ObjectId id = stack.back();
        stack.pop_back();
        const auto it = objects_.find(id);
        if (it == objects_.end()) {
            continue;
        }
        order.push_back(id);
        for (const ObjectId child : it->second.children) {
            stack.push_back(child);
        }
    }
    return order;
}

Status MemoryModelStore::remove(ObjectId objectId, bool recursive) {
    std::vector<ModelChange> changes;
    {
        const std::lock_guard lock{mutex_};

        const auto it = objects_.find(objectId);
        if (it == objects_.end()) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + objectId.toString()};
        }
        if (!it->second.children.empty() && !recursive) {
            // Orphaning a subtree would leave objects the namespace can no
            // longer reach while the historian keeps writing to them.
            return Status{StatusCode::BadInvalidState,
                          it->second.path.toString() + " has " +
                              std::to_string(it->second.children.size()) +
                              " children; pass recursive to delete them"};
        }

        const ObjectId parentId = it->second.parent;
        const auto victims = collectSubtree(objectId);
        ++configVersion_;

        // collectSubtree yields a parent before its descendants, so iterating in
        // reverse deletes every child before the parent it hung from. A watcher
        // therefore never sees a parent vanish while its children still exist.
        for (const ObjectId id : std::ranges::reverse_view(victims)) {
            const auto victim = objects_.find(id);
            if (victim == objects_.end()) {
                continue;
            }
            victim->second.configVersion = configVersion_;
            enqueue(changes, ChangeType::Deleted, victim->second);
            byPath_.erase(victim->second.path);
            objects_.erase(victim);
        }

        if (parentId.isValid()) {
            if (const auto parent = objects_.find(parentId); parent != objects_.end()) {
                std::erase(parent->second.children, objectId);
            }
        }
    }
    dispatch(changes);
    return Status::ok();
}

Status MemoryModelStore::move(ObjectId objectId, const ObjectPath& newPath) {
    std::vector<ModelChange> changes;
    {
        const std::lock_guard lock{mutex_};

        const auto it = objects_.find(objectId);
        if (it == objects_.end()) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + objectId.toString()};
        }
        const ObjectPath oldPath = it->second.path;
        if (oldPath == newPath) {
            return Status::ok();
        }
        if (byPath_.contains(newPath)) {
            return Status{StatusCode::BadAlreadyExists,
                          "an object already exists at " + newPath.toString()};
        }
        if (oldPath.contains(newPath)) {
            // Re-parenting a subtree under itself produces a cycle, and the
            // path rewrite below would not terminate meaningfully.
            return Status{StatusCode::BadInvalidArgument,
                          "cannot move " + oldPath.toString() + " beneath itself"};
        }

        // Resolve the new parent and re-check containment: a Datasource dragged
        // out from under its Connector has to be rejected, not silently allowed
        // because it was legal where it used to be.
        ObjectId newParentId;
        std::optional<ObjectKind> newParentKind;
        if (newPath.depth() > 1) {
            const auto parentIt = byPath_.find(newPath.parent());
            if (parentIt == byPath_.end()) {
                return Status{StatusCode::BadNodeIdUnknown,
                              "no object at " + newPath.parent().toString()};
            }
            newParentId = parentIt->second;
            newParentKind = objects_.at(newParentId).kind;
        }
        if (newParentKind && !canContain(*newParentKind, it->second.kind)) {
            return Status{StatusCode::BadInvalidArgument,
                          std::string{objectKindName(it->second.kind)} +
                              " may not live under " +
                              std::string{objectKindName(*newParentKind)}};
        }

        const ObjectId oldParentId = it->second.parent;
        const auto affected = collectSubtree(objectId);

        // Rebuild every descendant path BEFORE touching anything. Moving a
        // subtree can push a deep descendant past the depth or total-length
        // limit, and a move that fails halfway leaves the tree and the path
        // index disagreeing - which is unrecoverable without a restart.
        const auto oldSegments = oldPath.segments().size();
        std::vector<std::pair<ObjectId, ObjectPath>> rebuilt;
        rebuilt.reserve(affected.size());
        for (const ObjectId id : affected) {
            const Object& obj = objects_.at(id);
            // Splice: replace the old prefix with the new one, keeping the tail.
            std::vector<std::string> segments = newPath.segments();
            const auto& current = obj.path.segments();
            segments.insert(segments.end(),
                            current.begin() + static_cast<std::ptrdiff_t>(oldSegments),
                            current.end());
            auto path = ObjectPath::fromSegments(segments);
            if (!path) {
                return path.status();
            }
            rebuilt.emplace_back(id, std::move(path).value());
        }

        ++configVersion_;
        for (auto& [id, path] : rebuilt) {
            Object& obj = objects_.at(id);
            byPath_.erase(obj.path);
            obj.path = std::move(path);
            byPath_.emplace(obj.path, id);
            obj.configVersion = configVersion_;
            enqueue(changes, ChangeType::Updated, obj);
        }

        Object& moved = objects_.at(objectId);
        if (oldParentId != newParentId) {
            if (oldParentId.isValid()) {
                std::erase(objects_.at(oldParentId).children, objectId);
            }
            if (newParentId.isValid()) {
                objects_.at(newParentId).children.push_back(objectId);
            }
            moved.parent = newParentId;
        }
    }
    dispatch(changes);
    return Status::ok();
}

Status MemoryModelStore::setState(ObjectId objectId, ObjectState state,
                                  std::string_view detail) {
    std::vector<ModelChange> changes;
    {
        const std::lock_guard lock{mutex_};
        const auto it = objects_.find(objectId);
        if (it == objects_.end()) {
            return Status{StatusCode::BadNodeIdUnknown,
                          "no object with id " + objectId.toString()};
        }
        it->second.state = state;
        it->second.statusDetail = std::string{detail};
        // configVersion deliberately unchanged - see the header. Watchers are
        // still notified, because the UI tree shows state; a Connector keyed on
        // configVersion correctly treats this as nothing to re-apply.
        enqueue(changes, ChangeType::Updated, it->second);
    }
    dispatch(changes);
    return Status::ok();
}

Result<Object> MemoryModelStore::get(ObjectId objectId) {
    const std::lock_guard lock{mutex_};
    const auto it = objects_.find(objectId);
    if (it == objects_.end()) {
        return Status{StatusCode::BadNodeIdUnknown,
                      "no object with id " + objectId.toString()};
    }
    return it->second;
}

Result<Object> MemoryModelStore::getByPath(const ObjectPath& path) {
    const std::lock_guard lock{mutex_};
    const auto it = byPath_.find(path);
    if (it == byPath_.end()) {
        return Status{StatusCode::BadNodeIdUnknown, "no object at " + path.toString()};
    }
    return objects_.at(it->second);
}

Result<std::vector<Object>> MemoryModelStore::children(ObjectId parent) {
    const std::lock_guard lock{mutex_};
    const auto it = objects_.find(parent);
    if (it == objects_.end()) {
        return Status{StatusCode::BadNodeIdUnknown,
                      "no object with id " + parent.toString()};
    }
    std::vector<Object> result;
    result.reserve(it->second.children.size());
    for (const ObjectId child : it->second.children) {
        if (const auto childIt = objects_.find(child); childIt != objects_.end()) {
            result.push_back(childIt->second);
        }
    }
    std::ranges::sort(result, {}, &Object::path);
    return result;
}

Result<std::vector<Object>> MemoryModelStore::subtree(const ObjectPath& path) {
    const std::lock_guard lock{mutex_};
    const auto rootIt = byPath_.find(path);
    if (rootIt == byPath_.end()) {
        return Status{StatusCode::BadNodeIdUnknown, "no object at " + path.toString()};
    }
    std::vector<Object> result;
    for (const ObjectId id : collectSubtree(rootIt->second)) {
        result.push_back(objects_.at(id));
    }
    // Path order is hierarchy order: ObjectPath sorts a parent immediately
    // before its children.
    std::ranges::sort(result, {}, &Object::path);
    return result;
}

Result<std::vector<Object>> MemoryModelStore::query(const ModelQuery& query) {
    const std::lock_guard lock{mutex_};
    std::vector<Object> result;
    for (const auto& [id, object] : objects_) {
        if (query.kind && object.kind != *query.kind) {
            continue;
        }
        if (query.under && !query.under->contains(object.path)) {
            continue;
        }
        if (query.archivable && object.isArchivable() != *query.archivable) {
            continue;
        }
        if (query.connector) {
            // "Assigned to this Connector" means "somewhere beneath it", which
            // is how the Core decides what to push on a Connector session.
            const auto connectorIt = objects_.find(*query.connector);
            if (connectorIt == objects_.end() ||
                !connectorIt->second.path.contains(object.path)) {
                continue;
            }
        }
        result.push_back(object);
    }
    std::ranges::sort(result, {}, &Object::path);
    if (query.limit > 0 && result.size() > query.limit) {
        result.resize(query.limit);
    }
    return result;
}

Result<bool> MemoryModelStore::exists(const ObjectPath& path) {
    const std::lock_guard lock{mutex_};
    return byPath_.contains(path);
}

Result<std::uint64_t> MemoryModelStore::currentConfigVersion() {
    const std::lock_guard lock{mutex_};
    return configVersion_;
}

Status MemoryModelStore::watch(ChangeCallback callback) {
    if (!callback) {
        return Status{StatusCode::BadInvalidArgument, "callback is empty"};
    }
    const std::lock_guard lock{mutex_};
    if (callback_) {
        return Status{StatusCode::BadInvalidState, "a watcher is already registered"};
    }
    callback_ = std::move(callback);
    return Status::ok();
}

Status MemoryModelStore::unwatch() {
    const std::lock_guard lock{mutex_};
    callback_ = nullptr;
    return Status::ok();
}

std::size_t MemoryModelStore::size() const {
    const std::lock_guard lock{mutex_};
    return objects_.size();
}

// ---------------------------------------------------------------------------
// MemoryHistoryStore
// ---------------------------------------------------------------------------

Status MemoryHistoryStore::write(std::span<const HistorySample> samples) {
    const std::lock_guard lock{mutex_};
    for (const auto& sample : samples) {
        if (!sample.objectId.isValid()) {
            return Status{StatusCode::BadInvalidArgument,
                          "history sample has no object id"};
        }
        if (sample.vqt.sourceTime.isNone()) {
            // Without a source time the sample cannot be placed on a trend, and
            // it would collide with every other timeless sample for this tag.
            return Status{StatusCode::BadInvalidTimestamp,
                          "history sample has no source timestamp"};
        }
        series_[sample.objectId].insert_or_assign(sample.vqt.sourceTime, sample.vqt);
    }
    return Status::ok();
}

Result<HistoryPage> MemoryHistoryStore::readRaw(const RawQuery& query) {
    const std::lock_guard lock{mutex_};

    HistoryPage page;
    const auto seriesIt = series_.find(query.objectId);
    if (seriesIt == series_.end()) {
        return page;  // an unarchived tag is empty, not an error
    }
    const Series& series = seriesIt->second;

    // `after` is an exclusive lower bound used to continue a page; in descending
    // order it is an exclusive UPPER bound, because the cursor always points at
    // the last sample already delivered.
    const auto accept = [&](const VQT& vqt) {
        return query.includeBad || vqt.isGood() || vqt.isUncertain();
    };
    const std::size_t limit =
        query.limit > 0 ? query.limit : std::numeric_limits<std::size_t>::max();

    if (!query.descending) {
        auto begin = series.lower_bound(query.range.start);
        if (query.after) {
            begin = series.upper_bound(std::max(*query.after, query.range.start));
        }
        for (auto it = begin; it != series.end() && it->first < query.range.end; ++it) {
            if (!accept(it->second)) {
                continue;
            }
            if (page.samples.size() == limit) {
                page.nextCursor = page.samples.back().vqt.sourceTime;
                break;
            }
            page.samples.push_back(HistorySample{query.objectId, it->second});
        }
    } else {
        auto end = series.lower_bound(query.range.end);
        if (query.after) {
            end = series.lower_bound(std::min(*query.after, query.range.end));
        }
        for (auto it = end; it != series.begin();) {
            --it;
            if (it->first < query.range.start) {
                break;
            }
            if (!accept(it->second)) {
                continue;
            }
            if (page.samples.size() == limit) {
                page.nextCursor = page.samples.back().vqt.sourceTime;
                break;
            }
            page.samples.push_back(HistorySample{query.objectId, it->second});
        }
    }

    return page;
}

Result<std::vector<AggregateBin>> MemoryHistoryStore::readAggregate(
    const AggregateQuery& query) {
    std::vector<HistorySample> samples;
    std::optional<HistorySample> prior;
    {
        const std::lock_guard lock{mutex_};
        const auto seriesIt = series_.find(query.objectId);
        if (seriesIt != series_.end()) {
            const Series& series = seriesIt->second;

            // The value holding at the start of the window, which is what lets
            // the first bin be time-weighted correctly instead of starting from
            // nothing. Exception-reported data routinely has no sample inside
            // the window's leading minutes.
            if (const auto it = series.lower_bound(query.range.start);
                it != series.begin()) {
                const auto before = std::prev(it);
                prior = HistorySample{query.objectId, before->second};
            }

            for (auto it = series.lower_bound(query.range.start);
                 it != series.end() && it->first < query.range.end; ++it) {
                samples.push_back(HistorySample{query.objectId, it->second});
            }
        }
    }
    // Bad samples are passed through deliberately: computeAggregate needs them
    // to see a gap in coverage, which is how PercentGood and the Uncertain
    // aggregate quality come out right.
    return computeAggregate(samples, query, prior);
}

Result<std::optional<HistorySample>> MemoryHistoryStore::readValueAt(ObjectId objectId,
                                                                     Timestamp at) {
    const std::lock_guard lock{mutex_};
    const auto seriesIt = series_.find(objectId);
    if (seriesIt == series_.end()) {
        return std::optional<HistorySample>{};
    }
    const Series& series = seriesIt->second;
    const auto it = series.upper_bound(at);
    if (it == series.begin()) {
        return std::optional<HistorySample>{};
    }
    const auto atOrBefore = std::prev(it);
    return std::optional{HistorySample{objectId, atOrBefore->second}};
}

Result<SeriesInfo> MemoryHistoryStore::seriesInfo(ObjectId objectId) {
    const std::lock_guard lock{mutex_};
    SeriesInfo info;
    info.objectId = objectId;
    const auto seriesIt = series_.find(objectId);
    if (seriesIt == series_.end() || seriesIt->second.empty()) {
        return info;
    }
    info.sampleCount = seriesIt->second.size();
    info.firstSample = seriesIt->second.begin()->first;
    info.lastSample = std::prev(seriesIt->second.end())->first;
    return info;
}

Status MemoryHistoryStore::erase(ObjectId objectId, TimeRange range) {
    const std::lock_guard lock{mutex_};
    const auto seriesIt = series_.find(objectId);
    if (seriesIt == series_.end()) {
        return Status::ok();
    }
    Series& series = seriesIt->second;
    series.erase(series.lower_bound(range.start), series.lower_bound(range.end));
    if (series.empty()) {
        series_.erase(seriesIt);
    }
    return Status::ok();
}

Status MemoryHistoryStore::flush() {
    return Status::ok();  // nothing is buffered
}

std::size_t MemoryHistoryStore::sampleCount() const {
    const std::lock_guard lock{mutex_};
    std::size_t total = 0;
    for (const auto& [id, series] : series_) {
        total += series.size();
    }
    return total;
}

void MemoryHistoryStore::clear() {
    const std::lock_guard lock{mutex_};
    series_.clear();
}

}  // namespace otgate::repository
