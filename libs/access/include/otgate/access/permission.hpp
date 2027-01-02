// Permissions - what an identity may do to one object.
//
// A bitmask rather than a role name, because the questions the gateway has to
// answer are per-operation and not per-job-title: a plant operator may need to
// write a setpoint on one tag and be forbidden from editing its configuration,
// and an ERP service account is usually the reverse.
//
// The split between configuration and value is the important one, and it is
// what inmation has too. Reading a tag's current value and reading how that tag
// is wired to a PLC are different privileges: the first is normal operation,
// the second tells a reader the register map of the plant.

#ifndef OTGATE_ACCESS_PERMISSION_HPP
#define OTGATE_ACCESS_PERMISSION_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace otgate::access {

/// One permission bit.
///
/// The numeric values are persisted in MongoDB and appear in audit entries, so
/// they are assigned explicitly and must never be renumbered - an audit trail
/// whose meaning changes with a software version is not an audit trail.
enum class Permission : std::uint32_t {
    None = 0,

    /// The object appears in a browse, a query or a subtree listing at all.
    ///
    /// Distinct from ReadConfig deliberately: a reader who may not know the
    /// plant's structure must not be able to infer it from which paths exist,
    /// so an object without Browse is filtered out of results rather than
    /// returned with an error.
    Browse = 1U << 0U,

    /// Read the object's configuration: its kind, properties and state.
    ReadConfig = 1U << 1U,

    /// Change the object's configuration (ModelStore::update, move, setState).
    ModifyConfig = 1U << 2U,

    /// Create a child under this object.
    ///
    /// Held on the PARENT, not on the object being made, because the object
    /// does not exist yet and so can carry no permissions of its own.
    Create = 1U << 3U,

    /// Delete this object. A recursive delete requires it on every descendant.
    Delete = 1U << 4U,

    /// Read the object's current value (its VQT).
    ReadValue = 1U << 5U,

    /// Write the object's value - which, for a SourceItem, reaches a real
    /// device. This is the most consequential bit in the set.
    WriteValue = 1U << 6U,

    /// Read archived values for this object.
    ReadHistory = 1U << 7U,

    /// Write or delete archived values. Separate from WriteValue because
    /// rewriting history is a different kind of act from writing a setpoint,
    /// and in a regulated plant it is the one that has to be accounted for.
    ModifyHistory = 1U << 8U,

    /// Acknowledge or shelve an alarm on this object. (Step 10.)
    Acknowledge = 1U << 9U,

    /// Run a script held by this object. (Step 15.)
    Execute = 1U << 10U,

    /// Grant and revoke permissions on this subtree, and read the unrestricted
    /// audit trail. The bit that lets its holder give itself the others, so it
    /// is never granted by inheritance from a broad path - see
    /// effectivePermissions.
    Administer = 1U << 11U,
};

// --- Bitmask operators -----------------------------------------------------
//
// Written out rather than pulled from a macro so each one is visible to the
// reader and to the debugger.
//
// Each cast carries a NOLINT for clang-analyzer-optin.core.EnumCastOutOfRange.
// The check is right that, say, 20 is not one of the enumerators - and wrong
// about what that means here: the valid values of a flag enum are the UNIONS of
// its bits, not the bits alone, and there is no way to spell that in C++ short
// of enumerating all 4096 combinations. The alternative the check would accept
// is a std::bitset wrapper, which buys nothing and loses the ability to write a
// permission as a single integer in MongoDB and in an audit entry.

[[nodiscard]] constexpr Permission operator|(Permission lhs, Permission rhs) noexcept {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    return static_cast<Permission>(static_cast<std::uint32_t>(lhs) |
                                   static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr Permission operator&(Permission lhs, Permission rhs) noexcept {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    return static_cast<Permission>(static_cast<std::uint32_t>(lhs) &
                                   static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr Permission operator~(Permission value) noexcept {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
    return static_cast<Permission>(~static_cast<std::uint32_t>(value));
}

constexpr Permission& operator|=(Permission& lhs, Permission rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

constexpr Permission& operator&=(Permission& lhs, Permission rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

/// Whether every bit in @p wanted is present in @p held.
///
/// Note the "every": a caller asking for `ReadValue | ReadHistory` is asking
/// whether it may do both, and a partial grant is a refusal. Answering
/// otherwise would let a trend request that needs history fall back to a single
/// live value and look like it had succeeded.
[[nodiscard]] constexpr bool contains(Permission held, Permission wanted) noexcept {
    return (static_cast<std::uint32_t>(held) & static_cast<std::uint32_t>(wanted)) ==
           static_cast<std::uint32_t>(wanted);
}

[[nodiscard]] constexpr bool any(Permission value) noexcept {
    return static_cast<std::uint32_t>(value) != 0U;
}

/// Permissions that are never acquired by inheriting from an ancestor.
///
/// Administer is the only one. Granting it on a broad path - `/` or a site
/// folder - is a thing an administrator does deliberately; acquiring it because
/// somebody once granted it higher up the tree is a privilege escalation that
/// nobody reviews, because nothing in the UI shows it happening. So it is
/// honoured only where it is written.
[[nodiscard]] constexpr Permission nonInheritable() noexcept {
    return Permission::Administer;
}

// --- Named sets ------------------------------------------------------------
//
// Convenience for configuration and for tests. They are unions of the bits
// above and carry no separate meaning: nothing in the resolver special-cases
// them, so a set cannot drift away from the bits it names.

/// What a read-only consumer needs: see it, read it, trend it.
[[nodiscard]] constexpr Permission readOnlyAccess() noexcept {
    return Permission::Browse | Permission::ReadConfig | Permission::ReadValue |
           Permission::ReadHistory;
}

/// Read, plus writing values and acknowledging alarms. An operator: may act on
/// the plant, may not re-engineer it.
[[nodiscard]] constexpr Permission operatorAccess() noexcept {
    return readOnlyAccess() | Permission::WriteValue | Permission::Acknowledge;
}

/// Operator, plus changing the model. An engineer.
[[nodiscard]] constexpr Permission engineerAccess() noexcept {
    return operatorAccess() | Permission::ModifyConfig | Permission::Create |
           Permission::Delete | Permission::Execute;
}

/// Everything, Administer and history rewriting included.
[[nodiscard]] constexpr Permission fullAccess() noexcept {
    return engineerAccess() | Permission::ModifyHistory | Permission::Administer;
}

/// Human-readable, e.g. "Browse|ReadConfig|ReadValue". "None" when empty.
///
/// Used in audit entries and in test failure output, which is why it lists the
/// bits rather than collapsing them into a set name: an audit reader needs to
/// know exactly what was granted, not the closest label.
[[nodiscard]] std::string permissionNames(Permission value);

/// Parse one bit by name, as `permissionNames` spells it. Absent if unknown.
[[nodiscard]] std::optional<Permission> parsePermission(std::string_view name) noexcept;

/// Parse a `|`-separated list. Absent if any element is unknown - a typo in a
/// permission string must not silently grant less (or more) than intended.
[[nodiscard]] std::optional<Permission> parsePermissions(std::string_view text);

}  // namespace otgate::access

#endif  // OTGATE_ACCESS_PERMISSION_HPP
