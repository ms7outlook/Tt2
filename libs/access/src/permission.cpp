#include "otgate/access/permission.hpp"

#include <array>
#include <utility>

namespace otgate::access {
namespace {

/// The one table. Names are persisted in audit entries and accepted from
/// configuration, so printing and parsing must not drift apart - which they
/// cannot, being the same table read in both directions.
constexpr std::array<std::pair<Permission, std::string_view>, 12> kNames{{
    {Permission::Browse, "Browse"},
    {Permission::ReadConfig, "ReadConfig"},
    {Permission::ModifyConfig, "ModifyConfig"},
    {Permission::Create, "Create"},
    {Permission::Delete, "Delete"},
    {Permission::ReadValue, "ReadValue"},
    {Permission::WriteValue, "WriteValue"},
    {Permission::ReadHistory, "ReadHistory"},
    {Permission::ModifyHistory, "ModifyHistory"},
    {Permission::Acknowledge, "Acknowledge"},
    {Permission::Execute, "Execute"},
    {Permission::Administer, "Administer"},
}};

}  // namespace

std::string permissionNames(Permission value) {
    if (!any(value)) {
        return "None";
    }

    std::string out;
    for (const auto& [bit, name] : kNames) {
        if (!contains(value, bit)) {
            continue;
        }
        if (!out.empty()) {
            out += '|';
        }
        out += name;
    }

    // A bit outside the table - which can only happen if someone adds one to
    // the enum and not to kNames. Said plainly rather than dropped: an audit
    // line that silently omits a permission is worse than an ugly one.
    Permission known = Permission::None;
    for (const auto& [bit, name] : kNames) {
        static_cast<void>(name);
        known |= bit;
    }
    if (const Permission unknown = value & ~known; any(unknown)) {
        if (!out.empty()) {
            out += '|';
        }
        out += "Unknown(";
        out += std::to_string(static_cast<std::uint32_t>(unknown));
        out += ')';
    }

    return out;
}

std::optional<Permission> parsePermission(std::string_view name) noexcept {
    for (const auto& [bit, candidate] : kNames) {
        if (candidate == name) {
            return bit;
        }
    }
    return std::nullopt;
}

std::optional<Permission> parsePermissions(std::string_view text) {
    if (text.empty() || text == "None") {
        return Permission::None;
    }

    Permission out = Permission::None;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find('|', start);
        const std::string_view token = text.substr(
            start, end == std::string_view::npos ? std::string_view::npos : end - start);

        // An empty token means "Read||Write" or a trailing '|'. Refused rather
        // than skipped: it is a typo, and a typo in a permission string must
        // not quietly grant a different set from the one intended.
        const std::optional<Permission> bit = parsePermission(token);
        if (!bit.has_value()) {
            return std::nullopt;
        }
        out |= *bit;

        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }

    return out;
}

}  // namespace otgate::access
