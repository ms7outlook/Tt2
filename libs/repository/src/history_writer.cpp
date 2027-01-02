#include "otgate/repository/history_writer.hpp"

#include <algorithm>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "otgate/common/log.hpp"

namespace otgate::repository {

namespace {

/// Looked up per call rather than cached: a writer constructed before
/// log::initialize() would otherwise hold the default logger for the life of the
/// process and its warnings would never reach the service's own sinks. These are
/// failure paths, so the lookup cost is irrelevant.
spdlog::logger& logger() {
    static const std::string kName{"repo.history"};
    return *log::get(kName);
}

}  // namespace

HistoryWriter::HistoryWriter(HistoryStore& store, HistoryWriterConfig config)
    : store_(store), config_(config) {
    // A zero batch size or linger would spin; a zero ceiling would reject
    // everything. Clamp rather than fail, because these come from a config file
    // and a typo should degrade to something sane, not stop the archive.
    config_.batchSize = std::max<std::size_t>(config_.batchSize, 1);
    config_.maxQueued = std::max(config_.maxQueued, config_.batchSize);
    config_.linger = std::max(config_.linger, std::chrono::milliseconds{1});
    config_.retryBackoff = std::max(config_.retryBackoff, std::chrono::milliseconds{1});
    config_.retryBackoffMax = std::max(config_.retryBackoffMax, config_.retryBackoff);

    thread_ = std::thread{[this] { run(); }};
}

HistoryWriter::~HistoryWriter() {
    stop();
    if (thread_.joinable()) {
        thread_.join();
    }
    const std::lock_guard lock{mutex_};
    if (!queue_.empty()) {
        stats_.lostOnShutdown += queue_.size();
        logger().error(
            "history writer: {} samples lost at shutdown - the archive has a gap "
            "that no replay will fill",
            queue_.size());
        queue_.clear();
    }
}

Status HistoryWriter::enqueue(std::span<const HistorySample> samples) {
    if (samples.empty()) {
        return Status::ok();
    }
    {
        const std::lock_guard lock{mutex_};
        if (stopping_) {
            return Status{StatusCode::BadShutdown, "the history writer is stopping"};
        }
        if (queue_.size() + samples.size() > config_.maxQueued) {
            // All-or-nothing: accepting part of a batch would leave the caller
            // unable to say which samples it still owns, and store-and-forward
            // replay depends on knowing exactly that.
            stats_.rejected += samples.size();
            return Status{
                StatusCode::BadResourceUnavailable,
                "history write queue is full (" + std::to_string(queue_.size()) + "/" +
                    std::to_string(config_.maxQueued) + "); spill to disk and replay"};
        }
        queue_.insert(queue_.end(), samples.begin(), samples.end());
        stats_.accepted += samples.size();
        stats_.queued = queue_.size();
        stats_.highWater = std::max(stats_.highWater, stats_.queued);
    }
    hasWork_.notify_one();
    return Status::ok();
}

std::vector<HistorySample> HistoryWriter::takeBatch() {
    const std::size_t count = std::min(queue_.size(), config_.batchSize);
    std::vector<HistorySample> batch;
    batch.reserve(count);
    std::move(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(count),
              std::back_inserter(batch));
    queue_.erase(queue_.begin(), queue_.begin() + static_cast<std::ptrdiff_t>(count));
    return batch;
}

void HistoryWriter::run() {
    auto backoff = config_.retryBackoff;

    while (true) {
        std::vector<HistorySample> batch;
        bool draining = false;
        {
            std::unique_lock lock{mutex_};
            // Wake on: a full batch, the linger deadline, or shutdown. Waiting
            // on the linger even when the queue is empty is harmless and keeps
            // the loop to one place.
            hasWork_.wait_for(lock, config_.linger, [this] {
                return stopping_ || queue_.size() >= config_.batchSize;
            });

            if (queue_.empty()) {
                if (stopping_) {
                    return;
                }
                continue;
            }
            draining = stopping_;
            batch = takeBatch();
            stats_.queued = queue_.size();
        }

        // The store call happens outside the lock: it talks to a database, and
        // holding the queue lock across it would turn every slow write into
        // backpressure on ingestion even when the queue has room.
        Status status = store_.write(batch);

        // Retry on failure, putting the batch back at the FRONT so ordering and
        // completeness survive a transient outage such as a primary election.
        unsigned attempt = 0;
        while (!status.isGood()) {
            ++attempt;
            {
                const std::lock_guard lock{mutex_};
                ++stats_.failures;
            }
            logger().warn("history writer: batch of {} failed ({}), attempt {}",
                          batch.size(), status.toString(), attempt);

            // During shutdown, give up after a few tries rather than hanging a
            // process that has been asked to exit. The loss is counted and
            // logged, never hidden.
            constexpr unsigned kShutdownAttempts = 3;
            if (draining && attempt >= kShutdownAttempts) {
                const std::lock_guard lock{mutex_};
                stats_.lostOnShutdown += batch.size();
                logger().error("history writer: giving up on {} samples during shutdown",
                               batch.size());
                drained_.notify_all();
                break;
            }

            {
                std::unique_lock lock{mutex_};
                hasWork_.wait_for(lock, backoff, [this] { return stopping_; });
                draining = draining || stopping_;
            }
            backoff = std::min(backoff * 2, config_.retryBackoffMax);
            status = store_.write(batch);
        }

        if (status.isGood()) {
            backoff = config_.retryBackoff;
            const std::lock_guard lock{mutex_};
            stats_.written += batch.size();
            ++stats_.batches;
            drained_.notify_all();
        }
    }
}

Status HistoryWriter::flush(std::chrono::milliseconds timeout) {
    std::uint64_t target = 0;
    {
        const std::lock_guard lock{mutex_};
        target = stats_.accepted;
        if (stats_.written + stats_.lostOnShutdown >= target) {
            return Status::ok();
        }
    }
    hasWork_.notify_one();

    std::unique_lock lock{mutex_};
    const bool done = drained_.wait_for(lock, timeout, [this, target] {
        return stats_.written + stats_.lostOnShutdown >= target;
    });
    if (!done) {
        return Status{StatusCode::BadTimeout, "history writer still has " +
                                                  std::to_string(queue_.size()) +
                                                  " samples queued"};
    }
    return Status::ok();
}

void HistoryWriter::stop() {
    {
        const std::lock_guard lock{mutex_};
        if (stopping_) {
            return;
        }
        stopping_ = true;
    }
    hasWork_.notify_all();
    drained_.notify_all();
}

HistoryWriterStats HistoryWriter::stats() const {
    const std::lock_guard lock{mutex_};
    HistoryWriterStats snapshot = stats_;
    snapshot.queued = queue_.size();
    return snapshot;
}

}  // namespace otgate::repository
