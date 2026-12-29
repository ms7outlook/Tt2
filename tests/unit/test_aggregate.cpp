// Aggregate maths.
//
// These tests exist because an aggregate is the one part of a historian that
// can be confidently, silently wrong. A dropped sample eventually shows up as a
// gap on a trend; a TimeAverage that weights samples equally instead of by
// duration just produces a plausible number that nobody questions.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "otgate/repository/history_store.hpp"

using namespace otgate;
using namespace otgate::repository;
using Catch::Approx;

namespace {

constexpr auto kSecond = std::chrono::seconds{1};

Timestamp at(std::int64_t second) {
    return Timestamp{std::chrono::seconds{second}};
}

HistorySample sample(std::int64_t second, double value,
                     StatusCode quality = StatusCode::Good) {
    VQT vqt;
    vqt.value = Variant::fromDouble(value);
    vqt.quality = quality;
    vqt.sourceTime = at(second);
    vqt.serverTime = at(second);
    return HistorySample{ObjectId{1}, vqt};
}

AggregateQuery query(Aggregate aggregate, std::int64_t fromSecond, std::int64_t toSecond,
                     std::chrono::nanoseconds interval) {
    AggregateQuery q;
    q.objectId = ObjectId{1};
    q.range = TimeRange{at(fromSecond), at(toSecond)};
    q.aggregate = aggregate;
    q.interval = interval;
    return q;
}

}  // namespace

TEST_CASE("aggregate names round-trip", "[unit][repository][aggregate]") {
    for (const auto aggregate :
         {Aggregate::Raw, Aggregate::Interpolative, Aggregate::Average,
          Aggregate::TimeAverage, Aggregate::Minimum, Aggregate::Maximum,
          Aggregate::Count, Aggregate::Delta, Aggregate::PercentGood}) {
        const auto name = aggregateName(aggregate);
        INFO("aggregate " << name);
        REQUIRE(parseAggregate(name) == aggregate);
    }

    SECTION("parsing ignores case") {
        REQUIRE(parseAggregate("timeaverage") == Aggregate::TimeAverage);
        REQUIRE(parseAggregate("PERCENTGOOD") == Aggregate::PercentGood);
    }

    SECTION("None is accepted as an alias for Raw") {
        // OPC UA HA clients send "None" when they want unprocessed values.
        REQUIRE(parseAggregate("None") == Aggregate::Raw);
        // ...but it is never what we emit back.
        REQUIRE(aggregateName(Aggregate::Raw) == "Raw");
    }

    SECTION("an unknown name is rejected rather than guessed") {
        REQUIRE_FALSE(parseAggregate("Median").has_value());
        REQUIRE_FALSE(parseAggregate("").has_value());
    }
}

TEST_CASE("binning", "[unit][repository][aggregate]") {
    const std::vector<HistorySample> samples{sample(0, 1.0), sample(10, 2.0),
                                             sample(20, 3.0)};

    SECTION("a zero interval collapses to one bin over the whole range") {
        const auto bins =
            computeAggregate(samples, query(Aggregate::Count, 0, 30, {}), std::nullopt);
        REQUIRE(bins.size() == 1);
        REQUIRE(bins[0].start == at(0));
        REQUIRE(bins[0].end == at(30));
        REQUIRE(bins[0].value == 3.0);
    }

    SECTION("an interval that does not divide the range clips the final bin") {
        // 25 s of range in 10 s bins: the third bin must be 5 s, not 10 s, or
        // the aggregate would cover time the caller did not ask about.
        const auto bins = computeAggregate(
            samples, query(Aggregate::Count, 0, 25, 10 * kSecond), std::nullopt);
        REQUIRE(bins.size() == 3);
        REQUIRE(bins[2].start == at(20));
        REQUIRE(bins[2].end == at(25));
    }

    SECTION("an empty range yields no bins") {
        REQUIRE(computeAggregate(samples, query(Aggregate::Count, 10, 10, kSecond),
                                 std::nullopt)
                    .empty());
        REQUIRE(computeAggregate(samples, query(Aggregate::Count, 20, 10, kSecond),
                                 std::nullopt)
                    .empty());
    }

    SECTION("an absurd bin count is refused instead of exhausting memory") {
        // One nanosecond bins across an hour. A units mistake in a REST query
        // must not be able to take the historian down.
        const auto bins = computeAggregate(
            samples, query(Aggregate::Count, 0, 3600, std::chrono::nanoseconds{1}),
            std::nullopt);
        REQUIRE(bins.empty());
    }

    SECTION("samples land in the bin whose half-open interval contains them") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::Count, 0, 30, 10 * kSecond), std::nullopt);
        REQUIRE(bins.size() == 3);
        // A sample exactly on a boundary belongs to the bin it starts.
        REQUIRE(bins[0].sampleCount == 1);
        REQUIRE(bins[1].sampleCount == 1);
        REQUIRE(bins[2].sampleCount == 1);
    }
}

TEST_CASE("Average versus TimeAverage", "[unit][repository][aggregate]") {
    // The case that makes the distinction matter. A tag sits at 0 for 90 s, then
    // is written twice in the last 10 s as it rises to 100. Exception reporting
    // produces three samples; two of them describe the final 10 seconds.
    const std::vector<HistorySample> samples{sample(0, 0.0), sample(90, 50.0),
                                             sample(95, 100.0)};

    SECTION("Average counts each sample once") {
        const auto bins = computeAggregate(samples, query(Aggregate::Average, 0, 100, {}),
                                           std::nullopt);
        REQUIRE(bins.size() == 1);
        REQUIRE(bins[0].value.has_value());
        REQUIRE(*bins[0].value == Approx(50.0));  // (0 + 50 + 100) / 3
    }

    SECTION("TimeAverage weights by how long each value held") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::TimeAverage, 0, 100, {}), std::nullopt);
        REQUIRE(bins.size() == 1);
        REQUIRE(bins[0].value.has_value());
        // 0 for 90 s, 50 for 5 s, 100 for 5 s => 750 / 100
        REQUIRE(*bins[0].value == Approx(7.5));
    }

    SECTION("the two agree on evenly spaced data") {
        const std::vector<HistorySample> even{sample(0, 10.0), sample(10, 20.0),
                                              sample(20, 30.0)};
        const auto avg =
            computeAggregate(even, query(Aggregate::Average, 0, 30, {}), std::nullopt);
        const auto tavg = computeAggregate(even, query(Aggregate::TimeAverage, 0, 30, {}),
                                           std::nullopt);
        REQUIRE(*avg[0].value == Approx(*tavg[0].value));
    }
}

TEST_CASE("the value held at a window's start is carried in",
          "[unit][repository][aggregate]") {
    // Exception-reported data routinely has no sample in a window's leading
    // minutes. Without the prior value the first bin would read as empty, and a
    // trend would show a hole where the signal was simply steady.
    const auto prior = sample(-100, 42.0);
    const std::vector<HistorySample> samples{sample(50, 10.0)};

    SECTION("TimeAverage uses it for the leading edge") {
        const auto bins =
            computeAggregate(samples, query(Aggregate::TimeAverage, 0, 100, {}), prior);
        REQUIRE(bins.size() == 1);
        // 42 for 50 s, 10 for 50 s
        REQUIRE(*bins[0].value == Approx(26.0));
    }

    SECTION("without it the uncovered leading edge is excluded, not zeroed") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::TimeAverage, 0, 100, {}), std::nullopt);
        REQUIRE(bins.size() == 1);
        // Only the covered 50 s counts; treating the gap as 0.0 would halve it.
        REQUIRE(*bins[0].value == Approx(10.0));
        REQUIRE(bins[0].quality == StatusCode::UncertainDataSubNormal);
    }

    SECTION("Maximum sees a peak that was reached before the window opened") {
        const auto bins =
            computeAggregate(samples, query(Aggregate::Maximum, 0, 100, {}), prior);
        REQUIRE(*bins[0].value == Approx(42.0));
    }

    SECTION("the carry rolls from one bin to the next") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::Interpolative, 0, 100, 25 * kSecond), prior);
        REQUIRE(bins.size() == 4);
        REQUIRE(*bins[0].value == Approx(42.0));
        REQUIRE(*bins[1].value == Approx(42.0));
        REQUIRE(*bins[2].value == Approx(10.0));  // sample at 50 s
        REQUIRE(*bins[3].value == Approx(10.0));  // still holding
    }
}

TEST_CASE("an empty bin reports no value rather than zero",
          "[unit][repository][aggregate]") {
    // Reporting 0.0 for an interval where a reactor temperature was simply not
    // sampled is worse than reporting nothing: a trend would plot it.
    const std::vector<HistorySample> samples{sample(0, 100.0)};
    const auto bins = computeAggregate(
        samples, query(Aggregate::Average, 0, 30, 10 * kSecond), std::nullopt);

    REQUIRE(bins.size() == 3);
    REQUIRE(bins[0].value.has_value());
    REQUIRE_FALSE(bins[1].value.has_value());
    REQUIRE_FALSE(bins[2].value.has_value());

    SECTION("but Count is defined at zero - 'no samples' is a real answer") {
        const auto counts = computeAggregate(
            samples, query(Aggregate::Count, 0, 30, 10 * kSecond), std::nullopt);
        REQUIRE(counts[1].value.has_value());
        REQUIRE(*counts[1].value == 0.0);
        REQUIRE(counts[1].quality == StatusCode::Good);
    }
}

TEST_CASE("bad quality is excluded and shows up as reduced coverage",
          "[unit][repository][aggregate]") {
    const std::vector<HistorySample> samples{
        sample(0, 10.0),
        sample(50, 999.0, StatusCode::BadDeviceFailure),
    };

    SECTION("a bad sample does not contribute its value") {
        const auto bins = computeAggregate(samples, query(Aggregate::Average, 0, 100, {}),
                                           std::nullopt);
        REQUIRE(*bins[0].value == Approx(10.0));
    }

    SECTION("it leaves a hole in the interval, which the quality reports") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::TimeAverage, 0, 100, {}), std::nullopt);
        REQUIRE(*bins[0].value == Approx(10.0));
        REQUIRE(bins[0].quality == StatusCode::UncertainDataSubNormal);
    }

    SECTION("PercentGood quantifies the hole") {
        const auto bins = computeAggregate(
            samples, query(Aggregate::PercentGood, 0, 100, {}), std::nullopt);
        REQUIRE(*bins[0].value == Approx(50.0));
    }

    SECTION("an interval with nothing usable reports BadNoData") {
        const std::vector<HistorySample> allBad{
            sample(0, 1.0, StatusCode::BadDeviceFailure)};
        const auto bins =
            computeAggregate(allBad, query(Aggregate::Average, 0, 100, {}), std::nullopt);
        REQUIRE_FALSE(bins[0].value.has_value());
        REQUIRE(bins[0].quality == StatusCode::BadNoData);
    }
}

TEST_CASE("uncertain samples are usable by default", "[unit][repository][aggregate]") {
    const std::vector<HistorySample> samples{
        sample(0, 10.0),
        sample(50, 20.0, StatusCode::UncertainLastUsableValue),
    };

    SECTION("included, the uncertain value counts toward the average") {
        auto q = query(Aggregate::TimeAverage, 0, 100, {});
        REQUIRE(q.includeUncertain);
        const auto bins = computeAggregate(samples, q, std::nullopt);
        REQUIRE(*bins[0].value == Approx(15.0));
        // Covered end to end, but not all of it by Good data.
        REQUIRE(bins[0].quality == StatusCode::UncertainDataSubNormal);
    }

    SECTION("excluded, it becomes a gap") {
        auto q = query(Aggregate::TimeAverage, 0, 100, {});
        q.includeUncertain = false;
        const auto bins = computeAggregate(samples, q, std::nullopt);
        REQUIRE(*bins[0].value == Approx(10.0));
        REQUIRE(bins[0].quality == StatusCode::UncertainDataSubNormal);
    }

    SECTION("a fully Good interval is Good") {
        const std::vector<HistorySample> good{sample(0, 10.0), sample(50, 20.0)};
        const auto bins = computeAggregate(
            good, query(Aggregate::TimeAverage, 0, 100, {}), std::nullopt);
        REQUIRE(bins[0].quality == StatusCode::Good);
    }
}

TEST_CASE("Minimum, Maximum, Count and Delta", "[unit][repository][aggregate]") {
    const std::vector<HistorySample> samples{sample(0, 30.0), sample(10, 10.0),
                                             sample(20, 50.0), sample(30, 20.0)};

    SECTION("Minimum and Maximum") {
        REQUIRE(*computeAggregate(samples, query(Aggregate::Minimum, 0, 40, {}),
                                  std::nullopt)[0]
                     .value == Approx(10.0));
        REQUIRE(*computeAggregate(samples, query(Aggregate::Maximum, 0, 40, {}),
                                  std::nullopt)[0]
                     .value == Approx(50.0));
    }

    SECTION("Count counts samples, including ones it would not average") {
        const std::vector<HistorySample> mixed{
            sample(0, 1.0), sample(1, 2.0, StatusCode::BadDeviceFailure)};
        const auto bins =
            computeAggregate(mixed, query(Aggregate::Count, 0, 40, {}), std::nullopt);
        REQUIRE(*bins[0].value == 2.0);
    }

    SECTION("Delta measures change across the interval") {
        const auto bins =
            computeAggregate(samples, query(Aggregate::Delta, 0, 40, {}), std::nullopt);
        REQUIRE(*bins[0].value == Approx(-10.0));  // 20 - 30
    }

    SECTION("Delta measures from the value in force at the interval start") {
        // The window opens between samples, so the baseline is the value carried
        // in rather than the first sample inside the window.
        const std::vector<HistorySample> later{sample(10, 10.0), sample(30, 20.0)};
        const auto bins =
            computeAggregate(later, query(Aggregate::Delta, 0, 40, {}), sample(-5, 0.0));
        REQUIRE(*bins[0].value == Approx(20.0));  // 20 - 0
    }

    SECTION("a sample on the boundary supersedes the carried value") {
        // samples[0] is timestamped exactly at the window start, so 30 - not the
        // carry - is the value in force there.
        const auto bins = computeAggregate(samples, query(Aggregate::Delta, 0, 40, {}),
                                           sample(-5, 0.0));
        REQUIRE(*bins[0].value == Approx(-10.0));  // 20 - 30
    }

    SECTION("a steady signal has a delta of zero, not an absent one") {
        // The one case where zero is right for a bin with no samples in it.
        const auto bins =
            computeAggregate({}, query(Aggregate::Delta, 0, 40, {}), sample(-5, 7.0));
        REQUIRE(bins[0].value.has_value());
        REQUIRE(*bins[0].value == Approx(0.0));
    }
}

TEST_CASE("integer and boolean tags aggregate as numbers",
          "[unit][repository][aggregate]") {
    // A digital tag's duty cycle is one of the most common things an ERP asks
    // for, and it falls straight out of TimeAverage over a boolean.
    const auto boolSample = [](std::int64_t second, bool value) {
        VQT vqt;
        vqt.value = Variant::fromDouble(value);
        vqt.quality = StatusCode::Good;
        vqt.sourceTime = at(second);
        return HistorySample{ObjectId{1}, vqt};
    };
    const std::vector<HistorySample> samples{boolSample(0, true), boolSample(75, false)};

    const auto bins = computeAggregate(samples, query(Aggregate::TimeAverage, 0, 100, {}),
                                       std::nullopt);
    REQUIRE(*bins[0].value == Approx(0.75));
}

TEST_CASE("a non-numeric tag yields no aggregate", "[unit][repository][aggregate]") {
    // Averaging a string is meaningless; the honest answer is "no value", not a
    // coerced zero.
    VQT vqt;
    vqt.value = Variant::fromString("RUNNING");
    vqt.quality = StatusCode::Good;
    vqt.sourceTime = at(0);
    const std::vector<HistorySample> samples{HistorySample{ObjectId{1}, vqt}};

    const auto bins =
        computeAggregate(samples, query(Aggregate::Average, 0, 100, {}), std::nullopt);
    REQUIRE_FALSE(bins[0].value.has_value());
    REQUIRE(bins[0].sampleCount == 1);  // it was still a sample
}
