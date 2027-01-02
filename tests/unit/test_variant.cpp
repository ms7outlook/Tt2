#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

#include "otgate/model/variant.hpp"

using otgate::ByteString;
using otgate::DataType;
using otgate::StatusCode;
using otgate::Timestamp;
using otgate::Variant;
using DeadbandMode = otgate::Variant::DeadbandMode;

TEST_CASE("the declared type survives widening", "[variant]") {
    // This is the whole point of keeping type and storage apart: the value is
    // stored widened, but the northbound server must still publish UInt16 so a
    // UA client decodes the right width.
    const auto reg = Variant::fromUInt16(42);
    REQUIRE(reg.type() == DataType::UInt16);
    REQUIRE(reg.asUInt64() == 42U);
    REQUIRE(reg.numericValue() == 42.0);

    const auto small = Variant::fromSByte(-5);
    REQUIRE(small.type() == DataType::SByte);
    REQUIRE(small.asInt64() == -5);

    const auto f = Variant::fromFloat(1.5F);
    REQUIRE(f.type() == DataType::Float);
    REQUIRE(f.asDouble() == 1.5);
}

TEST_CASE("values of the same magnitude but different declared type differ",
          "[variant]") {
    // Equality includes the declared type deliberately: publishing a UInt16 tag
    // as Int32 changes what a UA client decodes, so they are not interchangeable.
    REQUIRE_FALSE(Variant::fromUInt16(42) == Variant::fromInt32(42));
    REQUIRE(Variant::fromUInt16(42) == Variant::fromUInt16(42));
}

TEST_CASE("every integer width round-trips exactly at its extremes", "[variant]") {
    REQUIRE(Variant::fromSByte(-128).asInt64() == -128);
    REQUIRE(Variant::fromSByte(127).asInt64() == 127);
    REQUIRE(Variant::fromByte(255).asUInt64() == 255U);
    REQUIRE(Variant::fromInt16(-32768).asInt64() == -32768);
    REQUIRE(Variant::fromUInt16(65535).asUInt64() == 65535U);
    REQUIRE(Variant::fromInt32(std::numeric_limits<std::int32_t>::min()).asInt64() ==
            std::numeric_limits<std::int32_t>::min());
    REQUIRE(Variant::fromUInt32(4'294'967'295U).asUInt64() == 4'294'967'295U);
    REQUIRE(Variant::fromInt64(std::numeric_limits<std::int64_t>::min()).asInt64() ==
            std::numeric_limits<std::int64_t>::min());
    REQUIRE(Variant::fromUInt64(std::numeric_limits<std::uint64_t>::max()).asUInt64() ==
            std::numeric_limits<std::uint64_t>::max());
}

TEST_CASE("uint64 above int64 max does not wrap negative", "[variant]") {
    // Returning a negative int64 here would be worse than refusing: a setpoint
    // that reads as -1 instead of 18446744073709551615 is actionable nonsense.
    const auto huge = Variant::fromUInt64(std::numeric_limits<std::uint64_t>::max());
    REQUIRE_FALSE(huge.asInt64().has_value());
    REQUIRE(huge.asUInt64().has_value());
}

TEST_CASE("negative int64 does not become a huge unsigned value", "[variant]") {
    const auto negative = Variant::fromInt64(-1);
    REQUIRE_FALSE(negative.asUInt64().has_value());
    REQUIRE(negative.asInt64() == -1);
}

TEST_CASE("a fractional double is not silently truncated to an integer", "[variant]") {
    // Truncating 3.7 to 3 for an integer tag hides a genuine type error at the
    // driver boundary.
    REQUIRE_FALSE(Variant::fromDouble(3.7).asInt64().has_value());
    REQUIRE(Variant::fromDouble(3.0).asInt64() == 3);
    REQUIRE_FALSE(Variant::fromDouble(std::nan("")).asInt64().has_value());
    REQUIRE_FALSE(Variant::fromDouble(std::numeric_limits<double>::infinity())
                      .asInt64()
                      .has_value());
}

TEST_CASE("numeric values read as booleans by zero/non-zero", "[variant]") {
    // Modbus holding registers used as flags are extremely common.
    REQUIRE(Variant::fromUInt16(0).asBool() == false);
    REQUIRE(Variant::fromUInt16(1).asBool() == true);
    REQUIRE(Variant::fromUInt16(7).asBool() == true);
    REQUIRE(Variant::fromDouble(0.0).asBool() == false);
    REQUIRE(Variant::fromBool(true).asBool() == true);
}

TEST_CASE("non-numeric values have no numeric magnitude", "[variant]") {
    REQUIRE_FALSE(Variant::fromString("hello").numericValue().has_value());
    REQUIRE_FALSE(Variant{}.numericValue().has_value());
    REQUIRE_FALSE(Variant::fromDateTime(Timestamp::now()).numericValue().has_value());
    // An array has no single magnitude, even a numeric one.
    REQUIRE_FALSE(Variant::fromDoubleArray({1.0, 2.0}).numericValue().has_value());
}

TEST_CASE("a null variant is distinguishable from zero", "[variant]") {
    const Variant null;
    REQUIRE(null.isNull());
    REQUIRE(null.type() == DataType::Null);
    REQUIRE(null.size() == 0);
    REQUIRE_FALSE(null.asInt64().has_value());
    REQUIRE_FALSE(Variant::fromInt32(0).isNull());
}

// ---------------------------------------------------------------------------
// make() - the driver-facing boundary
// ---------------------------------------------------------------------------

TEST_CASE("make() rejects storage that cannot hold the declared type", "[variant]") {
    const auto bad = Variant::make(DataType::UInt16, std::string{"not a number"});
    REQUIRE_FALSE(bad.hasValue());
    REQUIRE(bad.code() == StatusCode::BadTypeMismatch);
}

TEST_CASE("make() range-checks against the declared width", "[variant]") {
    // A driver reporting 70000 for a UInt16 register is a bug. Silently
    // truncating it to 4464 would put a plausible-looking wrong number in the
    // historian forever.
    const auto overflow = Variant::make(DataType::UInt16, std::uint64_t{70'000});
    REQUIRE_FALSE(overflow.hasValue());
    REQUIRE(overflow.code() == StatusCode::BadOutOfRange);

    const auto ok = Variant::make(DataType::UInt16, std::uint64_t{65'535});
    REQUIRE(ok.hasValue());
    REQUIRE(ok->type() == DataType::UInt16);
}

TEST_CASE("make() accepts matching arrays and infers arrayness", "[variant]") {
    const auto arr = Variant::make(DataType::Double, std::vector<double>{1.0, 2.0, 3.0});
    REQUIRE(arr.hasValue());
    REQUIRE(arr->isArray());
    REQUIRE(arr->size() == 3);
    REQUIRE(arr->type() == DataType::Double);
}

TEST_CASE("make() rejects a declared ByteString given an array", "[variant]") {
    // A ByteString is one opaque blob, not an array of anything.
    const auto bad = Variant::make(DataType::ByteString, std::vector<std::int64_t>{1, 2});
    REQUIRE_FALSE(bad.hasValue());
    REQUIRE(bad.code() == StatusCode::BadTypeMismatch);
}

TEST_CASE("an out-of-range array element is caught", "[variant]") {
    const auto bad = Variant::make(DataType::Byte, std::vector<std::uint64_t>{1, 2, 300});
    REQUIRE_FALSE(bad.hasValue());
    REQUIRE(bad.code() == StatusCode::BadOutOfRange);
    // The message names the offending value so an engineer can find the register.
    REQUIRE(bad.status().detail().find("300") != std::string_view::npos);
}

TEST_CASE("checkFitsDeclaredType catches a directly-built bad variant", "[variant]") {
    // Drivers and model import can build a Variant without going through
    // make(); Object::validate() relies on this backstop.
    const auto inRange = Variant::fromInt64Array({1, 2, 3}, DataType::Byte);
    REQUIRE(inRange.checkFitsDeclaredType().isGood());

    const auto overflowing = Variant::fromInt64Array({1, 2, 999}, DataType::Byte);
    REQUIRE(overflowing.checkFitsDeclaredType().code() == StatusCode::BadOutOfRange);
}

// ---------------------------------------------------------------------------
// Deadband
// ---------------------------------------------------------------------------

TEST_CASE("absolute deadband", "[variant][deadband]") {
    const auto previous = Variant::fromDouble(100.0);

    REQUIRE_FALSE(Variant::fromDouble(100.4).exceedsDeadband(
        previous, DeadbandMode::Absolute, 0.5));
    REQUIRE(Variant::fromDouble(100.5).exceedsDeadband(previous, DeadbandMode::Absolute,
                                                       0.5));
    // Symmetric: the band is on magnitude, not direction.
    REQUIRE(
        Variant::fromDouble(99.5).exceedsDeadband(previous, DeadbandMode::Absolute, 0.5));
}

TEST_CASE("percent deadband", "[variant][deadband]") {
    const auto previous = Variant::fromDouble(200.0);

    // 1% of 200 is 2.0
    REQUIRE_FALSE(
        Variant::fromDouble(201.9).exceedsDeadband(previous, DeadbandMode::Percent, 1.0));
    REQUIRE(
        Variant::fromDouble(202.0).exceedsDeadband(previous, DeadbandMode::Percent, 1.0));
}

TEST_CASE("percent deadband around zero reports any change", "[variant][deadband]") {
    // A percentage band around zero is zero-width. Without this case a tag
    // sitting at zero would latch silent and never report again - which looks
    // exactly like a working tag with a steady value.
    const auto zero = Variant::fromDouble(0.0);

    REQUIRE(
        Variant::fromDouble(0.0001).exceedsDeadband(zero, DeadbandMode::Percent, 10.0));
    REQUIRE_FALSE(
        Variant::fromDouble(0.0).exceedsDeadband(zero, DeadbandMode::Percent, 10.0));
}

TEST_CASE("no deadband means any change reports", "[variant][deadband]") {
    const auto previous = Variant::fromDouble(100.0);
    REQUIRE(Variant::fromDouble(100.000001)
                .exceedsDeadband(previous, DeadbandMode::None, 0.0));
    REQUIRE_FALSE(
        Variant::fromDouble(100.0).exceedsDeadband(previous, DeadbandMode::None, 0.0));
}

TEST_CASE("a NaN transition always reports", "[variant][deadband]") {
    // NaN never compares equal to itself, so a naive equality check would see a
    // sensor going bad as an unchanging value and stop archiving it.
    const auto good = Variant::fromDouble(42.0);
    const auto nan = Variant::fromDouble(std::nan(""));

    REQUIRE(nan.exceedsDeadband(good, DeadbandMode::Absolute, 100.0));
    REQUIRE(good.exceedsDeadband(nan, DeadbandMode::Absolute, 100.0));
    // Staying NaN is not a new event.
    REQUIRE_FALSE(nan.exceedsDeadband(nan, DeadbandMode::Absolute, 100.0));
}

TEST_CASE("a type change always reports regardless of deadband", "[variant][deadband]") {
    const auto asInt = Variant::fromInt32(100);
    const auto asDouble = Variant::fromDouble(100.0);
    REQUIRE(asDouble.exceedsDeadband(asInt, DeadbandMode::Absolute, 1000.0));
}

TEST_CASE("deadband on non-numeric types falls back to equality", "[variant][deadband]") {
    const auto before = Variant::fromString("RUNNING");
    REQUIRE(Variant::fromString("STOPPED").exceedsDeadband(before, DeadbandMode::Absolute,
                                                           10.0));
    REQUIRE_FALSE(Variant::fromString("RUNNING").exceedsDeadband(
        before, DeadbandMode::Absolute, 10.0));
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------

TEST_CASE("toString renders scalars", "[variant]") {
    REQUIRE(Variant{}.toString() == "null");
    REQUIRE(Variant::fromBool(true).toString() == "true");
    REQUIRE(Variant::fromInt32(-42).toString() == "-42");
    REQUIRE(Variant::fromUInt16(7).toString() == "7");
    REQUIRE(Variant::fromString("hello").toString() == "hello");
    REQUIRE(Variant::fromByteString(ByteString(5)).toString() == "<5 bytes>");
}

TEST_CASE("toString abbreviates long arrays", "[variant]") {
    // A 10,000-element array in a log line helps nobody.
    std::vector<double> many(1000, 1.5);
    const auto text = Variant::fromDoubleArray(many).toString();
    INFO("rendered: " << text);
    REQUIRE(text.find("more") != std::string::npos);
    REQUIRE(text.size() < 200);

    const auto shortText = Variant::fromDoubleArray({1.0, 2.0}).toString();
    REQUIRE(shortText == "[1, 2]");
}

TEST_CASE("boolean arrays render despite vector<bool>'s proxy reference", "[variant]") {
    const auto coils = Variant::fromBoolArray({true, false, true});
    REQUIRE(coils.isArray());
    REQUIRE(coils.size() == 3);
    REQUIRE(coils.toString() == "[true, false, true]");
}

TEST_CASE("a Table is JSON text declared as Table", "[variant]") {
    const auto table = Variant::fromTable(R"({"rows":[]})");
    REQUIRE(table.type() == DataType::Table);
    REQUIRE(table.asString() == R"({"rows":[]})");
}
