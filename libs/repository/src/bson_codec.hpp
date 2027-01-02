// Model <-> BSON. Private to libs/repository.
//
// Every encode has a decode and the pair is round-trip tested, because this is
// the layer where a mistake does not crash: it writes a value that reads back as
// a different type, or as a plausible wrong number, and nothing notices until
// someone correlates two signals months later.
//
// Two decisions worth stating up front:
//
//   * A Variant stores its DECLARED type alongside its value. BSON has no
//     UInt16, so without carrying the declared type a Modbus holding register
//     would come back as a generic int64 and the northbound OPC UA server would
//     advertise the wrong data type for the node.
//
//   * Timestamps are split into (milliseconds, sub-millisecond nanoseconds).
//     BSON Date is millisecond-resolution; a 100 ms poll loses nothing, but a
//     fast signal truncated to the millisecond cannot be correlated with
//     another, and truncation in a historian is invisible after the fact.

#ifndef OTGATE_REPOSITORY_BSON_CODEC_HPP
#define OTGATE_REPOSITORY_BSON_CODEC_HPP

#include <cstdint>
#include <string>
#include <string_view>

#include <bsoncxx/builder/basic/sub_document.hpp>
#include <bsoncxx/document/value.hpp>
#include <bsoncxx/document/view.hpp>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/timestamp.hpp"
#include "otgate/model/variant.hpp"
#include "otgate/model/vqt.hpp"
#include "otgate/repository/history_store.hpp"

namespace otgate::repository::codec {

// --- Field names -----------------------------------------------------------
//
// std::string_view rather than const char*: bsoncxx's key_view_pair refuses a
// raw pointer, so a const char* constant here would fail at every use site.
//
// Short, because they are repeated in every one of what will be billions of
// history documents. BSON stores field names in full in each document, so a
// three-character name instead of a sixteen-character one is a real reduction in
// archive size, not a micro-optimisation.

namespace field {
inline constexpr std::string_view kId = "_id";
// history
inline constexpr std::string_view kObject = "o";      // ObjectId
inline constexpr std::string_view kTime = "t";        // source time, BSON Date
inline constexpr std::string_view kTimeNanos = "ns";  // sub-millisecond remainder
inline constexpr std::string_view kServerTime = "s";  // server time, BSON Date
inline constexpr std::string_view kServerNanos = "sns";
inline constexpr std::string_view kQuality = "q";  // StatusCode
inline constexpr std::string_view kValue = "v";
// variant envelope
inline constexpr std::string_view kType = "dt";  // DataType
inline constexpr std::string_view kIsArray = "ar";
// model
inline constexpr std::string_view kKind = "kind";
inline constexpr std::string_view kPath = "path";
inline constexpr std::string_view kSegments = "seg";
inline constexpr std::string_view kDepth = "depth";
inline constexpr std::string_view kParent = "parent";
inline constexpr std::string_view kDescription = "desc";
inline constexpr std::string_view kProperties = "props";
inline constexpr std::string_view kState = "state";
inline constexpr std::string_view kStatusDetail = "detail";
inline constexpr std::string_view kConfigVersion = "cv";
inline constexpr std::string_view kArchivable = "arch";
}  // namespace field

// --- Timestamps ------------------------------------------------------------

/// Append @p stamp to @p builder as a Date plus its sub-millisecond remainder,
/// under @p dateKey and @p nanosKey. An absent stamp writes neither field, so
/// "no source time" is distinguishable from "the epoch" after a round trip.
void appendTimestamp(bsoncxx::builder::basic::sub_document& builder,
                     std::string_view dateKey, std::string_view nanosKey,
                     Timestamp stamp);

[[nodiscard]] Timestamp readTimestamp(const bsoncxx::document::view& doc,
                                      std::string_view dateKey,
                                      std::string_view nanosKey);

// --- Variant ---------------------------------------------------------------

/// Encode as a self-describing envelope: {dt, ar, v}.
[[nodiscard]] bsoncxx::document::value encodeVariant(const Variant& value);

/// Decode an envelope. Returns BadDecodingError when a field is missing or of
/// an unexpected BSON type, BadTypeMismatch when the stored value does not fit
/// the declared DataType - never a silently coerced value.
[[nodiscard]] Result<Variant> decodeVariant(const bsoncxx::document::view& doc);

// --- VQT and history samples ----------------------------------------------

/// One archived value, ready to insert.
///
/// _id is the composite {o, t, ns}: that makes uniqueness per
/// (objectId, sourceTime) a property of the mandatory _id index rather than
/// something a secondary index has to be remembered for, which is what makes a
/// store-and-forward replay a no-op instead of a duplicate.
[[nodiscard]] bsoncxx::document::value encodeSample(const HistorySample& sample);

/// The _id alone, for a targeted replace.
[[nodiscard]] bsoncxx::document::value encodeSampleId(const HistorySample& sample);

[[nodiscard]] Result<HistorySample> decodeSample(const bsoncxx::document::view& doc);

// --- Objects ---------------------------------------------------------------

/// Encode an object. `children` is NOT stored: it is derived from the parent
/// index, and persisting it would give the tree two representations that can
/// disagree.
[[nodiscard]] bsoncxx::document::value encodeObject(const Object& object);

[[nodiscard]] Result<Object> decodeObject(const bsoncxx::document::view& doc);

}  // namespace otgate::repository::codec

#endif  // OTGATE_REPOSITORY_BSON_CODEC_HPP
