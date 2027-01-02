// Modbus address grammar, codec and scan planner.
//
// The codec tests assert EXACT BYTE PATTERNS against hand-computed registers,
// not round-trips. A round-trip through encode and decode proves only that the
// two functions agree with each other, which they would also do if both were
// wrong in the same direction - and a wrong word order is the one Modbus bug
// that returns a plausible number instead of an error.

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "otgate/drivers/modbus_address.hpp"
#include "otgate/drivers/modbus_codec.hpp"
#include "otgate/drivers/scan_plan.hpp"

using namespace otgate;
using namespace otgate::drivers::modbus;

namespace {

/// Parse and require success, so a test reads as the thing it is testing.
[[nodiscard]] Address parsed(const std::string& text) {
    auto address = parseAddress(text);
    INFO("parsing '" << text << "': " << address.status().toString());
    REQUIRE(address);
    return *address;
}

}  // namespace

// ---------------------------------------------------------------------------

TEST_CASE("the canonical address form parses and round-trips", "[modbus][address]") {
    SECTION("a bare register defaults to int16") {
        const auto address = parsed("unit:1/holding:0");
        CHECK(address.unit == 1);
        CHECK(address.block == Block::Holding);
        CHECK(address.offset == 0);
        CHECK(address.type == ValueType::Int16);
        CHECK(address.order == WordOrder::ABCD);
        CHECK(address.registerCount() == 1);
        // An int16 occupies one register, so the order is not printed: printing
        // it would invite the belief that it does something there.
        CHECK(address.toString() == "unit:1/holding:0:int16");
    }

    SECTION("a bit block implies the bit type and prints no type") {
        const auto coil = parsed("unit:3/coil:17");
        CHECK(coil.block == Block::Coil);
        CHECK(coil.type == ValueType::Bit);
        CHECK(coil.toString() == "unit:3/coil:17");

        const auto discrete = parsed("unit:1/discrete:4");
        CHECK(discrete.block == Block::Discrete);
        CHECK(discrete.toString() == "unit:1/discrete:4");
    }

    SECTION("a multi-register value prints its word order") {
        const auto address = parsed("unit:1/holding:100:float32:cdab");
        CHECK(address.type == ValueType::Float32);
        CHECK(address.order == WordOrder::CDAB);
        CHECK(address.registerCount() == 2);
        CHECK(address.toString() == "unit:1/holding:100:float32:cdab");
    }

    SECTION("every block spelling and alias is accepted") {
        CHECK(parsed("unit:1/coil:0").block == Block::Coil);
        CHECK(parsed("unit:1/do:0").block == Block::Coil);
        CHECK(parsed("unit:1/discrete:0").block == Block::Discrete);
        CHECK(parsed("unit:1/di:0").block == Block::Discrete);
        CHECK(parsed("unit:1/holding:0").block == Block::Holding);
        CHECK(parsed("unit:1/hr:0").block == Block::Holding);
        CHECK(parsed("unit:1/input:0").block == Block::Input);
        CHECK(parsed("unit:1/ir:0").block == Block::Input);
    }

    SECTION("case does not matter on input but output is canonical") {
        const auto address = parsed("UNIT:2/HOLDING:5:FLOAT32:DCBA");
        CHECK(address.toString() == "unit:2/holding:5:float32:dcba");
    }

    SECTION("every type parses with the right register count") {
        CHECK(parsed("unit:1/holding:0:int16").registerCount() == 1);
        CHECK(parsed("unit:1/holding:0:uint16").registerCount() == 1);
        CHECK(parsed("unit:1/holding:0:int32").registerCount() == 2);
        CHECK(parsed("unit:1/holding:0:uint32").registerCount() == 2);
        CHECK(parsed("unit:1/holding:0:float32").registerCount() == 2);
        CHECK(parsed("unit:1/holding:0:int64").registerCount() == 4);
        CHECK(parsed("unit:1/holding:0:uint64").registerCount() == 4);
        CHECK(parsed("unit:1/holding:0:float64").registerCount() == 4);
    }

    SECTION("a string carries its byte length and rounds up to whole registers") {
        const auto even = parsed("unit:1/holding:200:string:20");
        CHECK(even.length == 20);
        CHECK(even.registerCount() == 10);
        CHECK(even.toString() == "unit:1/holding:200:string:20");

        // An odd length still needs the whole register carrying its last byte.
        const auto odd = parsed("unit:1/holding:200:string:7");
        CHECK(odd.length == 7);
        CHECK(odd.registerCount() == 4);
    }

    SECTION("every word order parses") {
        CHECK(parsed("unit:1/holding:0:int32:abcd").order == WordOrder::ABCD);
        CHECK(parsed("unit:1/holding:0:int32:badc").order == WordOrder::BADC);
        CHECK(parsed("unit:1/holding:0:int32:cdab").order == WordOrder::CDAB);
        CHECK(parsed("unit:1/holding:0:int32:dcba").order == WordOrder::DCBA);
    }
}

TEST_CASE("malformed addresses are refused with a reason", "[modbus][address]") {
    struct Case {
        const char* text;
        const char* mustMention;
    };

    // Each message must name what was wrong. "bad address" at 2am costs an hour;
    // "unit 300 is out of range 0-247" costs nothing.
    const std::vector<Case> cases{
        {"", "empty"},
        {"unit:1holding:0", "/"},
        {"unit:1/", "block"},
        {"unit:1/holding", "offset"},
        {"slave:1/holding:0", "unit:"},
        {"unit:300/holding:0", "out of range"},
        {"unit:1/register:0", "unknown block"},
        {"unit:1/holding:abc", "whole number"},
        {"unit:1/holding:0:double", "unknown type"},
        {"unit:1/holding:0:int32:efgh", "unknown word order"},
        {"unit:1/holding:0:string", "byte length"},
        {"unit:1/holding:0:string:0", "out of range"},
        {"unit:1/holding:0:string:9999", "out of range"},
        {"unit:1/holding:0:int16:abcd:extra", "trailing"},
        // A contradiction the grammar alone allows.
        {"unit:1/coil:0:int16", "single bits"},
        {"unit:1/holding:0:bit", "not bits"},
        // Running off the end of the address space.
        {"unit:1/holding:65535:float64", "past the end"},
    };

    for (const auto& item : cases) {
        INFO("address: '" << item.text << "'");
        const auto result = parseAddress(item.text);
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadConfigurationError);
        const std::string message = result.status().toString();
        INFO("message: " << message);
        CHECK(message.find(item.mustMention) != std::string::npos);
    }
}

TEST_CASE("the classic 4xxxxx form translates with the off-by-one correct",
          "[modbus][address]") {
    // THE CASE THAT MATTERS. 40001 is holding register ZERO. Off by one here
    // shifts an entire tag list onto its neighbours, which reads as plausible
    // numbers from the wrong tag.
    SECTION("the first register of each block is offset zero") {
        CHECK(parsed("40001").offset == 0);
        CHECK(parsed("40001").block == Block::Holding);
        CHECK(parsed("30001").offset == 0);
        CHECK(parsed("30001").block == Block::Input);
        CHECK(parsed("10001").offset == 0);
        CHECK(parsed("10001").block == Block::Discrete);
        CHECK(parsed("1").offset == 0);
        CHECK(parsed("1").block == Block::Coil);
    }

    SECTION("the documented examples") {
        CHECK(parsed("40001").toString() == "unit:1/holding:0:int16");
        CHECK(parsed("30010").toString() == "unit:1/input:9:int16");
        CHECK(parsed("10005").toString() == "unit:1/discrete:4");
        CHECK(parsed("12").toString() == "unit:1/coil:11");
    }

    SECTION("the 6-digit form for devices with more than 9999 registers") {
        CHECK(parsed("400001").toString() == "unit:1/holding:0:int16");
        CHECK(parsed("412345").offset == 12344);
    }

    SECTION("a classic address can be given a non-default unit") {
        const auto address = parseClassicAddress("40001", 7);
        REQUIRE(address);
        CHECK(address->unit == 7);
        CHECK(address->toString() == "unit:7/holding:0:int16");
    }

    SECTION("a number in no block is refused rather than guessed") {
        for (const char* text : {"0", "20000", "50000", "99999"}) {
            INFO("classic: " << text);
            const auto result = parseAddress(text);
            REQUIRE_FALSE(result);
            CHECK(result.status().toString().find("classic") != std::string::npos);
        }
    }

    SECTION("a canonical address is never read as classic") {
        // The discriminator is the separator, so there is no ambiguity between
        // the two forms.
        CHECK(parsed("unit:1/holding:40001").offset == 40001);
    }
}

// ---------------------------------------------------------------------------

TEST_CASE("word order produces exactly the documented byte layout", "[modbus][codec]") {
    // 0x01020304 is chosen so every byte is distinct: a swap that moves the
    // wrong byte cannot coincidentally produce the right answer.
    //
    // Naming the bytes A=01 B=02 C=03 D=04 from most significant:
    //   abcd  R0=AB=0x0102  R1=CD=0x0304
    //   badc  R0=BA=0x0201  R1=DC=0x0403
    //   cdab  R0=CD=0x0304  R1=AB=0x0102
    //   dcba  R0=DC=0x0403  R1=BA=0x0201
    struct Case {
        WordOrder order;
        std::uint16_t r0;
        std::uint16_t r1;
    };
    const std::vector<Case> cases{
        {WordOrder::ABCD, 0x0102, 0x0304},
        {WordOrder::BADC, 0x0201, 0x0403},
        {WordOrder::CDAB, 0x0304, 0x0102},
        {WordOrder::DCBA, 0x0403, 0x0201},
    };

    for (const auto& item : cases) {
        INFO("order: " << wordOrderName(item.order));
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::UInt32;
        address.order = item.order;

        SECTION(std::string{"decode "} + std::string{wordOrderName(item.order)}) {
            const std::vector<std::uint16_t> registers{item.r0, item.r1};
            const auto value = decodeRegisters(address, registers);
            REQUIRE(value);
            REQUIRE(value->asUInt64().has_value());
            CHECK(*value->asUInt64() == 0x01020304U);
            CHECK(value->type() == DataType::UInt32);
        }

        SECTION(std::string{"encode "} + std::string{wordOrderName(item.order)}) {
            const auto registers =
                encodeRegisters(address, Variant::fromUInt32(0x01020304U));
            REQUIRE(registers);
            REQUIRE(registers->size() == 2);
            CHECK((*registers)[0] == item.r0);
            CHECK((*registers)[1] == item.r1);
        }
    }
}

TEST_CASE("a float decodes from the exact IEEE-754 registers", "[modbus][codec]") {
    // 3.14f is 0x4048F5C3. These registers were computed by hand from that,
    // not produced by this codec.
    Address address;
    address.block = Block::Holding;
    address.type = ValueType::Float32;

    SECTION("big-endian, the common default") {
        address.order = WordOrder::ABCD;
        const std::vector<std::uint16_t> registers{0x4048, 0xF5C3};
        const auto value = decodeRegisters(address, registers);
        REQUIRE(value);
        REQUIRE(value->asDouble().has_value());
        CHECK(*value->asDouble() == Catch::Approx(3.14).epsilon(1e-6));
        CHECK(value->type() == DataType::Float);
    }

    SECTION("word-swapped, which is just as common in the field") {
        address.order = WordOrder::CDAB;
        const std::vector<std::uint16_t> registers{0xF5C3, 0x4048};
        const auto value = decodeRegisters(address, registers);
        REQUIRE(value);
        CHECK(*value->asDouble() == Catch::Approx(3.14).epsilon(1e-6));
    }

    SECTION("THE BUG THIS FILE EXISTS FOR: the wrong order is a plausible number") {
        // Read big-endian registers as if they were word-swapped. The point is
        // that this does NOT fail - it returns a number, and that is precisely
        // why the order has to be carried in the address rather than guessed.
        address.order = WordOrder::CDAB;
        const std::vector<std::uint16_t> bigEndianRegisters{0x4048, 0xF5C3};
        const auto value = decodeRegisters(address, bigEndianRegisters);
        REQUIRE(value);
        REQUIRE(value->asDouble().has_value());
        CHECK(*value->asDouble() != Catch::Approx(3.14).epsilon(1e-6));
        // 0xF5C34048 as a float is about -4.96e32: finite, not NaN, and utterly
        // wrong. Nothing downstream can tell.
        CHECK(std::isfinite(*value->asDouble()));
    }
}

TEST_CASE("integers keep their declared width and sign", "[modbus][codec]") {
    SECTION("a negative int16 is two's complement in one register") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::Int16;

        const auto registers = encodeRegisters(address, Variant::fromInt16(-1));
        REQUIRE(registers);
        REQUIRE(registers->size() == 1);
        // 0xFFFF, not 0xFFFFFFFFFFFFFFFF masked badly.
        CHECK((*registers)[0] == 0xFFFF);

        const auto value = decodeRegisters(address, *registers);
        REQUIRE(value);
        CHECK(*value->asInt64() == -1);
        CHECK(value->type() == DataType::Int16);
    }

    SECTION("a negative int32 spans two registers correctly") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::Int32;

        const auto registers = encodeRegisters(address, Variant::fromInt32(-2));
        REQUIRE(registers);
        REQUIRE(registers->size() == 2);
        CHECK((*registers)[0] == 0xFFFF);
        CHECK((*registers)[1] == 0xFFFE);
    }

    SECTION("the declared type is preserved, not widened") {
        // Step 5's deadband treats a type change as always-archive, so a
        // register that reported Int16 once must not report Int64 later or
        // every sample would look like a type change.
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::UInt16;
        const std::vector<std::uint16_t> registers{42};
        const auto value = decodeRegisters(address, registers);
        REQUIRE(value);
        CHECK(value->type() == DataType::UInt16);
    }
}

TEST_CASE("a value that does not fit is refused, never truncated", "[modbus][codec]") {
    // Truncation is never right for a setpoint. 70000 written to a uint16 as
    // 4464 is a silent error with physical consequences.
    SECTION("too large for the declared width") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::UInt16;
        const auto result = encodeRegisters(address, Variant::fromInt32(70000));
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadOutOfRange);
        CHECK(result.status().toString().find("70000") != std::string::npos);
    }

    SECTION("negative into unsigned") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::UInt16;
        const auto result = encodeRegisters(address, Variant::fromInt32(-5));
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadOutOfRange);
    }

    SECTION("a string into a numeric register") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::Int16;
        const auto result = encodeRegisters(address, Variant::fromString("not a number"));
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadTypeMismatch);
    }

    SECTION("a double beyond float range does not become infinity") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::Float32;
        const auto result = encodeRegisters(address, Variant::fromDouble(1e300));
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadOutOfRange);
    }

    SECTION("a short register run is an error, not a zero-padded guess") {
        Address address;
        address.block = Block::Holding;
        address.type = ValueType::Float32;
        const std::vector<std::uint16_t> tooFew{0x4048};
        const auto result = decodeRegisters(address, tooFew);
        REQUIRE_FALSE(result);
        CHECK(result.status().toString().find("needs 2") != std::string::npos);
    }
}

TEST_CASE("strings are padded and trimmed predictably", "[modbus][codec]") {
    Address address;
    address.block = Block::Holding;
    address.type = ValueType::String;
    address.length = 10;

    SECTION("text lands two characters per register, first in the high byte") {
        const auto registers = encodeRegisters(address, Variant::fromString("AB"));
        REQUIRE(registers);
        REQUIRE(registers->size() == 5);
        CHECK((*registers)[0] == 0x4142);  // 'A' 'B'
        // The rest is NUL-padded, so a shorter value does not leave the tail of
        // a longer previous one behind.
        CHECK((*registers)[1] == 0);
        CHECK((*registers)[4] == 0);
    }

    SECTION("an odd-length value keeps its last byte in a high position") {
        const auto registers = encodeRegisters(address, Variant::fromString("ABC"));
        REQUIRE(registers);
        CHECK((*registers)[1] == 0x4300);  // 'C' then padding
    }

    SECTION("trailing NULs are padding, not content") {
        // 'B''A' | 'T''C' | 'H' then padding. Written out per byte because the
        // first attempt at this constant had the last register byte-swapped,
        // and the test read "BATC" - the padding NUL landed mid-string.
        const std::vector<std::uint16_t> registers{0x4241, 0x5443, 0x4800, 0, 0};
        const auto value = decodeRegisters(address, registers);
        REQUIRE(value);
        REQUIRE(value->asString().has_value());
        CHECK(*value->asString() == "BATCH");
    }

    SECTION("a value longer than the field is refused") {
        const auto result =
            encodeRegisters(address, Variant::fromString("far too long for ten"));
        REQUIRE_FALSE(result);
        CHECK(result.code() == StatusCode::BadOutOfRange);
    }
}

TEST_CASE("coils accept booleans and a numeric 0 or 1", "[modbus][codec]") {
    Address address;
    address.block = Block::Coil;
    address.type = ValueType::Bit;

    CHECK(encodeBit(address, Variant::fromBool(true)).valueOr(false));
    CHECK_FALSE(encodeBit(address, Variant::fromBool(false)).valueOr(true));

    // A northbound UA client writing to a coil may well send an integer.
    CHECK(encodeBit(address, Variant::fromInt16(1)).valueOr(false));
    CHECK_FALSE(encodeBit(address, Variant::fromInt16(0)).valueOr(true));

    // Anything else is refused rather than coerced to "nonzero is true", which
    // would turn a mistyped setpoint into a coil command.
    const auto two = encodeBit(address, Variant::fromInt16(2));
    REQUIRE_FALSE(two);
    CHECK(two.code() == StatusCode::BadOutOfRange);

    const auto text = encodeBit(address, Variant::fromString("on"));
    REQUIRE_FALSE(text);
    CHECK(text.code() == StatusCode::BadTypeMismatch);
}

// ---------------------------------------------------------------------------

TEST_CASE("the scan planner coalesces adjacent registers", "[modbus][scan]") {
    SECTION("100 consecutive registers become ONE request") {
        // This is the planner's entire justification. At a 5 ms round trip,
        // 100 separate reads is half a second per scan; one read is 5 ms.
        std::vector<Address> addresses;
        for (std::uint16_t i = 0; i < 100; ++i) {
            addresses.push_back(parsed("unit:1/holding:" + std::to_string(i)));
        }
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].start == 0);
        CHECK(plan[0].count == 100);
        CHECK(plan[0].members.size() == 100);
    }

    SECTION("a small gap is crossed, a large one is not") {
        const std::vector<Address> addresses{
            parsed("unit:1/holding:0"),
            parsed("unit:1/holding:4"),    // gap of 3, under the default 8
            parsed("unit:1/holding:100"),  // gap of 95, far over
        };
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() == 2);
        CHECK(plan[0].start == 0);
        CHECK(plan[0].count == 5);  // 0..4 inclusive
        CHECK(plan[0].members.size() == 2);
        CHECK(plan[1].start == 100);
        CHECK(plan[1].count == 1);
    }

    SECTION("the gap threshold is honoured exactly") {
        const std::vector<Address> addresses{parsed("unit:1/holding:0"),
                                             parsed("unit:1/holding:9")};
        ScanPlanOptions tight;
        tight.maxGap = 8;
        // Register 0 ends at 1; register 9 leaves a gap of 8, which is allowed.
        CHECK(planScan(addresses, tight).size() == 1);

        tight.maxGap = 7;
        CHECK(planScan(addresses, tight).size() == 2);

        // Zero merges only strictly adjacent addresses.
        ScanPlanOptions none;
        none.maxGap = 0;
        CHECK(planScan(addresses, none).size() == 2);
        const std::vector<Address> adjacent{parsed("unit:1/holding:0"),
                                            parsed("unit:1/holding:1")};
        CHECK(planScan(adjacent, none).size() == 1);
    }

    SECTION("a block never spans two address spaces") {
        // Holding 0 and input 0 are different storage reached by different
        // function codes, and so is each unit. Merging them would read one and
        // report it as the other.
        const std::vector<Address> addresses{
            parsed("unit:1/holding:0"), parsed("unit:1/input:0"),
            parsed("unit:1/coil:0"),    parsed("unit:1/discrete:0"),
            parsed("unit:2/holding:0"),
        };
        const auto plan = planScan(addresses);
        CHECK(plan.size() == 5);
    }

    SECTION("the 125-register protocol limit is never exceeded") {
        std::vector<Address> addresses;
        for (std::uint16_t i = 0; i < 300; ++i) {
            addresses.push_back(parsed("unit:1/holding:" + std::to_string(i)));
        }
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() >= 3);
        std::size_t covered = 0;
        for (const auto& block : plan) {
            INFO("block at " << block.start << " count " << block.count);
            CHECK(block.count <= kMaxRegistersPerRead);
            covered += block.members.size();
        }
        CHECK(covered == 300);
    }

    SECTION("a caller asking past the protocol limit is clamped, not obeyed") {
        std::vector<Address> addresses;
        for (std::uint16_t i = 0; i < 200; ++i) {
            addresses.push_back(parsed("unit:1/holding:" + std::to_string(i)));
        }
        ScanPlanOptions greedy;
        greedy.maxBlockRegisters = 500;  // beyond what any device will answer
        const auto plan = planScan(addresses, greedy);
        for (const auto& block : plan) {
            CHECK(block.count <= kMaxRegistersPerRead);
        }
    }

    SECTION("coils get their own much larger limit") {
        std::vector<Address> addresses;
        for (std::uint16_t i = 0; i < 500; ++i) {
            addresses.push_back(parsed("unit:1/coil:" + std::to_string(i)));
        }
        const auto plan = planScan(addresses);
        // 500 bits fit in one request; 500 registers would not.
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].count == 500);
    }

    SECTION("a wide value extends the block by its full width") {
        const std::vector<Address> addresses{
            parsed("unit:1/holding:0:float64"),  // 4 registers, 0..3
        };
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].count == 4);
    }

    SECTION("overlapping tags are both served by one block") {
        // An int32 and its low word are both legitimate tags on the same
        // registers.
        const std::vector<Address> addresses{
            parsed("unit:1/holding:10:int32"),
            parsed("unit:1/holding:11:uint16"),
        };
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].start == 10);
        CHECK(plan[0].count == 2);
        CHECK(plan[0].members.size() == 2);
    }

    SECTION("unsorted input plans the same as sorted") {
        const std::vector<Address> shuffled{
            parsed("unit:1/holding:5"),
            parsed("unit:1/holding:1"),
            parsed("unit:1/holding:3"),
            parsed("unit:1/holding:0"),
        };
        const auto plan = planScan(shuffled);
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].start == 0);
        CHECK(plan[0].count == 6);
        CHECK(plan[0].members.size() == 4);
    }

    SECTION("an empty set plans nothing") {
        CHECK(planScan({}).empty());
    }

    SECTION("offsetWithin locates a tag inside its block's reply") {
        const std::vector<Address> addresses{parsed("unit:1/holding:10"),
                                             parsed("unit:1/holding:12")};
        const auto plan = planScan(addresses);
        REQUIRE(plan.size() == 1);
        CHECK(plan[0].offsetWithin(addresses[0]) == 0);
        CHECK(plan[0].offsetWithin(addresses[1]) == 2);
    }
}
