// Timestamps.
//
// Three representations meet in this gateway and they do not agree on
// resolution, which is worth stating plainly because the mismatch is a silent
// data-loss hazard rather than a compile error:
//
//   OPC UA DateTime   100-nanosecond ticks since 1601-01-01 UTC (int64)
//   BSON Date         MILLISECONDS since 1970-01-01 UTC (int64)
//   std::chrono       whatever the clock offers; nanoseconds here
//
// The internal representation is nanoseconds since the Unix epoch: it is a
// superset of both wire formats, so nothing is lost in flight.
//
// The pinch point is storage. MongoDB time-series collections require the time
// field to be a BSON Date, which is millisecond-resolution. A 10 ms or 1 s poll
// loses nothing, but sub-millisecond data would be truncated, and truncation in
// a historian is the kind of error nobody notices until they try to correlate
// two fast signals. The history store therefore keeps the millisecond Date for
// indexing AND a sub-millisecond remainder alongside it, so the exact source
// timestamp can always be reconstructed. See libs/repository.

#ifndef OTGATE_MODEL_TIMESTAMP_HPP
#define OTGATE_MODEL_TIMESTAMP_HPP

#include <chrono>
#include <cstdint>
#include <string>

namespace otgate {

/// Nanoseconds since the Unix epoch, UTC.
class Timestamp {
public:
    using rep = std::int64_t;
    using Duration = std::chrono::nanoseconds;
    using TimePoint = std::chrono::sys_time<Duration>;

    constexpr Timestamp() noexcept = default;

    explicit constexpr Timestamp(Duration sinceEpoch) noexcept
        : nanos_(sinceEpoch.count()) {}

    explicit constexpr Timestamp(TimePoint tp) noexcept
        : nanos_(tp.time_since_epoch().count()) {}

    [[nodiscard]] static Timestamp now() noexcept;

    /// The absence of a timestamp, represented by zero.
    ///
    /// This means the Unix epoch itself is NOT representable as a present
    /// value - 1970-01-01T00:00:00.000000000Z reads as "none". That is a
    /// deliberate alignment with OPC UA, which defines DateTime 0 as a null
    /// value rather than as an instant, so the sentinel survives a round trip
    /// through UA without a separate "has value" flag. No industrial
    /// measurement legitimately carries that exact timestamp; a value that
    /// appears to is a driver reporting no source time.
    [[nodiscard]] static constexpr Timestamp none() noexcept { return Timestamp{}; }
    [[nodiscard]] constexpr bool isNone() const noexcept { return nanos_ == 0; }
    [[nodiscard]] constexpr bool hasValue() const noexcept { return nanos_ != 0; }

    [[nodiscard]] constexpr rep nanoseconds() const noexcept { return nanos_; }
    [[nodiscard]] constexpr rep microseconds() const noexcept { return nanos_ / 1'000; }
    [[nodiscard]] constexpr rep milliseconds() const noexcept {
        return floorDiv(nanos_, 1'000'000);
    }
    [[nodiscard]] constexpr rep seconds() const noexcept {
        return floorDiv(nanos_, 1'000'000'000);
    }

    /// Nanoseconds past the whole millisecond, always in [0, 1'000'000).
    /// This is the remainder the history store persists so that a BSON Date
    /// round-trip stays lossless.
    [[nodiscard]] constexpr std::int32_t subMillisecondNanos() const noexcept {
        const rep rem = nanos_ - (milliseconds() * 1'000'000);
        return static_cast<std::int32_t>(rem);
    }

    [[nodiscard]] constexpr TimePoint timePoint() const noexcept {
        return TimePoint{Duration{nanos_}};
    }

    // --- OPC UA DateTime ---------------------------------------------------

    /// 100 ns ticks between 1601-01-01 and 1970-01-01. 369 years including 89
    /// leap days: (369 * 365 + 89) * 86400 * 10^7.
    static constexpr rep kUnixEpochInUaTicks = 116'444'736'000'000'000;

    [[nodiscard]] static constexpr Timestamp fromUaTicks(rep ticks) noexcept {
        return Timestamp{Duration{(ticks - kUnixEpochInUaTicks) * 100}};
    }

    /// Truncates to 100 ns, which is UA's own resolution - not a loss.
    [[nodiscard]] constexpr rep toUaTicks() const noexcept {
        return floorDiv(nanos_, 100) + kUnixEpochInUaTicks;
    }

    // --- BSON Date ---------------------------------------------------------

    [[nodiscard]] static constexpr Timestamp fromBsonMillis(rep millis) noexcept {
        return Timestamp{Duration{millis * 1'000'000}};
    }

    /// Lossy below a millisecond; pair it with subMillisecondNanos().
    [[nodiscard]] constexpr rep toBsonMillis() const noexcept { return milliseconds(); }

    /// Reassemble an exact timestamp from what the history store persisted.
    [[nodiscard]] static constexpr Timestamp fromBsonMillis(
        rep millis, std::int32_t subMillisNanos) noexcept {
        return Timestamp{Duration{(millis * 1'000'000) + subMillisNanos}};
    }

    // --- Text --------------------------------------------------------------

    /// RFC 3339 / ISO 8601 with nanosecond precision, e.g.
    /// "2026-12-29T17:59:26.303441920Z". Returns "none" for an absent stamp.
    [[nodiscard]] std::string toIso8601() const;

    friend constexpr bool operator==(Timestamp a, Timestamp b) noexcept {
        return a.nanos_ == b.nanos_;
    }
    friend constexpr auto operator<=>(Timestamp a, Timestamp b) noexcept {
        return a.nanos_ <=> b.nanos_;
    }

    constexpr Timestamp& operator+=(Duration d) noexcept {
        nanos_ += d.count();
        return *this;
    }
    constexpr Timestamp& operator-=(Duration d) noexcept {
        nanos_ -= d.count();
        return *this;
    }

    friend constexpr Timestamp operator+(Timestamp t, Duration d) noexcept {
        return Timestamp{Duration{t.nanos_ + d.count()}};
    }
    friend constexpr Timestamp operator-(Timestamp t, Duration d) noexcept {
        return Timestamp{Duration{t.nanos_ - d.count()}};
    }
    friend constexpr Duration operator-(Timestamp a, Timestamp b) noexcept {
        return Duration{a.nanos_ - b.nanos_};
    }

private:
    /// Floor division, so that pre-epoch instants truncate toward negative
    /// infinity rather than toward zero. C++ integer division rounds toward
    /// zero, which would make -1'500'000 ns report as -1 ms instead of -2 ms
    /// and put a pre-1970 sample in the wrong millisecond bucket.
    [[nodiscard]] static constexpr rep floorDiv(rep value, rep divisor) noexcept {
        const rep quotient = value / divisor;
        return ((value % divisor != 0) && ((value < 0) != (divisor < 0))) ? quotient - 1
                                                                          : quotient;
    }

    rep nanos_{0};
};

/// Half-open interval [start, end). Used by every history query.
struct TimeRange {
    Timestamp start;
    Timestamp end;

    [[nodiscard]] constexpr bool isEmpty() const noexcept { return !(start < end); }
    [[nodiscard]] constexpr bool contains(Timestamp t) const noexcept {
        return start <= t && t < end;
    }
    [[nodiscard]] constexpr Timestamp::Duration duration() const noexcept {
        return end - start;
    }
};

}  // namespace otgate

#endif  // OTGATE_MODEL_TIMESTAMP_HPP
