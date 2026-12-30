// Body compression, negotiated rather than assumed.
//
// A Connector built without zstd must still talk to a Core that has it. So the
// codec is agreed in the handshake from what both ends actually support, and
// the frame header carries the choice per frame. The alternative - a compile
// time choice - means a Connector and a Core from the same release cannot
// necessarily talk to each other, which is exactly the failure Ignition hit
// with Java serialization and needed a compatibility flag to escape.
//
// This header always compiles. Where a codec's library is absent, compress()
// and decompress() refuse with BadNotSupported, and `available()` reports it so
// negotiation never selects it in the first place.

#ifndef OTGATE_WIRE_COMPRESSION_HPP
#define OTGATE_WIRE_COMPRESSION_HPP

#include <cstddef>
#include <span>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/wire/frame.hpp"

namespace otgate::wire {

/// Whether this build can use @p codec. None is always available.
[[nodiscard]] bool codecAvailable(BodyCodec codec) noexcept;

/// Every codec this build supports, best first. Sent in Hello and matched
/// against the peer's list.
[[nodiscard]] std::vector<BodyCodec> supportedCodecs();

/// The best codec both ends support, from the peer's preference list.
///
/// Ordered by OUR preference, not the peer's: the two lists are intersected and
/// the first of ours that survives wins. Deterministic either way, but this way
/// a Core upgraded to zstd starts using it with every Connector that can,
/// without the Connectors being reconfigured.
[[nodiscard]] BodyCodec negotiateCodec(std::span<const BodyCodec> peerSupported);

/// Compress. Returns BadNotSupported if the codec's library is not in this
/// build, which a caller that respected negotiateCodec cannot hit.
[[nodiscard]] Result<std::vector<std::byte>> compress(BodyCodec codec,
                                                      std::span<const std::byte> plain);

/// Decompress to exactly @p plainLength bytes.
///
/// The expected length is an argument rather than discovered, and the output is
/// sized to it up front: a decompressor that grows its buffer as it goes will
/// happily turn a 1 KiB frame into a gigabyte of resident memory, and a Core
/// that accepts connections from the plant network cannot afford that. A stream
/// that does not produce exactly plainLength bytes is refused.
[[nodiscard]] Result<std::vector<std::byte>> decompress(BodyCodec codec,
                                                        std::span<const std::byte> packed,
                                                        std::uint32_t plainLength);

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_COMPRESSION_HPP
