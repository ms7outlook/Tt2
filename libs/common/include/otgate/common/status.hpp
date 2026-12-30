// Status and Result - the error-handling vocabulary for the whole gateway.
//
// The gateway's native status type IS the OPC UA StatusCode. This is a
// deliberate architectural choice rather than convenience: values travel from a
// field device, through a driver, a Connector, the Core and the historian, and
// out to a northbound OPC UA client. Every one of those hops has to carry
// quality. Picking any other representation would mean translating at the
// northbound edge, and every translation table between a private quality enum
// and UA's 274 codes loses information - usually by collapsing a specific
// diagnosis like BadDeviceFailure into a generic "bad". Using UA's codes
// end-to-end makes the northbound projection a cast instead of a mapping.
//
// Southbound drivers map their protocol's native error into the closest UA
// code; that mapping is lossy by nature (Modbus has 8 exception codes, UA has
// 274), but it happens once, at the edge, in the driver that actually knows
// what the error meant.

#ifndef OTGATE_COMMON_STATUS_HPP
#define OTGATE_COMMON_STATUS_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

namespace otgate {

/// OPC UA status codes, generated from the OPC Foundation's authoritative CSV.
/// @see tools/gen_statuscodes.py
enum class StatusCode : std::uint32_t {
#define OTGATE_STATUSCODE(name, value, desc) name = value,
#include "otgate/common/statuscode_table.inc"  // NOLINT(bugprone-suspicious-include)
#undef OTGATE_STATUSCODE
};

/// The two most significant bits of a UA status code encode severity.
enum class Severity : std::uint8_t { Good = 0, Uncertain = 1, Bad = 2 };

[[nodiscard]] constexpr std::uint32_t rawValue(StatusCode code) noexcept {
    return static_cast<std::uint32_t>(code);
}

[[nodiscard]] constexpr Severity severityOf(StatusCode code) noexcept {
    switch (rawValue(code) >> 30U) {
        case 0U: return Severity::Good;
        case 1U: return Severity::Uncertain;
        default:
            // 0b10 is Bad; 0b11 is reserved by the spec and treated as Bad,
            // because an unknown severity must never read as usable data.
            return Severity::Bad;
    }
}

[[nodiscard]] constexpr bool isGood(StatusCode c) noexcept {
    return severityOf(c) == Severity::Good;
}
[[nodiscard]] constexpr bool isUncertain(StatusCode c) noexcept {
    return severityOf(c) == Severity::Uncertain;
}
[[nodiscard]] constexpr bool isBad(StatusCode c) noexcept {
    return severityOf(c) == Severity::Bad;
}

/// Whether a value carrying this code may be shown to a consumer at all.
/// Uncertain counts as usable - that is what Uncertain means in UA, and
/// discarding it would throw away a sensor's last known good reading.
[[nodiscard]] constexpr bool isUsable(StatusCode c) noexcept {
    return !isBad(c);
}

/// Symbolic name, e.g. "BadDeviceFailure". Returns "Unknown" for codes outside
/// the generated table (a device may report a vendor-specific code).
[[nodiscard]] std::string_view statusName(StatusCode code) noexcept;

/// Human-readable description from the UA spec, or an empty view if unknown.
[[nodiscard]] std::string_view statusDescription(StatusCode code) noexcept;

/// Whether the code appears in the generated table.
[[nodiscard]] bool isKnownStatus(StatusCode code) noexcept;

/// The reverse of statusName: a symbolic name, or "0x80050000" / "2147811328",
/// back to a code. Nullopt if the text is neither a known name nor a number.
///
/// Needed wherever a human writes a status code down - a driver's configured
/// failure mode, a quality override in a config file, a REST query filtering on
/// quality. Numeric forms are accepted too, because a device may report a
/// vendor-specific code that is not in the UA table at all.
[[nodiscard]] std::optional<StatusCode> parseStatusCode(std::string_view text) noexcept;

/// "BadDeviceFailure (0x808B0000)" - for logs and diagnostics.
[[nodiscard]] std::string toString(StatusCode code);

// ---------------------------------------------------------------------------
// Status
// ---------------------------------------------------------------------------

/// A status code plus optional context about where it came from.
///
/// The detail string is for humans - a log line or a diagnostic field. It is
/// never parsed, and never crosses the wire as semantics; the code is the
/// semantics. Keeping detail optional means the common Good path allocates
/// nothing.
// The NOLINT suppresses a false positive, not a real risk: clang's static
// analyzer does not model std::variant alternatives, so reading the Status
// alternative out of Result<T>::storage_ looks to it like copying an
// uninitialized object. It reports that against this class rather than against
// the read, which is why the suppression is here. A defaulted constructor
// cannot leave code_ uninitialized - it has a default member initializer - so
// nothing real is being hidden.
// NOLINTNEXTLINE(clang-analyzer-core.uninitialized.Assign)
class Status {
public:
    constexpr Status() noexcept = default;

    constexpr Status(StatusCode code) noexcept  // NOLINT(google-explicit-constructor)
        : code_(code) {}

    Status(StatusCode code, std::string detail)
        : code_(code), detail_(std::move(detail)) {}

    [[nodiscard]] static Status ok() noexcept { return Status{StatusCode::Good}; }

    [[nodiscard]] constexpr StatusCode code() const noexcept { return code_; }
    [[nodiscard]] Severity severity() const noexcept { return severityOf(code_); }

    [[nodiscard]] bool isGood() const noexcept { return otgate::isGood(code_); }
    [[nodiscard]] bool isUncertain() const noexcept { return otgate::isUncertain(code_); }
    [[nodiscard]] bool isBad() const noexcept { return otgate::isBad(code_); }
    [[nodiscard]] bool isUsable() const noexcept { return otgate::isUsable(code_); }

    /// True when the status is Good. Note that Uncertain is NOT ok() - callers
    /// checking success must decide explicitly whether Uncertain is acceptable,
    /// which is the behaviour we want at call sites that write to a device.
    [[nodiscard]] explicit operator bool() const noexcept { return isGood(); }

    [[nodiscard]] bool hasDetail() const noexcept { return detail_.has_value(); }
    [[nodiscard]] std::string_view detail() const noexcept {
        return detail_ ? std::string_view{*detail_} : std::string_view{};
    }

    /// Attach or replace context, e.g. st.withDetail("unit 3, register 40001").
    [[nodiscard]] Status withDetail(std::string d) const {
        return Status{code_, std::move(d)};
    }

    [[nodiscard]] std::string toString() const;

    friend bool operator==(const Status& a, const Status& b) noexcept {
        return a.code_ == b.code_;
    }
    friend bool operator==(const Status& a, StatusCode b) noexcept {
        return a.code_ == b;
    }

private:
    StatusCode code_{StatusCode::Good};
    std::optional<std::string> detail_;
};

// ---------------------------------------------------------------------------
// Result<T>
// ---------------------------------------------------------------------------

/// Either a value or a bad Status. std::expected is C++23; this is the C++20
/// stand-in with the same shape, so migrating later is mechanical.
///
/// A Result never holds a Good status in its error slot - constructing one from
/// a non-bad Status is a precondition violation, because "failed with Good"
/// would make error handling meaningless.
template<typename T>
class [[nodiscard]] Result {
    static_assert(!std::is_same_v<std::remove_cv_t<T>, Status>,
                  "Result<Status> is a mistake - use Status on its own");

public:
    using value_type = T;

    Result(T value)  // NOLINT(google-explicit-constructor)
        : storage_(std::in_place_index<0>, std::move(value)) {}

    Result(Status error)  // NOLINT(google-explicit-constructor)
        : storage_(std::in_place_index<1>, normalise(std::move(error))) {}

    Result(StatusCode code)  // NOLINT(google-explicit-constructor)
        : Result(Status{code}) {}

    [[nodiscard]] bool hasValue() const noexcept { return storage_.index() == 0; }
    [[nodiscard]] explicit operator bool() const noexcept { return hasValue(); }

    [[nodiscard]] T& value() & { return std::get<0>(storage_); }
    [[nodiscard]] const T& value() const& { return std::get<0>(storage_); }
    [[nodiscard]] T&& value() && { return std::get<0>(std::move(storage_)); }

    [[nodiscard]] T* operator->() { return &std::get<0>(storage_); }
    [[nodiscard]] const T* operator->() const { return &std::get<0>(storage_); }
    [[nodiscard]] T& operator*() & { return std::get<0>(storage_); }
    [[nodiscard]] const T& operator*() const& { return std::get<0>(storage_); }

    /// The error status, or Good when a value is held.
    [[nodiscard]] Status status() const {
        return hasValue() ? Status::ok() : std::get<1>(storage_);
    }

    [[nodiscard]] StatusCode code() const noexcept {
        return hasValue() ? StatusCode::Good : std::get<1>(storage_).code();
    }

    template<typename U>
    [[nodiscard]] T valueOr(U&& fallback) const& {
        return hasValue() ? std::get<0>(storage_)
                          : static_cast<T>(std::forward<U>(fallback));
    }

private:
    static Status normalise(Status s) {
        // Defensive: a Good status in the error slot almost certainly means a
        // caller returned an uninitialised Status. Fail loudly instead of
        // reporting a phantom success.
        if (!s.isBad()) {
            return Status{StatusCode::BadInternalError,
                          "Result constructed from non-bad status: " + s.toString()};
        }
        return s;
    }

    std::variant<T, Status> storage_;
};

}  // namespace otgate

#endif  // OTGATE_COMMON_STATUS_HPP
