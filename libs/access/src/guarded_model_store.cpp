#include "otgate/access/guarded_model_store.hpp"

#include <atomic>
#include <mutex>
#include <utility>

#include "otgate/common/log.hpp"

namespace otgate::access {

using repository::ChangeCallback;
using repository::ModelChange;
using repository::ModelQuery;
using repository::ModelStore;

struct GuardedModelStore::Impl {
    ModelStore& inner;
    AuditSink& audit;
    PolicyProvider policy;
    Clock clock;
    GuardConfig config;

    std::atomic<std::uint64_t> refusals{0};

    /// Guards `userCallback`. The change-stream thread reads it while the
    /// owning thread may be replacing it in watch()/unwatch().
    std::mutex callbackMutex;
    ChangeCallback userCallback;

    Impl(ModelStore& innerStore, AuditSink& auditSink, PolicyProvider policyProvider,
         Clock clockSource, GuardConfig guardConfig)
        : inner(innerStore),
          audit(auditSink),
          policy(std::move(policyProvider)),
          clock(std::move(clockSource)),
          config(std::move(guardConfig)) {}

    [[nodiscard]] Decision decide(const ObjectPath& path, Permission wanted) const {
        return check(config.identity, path, wanted, policy());
    }

    /// Record one decision, honouring the auditReads / auditRefusals policy.
    ///
    /// Returns the Status the CALLER must propagate. A failure to record an
    /// always-audited action is fatal to the operation: a permission change
    /// that happened but was not recorded is indistinguishable, afterwards,
    /// from one made secretly.
    [[nodiscard]] Status note(AuditAction action, const ObjectPath& path,
                              Permission required, const Decision& decision,
                              std::optional<ObjectId> objectId = {},
                              std::string detail = {},
                              StatusCode outcome = StatusCode::Good) {
        const bool permitted = contains(decision.granted, required);

        if (!permitted) {
            refusals.fetch_add(1, std::memory_order_relaxed);
        }

        const bool mandatory = alwaysAudited(action);
        const bool isRead =
            action == AuditAction::ReadConfig || action == AuditAction::Browse ||
            action == AuditAction::ReadValue || action == AuditAction::ReadHistory;

        if (!mandatory) {
            if (!permitted && !config.auditRefusals) {
                return Status::ok();
            }
            if (permitted && isRead && !config.auditReads) {
                return Status::ok();
            }
        }

        AuditEntry entry =
            auditFor(config.identity, action, path, required, decision, clock());
        entry.objectId = objectId;
        entry.detail = std::move(detail);
        entry.outcome = outcome;

        const Status recorded = audit.record(entry);
        if (recorded.isGood()) {
            return Status::ok();
        }

        if (mandatory) {
            // Refused rather than logged-and-continued. This is the one place
            // where an audit failure must stop the work.
            OTGATE_ERROR(
                "audit: refusing {} on {} because the entry could not be recorded: {}",
                auditActionName(action), path.toString(), recorded.toString());
            return Status{
                StatusCode::BadInternalError,
                "the audit entry for this operation could not be recorded, so the "
                "operation was refused"};
        }

        // For everything else, losing an entry must not lose the plant's data.
        // Loud, because a trail with holes needs to be visibly broken rather
        // than quietly incomplete.
        OTGATE_ERROR("audit: failed to record {} on {}: {}", auditActionName(action),
                     path.toString(), recorded.toString());
        return Status::ok();
    }

    /// The refusal a caller sees. Names the permission and, when a rule refused
    /// it rather than nothing granting it, says so - those are operationally
    /// very different and the message is what an engineer reads first.
    [[nodiscard]] static Status denied(Permission wanted, const Decision& decision,
                                       const ObjectPath& path) {
        std::string detail = "requires ";
        detail += permissionNames(wanted);
        detail += " on ";
        detail += path.toString();

        if (decision.deniedExplicitly && decision.decidedBy.has_value()) {
            detail += "; refused by a Deny on profile ";
            detail += *decision.decidedBy;
            if (decision.decidedAt.has_value()) {
                detail += " at ";
                detail += decision.decidedAt->toString();
            }
        } else {
            detail += "; held ";
            detail += permissionNames(decision.granted);
        }

        return Status{StatusCode::BadUserAccessDenied, detail};
    }

    /// Whether the bound identity may see @p path at all.
    [[nodiscard]] bool visible(const ObjectPath& path) const {
        return allows(decide(path, Permission::Browse), Permission::Browse);
    }
};

GuardedModelStore::GuardedModelStore(ModelStore& inner, AuditSink& audit,
                                     PolicyProvider policy, Clock clock,
                                     GuardConfig config)
    : impl_(std::make_unique<Impl>(inner, audit, std::move(policy), std::move(clock),
                                   std::move(config))) {}

GuardedModelStore::~GuardedModelStore() {
    // Best effort: a destructor cannot report, and leaving the inner store
    // calling into a freed callback is worse than an ignored status.
    static_cast<void>(impl_->inner.unwatch());
}

// --- Writes ----------------------------------------------------------------

Result<ObjectId> GuardedModelStore::create(const Object& object) {
    // Create is held on the PARENT: the object does not exist yet, so it can
    // carry no permissions of its own.
    const ObjectPath parent = object.path.parent();
    const Decision decision = impl_->decide(parent, Permission::Create);

    if (!allows(decision, Permission::Create)) {
        Status audited = impl_->note(AuditAction::Create, object.path, Permission::Create,
                                     decision, {}, "parent " + parent.toString());
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::Create, decision, parent);
    }

    Result<ObjectId> created = impl_->inner.create(object);

    Status audited =
        impl_->note(AuditAction::Create, object.path, Permission::Create, decision,
                    created ? std::optional<ObjectId>{*created} : std::nullopt,
                    std::string{objectKindName(object.kind)},
                    created ? StatusCode::Good : created.code());
    if (!audited.isGood()) {
        return audited;
    }

    return created;
}

Status GuardedModelStore::update(const Object& object) {
    const Decision decision = impl_->decide(object.path, Permission::ModifyConfig);

    if (!allows(decision, Permission::ModifyConfig)) {
        Status audited = impl_->note(AuditAction::Update, object.path,
                                     Permission::ModifyConfig, decision, object.id);
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::ModifyConfig, decision, object.path);
    }

    Status updated = impl_->inner.update(object);

    Status audited =
        impl_->note(AuditAction::Update, object.path, Permission::ModifyConfig, decision,
                    object.id, {}, updated.code());
    if (!audited.isGood()) {
        return audited;
    }

    return updated;
}

Status GuardedModelStore::remove(ObjectId objectId, bool recursive) {
    // The object's own path has to come from the inner store, unguarded: the
    // caller gave an id, and refusing to look it up would make the permission
    // check impossible. Reading it here discloses nothing, because nothing is
    // returned to the caller unless the delete is permitted.
    const Result<Object> target = impl_->inner.get(objectId);
    if (!target) {
        return target.status();
    }

    const Decision decision = impl_->decide(target->path, Permission::Delete);
    if (!allows(decision, Permission::Delete)) {
        Status audited = impl_->note(AuditAction::Delete, target->path,
                                     Permission::Delete, decision, objectId);
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::Delete, decision, target->path);
    }

    if (recursive) {
        // Every descendant, checked BEFORE anything is removed. A partial
        // delete that stopped halfway at a forbidden child would leave the tree
        // in a state nobody asked for and that no single operation can undo.
        const Result<std::vector<Object>> descendants =
            impl_->inner.subtree(target->path);
        if (!descendants) {
            return descendants.status();
        }
        for (const auto& descendant : *descendants) {
            const Decision child = impl_->decide(descendant.path, Permission::Delete);
            if (allows(child, Permission::Delete)) {
                continue;
            }
            Status audited =
                impl_->note(AuditAction::Delete, descendant.path, Permission::Delete,
                            child, descendant.id,
                            "blocked a recursive delete of " + target->path.toString());
            if (!audited.isGood()) {
                return audited;
            }
            return Impl::denied(Permission::Delete, child, descendant.path);
        }
    }

    Status removed = impl_->inner.remove(objectId, recursive);

    Status audited =
        impl_->note(AuditAction::Delete, target->path, Permission::Delete, decision,
                    objectId, recursive ? "recursive" : "", removed.code());
    if (!audited.isGood()) {
        return audited;
    }

    return removed;
}

Status GuardedModelStore::move(ObjectId objectId, const ObjectPath& newPath) {
    const Result<Object> target = impl_->inner.get(objectId);
    if (!target) {
        return target.status();
    }

    // A move is a delete and a create as far as the namespace is concerned.
    // Charging for only one of them would let a caller relocate an object into
    // a subtree they may write, and edit it there.
    const Decision source =
        impl_->decide(target->path, Permission::ModifyConfig | Permission::Delete);
    if (!allows(source, Permission::ModifyConfig | Permission::Delete)) {
        Status audited = impl_->note(AuditAction::Move, target->path,
                                     Permission::ModifyConfig | Permission::Delete,
                                     source, objectId, "to " + newPath.toString());
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::ModifyConfig | Permission::Delete, source,
                            target->path);
    }

    const ObjectPath destination = newPath.parent();
    const Decision destinationGrant = impl_->decide(destination, Permission::Create);
    if (!allows(destinationGrant, Permission::Create)) {
        Status audited =
            impl_->note(AuditAction::Move, newPath, Permission::Create, destinationGrant,
                        objectId, "from " + target->path.toString());
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::Create, destinationGrant, destination);
    }

    Status moved = impl_->inner.move(objectId, newPath);

    Status audited = impl_->note(AuditAction::Move, target->path,
                                 Permission::ModifyConfig | Permission::Delete, source,
                                 objectId, "to " + newPath.toString(), moved.code());
    if (!audited.isGood()) {
        return audited;
    }

    return moved;
}

Status GuardedModelStore::setState(ObjectId objectId, ObjectState state,
                                   std::string_view detail) {
    const Result<Object> target = impl_->inner.get(objectId);
    if (!target) {
        return target.status();
    }

    const Decision decision = impl_->decide(target->path, Permission::ModifyConfig);
    if (!allows(decision, Permission::ModifyConfig)) {
        Status audited = impl_->note(AuditAction::SetState, target->path,
                                     Permission::ModifyConfig, decision, objectId);
        if (!audited.isGood()) {
            return audited;
        }
        return Impl::denied(Permission::ModifyConfig, decision, target->path);
    }

    Status applied = impl_->inner.setState(objectId, state, detail);

    Status audited = impl_->note(AuditAction::SetState, target->path,
                                 Permission::ModifyConfig, decision, objectId,
                                 std::string{objectStateName(state)}, applied.code());
    if (!audited.isGood()) {
        return audited;
    }

    return applied;
}

// --- Reads -------------------------------------------------------------------

Result<Object> GuardedModelStore::get(ObjectId objectId) {
    Result<Object> object = impl_->inner.get(objectId);
    if (!object) {
        return object;
    }

    const Decision decision = impl_->decide(object->path, Permission::ReadConfig);
    Status audited = impl_->note(AuditAction::ReadConfig, object->path,
                                 Permission::ReadConfig, decision, objectId);
    if (!audited.isGood()) {
        return audited;
    }

    if (!allows(decision, Permission::ReadConfig)) {
        return Impl::denied(Permission::ReadConfig, decision, object->path);
    }

    return object;
}

Result<Object> GuardedModelStore::getByPath(const ObjectPath& path) {
    const Decision decision = impl_->decide(path, Permission::ReadConfig);
    Status audited =
        impl_->note(AuditAction::ReadConfig, path, Permission::ReadConfig, decision);
    if (!audited.isGood()) {
        return audited;
    }

    if (!allows(decision, Permission::ReadConfig)) {
        // BadNodeIdUnknown, NOT BadUserAccessDenied. The caller supplied a
        // path, so a distinguishable refusal would let them map the plant by
        // probing: "denied" means it exists, "unknown" means nothing. Where the
        // caller supplied an id (get, above) they already had it, so there is
        // nothing left to disclose and the honest error is better.
        return Status{StatusCode::BadNodeIdUnknown, "no object at " + path.toString()};
    }

    return impl_->inner.getByPath(path);
}

Result<std::vector<Object>> GuardedModelStore::children(ObjectId parent) {
    Result<std::vector<Object>> all = impl_->inner.children(parent);
    if (!all) {
        return all;
    }

    std::vector<Object> visible;
    visible.reserve(all->size());
    for (const auto& child : *all) {
        if (impl_->visible(child.path)) {
            visible.push_back(child);
        }
    }

    return visible;
}

Result<std::vector<Object>> GuardedModelStore::subtree(const ObjectPath& path) {
    Result<std::vector<Object>> all = impl_->inner.subtree(path);
    if (!all) {
        return all;
    }

    std::vector<Object> visible;
    visible.reserve(all->size());
    for (const auto& object : *all) {
        if (impl_->visible(object.path)) {
            visible.push_back(object);
        }
    }

    return visible;
}

Result<std::vector<Object>> GuardedModelStore::query(const ModelQuery& query) {
    // The limit is applied AFTER filtering, so it counts what the caller may
    // see. Asking the inner store for `limit` rows and then removing some would
    // return 3 of 10 and look like the end of the data.
    ModelQuery widened = query;
    widened.limit = 0;

    Result<std::vector<Object>> all = impl_->inner.query(widened);
    if (!all) {
        return all;
    }

    std::vector<Object> visible;
    visible.reserve(all->size());
    for (const auto& object : *all) {
        if (!impl_->visible(object.path)) {
            continue;
        }
        visible.push_back(object);
        if (query.limit != 0 && visible.size() >= query.limit) {
            break;
        }
    }

    return visible;
}

Result<bool> GuardedModelStore::exists(const ObjectPath& path) {
    if (!impl_->visible(path)) {
        // False rather than an error, and false whether or not it exists. The
        // honest answer is itself the disclosure this permission exists to
        // prevent.
        return false;
    }
    return impl_->inner.exists(path);
}

Result<std::uint64_t> GuardedModelStore::currentConfigVersion() {
    return impl_->inner.currentConfigVersion();
}

// --- Change notification -------------------------------------------------------

Status GuardedModelStore::watch(ChangeCallback callback) {
    {
        const std::lock_guard lock{impl_->callbackMutex};
        impl_->userCallback = std::move(callback);
    }

    // The filter runs inside the callback, on the change-stream thread, because
    // that is the only place it can run: a Connector subscribing to its own
    // subtree would otherwise be told about every edit in the plant.
    //
    // No audit entry per change. A change notification is a consequence of a
    // write that was already audited at its source, and recording it again
    // would double every configuration entry in the trail.
    return impl_->inner.watch([impl = impl_.get()](const ModelChange& change) {
        if (!impl->visible(change.path)) {
            return;
        }
        ChangeCallback target;
        {
            const std::lock_guard lock{impl->callbackMutex};
            target = impl->userCallback;
        }
        if (target) {
            target(change);
        }
    });
}

Status GuardedModelStore::unwatch() {
    const Status stopped = impl_->inner.unwatch();
    const std::lock_guard lock{impl_->callbackMutex};
    impl_->userCallback = nullptr;
    return stopped;
}

// --- Introspection -------------------------------------------------------------

Decision GuardedModelStore::permissionsFor(const ObjectPath& path) const {
    return impl_->decide(path, Permission::None);
}

std::uint64_t GuardedModelStore::refusals() const noexcept {
    return impl_->refusals.load(std::memory_order_relaxed);
}

}  // namespace otgate::access
