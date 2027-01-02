// The enforcement point.
//
// One class, wrapping any ModelStore. Not a check inside each backend, and not
// a check at each call site, for a reason the plan states and this file exists
// to honour: permissions and audit must be enforced at a single choke point or
// they can be bypassed, and every writer built before the choke point exists
// has to be revisited afterwards - which is how a security retrofit misses one.
//
// Right now there are two ModelStore backends (in-memory and MongoDB) and three
// more writers still to be built (discovery, the Lua host, the Web API). Each of
// those would otherwise need its own check. Wrapping the store instead means
// they get enforcement by construction, and a new backend gets it for free.
//
// WHY A DECORATOR AND NOT A PARAMETER. The alternative is passing an Identity
// into every ModelStore call. That changes a frozen-ish interface, leaves the
// unguarded methods reachable, and gives every caller the chance to pass the
// wrong identity - including a service identity where a user's should have
// been. Binding the identity at construction instead means a guarded store IS
// a caller's view of the model: there is no way to hold one and ask a question
// as somebody else.
//
// The Core therefore builds one per authenticated session and hands out nothing
// else. The unguarded store stays inside the Core's own construction path,
// where `ensureRoot()` and the integration tests can still reach it.

#ifndef OTGATE_ACCESS_GUARDED_MODEL_STORE_HPP
#define OTGATE_ACCESS_GUARDED_MODEL_STORE_HPP

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "otgate/access/audit.hpp"
#include "otgate/access/effective.hpp"
#include "otgate/repository/model_store.hpp"

namespace otgate::access {

/// Where the access-control entries come from.
///
/// A function rather than a container, because the entries live in the model
/// itself (under Profile objects) and change while the gateway runs. Called on
/// every decision; an implementation that reads MongoDB each time would be
/// unusable, so the Core caches and invalidates on the model change stream.
///
/// Returning the entries by value is deliberate: a reference into a cache that
/// a change stream may replace mid-decision is a use-after-free waiting for a
/// busy day.
using PolicyProvider = std::function<std::vector<AccessControlEntry>()>;

/// Supplies the current time. Injected so the audit trail is testable without
/// waiting, and so every entry in one operation shares one timestamp.
using Clock = std::function<Timestamp()>;

/// Configuration for one guarded view of the model.
struct GuardConfig {
    /// Who is asking. Bound for the life of the object.
    Identity identity;

    /// Whether reads are audited as well as writes.
    ///
    /// Off by default, and that is a considered default rather than a lazy one:
    /// a gateway serving an ERP answers thousands of reads a second, and an
    /// audit entry per read would cost more storage than the history it is
    /// auditing. Configuration changes, value writes and everything
    /// `alwaysAudited` names are recorded regardless of this flag.
    bool auditReads{false};

    /// Whether a refused attempt is recorded. On by default: a trail that holds
    /// only successes cannot answer "did anybody try", which is the question
    /// asked after an incident.
    bool auditRefusals{true};
};

/// A ModelStore that enforces permissions and records an audit trail.
///
/// Read methods FILTER rather than fail where filtering is meaningful: a
/// `children()` call returns the children the caller may browse, because
/// returning an error for a subtree that contains one forbidden object would
/// make the whole tree unusable, and returning the forbidden object's existence
/// would defeat the Browse permission. A direct `get()` of a forbidden object
/// fails, because there is nothing to filter.
class GuardedModelStore final : public repository::ModelStore {
public:
    /// @param inner   the real store. Must outlive this object.
    /// @param audit   where entries go. Must outlive this object.
    /// @param policy  supplies the current access-control entries.
    /// @param clock   supplies the current time.
    GuardedModelStore(repository::ModelStore& inner, AuditSink& audit,
                      PolicyProvider policy, Clock clock, GuardConfig config);

    ~GuardedModelStore() override;

    GuardedModelStore(const GuardedModelStore&) = delete;
    GuardedModelStore& operator=(const GuardedModelStore&) = delete;
    GuardedModelStore(GuardedModelStore&&) = delete;
    GuardedModelStore& operator=(GuardedModelStore&&) = delete;

    // --- Writes ------------------------------------------------------------

    /// Requires Create on the PARENT. The object being created does not exist
    /// yet and so carries no permissions of its own.
    [[nodiscard]] Result<ObjectId> create(const Object& object) override;

    /// Requires ModifyConfig on the object.
    [[nodiscard]] Status update(const Object& object) override;

    /// Requires Delete on the object and, when @p recursive, on every
    /// descendant. Checked before anything is removed: a partial delete that
    /// stopped halfway at a forbidden child would leave the tree in a state
    /// nobody asked for.
    [[nodiscard]] Status remove(ObjectId objectId, bool recursive) override;

    /// Requires ModifyConfig on the object, Delete at its old location and
    /// Create at the new one - a move is a delete and a create as far as the
    /// namespace is concerned, and an access model that charged only for one of
    /// them would let a caller relocate an object into a subtree they may write
    /// and edit it there.
    [[nodiscard]] Status move(ObjectId objectId, const ObjectPath& newPath) override;

    /// Requires ModifyConfig. State is runtime rather than configuration, but
    /// disabling an object stops data flowing from a plant, so it is not a read.
    [[nodiscard]] Status setState(ObjectId objectId, ObjectState state,
                                  std::string_view detail) override;

    // --- Reads ---------------------------------------------------------------

    /// Requires ReadConfig. Fails with BadUserAccessDenied when refused.
    [[nodiscard]] Result<Object> get(ObjectId objectId) override;

    /// Requires ReadConfig. Fails with BadNodeIdUnknown - NOT
    /// BadUserAccessDenied - when the caller may not browse the path, so that
    /// probing paths cannot map a plant the caller may not see.
    [[nodiscard]] Result<Object> getByPath(const ObjectPath& path) override;

    /// Filtered to children the caller may Browse.
    [[nodiscard]] Result<std::vector<Object>> children(ObjectId parent) override;

    /// Filtered to objects the caller may Browse.
    [[nodiscard]] Result<std::vector<Object>> subtree(const ObjectPath& path) override;

    /// Filtered to objects the caller may Browse. Note that `limit` then applies
    /// to what the caller may see, not to what the store holds: a query for 10
    /// objects returns 10 visible ones where they exist, rather than 10 rows of
    /// which 7 were removed.
    [[nodiscard]] Result<std::vector<Object>> query(
        const repository::ModelQuery& query) override;

    /// Answers false for a path the caller may not Browse, whether or not it
    /// exists. The honest answer would be a disclosure.
    [[nodiscard]] Result<bool> exists(const ObjectPath& path) override;

    /// Unrestricted. A version number discloses that the model changed, not
    /// what changed, and a Connector needs it to converge after a disconnect.
    [[nodiscard]] Result<std::uint64_t> currentConfigVersion() override;

    // --- Change notification ---------------------------------------------------

    /// Delivers only changes to objects the caller may Browse.
    ///
    /// The filter is applied in the callback, on the change-stream thread. That
    /// is the one place it can be applied: a Connector subscribing to its own
    /// subtree would otherwise learn about every edit in the plant.
    [[nodiscard]] Status watch(repository::ChangeCallback callback) override;

    [[nodiscard]] Status unwatch() override;

    // --- Introspection -------------------------------------------------------

    /// What the bound identity may do to @p path. For the UI, which greys out
    /// what a user may not do rather than letting them try and be refused.
    [[nodiscard]] Decision permissionsFor(const ObjectPath& path) const;

    /// How many operations this view refused. For tests and for the health
    /// monitor: a sudden rise is either a misconfiguration or an attack, and
    /// either is worth a counter.
    [[nodiscard]] std::uint64_t refusals() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::access

#endif  // OTGATE_ACCESS_GUARDED_MODEL_STORE_HPP
