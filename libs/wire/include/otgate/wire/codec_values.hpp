// The columnar ValueBatch codec - the hot path of the whole link.
//
// A Connector watching 50,000 tags at a one-second scan produces 50,000 VQTs a
// second. Encoding each as a self-describing record, the way a JSON or
// MessagePack body would, spends most of its bytes on the same tag ids and
// nearly-identical timestamps over and over, and leaves a compressor to notice
// the repetition across interleaved, differently-typed fields - which it does
// badly.
//
// So a batch is COLUMNAR: all the object ids together, then all the
// timestamps, then all the qualities, then all the values. Three consequences,
// in order of how much they matter:
//
//   1. Ids in one column are near-consecutive, so delta + varint turns a
//      column of 8-byte ids into mostly one byte each.
//   2. Timestamps in one column are near-monotonic, so the same trick turns
//      8 bytes into one or two.
//   3. Qualities are overwhelmingly Good, so a run-length column of a batch of
//      50,000 healthy samples is a handful of bytes.
//
// And only then compression, which now sees long runs of similar bytes rather
// than a stripe of id/time/quality/value repeating. That ordering is the whole
// design: the layout does the work compression cannot, and compression does the
// rest.
//
// Ignition serialises Java objects and inmation does not publish its format.
// This is explicitly versioned and language-neutral, so a future Connector in
// another language is a reimplementation of a documented layout rather than a
// reverse-engineering exercise.

#ifndef OTGATE_WIRE_CODEC_VALUES_HPP
#define OTGATE_WIRE_CODEC_VALUES_HPP

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/model/object.hpp"
#include "otgate/model/vqt.hpp"

namespace otgate::wire {

/// One sample on the wire: which object, and its VQT.
struct BatchSample {
    ObjectId objectId;
    VQT value;

    [[nodiscard]] bool operator==(const BatchSample& other) const = default;
};

/// A batch of samples from one Connector.
struct ValueBatchMessage {
    /// Monotonic per session. The Core acks up to a sequence, and the
    /// Connector's spool releases everything at or below it - which is what
    /// makes store-and-forward resumable without re-sending the world.
    std::uint64_t sequence{0};

    /// Which datasource produced these, for diagnostics and for routing a
    /// quality fault back to the right object. Zero means "mixed".
    ObjectId datasourceId;

    std::vector<BatchSample> samples;

    [[nodiscard]] bool operator==(const ValueBatchMessage& other) const = default;
};

/// The layout version, inside the body and independent of the frame's protocol
/// version: the columnar layout can gain a column without the handshake
/// changing.
inline constexpr std::uint8_t kValueBatchLayoutVersion = 1;

/// Encode. Never fails on well-formed input; returns a Status for a batch too
/// large to frame, which is the caller's cue to split it rather than to drop it.
[[nodiscard]] Result<std::vector<std::byte>> encodeValueBatch(
    const ValueBatchMessage& batch);

/// Decode.
///
/// Every length read from the buffer is checked against what remains before it
/// is used. The input is a network buffer from a plant network, so a truncated
/// or crafted body has to produce a Status, never a read past the end - and the
/// CRC does not help here, because a valid CRC over a crafted body is trivial
/// to produce.
[[nodiscard]] Result<ValueBatchMessage> decodeValueBatch(std::span<const std::byte> body);

// --- primitives, exposed for the other message codecs and for testing -------

/// LEB128. One byte for values under 128, which is what makes the delta columns
/// pay off.
void putVarUInt(std::vector<std::byte>& out, std::uint64_t value);
void putVarInt(std::vector<std::byte>& out, std::int64_t value);  ///< zigzag

/// Reads advance @p offset and refuse to run past the end.
[[nodiscard]] Result<std::uint64_t> getVarUInt(std::span<const std::byte> in,
                                               std::size_t& offset);
[[nodiscard]] Result<std::int64_t> getVarInt(std::span<const std::byte> in,
                                             std::size_t& offset);

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_CODEC_VALUES_HPP
