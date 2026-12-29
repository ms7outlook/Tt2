// VQT - Value, Quality, Timestamp. The unit of data in the gateway.
//
// Every value that crosses any boundary is a VQT. Drivers produce them, the
// Connector forwards them, the historian stores them, the northbound server
// publishes them. Nothing in the pipeline handles a bare value, because a value
// without its quality and its source time is not interpretable: 20.5 from a
// disconnected sensor and 20.5 from a healthy one are different facts.

#ifndef OTGATE_MODEL_VQT_HPP
#define OTGATE_MODEL_VQT_HPP

#include <string>

#include "otgate/common/status.hpp"
#include "otgate/model/timestamp.hpp"
#include "otgate/model/variant.hpp"

namespace otgate {

struct VQT {
    Variant value;
    StatusCode quality{StatusCode::Good};

    /// When the value was true at the device. This is the one that matters for
    /// history and for correlating signals.
    Timestamp sourceTime;

    /// When the gateway observed it. Diverges from sourceTime by the poll
    /// interval plus network latency, and by much more after a store-and-forward
    /// backfill - which is precisely why both are kept. Without serverTime you
    /// cannot tell a late-arriving historical batch from live data.
    Timestamp serverTime;

    [[nodiscard]] static VQT good(Variant value, Timestamp sourceTime = {}) {
        const Timestamp source = sourceTime.hasValue() ? sourceTime : Timestamp::now();
        return VQT{std::move(value), StatusCode::Good, source, Timestamp::now()};
    }

    /// A bad reading. The value is deliberately null: a driver that could not
    /// read must not hand back a stale or zero value that a consumer might use.
    [[nodiscard]] static VQT bad(StatusCode code, Timestamp sourceTime = {}) {
        const Timestamp source = sourceTime.hasValue() ? sourceTime : Timestamp::now();
        return VQT{Variant{}, code, source, Timestamp::now()};
    }

    /// A last-known value whose freshness is no longer guaranteed - what a
    /// driver reports while reconnecting. Keeps the value, downgrades quality.
    [[nodiscard]] static VQT uncertain(Variant value, StatusCode code,
                                       Timestamp sourceTime = {}) {
        const Timestamp source = sourceTime.hasValue() ? sourceTime : Timestamp::now();
        return VQT{std::move(value), code, source, Timestamp::now()};
    }

    [[nodiscard]] bool isGood() const noexcept { return otgate::isGood(quality); }
    [[nodiscard]] bool isUncertain() const noexcept {
        return otgate::isUncertain(quality);
    }
    [[nodiscard]] bool isBad() const noexcept { return otgate::isBad(quality); }

    /// Whether a consumer may use this value. Uncertain qualifies - see
    /// docs/architecture.md on why discarding Uncertain loses real data.
    [[nodiscard]] bool isUsable() const noexcept { return otgate::isUsable(quality); }

    /// Latency between the device observing the value and the gateway seeing
    /// it. Zero when either stamp is absent.
    [[nodiscard]] Timestamp::Duration observationLatency() const noexcept {
        if (!sourceTime.hasValue() || !serverTime.hasValue()) {
            return Timestamp::Duration::zero();
        }
        return serverTime - sourceTime;
    }

    [[nodiscard]] std::string toString() const;

    friend bool operator==(const VQT& a, const VQT& b) {
        return a.quality == b.quality && a.sourceTime == b.sourceTime &&
               a.value == b.value;
        // serverTime is deliberately excluded: the same device reading
        // re-delivered after a reconnect is the same fact, and comparing
        // serverTime would make every backfilled sample look distinct.
    }
};

}  // namespace otgate

#endif  // OTGATE_MODEL_VQT_HPP
