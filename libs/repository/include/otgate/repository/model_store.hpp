// ModelStore - the configuration model.
//
// Holds the object tree and notifies watchers when it changes. The change
// notification is not a convenience: it is how a Core pushes configuration
// deltas to its Connectors. A Connector is zero-configuration by design, so
// every edit an engineer makes in the UI has to reach the plant floor through
// this path.

#ifndef OTGATE_REPOSITORY_MODEL_STORE_HPP
#define OTGATE_REPOSITORY_MODEL_STORE_HPP

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/object_path.hpp"

namespace otgate::repository {

enum class ChangeType : std::uint8_t { Created, Updated, Deleted };

struct ModelChange {
    ChangeType type{ChangeType::Updated};
    ObjectId objectId;
    ObjectPath path;

    /// The object after the change. Absent for Deleted.
    std::optional<Object> object;

    /// configVersion after the change. A Connector compares this against what
    /// it holds, so a Connector that missed an update while disconnected
    /// converges on reconnect rather than running stale indefinitely.
    std::uint64_t configVersion{0};
};

using ChangeCallback = std::function<void(const ModelChange&)>;

/// Criteria for a model query. All set fields must match.
struct ModelQuery {
    std::optional<ObjectKind> kind;

    /// Restrict to this subtree, inclusive of the root itself.
    std::optional<ObjectPath> under;

    /// Only objects assigned to this Connector - what the Core sends to one
    /// Connector on connect.
    std::optional<ObjectId> connector;

    /// Only objects marked for archiving.
    std::optional<bool> archivable;

    std::size_t limit{0};  ///< 0 means unlimited
};

class ModelStore {
public:
    virtual ~ModelStore() = default;

    ModelStore() = default;
    ModelStore(const ModelStore&) = delete;
    ModelStore& operator=(const ModelStore&) = delete;
    ModelStore(ModelStore&&) = delete;
    ModelStore& operator=(ModelStore&&) = delete;

    // --- Writes ------------------------------------------------------------

    /// Create an object, assigning its id. Validates the object and the
    /// parent/child rule before anything is persisted.
    ///
    /// Fails with BadAlreadyExists if the path is taken: two objects at one
    /// path would make path lookup ambiguous, and the UI addresses by path.
    [[nodiscard]] virtual Result<ObjectId> create(const Object& object) = 0;

    /// Replace an object's configuration, bumping configVersion.
    /// Fails with BadNodeIdUnknown if it does not exist.
    [[nodiscard]] virtual Status update(const Object& object) = 0;

    /// Delete an object. Without @p recursive, fails with BadInvalidState when
    /// it has children - silently orphaning a subtree would leave objects the
    /// namespace can no longer reach but the historian still writes to.
    [[nodiscard]] virtual Status remove(ObjectId objectId, bool recursive) = 0;

    /// Move or rename a subtree, rewriting descendant paths.
    ///
    /// Ids are untouched, which is the whole point of keying history on id:
    /// renaming a plant area is routine, and it must not disturb the archive.
    [[nodiscard]] virtual Status move(ObjectId objectId, const ObjectPath& newPath) = 0;

    /// Record runtime state. Separate from update() because state changes are
    /// frequent and must not bump configVersion - otherwise a flapping device
    /// would trigger a configuration push to every Connector on each transition.
    [[nodiscard]] virtual Status setState(ObjectId objectId, ObjectState state,
                                          std::string_view detail) = 0;

    // --- Reads ---------------------------------------------------------------

    [[nodiscard]] virtual Result<Object> get(ObjectId objectId) = 0;
    [[nodiscard]] virtual Result<Object> getByPath(const ObjectPath& path) = 0;
    [[nodiscard]] virtual Result<std::vector<Object>> children(ObjectId parent) = 0;

    /// Everything beneath @p path, inclusive, in hierarchy order.
    [[nodiscard]] virtual Result<std::vector<Object>> subtree(const ObjectPath& path) = 0;

    [[nodiscard]] virtual Result<std::vector<Object>> query(const ModelQuery& query) = 0;

    [[nodiscard]] virtual Result<bool> exists(const ObjectPath& path) = 0;

    /// Highest configVersion in the store. Lets a Connector ask "is anything
    /// new?" with one cheap call instead of diffing its whole subtree.
    [[nodiscard]] virtual Result<std::uint64_t> currentConfigVersion() = 0;

    // --- Change notification ---------------------------------------------------

    /// Start delivering changes to @p callback on a background thread.
    ///
    /// Callbacks must not call back into the store: the implementation may hold
    /// a lock, and the MongoDB backend runs this off a change stream cursor
    /// whose thread must keep draining. Post work elsewhere instead.
    [[nodiscard]] virtual Status watch(ChangeCallback callback) = 0;

    [[nodiscard]] virtual Status unwatch() = 0;
};

}  // namespace otgate::repository

#endif  // OTGATE_REPOSITORY_MODEL_STORE_HPP
