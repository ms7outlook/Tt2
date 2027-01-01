#include "otgate/core/write_router.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include "otgate/common/status.hpp"

namespace otgate::core {

void WriteRouter::setOwner(ObjectId itemId, ObjectId connectorId) {
    owners_[itemId] = connectorId;
}

void WriteRouter::forget(ObjectId itemId) {
    owners_.erase(itemId);
}

void WriteRouter::forgetConnector(ObjectId connectorId) {
    std::erase_if(owners_, [connectorId](const auto& entry) {
        return entry.second == connectorId;
    });
}

void WriteRouter::clear() {
    owners_.clear();
}

std::optional<ObjectId> WriteRouter::ownerOf(ObjectId itemId) const {
    const auto entry = owners_.find(itemId);
    if (entry == owners_.end()) {
        return std::nullopt;
    }
    return entry->second;
}

std::vector<Status> WriteRouter::write(std::span<const WriteTarget> items,
                                       std::chrono::milliseconds timeout) {
    // Start every item as "unknown id". Anything that is routed overwrites its
    // own slot, so an item that falls through every path below ends up with a
    // definite failure rather than a default-constructed Good - which would
    // report a write that never happened as successful.
    std::vector<Status> result(items.size(), Status{StatusCode::BadNodeIdUnknown,
                                                    "no Connector owns this item"});

    // Group by owner, remembering each item's position in the request so the
    // per-Connector answers can be put back in order.
    struct Group {
        std::vector<WriteTarget> targets;
        std::vector<std::size_t> positions;
    };
    std::unordered_map<ObjectId, Group> groups;

    for (std::size_t index = 0; index < items.size(); ++index) {
        const auto owner = ownerOf(items[index].objectId);
        if (!owner.has_value()) {
            continue;  // keeps its BadNodeIdUnknown
        }
        Group& group = groups[*owner];
        group.targets.push_back(items[index]);
        group.positions.push_back(index);
    }

    for (auto& [connectorId, group] : groups) {
        if (!dispatch_) {
            for (const std::size_t position : group.positions) {
                result[position] =
                    Status{StatusCode::BadNotConnected, "no write transport configured"};
            }
            continue;
        }

        auto answer = dispatch_(connectorId, group.targets, timeout);
        if (!answer) {
            // A transport-level failure applies to every item in the group: the
            // request did not reach the Connector, so none of them landed. Each
            // item carries the real reason rather than a generic one, because an
            // operator reading "BadTimeout" and one reading "BadNotConnected"
            // take different actions.
            for (const std::size_t position : group.positions) {
                result[position] = answer.status();
            }
            continue;
        }

        if (answer->size() != group.targets.size()) {
            // A Connector that answers with the wrong number of statuses cannot
            // be matched to items, and guessing the alignment could report the
            // wrong item as written. Fail the group, loudly.
            for (const std::size_t position : group.positions) {
                result[position] =
                    Status{StatusCode::BadInternalError,
                           "Connector returned a mismatched number of write statuses"};
            }
            continue;
        }

        for (std::size_t index = 0; index < group.positions.size(); ++index) {
            result[group.positions[index]] = (*answer)[index];
        }
    }

    return result;
}

}  // namespace otgate::core
