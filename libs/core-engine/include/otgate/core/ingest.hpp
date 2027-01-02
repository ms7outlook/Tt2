// The value path, and the rule that decides when a Connector may forget a batch.
//
// THIS IS THE CORRECTNESS CENTRE OF THE WHOLE SYSTEM. Everything else can be
// wrong and visibly so; this can be wrong and look fine for months.
//
// A Connector holds every sample in its spool until the Core says the sample is
// durable. That is the only thing that releases it - not receipt, not a
// successful decode, not an enqueue. So an ack is a promise: "this data now
// exists somewhere that survives my death." Issue it one moment too early and
// the Connector deletes its only copy of data the Core is still holding in RAM,
// and a crash in that window loses values that nothing will ever replay. The
// archive is then quietly short, which is worse than visibly broken.
//
// HOW DURABILITY IS OBSERVED. HistoryWriter::enqueue returns as soon as the
// samples are queued - it must, because blocking the ingestion thread on the
// database is how a slow MongoDB becomes a device buffer overflow. So accepting
// a batch is NOT the same as storing it, and the Core needs a way to learn when
// the store actually confirmed it.
//
// The writer gives one: stats().written, a monotonic count of samples the store
// has confirmed. The queue is FIFO, so that count is an in-order watermark.
// Assign each batch the cumulative sample offset at which it ends, and the
// batch is durable exactly when written >= that offset. No callback from the
// writer thread, no completion registry, nothing to leak. The writer does not
// need to know the Core exists.
//
// That it also behaves correctly in the failure cases is not luck, it is why
// this representation was chosen:
//
//   - A batch the store keeps rejecting is retried forever, so `written` does
//     not advance past it, so nothing at or after it is ever acked. The
//     Connector keeps its copy. Correct.
//   - A full queue refuses the batch all-or-nothing, so no offset is assigned
//     and no ack is owed. The Connector spools to disk. Correct.
//   - Samples unwritten at shutdown never reach their offset, so they were
//     never acked. They are still in the Connector's spool. Correct.
//
// WHY ACKS ARE IN ORDER. Spool::acknowledge takes a watermark - "everything at
// or below this sequence is durable" - not a set. So acking sequence 7 while 6
// is still in flight would tell the Connector to release 6 as well. Batches
// therefore retire strictly in sequence order, and a batch whose offset is
// already satisfied still waits for its predecessors. With one FIFO writer the
// predecessors are satisfied first anyway; the ordering is enforced regardless,
// because relying on that coincidence would make a future change to the writer
// - a second thread, a per-collection queue - silently lose data.

#ifndef OTGATE_CORE_INGEST_HPP
#define OTGATE_CORE_INGEST_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace otgate::core {

/// A batch accepted from one Connector, waiting to become durable.
struct PendingBatch {
    /// The Connector's sequence. What gets acked.
    std::uint64_t sequence{0};

    /// The writer's cumulative `written` count at which this batch is durable.
    /// Equal to the previous batch's watermark when every sample was filtered
    /// out, which is how an entirely-suppressed batch acks immediately.
    std::uint64_t durableAt{0};

    /// How many samples were actually handed to the writer. Diagnostics only.
    std::uint64_t archived{0};
};

struct IngestStats {
    std::uint64_t batchesAccepted{0};
    std::uint64_t batchesRefused{0};  ///< writer queue full
    std::uint64_t samplesReceived{0};
    std::uint64_t samplesArchived{0};
    std::uint64_t samplesSuppressed{0};  ///< deadband, or archiving off
    std::uint64_t acksIssued{0};
    std::uint64_t highestAcked{0};
};

/// Tracks one Connector's in-flight batches against the writer's watermark.
///
/// One per link. Not thread-safe; the owning link serialises access.
class AckTracker {
public:
    /// Record a batch that has been handed to the writer.
    ///
    /// @param sequence  the Connector's batch sequence
    /// @param durableAt the writer watermark at which it is durable
    /// @param archived  samples handed to the writer, for diagnostics
    void track(std::uint64_t sequence, std::uint64_t durableAt, std::uint64_t archived);

    /// The highest sequence that is now durable, given the writer's current
    /// count, or nullopt when nothing new has retired.
    ///
    /// Retires batches strictly in order and stops at the first one that is not
    /// yet durable, so the returned value is always a safe watermark.
    [[nodiscard]] std::optional<std::uint64_t> advance(std::uint64_t written);

    /// Everything in flight, for a reconnect. The Connector will re-send these
    /// from its spool because it never saw an ack, so forgetting them is right:
    /// keeping them would ack sequences from the OLD session against offsets
    /// that the new session's sequences will reuse.
    void reset();

    [[nodiscard]] std::size_t inFlight() const noexcept { return pending_.size(); }
    [[nodiscard]] std::uint64_t highestAcked() const noexcept { return highestAcked_; }

    /// Samples accepted but not yet durable. What would be re-sent if the link
    /// dropped now - the number an operator wants when asking "is it caught up?"
    [[nodiscard]] std::uint64_t samplesInFlight() const noexcept;

private:
    std::deque<PendingBatch> pending_;
    std::uint64_t highestAcked_{0};
};

}  // namespace otgate::core

#endif  // OTGATE_CORE_INGEST_HPP
