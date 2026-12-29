// The object model. Reproduces Inmation's I/O model: one hierarchical
// namespace in which every configurable thing - services, datasources, tags,
// scripts, schedules - is an object.
//
// Objects carry TWO identities, deliberately:
//
//   ObjectId    stable, numeric, never reused. Used for history series keys,
//               wire references and cross-references between objects.
//   ObjectPath  human-facing, and MUTABLE - renaming a plant area or moving a
//               subtree is routine engineering work.
//
// Keying history on the path would mean a rename silently orphans years of
// archive, or worse, grafts it onto whatever later takes that name. Keying on
// the id makes a rename a metadata edit.

#ifndef OTGATE_MODEL_OBJECT_HPP
#define OTGATE_MODEL_OBJECT_HPP

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object_path.hpp"
#include "otgate/model/variant.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate {

/// Stable object identifier. Zero means "none"; ids are never reused, so a
/// dangling reference reads as missing rather than as some unrelated object
/// that happened to be created later.
class ObjectId {
public:
    using value_type = std::uint64_t;

    constexpr ObjectId() noexcept = default;
    explicit constexpr ObjectId(value_type value) noexcept : value_(value) {}

    [[nodiscard]] static constexpr ObjectId none() noexcept { return ObjectId{}; }

    [[nodiscard]] constexpr value_type value() const noexcept { return value_; }
    [[nodiscard]] constexpr bool isValid() const noexcept { return value_ != 0; }
    [[nodiscard]] explicit constexpr operator bool() const noexcept { return isValid(); }

    [[nodiscard]] std::string toString() const;

    friend constexpr bool operator==(ObjectId a, ObjectId b) noexcept {
        return a.value_ == b.value_;
    }
    friend constexpr auto operator<=>(ObjectId a, ObjectId b) noexcept {
        return a.value_ <=> b.value_;
    }

private:
    value_type value_{0};
};

// ---------------------------------------------------------------------------
// Object kinds
// ---------------------------------------------------------------------------

/// Inmation's I/O model object types. See docs/architecture.md for the table.
enum class ObjectKind : std::uint8_t {
    // Infrastructure
    Core,       ///< root of a Core's namespace
    Connector,  ///< a Connector service instance
    Relay,      ///< a Relay service instance
    Folder,     ///< pure grouping, no behaviour

    // Southbound
    Datasource,  ///< managed client for one external system
    SourceItem,  ///< one source tag; the leaf that maps to a device address

    // Value holders
    HolderItem,   ///< dynamic value with limits and location; archivable
    Variable,     ///< lightweight holder; archivable
    TableHolder,  ///< tabular data as JSON

    // Active objects
    GenericItem,    ///< periodic generator / periodic script / perf counters
    ActionItem,     ///< script triggered by a reference or manually
    ReportItem,     ///< script returning JSON for reporting
    SchedulerItem,  ///< time-based trigger

    // Composite behaviour
    RedundantItem,       ///< failover across several producing items
    HistoryTransporter,  ///< bulk history backfill from an external historian
    FeedbackItem,        ///< write-and-verify
};

[[nodiscard]] std::string_view objectKindName(ObjectKind kind) noexcept;
[[nodiscard]] std::optional<ObjectKind> parseObjectKind(std::string_view name) noexcept;

/// Whether this kind carries a VQT of its own. Folders and service objects do
/// not; the UI uses this to decide what to show a value column for.
[[nodiscard]] constexpr bool holdsValue(ObjectKind kind) noexcept {
    switch (kind) {
        case ObjectKind::SourceItem:
        case ObjectKind::HolderItem:
        case ObjectKind::Variable:
        case ObjectKind::TableHolder:
        case ObjectKind::GenericItem:
        case ObjectKind::ActionItem:
        case ObjectKind::ReportItem:
        case ObjectKind::RedundantItem:
        case ObjectKind::FeedbackItem: return true;
        default: return false;
    }
}

/// Whether this kind may be archived to the historian.
[[nodiscard]] constexpr bool isArchivable(ObjectKind kind) noexcept {
    switch (kind) {
        case ObjectKind::SourceItem:
        case ObjectKind::HolderItem:
        case ObjectKind::Variable:
        case ObjectKind::RedundantItem: return true;
        default: return false;
    }
}

/// Whether this kind runs an embedded Lua script.
[[nodiscard]] constexpr bool runsScript(ObjectKind kind) noexcept {
    switch (kind) {
        case ObjectKind::ActionItem:
        case ObjectKind::ReportItem:
        case ObjectKind::GenericItem: return true;
        default: return false;
    }
}

/// Whether @p child may be created directly under @p parent.
///
/// The model is mostly free-form - Inmation lets most item types live anywhere -
/// but four containment rules are structural rather than stylistic, and
/// violating them produces a tree the Core cannot route through:
/// a Connector belongs under a Core, a Datasource under a Connector, a
/// SourceItem under a Datasource, and nothing at all nests under a SourceItem.
[[nodiscard]] bool canContain(ObjectKind parent, ObjectKind child) noexcept;

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

/// Where an object is in its lifecycle. Distinct from value quality: an object
/// can be Operational while its current value is Bad (a healthy driver reading
/// a failed sensor), and that distinction is what tells an operator whether to
/// go look at the gateway or at the instrument.
enum class ObjectState : std::uint8_t {
    Disabled,      ///< configured but deliberately not running
    Initialising,  ///< starting up
    Operational,   ///< running normally
    Degraded,      ///< running, but not fully (e.g. a redundant source lost)
    Faulted,       ///< not running; see statusDetail
};

[[nodiscard]] std::string_view objectStateName(ObjectState state) noexcept;

// ---------------------------------------------------------------------------
// Object
// ---------------------------------------------------------------------------

/// Configuration and runtime state of one object.
///
/// Kind-specific configuration lives in `properties` rather than in a subclass
/// hierarchy. That is a deliberate trade: the model is edited generically (by
/// the UI, by Lua, by model import, by discovery auto-commit) and persisted
/// generically to MongoDB, so a polymorphic hierarchy would need a
/// serialise/deserialise arm per type and a visitor at every generic edit site.
/// Typed accessors in the kind-specific headers give back the type safety where
/// it matters - at the point of use.
struct Object {
    ObjectId id;
    ObjectKind kind{ObjectKind::Folder};
    ObjectPath path;

    ObjectId parent;
    std::vector<ObjectId> children;

    /// Free-text, shown in the UI. Not an identifier.
    std::string description;

    /// Kind-specific configuration. Keys are documented per kind.
    std::unordered_map<std::string, Variant> properties;

    ObjectState state{ObjectState::Disabled};

    /// Why the object is Degraded or Faulted. Empty otherwise.
    std::string statusDetail;

    /// Monotonic, bumped on every configuration change. The Core compares this
    /// against what a Connector reports to decide whether a config push is
    /// needed, so a Connector that missed an update converges on reconnect
    /// instead of running stale forever.
    std::uint64_t configVersion{0};

    [[nodiscard]] std::string_view name() const noexcept { return path.name(); }

    [[nodiscard]] bool holdsValue() const noexcept { return otgate::holdsValue(kind); }
    [[nodiscard]] bool isArchivable() const noexcept {
        return otgate::isArchivable(kind);
    }

    /// Typed property access. Returns nullopt when absent or of another type -
    /// never a default, so a missing poll interval cannot read as zero.
    [[nodiscard]] const Variant* property(std::string_view key) const;
    [[nodiscard]] std::optional<std::string> stringProperty(std::string_view key) const;
    [[nodiscard]] std::optional<std::int64_t> intProperty(std::string_view key) const;
    [[nodiscard]] std::optional<double> doubleProperty(std::string_view key) const;
    [[nodiscard]] std::optional<bool> boolProperty(std::string_view key) const;

    void setProperty(std::string key, Variant value);

    /// Check required properties for the kind and the parent/child rule.
    /// Called before an object is committed to the model.
    [[nodiscard]] Status validate(std::optional<ObjectKind> parentKind) const;
};

}  // namespace otgate

template<>
struct std::hash<otgate::ObjectId> {
    [[nodiscard]] std::size_t operator()(otgate::ObjectId id) const noexcept {
        return std::hash<otgate::ObjectId::value_type>{}(id.value());
    }
};

#endif  // OTGATE_MODEL_OBJECT_HPP
