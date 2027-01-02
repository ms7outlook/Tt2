// UA types <-> otgate types.
//
// Three conversions, of very different weight:
//
//   StatusCode   nearly free. libs/common's StatusCode is a uint32 enum holding
//                the real UA numeric codes, so this is a cast with a check.
//   Timestamp    free. Timestamp::fromUaTicks/toUaTicks exist from step 2,
//                1601 epoch offset included.
//   Variant      the bulk of this library. Every scalar type, every array, and
//                the distinction step 2 deliberately keeps between a Variant's
//                DECLARED type and its widened storage.
//   NodeId       not free either, and the one with the longest consequences:
//                the textual form is what the model stores forever, so it has
//                to round-trip exactly.
//
// Shared by the client driver (step 6) and the northbound server (step 8), so
// the two cannot disagree about a mapping.

#ifndef OTGATE_OPCUA_CONVERT_HPP
#define OTGATE_OPCUA_CONVERT_HPP

#include <open62541/types.h>

#include <string>
#include <string_view>

#include "otgate/common/status.hpp"
#include "otgate/model/timestamp.hpp"
#include "otgate/model/variant.hpp"
#include "otgate/model/vqt.hpp"
#include "otgate/opcua/raii.hpp"

namespace otgate::opcua {

// --- Status ----------------------------------------------------------------

/// UA_StatusCode -> StatusCode.
///
/// An unrecognised code is mapped to the nearest SEVERITY rather than dropped
/// to a generic error: UA reserves the top two bits for severity, so a code
/// this build does not know is still known to be good, uncertain or bad. A
/// server returning a vendor-specific code must not have it read as Good.
[[nodiscard]] StatusCode fromUaStatus(UA_StatusCode status) noexcept;

/// StatusCode -> UA_StatusCode. Total: every StatusCode holds a real UA value.
[[nodiscard]] UA_StatusCode toUaStatus(StatusCode status) noexcept;

// --- Time --------------------------------------------------------------------

[[nodiscard]] Timestamp fromUaDateTime(UA_DateTime ticks) noexcept;
[[nodiscard]] UA_DateTime toUaDateTime(const Timestamp& time) noexcept;

// --- NodeId ------------------------------------------------------------------

/// Parse the canonical textual NodeId form.
///
///     ns=2;s=Demo.Double      string identifier
///     ns=3;i=1001             numeric identifier
///     ns=1;g=09087e75-...     GUID identifier
///     ns=1;b=M/RbKBsRVkePCePc byte-string identifier, base64
///     i=2258                  namespace 0 implied
///
/// This is the spelling the OPC Foundation's own tools use, which matters
/// because an engineer pastes these from UaExpert. The namespace INDEX is what
/// UA puts on the wire, but an index can change when a server restarts and adds
/// a namespace - so step 8's address space keeps the namespace URI alongside,
/// and this function is the wire-level half only.
[[nodiscard]] Result<UaNodeId> parseNodeId(std::string_view text);

/// Print the canonical textual form. Round-trips through parseNodeId exactly.
[[nodiscard]] std::string formatNodeId(const UA_NodeId& id);

// --- Variant -----------------------------------------------------------------

/// UA_Variant -> Variant, preserving the declared type.
///
/// Preserving it matters downstream rather than here: step 5's deadband treats
/// a type change as always-archive, so a node that reported Int16 once must not
/// report Int64 later, or every sample would look like a type change and
/// exception reporting would stop working.
[[nodiscard]] Result<Variant> fromUaVariant(const UA_Variant& value);

/// Variant -> UA_Variant. The holder owns the result.
[[nodiscard]] Result<UaVariant> toUaVariant(const Variant& value);

/// The UA type index a DataType maps onto, or nullptr for one UA has no
/// built-in for.
[[nodiscard]] const UA_DataType* uaTypeFor(DataType type) noexcept;

/// The DataType a UA built-in maps onto.
[[nodiscard]] DataType dataTypeForUa(const UA_DataType* type) noexcept;

// --- DataValue ---------------------------------------------------------------

/// UA_DataValue -> VQT.
///
/// A UA DataValue carries its value, status and both timestamps in one struct,
/// which is precisely a VQT - so this is the conversion that makes UA the
/// natural northbound protocol for this gateway, and it is lossless in both
/// directions.
[[nodiscard]] VQT fromUaDataValue(const UA_DataValue& value);

/// VQT -> UA_DataValue. The holder owns the result.
[[nodiscard]] Result<UaDataValue> toUaDataValue(const VQT& sample);

// --- Strings ------------------------------------------------------------------

/// UA_String -> std::string. A UA_String is not NUL-terminated, so this is not
/// a cast.
[[nodiscard]] std::string fromUaString(const UA_String& text);

/// A borrowed view of @p text as a UA_String. Does NOT copy, so @p text must
/// outlive every use - which is why it is named for what it does.
[[nodiscard]] UA_String borrowUaString(std::string_view text) noexcept;

}  // namespace otgate::opcua

#endif  // OTGATE_OPCUA_CONVERT_HPP
