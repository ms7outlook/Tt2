// The archive write path.
//
// Values arrive one at a time, from many Connector sessions, at whatever rate
// the plant produces them. A database wants them in batches. This sits between
// the two, and the two things it must never do are the reason it exists rather
// than being a loop around store.write():
//
//   1. Lose a value. A gateway that silently drops samples under load produces
//      an archive that is quietly wrong, which is worse than one with a visible
//      gap - nobody audits a trend that looks plausible.
//   2. Block the ingestion thread. A Connector session that stalls because the
//      database is slow stops reading from its socket, and then the device's
//      buffers overflow instead.
//
// So the queue is bounded and enqueue() REPORTS when it is full rather than
// dropping or blocking. The caller - the Connector's store-and-forward buffer -
// then spills to disk and replays later, which is what makes that buffer's
// disk spill meaningful rather than decorative.
//
// Deliberately backend-agnostic: it wraps any HistoryStore, so the batching and
// backpressure logic is unit-tested against the in-memory store with no database
// in sight.

#ifndef OTGATE_REPOSITORY_HISTORY_WRITER_HPP
#define OTGATE_REPOSITORY_HISTORY_WRITER_HPP

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <thread>

#include "otgate/repository/history_store.hpp"

namespace otgate::repository {

struct HistoryWriterConfig {
    /// Flush once this many samples are queued.
    std::size_t batchSize{1000};

    /// Flush anyway after this long, even with a part-full batch. Without a
    /// linger bound a slow tag would sit unarchived indefinitely, and a crash
    /// would lose values that were accepted minutes earlier.
    std::chrono::milliseconds linger{500};

    /// Hard ceiling on queued samples. Reached, enqueue() fails instead of
    /// growing without bound - an unbounded queue turns a slow database into an
    /// out-of-memory kill, which loses everything rather than the overflow.
    std::size_t maxQueued{100'000};

    /// How long to wait before retrying a failed batch, doubling up to
    /// retryBackoffMax. A MongoDB primary election takes seconds; retrying
    /// immediately just burns CPU while it completes.
    std::chrono::milliseconds retryBackoff{100};
    std::chrono::milliseconds retryBackoffMax{10'000};
};

/// Counters for diagnostics and for the UI's health view. All monotonic.
struct HistoryWriterStats {
    std::uint64_t accepted{0};   ///< samples enqueue() took
    std::uint64_t rejected{0};   ///< samples refused because the queue was full
    std::uint64_t written{0};    ///< samples the store confirmed
    std::uint64_t batches{0};    ///< successful store.write() calls
    std::uint64_t failures{0};   ///< store.write() calls that returned bad
    std::uint64_t queued{0};     ///< samples waiting right now
    std::uint64_t highWater{0};  ///< deepest the queue has ever been

    /// Samples still unwritten when the writer was torn down. Should always be
    /// zero; anything else is reported rather than hidden, because it means the
    /// archive has a gap that no replay will fill.
    std::uint64_t lostOnShutdown{0};
};

class HistoryWriter {
public:
    /// @param store must outlive the writer.
    HistoryWriter(HistoryStore& store, HistoryWriterConfig config = {});

    /// Stops the thread and flushes what is queued. Blocks until the queue is
    /// drained or the store rejects it outright.
    ~HistoryWriter();

    HistoryWriter(const HistoryWriter&) = delete;
    HistoryWriter& operator=(const HistoryWriter&) = delete;
    HistoryWriter(HistoryWriter&&) = delete;
    HistoryWriter& operator=(HistoryWriter&&) = delete;

    /// Queue samples for archiving. Never blocks on the database.
    ///
    /// Returns BadResourceUnavailable when the queue is full, having accepted
    /// NONE of the batch - partial acceptance would leave the caller unable to
    /// say which samples it still owns. Returns BadShutdown after stop().
    [[nodiscard]] Status enqueue(std::span<const HistorySample> samples);

    /// Block until everything queued at the moment of the call has been written.
    /// For shutdown and for tests; not for the hot path.
    ///
    /// Returns BadTimeout if the backlog has not cleared in @p timeout. The
    /// bound exists because the retry loop deliberately never gives up on a
    /// batch - losing archived values is worse than retrying for a long time -
    /// so without it a caller would wait forever on a database that is down.
    [[nodiscard]] Status flush(std::chrono::milliseconds timeout = std::chrono::seconds{
                                   30});

    /// Stop accepting samples and drain. Idempotent.
    void stop();

    [[nodiscard]] HistoryWriterStats stats() const;

private:
    void run();

    /// Take up to batchSize samples from the front of the queue.
    [[nodiscard]] std::vector<HistorySample> takeBatch();

    HistoryStore& store_;
    HistoryWriterConfig config_;

    mutable std::mutex mutex_;
    std::condition_variable hasWork_;
    std::condition_variable drained_;
    std::deque<HistorySample> queue_;
    bool stopping_{false};

    HistoryWriterStats stats_;
    std::thread thread_;
};

}  // namespace otgate::repository

#endif  // OTGATE_REPOSITORY_HISTORY_WRITER_HPP
