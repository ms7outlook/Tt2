#include "otgate/model/variant.hpp"

#include <cmath>
#include <limits>

#include <fmt/format.h>
#include <fmt/ranges.h>

namespace otgate {
namespace {

/// Arrays are abbreviated in toString() past this many elements.
constexpr std::size_t kMaxRenderedElements = 8;

template<typename... Ts>
struct Overloaded : Ts... {
    using Ts::operator()...;
};
template<typename... Ts>
Overloaded(Ts...) -> Overloaded<Ts...>;

/// Whether a storage alternative can represent a declared type. Guards
/// Variant::make() against, say, a String declared as UInt16.
bool storageMatchesType(DataType type, bool isArray, const Variant::Storage& s) {
    const auto scalarOk = [&](auto checker) { return !isArray && checker(); };
    const auto arrayOk = [&](auto checker) { return isArray && checker(); };

    switch (type) {
        case DataType::Null: return std::holds_alternative<std::monostate>(s);
        case DataType::Boolean:
            return scalarOk([&] { return std::holds_alternative<bool>(s); }) ||
                   arrayOk([&] { return std::holds_alternative<std::vector<bool>>(s); });
        case DataType::SByte:
        case DataType::Int16:
        case DataType::Int32:
        case DataType::Int64:
            return scalarOk([&] { return std::holds_alternative<std::int64_t>(s); }) ||
                   arrayOk([&] {
                       return std::holds_alternative<std::vector<std::int64_t>>(s);
                   });
        case DataType::Byte:
        case DataType::UInt16:
        case DataType::UInt32:
        case DataType::UInt64:
            return scalarOk([&] { return std::holds_alternative<std::uint64_t>(s); }) ||
                   arrayOk([&] {
                       return std::holds_alternative<std::vector<std::uint64_t>>(s);
                   });
        case DataType::Float:
        case DataType::Double:
            return scalarOk([&] { return std::holds_alternative<double>(s); }) ||
                   arrayOk(
                       [&] { return std::holds_alternative<std::vector<double>>(s); });
        case DataType::String:
        case DataType::Table:
            return scalarOk([&] { return std::holds_alternative<std::string>(s); }) ||
                   arrayOk([&] {
                       return std::holds_alternative<std::vector<std::string>>(s);
                   });
        case DataType::DateTime:
            return scalarOk([&] { return std::holds_alternative<Timestamp>(s); }) ||
                   arrayOk(
                       [&] { return std::holds_alternative<std::vector<Timestamp>>(s); });
        case DataType::ByteString:
            // A ByteString is a single opaque blob, not an array of anything.
            return !isArray && std::holds_alternative<ByteString>(s);
    }
    return false;
}

bool storageIsArray(const Variant::Storage& s) {
    return std::holds_alternative<std::vector<bool>>(s) ||
           std::holds_alternative<std::vector<std::int64_t>>(s) ||
           std::holds_alternative<std::vector<std::uint64_t>>(s) ||
           std::holds_alternative<std::vector<double>>(s) ||
           std::holds_alternative<std::vector<std::string>>(s) ||
           std::holds_alternative<std::vector<Timestamp>>(s);
}

}  // namespace

// ---------------------------------------------------------------------------
// Factories
// ---------------------------------------------------------------------------

Variant Variant::fromBool(bool value) {
    return Variant{DataType::Boolean, false, value};
}
Variant Variant::fromSByte(std::int8_t value) {
    return Variant{DataType::SByte, false, static_cast<std::int64_t>(value)};
}
Variant Variant::fromByte(std::uint8_t value) {
    return Variant{DataType::Byte, false, static_cast<std::uint64_t>(value)};
}
Variant Variant::fromInt16(std::int16_t value) {
    return Variant{DataType::Int16, false, static_cast<std::int64_t>(value)};
}
Variant Variant::fromUInt16(std::uint16_t value) {
    return Variant{DataType::UInt16, false, static_cast<std::uint64_t>(value)};
}
Variant Variant::fromInt32(std::int32_t value) {
    return Variant{DataType::Int32, false, static_cast<std::int64_t>(value)};
}
Variant Variant::fromUInt32(std::uint32_t value) {
    return Variant{DataType::UInt32, false, static_cast<std::uint64_t>(value)};
}
Variant Variant::fromInt64(std::int64_t value) {
    return Variant{DataType::Int64, false, value};
}
Variant Variant::fromUInt64(std::uint64_t value) {
    return Variant{DataType::UInt64, false, value};
}
Variant Variant::fromFloat(float value) {
    return Variant{DataType::Float, false, static_cast<double>(value)};
}
Variant Variant::fromDouble(double value) {
    return Variant{DataType::Double, false, value};
}
Variant Variant::fromString(std::string value) {
    return Variant{DataType::String, false, std::move(value)};
}
Variant Variant::fromDateTime(Timestamp value) {
    return Variant{DataType::DateTime, false, value};
}
Variant Variant::fromByteString(ByteString value) {
    return Variant{DataType::ByteString, false, std::move(value)};
}
Variant Variant::fromTable(std::string json) {
    return Variant{DataType::Table, false, std::move(json)};
}

Variant Variant::fromBoolArray(std::vector<bool> values) {
    return Variant{DataType::Boolean, true, std::move(values)};
}
Variant Variant::fromDoubleArray(std::vector<double> values, DataType declared) {
    return Variant{declared, true, std::move(values)};
}
Variant Variant::fromInt64Array(std::vector<std::int64_t> values, DataType declared) {
    return Variant{declared, true, std::move(values)};
}
Variant Variant::fromUInt64Array(std::vector<std::uint64_t> values, DataType declared) {
    return Variant{declared, true, std::move(values)};
}
Variant Variant::fromStringArray(std::vector<std::string> values) {
    return Variant{DataType::String, true, std::move(values)};
}
Variant Variant::fromDateTimeArray(std::vector<Timestamp> values) {
    return Variant{DataType::DateTime, true, std::move(values)};
}

Result<Variant> Variant::make(DataType declared, Storage storage) {
    const bool isArray = storageIsArray(storage);

    if (!storageMatchesType(declared, isArray, storage)) {
        return Status{StatusCode::BadTypeMismatch,
                      fmt::format("storage does not match declared type {}{}",
                                  dataTypeName(declared), isArray ? "[]" : "")};
    }

    Variant value{declared, isArray, std::move(storage)};
    if (Status st = value.checkFitsDeclaredType(); !st) {
        return st;
    }
    return value;
}

// ---------------------------------------------------------------------------
// Inspection
// ---------------------------------------------------------------------------

std::size_t Variant::size() const noexcept {
    // std::get_if rather than std::visit: visit can throw bad_variant_access on
    // a valueless variant, which would escape this noexcept function and
    // terminate. A variant becomes valueless only if a move throws mid-
    // assignment - possible under memory pressure with the string and vector
    // alternatives - and a long-running gateway is exactly where that happens.
    if (isNull() || storage_.valueless_by_exception()) {
        return 0;
    }
    if (const auto* v = std::get_if<std::vector<bool>>(&storage_)) {
        return v->size();
    }
    if (const auto* v = std::get_if<std::vector<std::int64_t>>(&storage_)) {
        return v->size();
    }
    if (const auto* v = std::get_if<std::vector<std::uint64_t>>(&storage_)) {
        return v->size();
    }
    if (const auto* v = std::get_if<std::vector<double>>(&storage_)) {
        return v->size();
    }
    if (const auto* v = std::get_if<std::vector<std::string>>(&storage_)) {
        return v->size();
    }
    if (const auto* v = std::get_if<std::vector<Timestamp>>(&storage_)) {
        return v->size();
    }
    return 1;
}

std::optional<bool> Variant::asBool() const {
    if (const auto* v = std::get_if<bool>(&storage_)) {
        return *v;
    }
    // A numeric zero/non-zero is a legitimate boolean reading - Modbus holding
    // registers used as flags are extremely common.
    if (const auto n = numericValue()) {
        return *n != 0.0;
    }
    return std::nullopt;
}

std::optional<std::int64_t> Variant::asInt64() const {
    if (const auto* v = std::get_if<std::int64_t>(&storage_)) {
        return *v;
    }
    if (const auto* v = std::get_if<std::uint64_t>(&storage_)) {
        if (*v > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return std::nullopt;  // would wrap negative
        }
        return static_cast<std::int64_t>(*v);
    }
    if (const auto* v = std::get_if<bool>(&storage_)) {
        return *v ? 1 : 0;
    }
    if (const auto* v = std::get_if<double>(&storage_)) {
        // Only convert when the double is exactly an integer; silently
        // truncating 3.7 to 3 for an integer tag hides a type error.
        if (std::isfinite(*v) && *v == std::trunc(*v) &&
            *v >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
            *v <= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<std::int64_t>(*v);
        }
    }
    return std::nullopt;
}

std::optional<std::uint64_t> Variant::asUInt64() const {
    if (const auto* v = std::get_if<std::uint64_t>(&storage_)) {
        return *v;
    }
    if (const auto* v = std::get_if<std::int64_t>(&storage_)) {
        if (*v < 0) {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(*v);
    }
    if (const auto* v = std::get_if<bool>(&storage_)) {
        return *v ? 1U : 0U;
    }
    if (const auto* v = std::get_if<double>(&storage_)) {
        if (std::isfinite(*v) && *v == std::trunc(*v) && *v >= 0.0 &&
            *v <= static_cast<double>(std::numeric_limits<std::uint64_t>::max())) {
            return static_cast<std::uint64_t>(*v);
        }
    }
    return std::nullopt;
}

std::optional<double> Variant::asDouble() const {
    return numericValue();
}

std::optional<double> Variant::numericValue() const {
    return std::visit(
        Overloaded{
            [](double v) { return std::optional{v}; },
            [](std::int64_t v) { return std::optional{static_cast<double>(v)}; },
            [](std::uint64_t v) { return std::optional{static_cast<double>(v)}; },
            [](bool v) { return std::optional{v ? 1.0 : 0.0}; },
            [](const auto&) { return std::optional<double>{}; },
        },
        storage_);
}

std::optional<std::string> Variant::asString() const {
    if (const auto* v = std::get_if<std::string>(&storage_)) {
        return *v;
    }
    if (isNull()) {
        return std::nullopt;
    }
    return toString();
}

std::optional<Timestamp> Variant::asDateTime() const {
    if (const auto* v = std::get_if<Timestamp>(&storage_)) {
        return *v;
    }
    return std::nullopt;
}

const ByteString* Variant::asByteString() const {
    return std::get_if<ByteString>(&storage_);
}

Status Variant::checkFitsDeclaredType() const {
    const auto limits = numericLimitsOf(type_);
    if (!limits) {
        return Status::ok();  // non-numeric types have nothing to range-check
    }

    const auto outOfRange = [&](double v) {
        return !std::isnan(v) && (v < limits->min || v > limits->max);
    };
    const auto fail = [&](double v) {
        return Status{StatusCode::BadOutOfRange,
                      fmt::format("{} is outside the range of {} [{}, {}]", v,
                                  dataTypeName(type_), limits->min, limits->max)};
    };

    if (!isArray_) {
        const auto value = numericValue();
        if (value && outOfRange(*value)) {
            return fail(*value);
        }
        return Status::ok();
    }

    // Arrays: report the first offending element rather than just "an element",
    // so the operator can find the register that is wrong.
    if (const auto* v = std::get_if<std::vector<double>>(&storage_)) {
        for (const double element : *v) {
            if (outOfRange(element)) {
                return fail(element);
            }
        }
    } else if (const auto* iv = std::get_if<std::vector<std::int64_t>>(&storage_)) {
        for (const std::int64_t element : *iv) {
            if (outOfRange(static_cast<double>(element))) {
                return fail(static_cast<double>(element));
            }
        }
    } else if (const auto* uv = std::get_if<std::vector<std::uint64_t>>(&storage_)) {
        for (const std::uint64_t element : *uv) {
            if (outOfRange(static_cast<double>(element))) {
                return fail(static_cast<double>(element));
            }
        }
    }
    return Status::ok();
}

// ---------------------------------------------------------------------------
// Comparison
// ---------------------------------------------------------------------------

bool operator==(const Variant& a, const Variant& b) {
    return a.type_ == b.type_ && a.isArray_ == b.isArray_ && a.storage_ == b.storage_;
}

bool Variant::exceedsDeadband(const Variant& previous, DeadbandMode mode,
                              double deadband) const {
    // Any type change is a change worth recording, whatever the deadband says.
    if (type_ != previous.type_ || isArray_ != previous.isArray_) {
        return true;
    }

    if (mode == DeadbandMode::None || deadband <= 0.0 || !supportsDeadband(type_) ||
        isArray_) {
        return !(*this == previous);
    }

    const auto current = numericValue();
    const auto before = previous.numericValue();
    if (!current || !before) {
        return !(*this == previous);
    }

    // NaN never equals itself, so a transition into or out of NaN must always
    // report - otherwise a sensor going bad would look like a steady value.
    if (std::isnan(*current) != std::isnan(*before)) {
        return true;
    }
    if (std::isnan(*current)) {
        return false;
    }

    const double delta = std::fabs(*current - *before);

    if (mode == DeadbandMode::Absolute) {
        return delta >= deadband;
    }

    // Percent of the previous magnitude. At zero this degenerates to "any
    // change", which is what you want: a percentage band around zero would
    // otherwise latch the tag silent forever.
    const double threshold = std::fabs(*before) * deadband / 100.0;
    if (threshold == 0.0) {
        return delta > 0.0;
    }
    return delta >= threshold;
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------

namespace {

template<typename T>
std::string renderArray(const std::vector<T>& values) {
    if (values.size() <= kMaxRenderedElements) {
        return fmt::format("[{}]", fmt::join(values, ", "));
    }
    return fmt::format(
        "[{}, ... {} more]",
        fmt::join(values.begin(), values.begin() + kMaxRenderedElements, ", "),
        values.size() - kMaxRenderedElements);
}

}  // namespace

std::string Variant::toString() const {
    return std::visit(
        Overloaded{
            [](const std::monostate&) { return std::string{"null"}; },
            [](bool v) { return std::string{v ? "true" : "false"}; },
            [](std::int64_t v) { return fmt::format("{}", v); },
            [](std::uint64_t v) { return fmt::format("{}", v); },
            [](double v) { return fmt::format("{}", v); },
            [](const std::string& v) { return v; },
            [](const Timestamp& v) { return v.toIso8601(); },
            [](const ByteString& v) { return fmt::format("<{} bytes>", v.size()); },
            [](const std::vector<bool>& v) {
                // vector<bool>'s proxy reference does not satisfy fmt's
                // formattable concept, so materialise it first.
                std::vector<std::string> flags;
                flags.reserve(std::min(v.size(), kMaxRenderedElements + 1));
                for (std::size_t i = 0; i < v.size() && i < kMaxRenderedElements; ++i) {
                    flags.emplace_back(v[i] ? "true" : "false");
                }
                if (v.size() <= kMaxRenderedElements) {
                    return fmt::format("[{}]", fmt::join(flags, ", "));
                }
                return fmt::format("[{}, ... {} more]", fmt::join(flags, ", "),
                                   v.size() - kMaxRenderedElements);
            },
            [](const std::vector<std::int64_t>& v) { return renderArray(v); },
            [](const std::vector<std::uint64_t>& v) { return renderArray(v); },
            [](const std::vector<double>& v) { return renderArray(v); },
            [](const std::vector<std::string>& v) { return renderArray(v); },
            [](const std::vector<Timestamp>& v) {
                std::vector<std::string> stamps;
                stamps.reserve(std::min(v.size(), kMaxRenderedElements));
                for (std::size_t i = 0; i < v.size() && i < kMaxRenderedElements; ++i) {
                    stamps.push_back(v[i].toIso8601());
                }
                if (v.size() <= kMaxRenderedElements) {
                    return fmt::format("[{}]", fmt::join(stamps, ", "));
                }
                return fmt::format("[{}, ... {} more]", fmt::join(stamps, ", "),
                                   v.size() - kMaxRenderedElements);
            },
        },
        storage_);
}

}  // namespace otgate
