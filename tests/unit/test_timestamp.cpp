#include <catch2/catch_test_macros.hpp>

#include <chrono>

#include "otgate/model/timestamp.hpp"

using namespace std::chrono_literals;
using otgate::TimeRange;
using otgate::Timestamp;

TEST_CASE("a default timestamp reads as absent", "[timestamp]") {
    // Zero is the absent-value sentinel, as in OPC UA. Callers must be able to
    // distinguish "this device reported no source time" from a real instant,
    // because substituting the epoch would archive samples 56 years in the past.
    const Timestamp none;
    REQUIRE(none.isNone());
    REQUIRE_FALSE(none.hasValue());

    const auto epochPlusOne = Timestamp{1ns};
    REQUIRE_FALSE(epochPlusOne.isNone());
    REQUIRE(epochPlusOne.hasValue());
}

TEST_CASE("the UA epoch offset matches its derivation", "[timestamp]") {
    // 369 years from 1601 to 1970, including 89 leap days, in 100 ns ticks.
    STATIC_REQUIRE(Timestamp::kUnixEpochInUaTicks == 116'444'736'000'000'000LL);
    STATIC_REQUIRE(Timestamp::kUnixEpochInUaTicks ==
                   ((369LL * 365LL) + 89LL) * 86'400LL * 10'000'000LL);
}

TEST_CASE("OPC UA ticks round-trip", "[timestamp]") {
    SECTION("the Unix epoch maps to the UA offset") {
        REQUIRE(Timestamp{0ns}.toUaTicks() == Timestamp::kUnixEpochInUaTicks);
        REQUIRE(Timestamp::fromUaTicks(Timestamp::kUnixEpochInUaTicks) == Timestamp{0ns});
    }

    SECTION("a 100 ns-aligned instant survives exactly") {
        const auto original = Timestamp{1'765'432'100'000'000'000ns};
        REQUIRE(Timestamp::fromUaTicks(original.toUaTicks()) == original);
    }

    SECTION("sub-100 ns detail truncates, which is UA's own resolution") {
        const auto original = Timestamp{1'000'000'000'000'000'042ns};
        const auto roundTripped = Timestamp::fromUaTicks(original.toUaTicks());
        REQUIRE(roundTripped.nanoseconds() == 1'000'000'000'000'000'000LL);
    }
}

TEST_CASE("BSON millisecond round-trip is lossless with the remainder", "[timestamp]") {
    // MongoDB time-series collections store the time field as a BSON Date,
    // which is millisecond resolution. Truncating silently would corrupt any
    // correlation between two fast signals, so the history store persists the
    // sub-millisecond remainder alongside it.
    const auto original = Timestamp{1'765'432'100'123'456'789ns};

    const auto millis = original.toBsonMillis();
    const auto remainder = original.subMillisecondNanos();

    REQUIRE(millis == 1'765'432'100'123LL);
    REQUIRE(remainder == 456'789);

    const auto restored = Timestamp::fromBsonMillis(millis, remainder);
    REQUIRE(restored == original);
}

TEST_CASE("the sub-millisecond remainder is always non-negative", "[timestamp]") {
    // Guarantees the remainder can be stored in an unsigned-ish field and that
    // reassembly never needs a sign correction.
    for (const auto nanos : {0LL, 1LL, 999'999LL, 1'000'000LL, 1'500'000LL, -1LL,
                             -999'999LL, -1'500'000LL}) {
        const Timestamp t{std::chrono::nanoseconds{nanos}};
        INFO("nanos = " << nanos);
        REQUIRE(t.subMillisecondNanos() >= 0);
        REQUIRE(t.subMillisecondNanos() < 1'000'000);
        REQUIRE(Timestamp::fromBsonMillis(t.toBsonMillis(), t.subMillisecondNanos()) ==
                t);
    }
}

TEST_CASE("pre-epoch instants floor rather than truncate toward zero", "[timestamp]") {
    // C++ integer division rounds toward zero, which would put -1'500'000 ns in
    // millisecond bucket -1 instead of -2 and misplace a pre-1970 sample.
    // Historical backfill from an old historian really does carry such stamps.
    const Timestamp t{-1'500'000ns};
    REQUIRE(t.milliseconds() == -2);
    REQUIRE(t.subMillisecondNanos() == 500'000);
    REQUIRE(Timestamp::fromBsonMillis(t.toBsonMillis(), t.subMillisecondNanos()) == t);

    const Timestamp s{-1'000'000'001ns};
    REQUIRE(s.seconds() == -2);
}

TEST_CASE("ISO 8601 rendering", "[timestamp]") {
    SECTION("absent stamps say so") {
        REQUIRE(Timestamp::none().toIso8601() == "none");
    }

    SECTION("the epoch is the 'none' sentinel, matching UA's null DateTime") {
        // Zero is the absent-value sentinel, so 1970-01-01T00:00:00Z is not
        // representable as a present value. This matches OPC UA, which defines
        // DateTime 0 as null, letting the sentinel survive a UA round trip
        // without a separate "has value" flag. One nanosecond later is a
        // perfectly ordinary instant.
        REQUIRE(Timestamp{0ns}.toIso8601() == "none");
        REQUIRE(Timestamp{1ns}.toIso8601() == "1970-01-01T00:00:00.000000001Z");
    }

    SECTION("nanosecond precision is preserved") {
        // 2026-12-29T17:59:26.303441920Z
        const Timestamp t{1'798'653'566'303'441'920ns};
        const auto text = t.toIso8601();
        INFO("rendered: " << text);
        REQUIRE(text.find('T') != std::string::npos);
        REQUIRE(text.ends_with("Z"));
        REQUIRE(text.find(".303441920") != std::string::npos);
    }
}

TEST_CASE("timestamp arithmetic and ordering", "[timestamp]") {
    const Timestamp base{1'000'000'000ns};

    REQUIRE((base + 500ms).nanoseconds() == 1'500'000'000);
    REQUIRE((base - 500ms).nanoseconds() == 500'000'000);
    REQUIRE((base + 1s) - base == 1s);

    REQUIRE(base < base + 1ns);
    REQUIRE(base <= base);
    REQUIRE(base + 1ns > base);
}

TEST_CASE("now() is monotonic enough to order two reads", "[timestamp]") {
    const auto first = Timestamp::now();
    const auto second = Timestamp::now();
    REQUIRE(first.hasValue());
    REQUIRE(second >= first);
}

TEST_CASE("TimeRange is half-open", "[timestamp]") {
    const TimeRange range{Timestamp{100ns}, Timestamp{200ns}};

    REQUIRE(range.contains(Timestamp{100ns}));  // start is inclusive
    REQUIRE(range.contains(Timestamp{199ns}));
    REQUIRE_FALSE(range.contains(Timestamp{200ns}));  // end is exclusive
    REQUIRE_FALSE(range.contains(Timestamp{99ns}));

    REQUIRE_FALSE(range.isEmpty());
    REQUIRE(range.duration() == 100ns);
}

TEST_CASE("an inverted or degenerate TimeRange is empty", "[timestamp]") {
    // A history query for [t, t) must return nothing rather than everything.
    REQUIRE(TimeRange{Timestamp{200ns}, Timestamp{100ns}}.isEmpty());
    REQUIRE(TimeRange{Timestamp{100ns}, Timestamp{100ns}}.isEmpty());
    REQUIRE_FALSE(
        TimeRange{Timestamp{100ns}, Timestamp{100ns}}.contains(Timestamp{100ns}));
}
