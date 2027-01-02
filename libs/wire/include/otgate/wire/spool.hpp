// Store-and-forward: the buffer that makes a dropped link cost nothing.
//
// A Connector keeps producing values whether or not the Core is reachable. The
// spool is where they go in the meantime, and getting it wrong is the single
// most expensive bug available in this product: a gateway that silently loses
// or double-counts data across a reconnect leaves an archive that is quietly
// wrong, and an archive nobody can trust is worth less than no archive, because
// decisions get made on it anyway.
//
// FOUR PROPERTIES, each with the failure it prevents:
//
//   1. BOUNDED, AND IT REFUSES RATHER THAN DISCARDS. When full, append() fails
//      all-or-nothing and increments a counter. inmation's documented behaviour
//      is the opposite - its store-and-forward buffer defaults to 20 GB and
//      "data purged from the Store and Forward buffer is lost". A refusal
//      propagates backpressure to the driver layer, which an operator can see
//      and act on; a silent purge is discovered months later, when a report
//      over that window comes out wrong.
//
//   2. CRASH-SAFE APPEND. Every record carries its length and a CRC. A record
//      half-written when the power went out fails one of those checks on
//      reopen, and the file is truncated to the last good record. A spool that
//      cannot survive an unplanned reboot is not store-and-forward; an
//      industrial PC next to a line loses power as a matter of routine.
//
//   3. RELEASE ON DURABILITY, NOT ON RECEIPT. A record is dropped only when the
//      Core says it is in MongoDB. A Core that crashes between receiving a
//      batch and writing it causes a re-send, never a loss.
//
//   4. DUPLICATES ARE ACCEPTABLE, GAPS ARE NOT. The ack watermark is persisted
//      after the records it covers, so a crash between the two re-sends a
//      little. That is deliberate and safe: step 3's archive keys on
//      (objectId, sourceTime) with a unique index, so a replayed sample
//      upserts onto itself. Ordering the two writes the other way round would
//      trade a harmless duplicate for a permanent gap.
//
// THREADING: one producer thread (the Connector's batching writer) and one
// consumer thread (the session). Guarded internally, because those genuinely
// are two threads and making the caller coordinate them would mean every caller
// gets it right.

#ifndef OTGATE_WIRE_SPOOL_HPP
#define OTGATE_WIRE_SPOOL_HPP

#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/wire/codec_values.hpp"

namespace otgate::wire {

struct SpoolConfig {
    /// Where segments live. One directory per Connector; created if absent.
    /// Empty means memory only, which is what a test or a Relay in pass-through
    /// mode wants.
    std::filesystem::path directory;

    /// How many samples may sit in memory before the oldest batches spill to
    /// disk. Memory is the fast path; disk is the safety net.
    std::uint64_t maxMemorySamples{200'000};

    /// Hard cap on disk. Reaching it is what makes append() refuse.
    ///
    /// 4 GiB rather than inmation's 20 GiB default, because the point here is
    /// to refuse early and visibly rather than to absorb an outage for a week
    /// and then start destroying data. An operator who needs a longer outage
    /// window raises this deliberately.
    std::uint64_t maxDiskBytes{4ULL * 1024 * 1024 * 1024};

    /// Roll to a new segment at this size. Segments are deleted whole once
    /// fully acknowledged, so this is the granularity at which disk is
    /// reclaimed - too large and an acked spool keeps its space for a long
    /// time; too small and a long outage means tens of thousands of files.
    std::uint64_t segmentBytes{64ULL * 1024 * 1024};
};

struct SpoolStats {
    std::uint64_t memoryBatches{0};
    std::uint64_t memorySamples{0};
    std::uint64_t diskBatches{0};
    std::uint64_t diskBytes{0};

    /// Lowest and highest sequence currently held, 0 when empty.
    std::uint64_t oldestSequence{0};
    std::uint64_t newestSequence{0};

    /// Acknowledged through this sequence.
    std::uint64_t ackedSequence{0};

    /// How many appends were refused for want of room. Non-zero means the link
    /// has been down long enough to lose data, and is meant to be surfaced as
    /// an alarm rather than buried in a log.
    std::uint64_t refusedAppends{0};
    std::uint64_t refusedSamples{0};

    /// Records discarded on reopen because their CRC or length did not check
    /// out - i.e. an unclean shutdown. Expected to be 0 or 1, never more: more
    /// than one means something other than a torn tail.
    std::uint64_t recoveredTruncations{0};
};

class Spool {
public:
    explicit Spool(SpoolConfig config);
    ~Spool();

    Spool(const Spool&) = delete;
    Spool& operator=(const Spool&) = delete;
    Spool(Spool&&) = delete;
    Spool& operator=(Spool&&) = delete;

    /// Open the directory and recover anything in it. Safe to call on a
    /// directory written by a previous process, which is the normal case.
    [[nodiscard]] Status open();

    /// Append one batch.
    ///
    /// All-or-nothing: either every sample in the batch is spooled or none is,
    /// and the caller is told which. A partial append would leave the caller
    /// unable to say what it still owns - and a caller that cannot say that
    /// either re-sends everything or loses the remainder.
    [[nodiscard]] Status append(const ValueBatchMessage& batch);

    /// The oldest unacknowledged batches, up to @p maxBatches, without
    /// removing them. Removal happens on acknowledgement, never on read.
    [[nodiscard]] Result<std::vector<ValueBatchMessage>> peek(std::size_t maxBatches);

    /// Drop everything at or below @p sequence, because the Core has it.
    [[nodiscard]] Status acknowledge(std::uint64_t sequence);

    /// Flush buffered writes and persist the watermark. Called on an orderly
    /// shutdown; crash safety does not depend on it.
    [[nodiscard]] Status flush();

    [[nodiscard]] SpoolStats stats() const;
    [[nodiscard]] bool empty() const;

    /// Next sequence to use. The Connector asks for this rather than keeping
    /// its own counter, so a restart resumes above what is already spooled
    /// instead of reusing sequences the Core has already seen.
    [[nodiscard]] std::uint64_t nextSequence() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_SPOOL_HPP
