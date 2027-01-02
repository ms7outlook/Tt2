#include "otgate/model/object.hpp"

#include "otgate/model/properties.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <ranges>

#include <fmt/format.h>

namespace otgate {
namespace {

struct KindName {
    ObjectKind kind;
    std::string_view name;
};

constexpr std::array<KindName, 16> kKindNames{{
    {ObjectKind::Core, "Core"},
    {ObjectKind::Connector, "Connector"},
    {ObjectKind::Relay, "Relay"},
    {ObjectKind::Folder, "Folder"},
    {ObjectKind::Datasource, "Datasource"},
    {ObjectKind::SourceItem, "SourceItem"},
    {ObjectKind::HolderItem, "HolderItem"},
    {ObjectKind::Variable, "Variable"},
    {ObjectKind::TableHolder, "TableHolder"},
    {ObjectKind::GenericItem, "GenericItem"},
    {ObjectKind::ActionItem, "ActionItem"},
    {ObjectKind::ReportItem, "ReportItem"},
    {ObjectKind::SchedulerItem, "SchedulerItem"},
    {ObjectKind::RedundantItem, "RedundantItem"},
    {ObjectKind::HistoryTransporter, "HistoryTransporter"},
    {ObjectKind::FeedbackItem, "FeedbackItem"},
}};

constexpr std::array<std::pair<ObjectState, std::string_view>, 5> kStateNames{{
    {ObjectState::Disabled, "Disabled"},
    {ObjectState::Initialising, "Initialising"},
    {ObjectState::Operational, "Operational"},
    {ObjectState::Degraded, "Degraded"},
    {ObjectState::Faulted, "Faulted"},
}};

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
        return std::tolower(static_cast<unsigned char>(x)) ==
               std::tolower(static_cast<unsigned char>(y));
    });
}

/// Required property keys per kind. A Datasource with no driver id is not a
/// partially-configured Datasource, it is an object the Connector cannot act
/// on at all, so this is checked before anything is committed.
std::vector<std::string_view> requiredProperties(ObjectKind kind) {
    switch (kind) {
        case ObjectKind::Connector:
        case ObjectKind::Relay: return {prop::kHostname};
        case ObjectKind::Datasource: return {prop::kDriver};
        case ObjectKind::SourceItem: return {prop::kAddress};
        case ObjectKind::ActionItem:
        case ObjectKind::ReportItem: return {prop::kScript};
        case ObjectKind::RedundantItem: return {prop::kSources};
        case ObjectKind::FeedbackItem: return {prop::kTarget};
        case ObjectKind::HistoryTransporter: return {prop::kSource};
        default: return {};
    }
}

}  // namespace

std::string ObjectId::toString() const {
    return isValid() ? fmt::format("#{}", value_) : std::string{"#none"};
}

std::string_view objectKindName(ObjectKind kind) noexcept {
    const auto* const it = std::ranges::find(kKindNames, kind, &KindName::kind);
    return it != kKindNames.end() ? it->name : std::string_view{"Unknown"};
}

std::optional<ObjectKind> parseObjectKind(std::string_view name) noexcept {
    const auto* const it = std::ranges::find_if(
        kKindNames, [name](const KindName& e) { return equalsIgnoreCase(e.name, name); });
    return it != kKindNames.end() ? std::optional{it->kind} : std::nullopt;
}

std::string_view objectStateName(ObjectState state) noexcept {
    const auto* const it = std::ranges::find(
        kStateNames, state, &std::pair<ObjectState, std::string_view>::first);
    return it != kStateNames.end() ? it->second : std::string_view{"Unknown"};
}

bool canContain(ObjectKind parent, ObjectKind child) noexcept {
    // Nothing nests under a leaf tag. A SourceItem maps to one device address;
    // a child of one would have no address to resolve against.
    if (parent == ObjectKind::SourceItem) {
        return false;
    }

    switch (child) {
        // Neither is ever a child of anything: a Core is a namespace root
        // created by the system, and a Relay is a standalone component that
        // sits outside any Core's tree.
        case ObjectKind::Core:
        case ObjectKind::Relay: return false;
        case ObjectKind::Connector: return parent == ObjectKind::Core;
        case ObjectKind::Datasource: return parent == ObjectKind::Connector;
        case ObjectKind::SourceItem:
            // Only under a Datasource: the Datasource holds the connection the
            // address is resolved against. Folders beneath a Datasource are
            // allowed so a browsed tree can keep the device's own hierarchy.
            return parent == ObjectKind::Datasource || parent == ObjectKind::Folder;
        case ObjectKind::RedundantItem:
            return parent == ObjectKind::Core || parent == ObjectKind::Connector ||
                   parent == ObjectKind::Folder;
        default:
            // Everything else may live anywhere that is not a leaf.
            return true;
    }
}

const Variant* Object::property(std::string_view key) const {
    const auto it = properties.find(std::string{key});
    return it != properties.end() ? &it->second : nullptr;
}

std::optional<std::string> Object::stringProperty(std::string_view key) const {
    const Variant* value = property(key);
    if (value == nullptr || value->isNull()) {
        return std::nullopt;
    }
    // Only a genuine string counts. Stringifying a number here would let a
    // mistyped property silently satisfy a required-string check.
    if (value->type() != DataType::String && value->type() != DataType::Table) {
        return std::nullopt;
    }
    return value->asString();
}

std::optional<std::int64_t> Object::intProperty(std::string_view key) const {
    const Variant* value = property(key);
    return value != nullptr ? value->asInt64() : std::nullopt;
}

std::optional<double> Object::doubleProperty(std::string_view key) const {
    const Variant* value = property(key);
    return value != nullptr ? value->numericValue() : std::nullopt;
}

std::optional<bool> Object::boolProperty(std::string_view key) const {
    const Variant* value = property(key);
    return value != nullptr ? value->asBool() : std::nullopt;
}

void Object::setProperty(std::string key, Variant value) {
    properties.insert_or_assign(std::move(key), std::move(value));
}

Status Object::validate(std::optional<ObjectKind> parentKind) const {
    if (parentKind && !canContain(*parentKind, kind)) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("{} may not be created under {}", objectKindName(kind),
                                  objectKindName(*parentKind))};
    }

    // The root Core is the one object with no parent; everything else must sit
    // somewhere, or it is unreachable from the namespace.
    if (!parentKind && kind != ObjectKind::Core && kind != ObjectKind::Relay) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("{} requires a parent", objectKindName(kind))};
    }

    for (const std::string_view key : requiredProperties(kind)) {
        const Variant* value = property(key);
        if (value == nullptr || value->isNull()) {
            return Status{StatusCode::BadConfigurationError,
                          fmt::format("{} '{}' is missing required property '{}'",
                                      objectKindName(kind), path.toString(), key)};
        }
    }

    // Every stored property value must still fit its declared type. A driver or
    // an import can construct a Variant directly, bypassing Variant::make().
    for (const auto& [key, value] : properties) {
        if (const Status st = value.checkFitsDeclaredType(); !st) {
            return st.withDetail(fmt::format("property '{}' of {}: {}", key,
                                             path.toString(), st.detail()));
        }
    }

    return Status::ok();
}

}  // namespace otgate
