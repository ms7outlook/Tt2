#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <string_view>

#include "otgate/common/status.hpp"

using otgate::isBad;
using otgate::isGood;
using otgate::isKnownStatus;
using otgate::isUncertain;
using otgate::isUsable;
using otgate::Result;
using otgate::Severity;
using otgate::severityOf;
using otgate::Status;
using otgate::StatusCode;
using otgate::statusDescription;
using otgate::statusName;

TEST_CASE("severity is decoded from the top two bits", "[status]") {
    // These three anchor the whole quality model; if they are wrong, every
    // value in the historian is mislabelled.
    STATIC_REQUIRE(severityOf(StatusCode::Good) == Severity::Good);
    STATIC_REQUIRE(severityOf(StatusCode::Uncertain) == Severity::Uncertain);
    STATIC_REQUIRE(severityOf(StatusCode::Bad) == Severity::Bad);

    STATIC_REQUIRE(severityOf(StatusCode::BadDeviceFailure) == Severity::Bad);
    STATIC_REQUIRE(severityOf(StatusCode::UncertainLastUsableValue) ==
                   Severity::Uncertain);
    STATIC_REQUIRE(severityOf(StatusCode::GoodLocalOverride) == Severity::Good);
}

TEST_CASE("GoodCascade is Good despite a non-zero high byte", "[status]") {
    // 0x04090000 - the sub-code bits are set but severity bits are 0b00. A
    // naive `raw != 0 means not good` check would get this wrong, and cascade
    // handshaking codes are exactly what a DCS reports.
    STATIC_REQUIRE(otgate::rawValue(StatusCode::GoodCascade) == 0x04090000u);
    STATIC_REQUIRE(isGood(StatusCode::GoodCascade));
    STATIC_REQUIRE(!isBad(StatusCode::GoodCascade));
}

TEST_CASE("reserved severity 0b11 is treated as Bad", "[status]") {
    // The spec reserves 0b11. Anything we cannot interpret must never read as
    // usable data.
    const auto reserved = static_cast<StatusCode>(0xC0000000u);
    REQUIRE(severityOf(reserved) == Severity::Bad);
    REQUIRE(isBad(reserved));
    REQUIRE_FALSE(isUsable(reserved));
}

TEST_CASE("Uncertain counts as usable", "[status]") {
    // UA's Uncertain means "degraded but meaningful". Dropping it would discard
    // a sensor's last usable reading during a comms outage.
    STATIC_REQUIRE(isUsable(StatusCode::UncertainLastUsableValue));
    STATIC_REQUIRE(isUsable(StatusCode::Good));
    STATIC_REQUIRE(!isUsable(StatusCode::BadNotConnected));
}

TEST_CASE("names and descriptions resolve for known codes", "[status]") {
    REQUIRE(statusName(StatusCode::BadDeviceFailure) == "BadDeviceFailure");
    REQUIRE(statusName(StatusCode::Good) == "Good");
    REQUIRE_FALSE(statusDescription(StatusCode::BadDeviceFailure).empty());
    REQUIRE(isKnownStatus(StatusCode::BadNodeIdUnknown));
}

TEST_CASE("unknown vendor codes degrade gracefully", "[status]") {
    // Devices do emit codes outside the standard table. Lookup must not crash
    // or report a neighbouring code's name.
    const auto vendor = static_cast<StatusCode>(0x80FF1234u);
    REQUIRE_FALSE(isKnownStatus(vendor));
    REQUIRE(statusName(vendor) == "Unknown");
    REQUIRE(statusDescription(vendor).empty());
    REQUIRE(isBad(vendor));
    REQUIRE(otgate::toString(vendor) == "Unknown (0x80FF1234)");
}

TEST_CASE("toString renders name and hex value", "[status]") {
    REQUIRE(otgate::toString(StatusCode::BadTimeout) == "BadTimeout (0x800A0000)");
}

TEST_CASE("the generated table has no duplicate names or values", "[status]") {
    // The generator enforces this, but the enum and the lookup table are
    // produced by two different include passes; a drift between them would be
    // silent.
    std::set<std::string> names;
    std::set<std::uint32_t> values;
    std::size_t count = 0;

#define OTGATE_STATUSCODE(name, value, desc) \
    ++count;                                 \
    names.insert(#name);                     \
    values.insert(value);
#include "otgate/common/statuscode_table.inc"  // NOLINT
#undef OTGATE_STATUSCODE

    REQUIRE(count > 200);
    REQUIRE(names.size() == count);
    REQUIRE(values.size() == count);
}

TEST_CASE("every table entry round-trips through lookup", "[status]") {
#define OTGATE_STATUSCODE(name, value, desc)                     \
    {                                                            \
        const auto code = static_cast<StatusCode>(value);        \
        INFO("code " #name);                                     \
        REQUIRE(isKnownStatus(code));                            \
        REQUIRE(statusName(code) == std::string_view { #name }); \
    }
#include "otgate/common/statuscode_table.inc"  // NOLINT
#undef OTGATE_STATUSCODE
}

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

TEST_CASE("a default Status is Good", "[status]") {
    const Status status;
    REQUIRE(status.isGood());
    REQUIRE(static_cast<bool>(status));
    REQUIRE_FALSE(status.hasDetail());
}

TEST_CASE("Status is truthy only for Good, not Uncertain", "[status]") {
    // Deliberate: a caller writing a setpoint to a PLC must opt in to accepting
    // Uncertain rather than have it pass a bare `if (status)`.
    const Status uncertain{StatusCode::UncertainLastUsableValue};
    REQUIRE_FALSE(static_cast<bool>(uncertain));
    REQUIRE(uncertain.isUncertain());
    REQUIRE(uncertain.isUsable());
}

TEST_CASE("Status carries optional detail", "[status]") {
    const Status status{StatusCode::BadDeviceFailure, "unit 3, register 40001"};
    REQUIRE(status.hasDetail());
    REQUIRE(status.detail() == "unit 3, register 40001");
    REQUIRE(status.toString() == "BadDeviceFailure (0x808B0000): unit 3, register 40001");
}

TEST_CASE("Status equality compares the code only", "[status]") {
    // Detail is diagnostic text, not semantics - two failures of the same kind
    // from different registers are the same status.
    const Status a{StatusCode::BadTimeout, "device A"};
    const Status b{StatusCode::BadTimeout, "device B"};
    REQUIRE(a == b);
    REQUIRE(a == StatusCode::BadTimeout);
}

TEST_CASE("withDetail replaces context without changing the code", "[status]") {
    const Status base{StatusCode::BadNotConnected};
    const Status annotated = base.withDetail("tcp connect refused");
    REQUIRE(annotated.code() == StatusCode::BadNotConnected);
    REQUIRE(annotated.detail() == "tcp connect refused");
    REQUIRE_FALSE(base.hasDetail());  // the original is untouched
}

// ---------------------------------------------------------------------------
// Result<T>
// ---------------------------------------------------------------------------

TEST_CASE("Result holds a value", "[result]") {
    Result<int> result{42};
    REQUIRE(result.hasValue());
    REQUIRE(static_cast<bool>(result));
    REQUIRE(result.value() == 42);
    REQUIRE(*result == 42);
    REQUIRE(result.status().isGood());
    REQUIRE(result.code() == StatusCode::Good);
}

TEST_CASE("Result holds an error", "[result]") {
    Result<int> result{Status{StatusCode::BadTimeout, "no reply"}};
    REQUIRE_FALSE(result.hasValue());
    REQUIRE(result.code() == StatusCode::BadTimeout);
    REQUIRE(result.status().detail() == "no reply");
    REQUIRE(result.valueOr(7) == 7);
}

TEST_CASE("Result converts implicitly from a bare StatusCode", "[result]") {
    const auto produce = []() -> Result<int> { return StatusCode::BadNotFound; };
    const auto result = produce();
    REQUIRE_FALSE(result.hasValue());
    REQUIRE(result.code() == StatusCode::BadNotFound);
}

TEST_CASE("Result rejects a non-bad status in the error slot", "[result]") {
    // Returning Result<T>{Status{}} is almost always an uninitialised-status
    // bug. Reporting phantom success would hide it; we surface it instead.
    Result<int> fromGood{Status{StatusCode::Good}};
    REQUIRE_FALSE(fromGood.hasValue());
    REQUIRE(fromGood.code() == StatusCode::BadInternalError);

    Result<int> fromUncertain{Status{StatusCode::UncertainLastUsableValue}};
    REQUIRE_FALSE(fromUncertain.hasValue());
    REQUIRE(fromUncertain.code() == StatusCode::BadInternalError);
}

TEST_CASE("Result supports move-only payloads", "[result]") {
    Result<std::unique_ptr<int>> result{std::make_unique<int>(5)};
    REQUIRE(result.hasValue());
    auto owned = std::move(result).value();
    REQUIRE(*owned == 5);
}

TEST_CASE("Result<T> arrow operator reaches members", "[result]") {
    Result<std::string> result{std::string{"hello"}};
    REQUIRE(result->size() == 5);
}
