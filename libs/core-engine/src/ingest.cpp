#include "otgate/core/ingest.hpp"

#include <cstdint>
#include <optional>

namespace otgate::core {

void AckTracker::track(std::uint64_t sequence, std::uint64_t durableAt,
                       std::uint64_t archived) {
    pending_.push_back(PendingBatch{sequence, durableAt, archived});
}

std::optional<std::uint64_t> AckTracker::advance(std::uint64_t written) {
    std::optional<std::uint64_t> acked;

    // Strictly in order, stopping at the first batch that is not yet durable.
    // The loop cannot skip ahead: an ack is a watermark, so acking a later
    // sequence would release the earlier ones too.
    while (!pending_.empty() && pending_.front().durableAt <= written) {
        acked = pending_.front().sequence;
        pending_.pop_front();
    }

    if (acked.has_value()) {
        highestAcked_ = *acked;
    }
    return acked;
}

void AckTracker::reset() {
    pending_.clear();
    // highestAcked_ is deliberately NOT cleared. It is a diagnostic of what this
    // Core has confirmed, and zeroing it on every reconnect would make the
    // counter useless for the one question it answers: has anything been
    // durably stored from this Connector at all?
}

std::uint64_t AckTracker::samplesInFlight() const noexcept {
    std::uint64_t total = 0;
    for (const auto& batch : pending_) {
        total += batch.archived;
    }
    return total;
}

}  // namespace otgate::core
