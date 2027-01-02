// Variant - a tag value of any supported type.
//
// Design: the DECLARED type is kept separately from the STORED value, and the
// value is stored widened (every signed integer in int64, every unsigned in
// uint64, float in double).
//
// The naive alternative - one std::variant alternative per UA type, plus one
// per array type - comes to 28 alternatives and makes every consumer write a
// 28-arm visitor to do anything. Widening collapses that to a handful of
// storage cases while losing nothing: int64 represents every signed UA integer
// exactly, uint64 every unsigned one, and double represents every float
// exactly. The declared type is retained so the northbound projection still
// publishes "UInt16" rather than "UInt64", and so narrowing back to the wire
// width can be range-checked.
//
// Arrays use std::vector<bool> for boolean arrays. Its proxy-reference
// behaviour is awkward in general, but the operations needed here (size,
// indexing, push_back) are unaffected, and PLC coil blocks are exactly the case
// it compresses well.

#ifndef OTGATE_MODEL_VARIANT_HPP
#define OTGATE_MODEL_VARIANT_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/datatype.hpp"
#include "otgate/model/timestamp.hpp"

namespace otgate {

using ByteString = std::vector<std::byte>;

// Same false positive, and the same reason, as the NOLINT on `class Status` in
// libs/common/status.hpp: clang's static analyzer does not model std::variant
// alternatives, so moving a Variant out of a checked `Result<Variant>` looks to
// it like copying an uninitialized object. It attributes the report to this
// class rather than to the read, which is why the suppression has to be here
// rather than at the call site.
//
// Nothing real is hidden: every constructor below sets `storage_`, and the
// default one selects std::monostate.
// NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign)
class Variant {
public:
    using Storage = std::variant<std::monostate,     // Null
                                 bool,               // Boolean
                                 std::int64_t,       // signed integers, widened
                                 std::uint64_t,      // unsigned integers, widened
                                 double,             // Float and Double
                                 std::string,        // String and Table (JSON text)
                                 Timestamp,          // DateTime
                                 ByteString,         // ByteString
                                 std::vector<bool>,  // Boolean[]
                                 std::vector<std::int64_t>,   // signed integer arrays
                                 std::vector<std::uint64_t>,  // unsigned integer arrays
                                 std::vector<double>,         // Float[] and Double[]
                                 std::vector<std::string>,    // String[]
                                 std::vector<Timestamp>>;     // DateTime[]

    // --- Construction ------------------------------------------------------

    constexpr Variant() noexcept = default;

    /// Build from a native C++ value, inferring the declared type.
    /// Prefer the explicit factories below when the wire width matters - a
    /// Modbus holding register is UInt16 even though it arrives as an int.
    static Variant fromBool(bool value);
    static Variant fromSByte(std::int8_t value);
    static Variant fromByte(std::uint8_t value);
    static Variant fromInt16(std::int16_t value);
    static Variant fromUInt16(std::uint16_t value);
    static Variant fromInt32(std::int32_t value);
    static Variant fromUInt32(std::uint32_t value);
    static Variant fromInt64(std::int64_t value);
    static Variant fromUInt64(std::uint64_t value);
    static Variant fromFloat(float value);
    static Variant fromDouble(double value);
    static Variant fromString(std::string value);
    static Variant fromDateTime(Timestamp value);
    static Variant fromByteString(ByteString value);

    /// Tabular data as JSON text. Not validated here; TableHolder validates
    /// against its schema when one is configured.
    static Variant fromTable(std::string json);

    static Variant fromBoolArray(std::vector<bool> values);
    static Variant fromDoubleArray(std::vector<double> values,
                                   DataType declared = DataType::Double);
    static Variant fromInt64Array(std::vector<std::int64_t> values,
                                  DataType declared = DataType::Int64);
    static Variant fromUInt64Array(std::vector<std::uint64_t> values,
                                   DataType declared = DataType::UInt64);
    static Variant fromStringArray(std::vector<std::string> values);
    static Variant fromDateTimeArray(std::vector<Timestamp> values);

    /// Construct with an explicit declared type, range-checking the value
    /// against it. Returns BadOutOfRange when the value does not fit, and
    /// BadTypeMismatch when the declared type cannot hold that storage kind.
    /// This is the boundary drivers should use.
    [[nodiscard]] static Result<Variant> make(DataType declared, Storage storage);

    // --- Inspection --------------------------------------------------------

    [[nodiscard]] DataType type() const noexcept { return type_; }
    [[nodiscard]] bool isArray() const noexcept { return isArray_; }
    [[nodiscard]] bool isNull() const noexcept { return type_ == DataType::Null; }
    [[nodiscard]] bool isNumeric() const noexcept { return otgate::isNumeric(type_); }

    /// Element count: 1 for a scalar, 0 for null, the array length otherwise.
    [[nodiscard]] std::size_t size() const noexcept;

    [[nodiscard]] const Storage& storage() const noexcept { return storage_; }

    // --- Typed access ------------------------------------------------------
    //
    // Each returns nullopt rather than throwing or returning a silent default.
    // A caller that cannot tell "absent" from "zero" will eventually treat a
    // failed read as a real zero, and a zero setpoint is not harmless.

    [[nodiscard]] std::optional<bool> asBool() const;
    [[nodiscard]] std::optional<std::int64_t> asInt64() const;
    [[nodiscard]] std::optional<std::uint64_t> asUInt64() const;
    [[nodiscard]] std::optional<double> asDouble() const;
    [[nodiscard]] std::optional<std::string> asString() const;
    [[nodiscard]] std::optional<Timestamp> asDateTime() const;
    [[nodiscard]] const ByteString* asByteString() const;

    /// Numeric magnitude, for deadband and aggregate maths. Only meaningful for
    /// numeric scalars; nullopt for everything else, including numeric arrays
    /// (an array has no single magnitude).
    [[nodiscard]] std::optional<double> numericValue() const;

    /// Narrow back to the declared wire width, range-checked.
    /// Returns BadOutOfRange if the stored value does not fit.
    [[nodiscard]] Status checkFitsDeclaredType() const;

    // --- Comparison --------------------------------------------------------

    /// Exact equality, including declared type. Two values that compare equal
    /// numerically but differ in declared type are NOT equal here, because
    /// publishing UInt16 as Int32 changes what a UA client decodes.
    friend bool operator==(const Variant& a, const Variant& b);

    /// Whether the value changed enough to be worth recording, given a deadband.
    ///
    ///   deadband <= 0            any difference counts
    ///   non-numeric types        any difference counts
    ///   absolute deadband        |new - old| >= deadband
    ///   percent deadband         |new - old| >= |old| * deadband / 100
    ///
    /// Percent deadband against a previous value of zero degenerates to "any
    /// change", which is the useful behaviour: otherwise a tag sitting at zero
    /// would never report again.
    enum class DeadbandMode : std::uint8_t { None, Absolute, Percent };

    [[nodiscard]] bool exceedsDeadband(const Variant& previous, DeadbandMode mode,
                                       double deadband) const;

    // --- Text --------------------------------------------------------------

    /// Human-readable, for logs and the UI. Arrays are abbreviated past a few
    /// elements - a 10,000-element array in a log line helps nobody.
    [[nodiscard]] std::string toString() const;

private:
    Variant(DataType type, bool isArray, Storage storage)
        : type_(type), isArray_(isArray), storage_(std::move(storage)) {}

    DataType type_{DataType::Null};
    bool isArray_{false};
    Storage storage_;
};

}  // namespace otgate

#endif  // OTGATE_MODEL_VARIANT_HPP
