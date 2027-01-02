// UA <-> otgate conversions.
//
// Two things are being pinned down here, and they have different lifetimes:
//
//   The NODEID TEXTUAL FORM is what the model stores forever. If it does not
//   round-trip exactly, a tag written today is unreadable tomorrow - so it is
//   tested against hand-written strings in the spelling UaExpert produces,
//   not only against our own printer.
//
//   The VARIANT MAPPING must preserve the DECLARED type, not just the value.
//   Step 5's deadband treats a type change as always-archive, so a node that
//   reports Int16 once and Int64 later would look like it changed type on every
//   sample and exception reporting would silently stop working.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <open62541/types.h>
#include <open62541/types_generated.h>

#include <cstdint>
#include <numbers>
#include <string>
#include <vector>

#include "otgate/opcua/convert.hpp"
#include "otgate/opcua/raii.hpp"

using namespace otgate;
using namespace otgate::opcua;

namespace {

/// Round-trip a Variant through UA and back.
[[nodiscard]] Result<Variant> throughUa(const Variant& value) {
    auto encoded = toUaVariant(value);
    if (!encoded) {
        return encoded.status();
    }
    return fromUaVariant(**encoded);
}

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("node ids round-trip through their textual form", "[opcua][nodeid]") {
    // The spellings below are what the OPC Foundation's own tools print, which
    // is what an engineer pastes in. They are written out literally rather than
    // generated, so the test cannot agree with a wrong printer.
    SECTION("a string identifier, the most common kind in practice") {
        const auto id = parseNodeId("ns=2;s=Demo.Static.Scalar.Double");
        REQUIRE(id);
        CHECK((*id)->namespaceIndex == 2);
        CHECK((*id)->identifierType == UA_NODEIDTYPE_STRING);
        CHECK(formatNodeId(**id) == "ns=2;s=Demo.Static.Scalar.Double");
    }

    SECTION("a numeric identifier") {
        const auto id = parseNodeId("ns=3;i=1001");
        REQUIRE(id);
        CHECK((*id)->namespaceIndex == 3);
        CHECK((*id)->identifierType == UA_NODEIDTYPE_NUMERIC);
        CHECK((*id)->identifier.numeric == 1001);
        CHECK(formatNodeId(**id) == "ns=3;i=1001");
    }

    SECTION("namespace 0 is implied on input and omitted on output") {
        // Both spellings must parse to the same node, and the canonical form
        // must be the short one - otherwise the standard nodes would be stored
        // two different ways.
        const auto implied = parseNodeId("i=2258");
        const auto explicitZero = parseNodeId("ns=0;i=2258");
        REQUIRE(implied);
        REQUIRE(explicitZero);
        CHECK(UA_NodeId_equal(implied->get(), explicitZero->get()));
        CHECK(formatNodeId(**implied) == "i=2258");
        CHECK(formatNodeId(**explicitZero) == "i=2258");
    }

    SECTION("a GUID identifier") {
        const auto id = parseNodeId("ns=1;g=09087e75-8e5e-499b-954f-f2a9603db28a");
        REQUIRE(id);
        CHECK((*id)->identifierType == UA_NODEIDTYPE_GUID);
        CHECK(formatNodeId(**id) == "ns=1;g=09087e75-8e5e-499b-954f-f2a9603db28a");
    }

    SECTION("a byte-string identifier") {
        const auto id = parseNodeId("ns=1;b=TGlnaHQ=");
        REQUIRE(id);
        CHECK((*id)->identifierType == UA_NODEIDTYPE_BYTESTRING);
        CHECK(formatNodeId(**id) == "ns=1;b=TGlnaHQ=");
    }

    SECTION("a string identifier containing separators survives") {
        // A semicolon or an equals sign inside the identifier must not be
        // re-parsed as structure: plant servers do produce these.
        const auto id = parseNodeId("ns=2;s=Line1;Tag=Temp");
        REQUIRE(id);
        CHECK(formatNodeId(**id) == "ns=2;s=Line1;Tag=Temp");
    }

    SECTION("the highest namespace index is accepted") {
        const auto id = parseNodeId("ns=65535;i=1");
        REQUIRE(id);
        CHECK((*id)->namespaceIndex == 65535);
    }
}

TEST_CASE("malformed node ids are refused with a reason", "[opcua][nodeid]") {
    struct Case {
        const char* text;
        const char* mustMention;
    };
    const std::vector<Case> cases{
        {"", "empty"},
        {"ns=2", "has ns= but no"},
        {"ns=2;", "identifier of the form"},
        {"ns=2;x=thing", "unknown identifier kind"},
        {"ns=abc;i=1", "namespace index"},
        {"ns=70000;i=1", "out of range"},
        {"ns=2;i=notanumber", "numeric identifier"},
        {"ns=2;g=not-a-guid", "GUID"},
        {"ns=2;s=", "empty string identifier"},
        {"i=1;extra", "numeric identifier"},
    };

    for (const auto& item : cases) {
        INFO("node id: '" << item.text << "'");
        const auto result = parseNodeId(item.text);
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadNodeIdInvalid);
        const std::string message = result.status().toString();
        INFO("message: " << message);
        CHECK(message.find(item.mustMention) != std::string::npos);
    }
}

// ---------------------------------------------------------------------------

TEST_CASE("every scalar type round-trips and keeps its declared type",
          "[opcua][variant]") {
    SECTION("boolean") {
        const auto out = throughUa(Variant::fromBool(true));
        REQUIRE(out);
        CHECK(out->type() == DataType::Boolean);
        CHECK(out->asBool() == true);
    }

    SECTION("the narrow integers keep their width, not their value's width") {
        // THE CASE THAT MATTERS. A UA Int16 holding 42 and a UA Int64 holding 42
        // are the same number and different types. Widening on the way through
        // would make the archive see a type change on the first sample after a
        // restart.
        struct Case {
            Variant value;
            DataType expected;
        };
        const std::vector<Case> cases{
            {Variant::fromSByte(-5), DataType::SByte},
            {Variant::fromByte(250), DataType::Byte},
            {Variant::fromInt16(-3000), DataType::Int16},
            {Variant::fromUInt16(60000), DataType::UInt16},
            {Variant::fromInt32(-100000), DataType::Int32},
            {Variant::fromUInt32(4000000000U), DataType::UInt32},
            {Variant::fromInt64(-5000000000LL), DataType::Int64},
            {Variant::fromUInt64(18000000000000000000ULL), DataType::UInt64},
        };
        for (const auto& item : cases) {
            INFO("declared: " << dataTypeName(item.expected));
            const auto out = throughUa(item.value);
            REQUIRE(out);
            CHECK(out->type() == item.expected);
            CHECK(out->toString() == item.value.toString());
        }
    }

    SECTION("float stays float and does not become double") {
        const auto out = throughUa(Variant::fromFloat(3.14F));
        REQUIRE(out);
        CHECK(out->type() == DataType::Float);
        CHECK(*out->asDouble() == Catch::Approx(3.14).epsilon(1e-6));
    }

    SECTION("double") {
        const auto out = throughUa(Variant::fromDouble(std::numbers::e));
        REQUIRE(out);
        CHECK(out->type() == DataType::Double);
        CHECK(*out->asDouble() == Catch::Approx(2.718281828459045));
    }

    SECTION("string, including non-ASCII bytes") {
        // Written as a literal rather than hex escapes: "\xc2\xb0C" makes the
        // compiler read "\xb0C" as one escape and reject it.
        const std::string degreeCelsius = "Reactor 3 / Temp °C";
        const auto out = throughUa(Variant::fromString(degreeCelsius));
        REQUIRE(out);
        CHECK(out->type() == DataType::String);
        CHECK(*out->asString() == degreeCelsius);
    }

    SECTION("an empty string is not a null") {
        const auto out = throughUa(Variant::fromString(""));
        REQUIRE(out);
        CHECK(out->type() == DataType::String);
        CHECK(out->asString()->empty());
    }

    SECTION("datetime keeps 100ns resolution") {
        // UA ticks are 100ns, so a timestamp on a tick boundary must survive
        // exactly - a rounded timestamp would reorder samples in the archive.
        const Timestamp when{std::chrono::nanoseconds{1'700'000'000'123'456'700LL}};
        const auto out = throughUa(Variant::fromDateTime(when));
        REQUIRE(out);
        CHECK(out->type() == DataType::DateTime);
        CHECK(out->asDateTime()->toUaTicks() == when.toUaTicks());
    }

    SECTION("bytestring") {
        const ByteString bytes{std::byte{0x00}, std::byte{0xFF}, std::byte{0x41}};
        const auto out = throughUa(Variant::fromByteString(bytes));
        REQUIRE(out);
        CHECK(out->type() == DataType::ByteString);
        REQUIRE(out->asByteString() != nullptr);
        CHECK(*out->asByteString() == bytes);
    }

    SECTION("a null variant stays null in both directions") {
        const auto encoded = toUaVariant(Variant{});
        REQUIRE(encoded);
        CHECK(UA_Variant_isEmpty(encoded->get()));
        const auto out = fromUaVariant(**encoded);
        REQUIRE(out);
        CHECK(out->isNull());
    }
}

TEST_CASE("arrays round-trip and keep their element type", "[opcua][variant]") {
    SECTION("boolean array") {
        // vector<bool> is a bitfield, so the encoder cannot hand its buffer
        // straight to UA - a detail the compiler caught and this pins down.
        const std::vector<bool> values{true, false, true, true};
        const auto out = throughUa(Variant::fromBoolArray(values));
        REQUIRE(out);
        CHECK(out->isArray());
        CHECK(out->type() == DataType::Boolean);
        CHECK(out->size() == 4);
    }

    SECTION("narrow integer arrays keep their declared element type") {
        const std::vector<std::int64_t> values{-1, 0, 1, 32767};
        for (const DataType declared :
             {DataType::Int16, DataType::Int32, DataType::Int64}) {
            INFO("declared: " << dataTypeName(declared));
            const auto out = throughUa(Variant::fromInt64Array(values, declared));
            REQUIRE(out);
            CHECK(out->isArray());
            CHECK(out->type() == declared);
            CHECK(out->size() == values.size());
        }
    }

    SECTION("unsigned integer arrays") {
        const std::vector<std::uint64_t> values{0, 1, 65535};
        for (const DataType declared :
             {DataType::UInt16, DataType::UInt32, DataType::UInt64}) {
            INFO("declared: " << dataTypeName(declared));
            const auto out = throughUa(Variant::fromUInt64Array(values, declared));
            REQUIRE(out);
            CHECK(out->type() == declared);
            CHECK(out->size() == values.size());
        }
    }

    SECTION("float and double arrays are distinguished") {
        const std::vector<double> values{1.5, -2.25, 0.0};
        for (const DataType declared : {DataType::Float, DataType::Double}) {
            INFO("declared: " << dataTypeName(declared));
            const auto out = throughUa(Variant::fromDoubleArray(values, declared));
            REQUIRE(out);
            CHECK(out->type() == declared);
            CHECK(out->size() == 3);
        }
    }

    SECTION("string array") {
        const std::vector<std::string> values{"alpha", "", "gamma"};
        const auto out = throughUa(Variant::fromStringArray(values));
        REQUIRE(out);
        CHECK(out->isArray());
        CHECK(out->type() == DataType::String);
        CHECK(out->size() == 3);
    }

    SECTION("datetime array") {
        const std::vector<Timestamp> values{
            Timestamp{std::chrono::nanoseconds{1'700'000'000'000'000'000LL}},
            Timestamp{std::chrono::nanoseconds{1'700'000'001'000'000'000LL}},
        };
        const auto out = throughUa(Variant::fromDateTimeArray(values));
        REQUIRE(out);
        CHECK(out->type() == DataType::DateTime);
        CHECK(out->size() == 2);
    }

    SECTION("an empty array is still an array, not a null") {
        const auto out = throughUa(Variant::fromDoubleArray({}, DataType::Double));
        REQUIRE(out);
        CHECK(out->size() == 0);
    }
}

// ---------------------------------------------------------------------------

TEST_CASE("status codes map both ways", "[opcua][status]") {
    SECTION("the codes we know are an exact cast") {
        // libs/common's StatusCode holds the real UA numeric values, so this is
        // identity rather than a lookup table that could drift.
        const std::vector<StatusCode> codes{
            StatusCode::Good,          StatusCode::Uncertain,
            StatusCode::Bad,           StatusCode::BadNodeIdUnknown,
            StatusCode::BadTimeout,    StatusCode::BadUserAccessDenied,
            StatusCode::BadOutOfRange, StatusCode::UncertainLastUsableValue,
        };
        for (const StatusCode code : codes) {
            INFO("code: " << statusName(code));
            CHECK(fromUaStatus(toUaStatus(code)) == code);
        }
    }

    SECTION("Good is numerically zero, as UA specifies") {
        CHECK(toUaStatus(StatusCode::Good) == UA_STATUSCODE_GOOD);
        CHECK(fromUaStatus(UA_STATUSCODE_GOOD) == StatusCode::Good);
    }

    SECTION("a vendor-specific code keeps its severity rather than reading Good") {
        // THE CASE THAT MATTERS. A server may return a code this build does not
        // know. Collapsing it to a generic error would be merely unhelpful;
        // collapsing it to Good would archive a bad reading as trustworthy.
        CHECK(fromUaStatus(0x8000'0000U | 0x0FFFU) == StatusCode::Bad);
        CHECK(fromUaStatus(0x4000'0000U | 0x0FFFU) == StatusCode::Uncertain);
        CHECK(fromUaStatus(0x0000'0FFFU) == StatusCode::Good);
    }

    SECTION("known UA codes map to their named equivalents") {
        CHECK(fromUaStatus(UA_STATUSCODE_BADNODEIDUNKNOWN) ==
              StatusCode::BadNodeIdUnknown);
        CHECK(fromUaStatus(UA_STATUSCODE_BADUSERACCESSDENIED) ==
              StatusCode::BadUserAccessDenied);
    }
}

// ---------------------------------------------------------------------------

TEST_CASE("a UA DataValue is exactly a VQT", "[opcua][vqt]") {
    // This conversion is why UA is the natural northbound protocol for this
    // gateway: a DataValue carries value, status and both timestamps, which is
    // precisely what a VQT is. It has to be lossless in both directions or the
    // archive and the northbound view disagree.
    const Timestamp source{std::chrono::nanoseconds{1'700'000'000'500'000'000LL}};
    const Timestamp server{std::chrono::nanoseconds{1'700'000'000'600'000'000LL}};

    VQT original;
    original.value = Variant::fromDouble(42.5);
    original.quality = StatusCode::Good;
    original.sourceTime = source;
    original.serverTime = server;

    const auto encoded = toUaDataValue(original);
    REQUIRE(encoded);
    CHECK((*encoded)->hasValue);
    CHECK((*encoded)->hasStatus);
    CHECK((*encoded)->hasSourceTimestamp);
    CHECK((*encoded)->hasServerTimestamp);

    const VQT out = fromUaDataValue(**encoded);
    CHECK(out.quality == StatusCode::Good);
    CHECK(out.value.type() == DataType::Double);
    CHECK(*out.value.asDouble() == Catch::Approx(42.5));
    CHECK(out.sourceTime.toUaTicks() == source.toUaTicks());
    CHECK(out.serverTime.toUaTicks() == server.toUaTicks());

    SECTION("a bad quality survives with its value") {
        VQT bad;
        bad.value = Variant::fromDouble(0.0);
        bad.quality = StatusCode::BadNoCommunication;
        bad.sourceTime = source;
        const auto encodedBad = toUaDataValue(bad);
        REQUIRE(encodedBad);
        const VQT outBad = fromUaDataValue(**encodedBad);
        CHECK(outBad.quality == StatusCode::BadNoCommunication);
    }

    SECTION("a UA timestamp of zero reads back as absent, not as 1601") {
        // The mirror of the case below. UA tick 0 is the 1601 epoch, and a null
        // Timestamp is 0 nanoseconds since 1970, so the two zeros are NOT the
        // same instant - passing one through unconverted put a real 1601 date
        // on a sample that had none.
        UaDataValue raw;
        const double number = 1.0;
        UA_Variant_setScalarCopy(&raw->value, &number, &UA_TYPES[UA_TYPES_DOUBLE]);
        raw->hasValue = true;
        raw->sourceTimestamp = 0;
        raw->hasSourceTimestamp = true;
        const VQT decoded = fromUaDataValue(*raw);
        CHECK_FALSE(decoded.sourceTime.hasValue());
    }

    SECTION("an absent timestamp is reported absent, not as the year 1601") {
        // Timestamp treats zero as "no value", and a client would otherwise
        // plot 1601 as a real point.
        VQT noTime;
        noTime.value = Variant::fromInt16(7);
        noTime.quality = StatusCode::Good;
        const auto encodedNoTime = toUaDataValue(noTime);
        REQUIRE(encodedNoTime);
        CHECK_FALSE((*encodedNoTime)->hasSourceTimestamp);
        CHECK_FALSE((*encodedNoTime)->hasServerTimestamp);
    }
}

// ---------------------------------------------------------------------------

TEST_CASE("the RAII holders clean up on every path", "[opcua][raii]") {
    // ASan is the real gate here - these assertions mostly prove the holders
    // behave, and the sanitizer build proves nothing leaked while they did.
    SECTION("a holder clears what a UA call wrote into it") {
        UaVariant value;
        const double raw = 1.0;
        UA_Variant_setScalarCopy(value.get(), &raw, &UA_TYPES[UA_TYPES_DOUBLE]);
        CHECK_FALSE(UA_Variant_isEmpty(value.get()));
        // Destruction at scope exit is the thing under test; ASan reports it.
    }

    SECTION("moving leaves the source safe to destroy") {
        UaVariant first;
        const double raw = 2.0;
        UA_Variant_setScalarCopy(first.get(), &raw, &UA_TYPES[UA_TYPES_DOUBLE]);

        UaVariant second{std::move(first)};
        CHECK_FALSE(UA_Variant_isEmpty(second.get()));
        // The moved-from holder must be empty rather than a second owner of the
        // same allocation, or both destructors free it.
        // Reading the moved-from object IS the assertion, so both move checks
        // are suppressed. A region rather than NOLINTNEXTLINE because
        // clang-format wraps this call and the diagnostic lands mid-statement.
        // NOLINTBEGIN(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
        CHECK(UA_Variant_isEmpty(first.get()));
        // NOLINTEND(bugprone-use-after-move,clang-analyzer-cplusplus.Move)
    }

    SECTION("move assignment clears what it replaces") {
        UaVariant first;
        UaVariant second;
        const double one = 1.0;
        const double two = 2.0;
        UA_Variant_setScalarCopy(first.get(), &one, &UA_TYPES[UA_TYPES_DOUBLE]);
        UA_Variant_setScalarCopy(second.get(), &two, &UA_TYPES[UA_TYPES_DOUBLE]);
        second = std::move(first);
        CHECK_FALSE(UA_Variant_isEmpty(second.get()));
    }

    SECTION("release hands ownership out") {
        UaNodeId id;
        id.adopt(UA_NODEID_STRING_ALLOC(1, "owned"));
        UA_NodeId taken = id.release();
        CHECK(id->identifierType == UA_NODEIDTYPE_NUMERIC);  // re-initialised
        CHECK(taken.identifierType == UA_NODEIDTYPE_STRING);
        UA_NodeId_clear(&taken);  // the caller now owns it
    }
}
