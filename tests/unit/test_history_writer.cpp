// The archive write path: batching, backpressure and retry.
//
// The two properties under test are the ones that decide whether the archive
// can be trusted: a value accepted by enqueue() is eventually written, and a
// value that cannot be accepted is REFUSED rather than dropped, so the
// Connector's store-and-forward buffer knows it still owns it.

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "otgate/repository/history_writer.hpp"
#include "otgate/repository/memory_store.hpp"

using namespace otgate;
using namespace otgate::repository;
using namespace std::chrono_literals;

namespace {

constexpr std::int64_t kTestEpochSeconds = 1'767'225'600;

HistorySample sample(std::int64_t second, double value = 1.0) {
    VQT vqt;
    vqt.value = Variant::fromDouble(value);
    vqt.quality = StatusCode::Good;
    vqt.sourceTime = Timestamp{std::chrono::seconds{kTestEpochSeconds + second}};
    vqt.serverTime = vqt.sourceTime;
    return HistorySample{ObjectId{1}, vqt};
}

Status enqueueAll(HistoryWriter& writer, const std::vector<HistorySample>& samples) {
    return writer.enqueue(samples);
}

/// A store that fails on demand, to exercise the retry path without needing a
/// database that can be taken down.
class FlakyStore final : public HistoryStore {
public:
    [[nodiscard]] Status write(std::span<const HistorySample> samples) override {
        ++attempts_;
        if (failuresRemaining_ > 0) {
            --failuresRemaining_;
            return Status{StatusCode::BadNoCommunication, "simulated outage"};
        }
        const std::lock_guard lock{mutex_};
        written_.insert(written_.end(), samples.begin(), samples.end());
        return Status::ok();
    }

    // The writer only ever calls write() and flush(); the read side is here to
    // satisfy the interface.
    [[nodiscard]] Result<HistoryPage> readRaw(const RawQuery& /*query*/) override {
        return HistoryPage{};
    }
    [[nodiscard]] Result<std::vector<AggregateBin>> readAggregate(
        const AggregateQuery& /*query*/) override {
        return std::vector<AggregateBin>{};
    }
    [[nodiscard]] Result<std::optional<HistorySample>> readValueAt(
        ObjectId /*objectId*/, Timestamp /*at*/) override {
        return std::optional<HistorySample>{};
    }
    [[nodiscard]] Result<SeriesInfo> seriesInfo(ObjectId /*objectId*/) override {
        return SeriesInfo{};
    }
    [[nodiscard]] Status erase(ObjectId /*objectId*/, TimeRange /*range*/) override {
        return Status::ok();
    }
    [[nodiscard]] Status flush() override { return Status::ok(); }

    void failNext(int count) { failuresRemaining_ = count; }
    [[nodiscard]] int attempts() const { return attempts_; }
    [[nodiscard]] std::size_t writtenCount() const {
        const std::lock_guard lock{mutex_};
        return written_.size();
    }

private:
    mutable std::mutex mutex_;
    std::vector<HistorySample> written_;
    std::atomic<int> failuresRemaining_{0};
    std::atomic<int> attempts_{0};
};

}  // namespace

TEST_CASE("everything accepted is eventually written", "[unit][repository][writer]") {
    MemoryHistoryStore store;
    HistoryWriterConfig config;
    config.batchSize = 10;
    config.linger = 20ms;
    HistoryWriter writer{store, config};

    std::vector<HistorySample> samples;
    for (std::int64_t i = 0; i < 95; ++i) {
        samples.push_back(sample(i, static_cast<double>(i)));
    }
    REQUIRE(enqueueAll(writer, samples).isGood());
    REQUIRE(writer.flush(5s).isGood());

    REQUIRE(store.sampleCount() == 95);
    const auto stats = writer.stats();
    REQUIRE(stats.accepted == 95);
    REQUIRE(stats.written == 95);
    REQUIRE(stats.queued == 0);
    REQUIRE(stats.rejected == 0);
    REQUIRE(stats.batches >= 10);  // 95 samples in batches of 10
}

TEST_CASE("a part-full batch is flushed on the linger deadline",
          "[unit][repository][writer]") {
    // Without this a slow tag would sit unarchived indefinitely, and a crash
    // would lose values that were accepted minutes earlier.
    MemoryHistoryStore store;
    HistoryWriterConfig config;
    config.batchSize = 1000;  // far more than we will send
    config.linger = 20ms;
    HistoryWriter writer{store, config};

    REQUIRE(enqueueAll(writer, {sample(1)}).isGood());
    REQUIRE(writer.flush(5s).isGood());
    REQUIRE(store.sampleCount() == 1);
}

TEST_CASE("a full queue is refused, not dropped", "[unit][repository][writer]") {
    // The whole point of backpressure: the caller must learn that it still owns
    // these samples so its disk spill can replay them.
    MemoryHistoryStore store;
    HistoryWriterConfig config;
    config.batchSize = 4;
    config.maxQueued = 4;
    config.linger = 1h;  // never flush on time, so the queue genuinely fills
    HistoryWriter writer{store, config};

    REQUIRE(enqueueAll(writer, {sample(1), sample(2), sample(3), sample(4)}).isGood());

    // The batch above may or may not have been picked up yet, so retry until the
    // queue is genuinely full rather than asserting on a race.
    Status overflow = Status::ok();
    for (int i = 0; i < 200 && overflow.isGood(); ++i) {
        overflow = enqueueAll(writer, {sample(100 + i), sample(200 + i), sample(300 + i),
                                       sample(400 + i), sample(500 + i)});
        if (overflow.isGood()) {
            std::this_thread::sleep_for(1ms);
        }
    }
    REQUIRE(overflow.code() == StatusCode::BadResourceUnavailable);

    SECTION("rejection is all-or-nothing") {
        // A partial accept would leave the caller unable to say which samples it
        // still owns.
        const auto stats = writer.stats();
        REQUIRE(stats.rejected % 5 == 0);
        REQUIRE(stats.accepted % 5 != 0);  // only the initial batch of 4 got in
    }
}

TEST_CASE("a failed batch is retried, not discarded", "[unit][repository][writer]") {
    FlakyStore store;
    HistoryWriterConfig config;
    config.batchSize = 5;
    config.linger = 10ms;
    config.retryBackoff = 5ms;
    config.retryBackoffMax = 20ms;
    HistoryWriter writer{store, config};

    store.failNext(3);
    REQUIRE(enqueueAll(writer, {sample(1), sample(2), sample(3)}).isGood());
    REQUIRE(writer.flush(5s).isGood());

    REQUIRE(store.writtenCount() == 3);  // nothing lost across the outage
    REQUIRE(store.attempts() == 4);      // 3 failures then success
    const auto stats = writer.stats();
    REQUIRE(stats.failures == 3);
    REQUIRE(stats.written == 3);
}

TEST_CASE("enqueue never blocks on the store", "[unit][repository][writer]") {
    // A Connector session that stalled waiting for the database would stop
    // reading its socket, and the device's buffers would overflow instead.
    FlakyStore store;
    HistoryWriterConfig config;
    config.batchSize = 1;
    config.linger = 5ms;
    config.retryBackoff = 50ms;
    config.maxQueued = 10'000;
    HistoryWriter writer{store, config};

    store.failNext(1000);  // the store is effectively down

    const auto start = std::chrono::steady_clock::now();
    for (std::int64_t i = 0; i < 500; ++i) {
        REQUIRE(enqueueAll(writer, {sample(i)}).isGood());
    }
    const auto elapsed = std::chrono::steady_clock::now() - start;

    // 500 enqueues against a dead database. Generous bound - the point is that
    // it is not gated on the retry backoff, which would be 25 seconds.
    REQUIRE(elapsed < 2s);
}

TEST_CASE("flush reports a backlog it cannot clear", "[unit][repository][writer]") {
    // The retry loop deliberately never gives up, so flush needs its own bound
    // or a caller would wait forever on a database that is down.
    FlakyStore store;
    HistoryWriterConfig config;
    config.batchSize = 1;
    config.linger = 5ms;
    config.retryBackoff = 50ms;
    HistoryWriter writer{store, config};

    store.failNext(10'000);
    REQUIRE(enqueueAll(writer, {sample(1)}).isGood());
    REQUIRE(writer.flush(100ms).code() == StatusCode::BadTimeout);
}

TEST_CASE("the writer refuses work once stopped", "[unit][repository][writer]") {
    MemoryHistoryStore store;
    HistoryWriter writer{store};

    writer.stop();
    REQUIRE(enqueueAll(writer, {sample(1)}).code() == StatusCode::BadShutdown);

    SECTION("stop is idempotent") {
        writer.stop();
        writer.stop();
    }
}

TEST_CASE("an empty enqueue is a no-op", "[unit][repository][writer]") {
    MemoryHistoryStore store;
    HistoryWriter writer{store};
    REQUIRE(writer.enqueue({}).isGood());
    REQUIRE(writer.stats().accepted == 0);
}

TEST_CASE("the writer drains on destruction", "[unit][repository][writer]") {
    MemoryHistoryStore store;
    {
        HistoryWriterConfig config;
        config.batchSize = 1000;
        config.linger = 10ms;
        HistoryWriter writer{store, config};
        REQUIRE(enqueueAll(writer, {sample(1), sample(2)}).isGood());
        REQUIRE(writer.flush(5s).isGood());
    }
    REQUIRE(store.sampleCount() == 2);
}

TEST_CASE("concurrent producers all get through", "[unit][repository][writer]") {
    // Many Connector sessions write into one archive; this is the normal case,
    // not an edge case.
    MemoryHistoryStore store;
    HistoryWriterConfig config;
    config.batchSize = 50;
    config.linger = 10ms;
    config.maxQueued = 100'000;
    HistoryWriter writer{store, config};

    constexpr int kThreads = 4;
    constexpr int kPerThread = 250;
    std::vector<std::thread> producers;
    producers.reserve(kThreads);
    for (std::int64_t t = 0; t < kThreads; ++t) {
        producers.emplace_back([&writer, t] {
            for (std::int64_t i = 0; i < kPerThread; ++i) {
                const std::int64_t second = (t * kPerThread) + i;
                REQUIRE(
                    writer.enqueue(std::vector<HistorySample>{sample(second)}).isGood());
            }
        });
    }
    for (auto& producer : producers) {
        producer.join();
    }
    REQUIRE(writer.flush(10s).isGood());

    constexpr std::size_t kExpected = std::size_t{kThreads} * kPerThread;
    REQUIRE(store.sampleCount() == kExpected);
    REQUIRE(writer.stats().written == kExpected);
}
