// Wire framing for the Core <-> Connector <-> Relay link.
//
// Every message on the link is one frame: a fixed 24-byte header followed by a
// body. The header is the only part that is never compressed, because a reader
// has to know how much to read and how to decode it before it can decode
// anything.
//
// WHAT THE HEADER HAS TO ANSWER, AND WHY EACH FIELD IS THERE:
//
//   magic        - this is an otgate link, not an HTTP client that found the
//                  port, not a port scanner. Rejected immediately, before any
//                  allocation, which is what stops a scan from costing memory.
//   version      - negotiated in Hello, but present per frame so a mismatch is
//                  caught on the first byte rather than after a parse.
//   type         - which message. Read before the body so an unknown type can
//                  be skipped by its length instead of desynchronising the
//                  stream, which is what makes adding a message type later a
//                  non-breaking change.
//   codec        - how the body is compressed, PER FRAME. Control messages are
//                  rare and tiny, value batches are the hot path; compressing
//                  both the same way is a bad trade in one direction or the
//                  other. Per-frame also means a sender can skip compression
//                  for a batch that did not compress well, which happens.
//   body_length  - the compressed length, i.e. what is actually on the wire.
//   plain_length - the length after decompression. Checked BEFORE allocating,
//                  so a frame claiming to expand to 4 GiB is refused rather
//                  than honoured; a decompression bomb is otherwise the
//                  cheapest possible denial of service against a Core.
//   crc32c       - over the body exactly as it appears on the wire. TCP's
//                  16-bit checksum misses a real fraction of multi-bit errors,
//                  and the thing this link carries is an archive that is
//                  supposed to be trustworthy years later.
//
// Everything is little-endian on the wire, written field by field rather than
// by memcpy of a struct, because struct layout is a compiler's business and
// this is a protocol.

#ifndef OTGATE_WIRE_FRAME_HPP
#define OTGATE_WIRE_FRAME_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "otgate/common/status.hpp"
#include "otgate/common/version.hpp"

namespace otgate::wire {

/// "OTGW".
inline constexpr std::uint32_t kFrameMagic = 0x5747544FU;

/// Bumped only for a change that is not backward compatible. A new message
/// type, a new codec or a new field at the end of a MessagePack body is not
/// one: those are negotiated or ignored.
///
/// Taken from version.hpp rather than declared here, because two constants both
/// claiming to be "the wire protocol version" is a guarantee that one of them
/// is eventually wrong, and the one that is wrong is whichever a reader
/// believed.
inline constexpr auto kProtocolVersion = static_cast<std::uint16_t>(kWireProtocolVersion);
static_assert(kWireProtocolVersion <= 0xFFFFU,
              "the protocol version has outgrown the frame header's 16-bit field");

inline constexpr std::size_t kFrameHeaderSize = 24;

/// Hard ceiling on one frame's body, before and after decompression.
///
/// 64 MiB is far above any legitimate message - a value batch is bounded by the
/// sender's batch size, and a config push by the size of one Connector's
/// subtree - and far below what would exhaust a Core. The limit exists so that
/// a corrupt or hostile length field cannot make the reader allocate: it is
/// checked against the header, before the body is read.
inline constexpr std::uint32_t kMaxBodySize = 64U * 1024U * 1024U;

enum class MessageType : std::uint16_t {
    Invalid = 0,

    // Handshake.
    Hello = 1,    ///< Connector -> Core: who I am, what I can do.
    Welcome = 2,  ///< Core -> Connector: agreed version, codec, session id.

    // Configuration.
    ApplyConfig = 10,  ///< Core -> Connector: an object subtree + configVersion.
    ConfigAck = 11,    ///< Connector -> Core: applied, or refused and why.

    // Data.
    ValueBatch = 20,     ///< Connector -> Core: columnar VQT batch.
    ValueBatchAck = 21,  ///< Core -> Connector: durable up to this sequence.

    // Northbound operations, Core -> Connector and back.
    WriteRequest = 30,
    WriteResponse = 31,
    BrowseRequest = 32,
    BrowseResponse = 33,
    ReadRequest = 34,
    ReadResponse = 35,

    // Liveness and teardown.
    Ping = 40,
    Pong = 41,
    Bye = 42,  ///< Orderly close, with a reason. Distinguishes a planned
               ///< shutdown from a dropped link, which decides whether the
               ///< other end should reconnect immediately or back off.
};

[[nodiscard]] std::string_view messageTypeName(MessageType type) noexcept;

/// Whether a type is one this build knows. An unknown type is skipped by its
/// length rather than treated as a protocol error.
[[nodiscard]] bool isKnownMessageType(MessageType type) noexcept;

enum class BodyCodec : std::uint8_t {
    None = 0,
    Deflate = 1,
    Zstd = 2,
};

[[nodiscard]] std::string_view bodyCodecName(BodyCodec codec) noexcept;

/// Per-frame flags.
///
/// Scoped, so `None` and `Continued` do not land in otgate::wire alongside
/// BodyCodec::None and everything else. The header field stays a plain byte
/// because that is what goes on the wire; the conversion happens once, here.
enum class FrameFlag : std::uint8_t {
    None = 0,
    /// This frame continues a logical message split across frames. Reserved for
    /// a config push larger than kMaxBodySize; not yet emitted, but in the
    /// header from the start because retrofitting a continuation bit into a
    /// shipped protocol means a version bump.
    Continued = 1U << 0U,
    /// The sender wants an ack for this frame. Set on value batches when
    /// store-and-forward needs to know what is durable.
    AckRequested = 1U << 1U,
};

/// Combine two flags. Returns the byte, because that is what a header holds.
[[nodiscard]] constexpr std::uint8_t operator|(FrameFlag left, FrameFlag right) noexcept {
    return static_cast<std::uint8_t>(static_cast<std::uint8_t>(left) |
                                     static_cast<std::uint8_t>(right));
}

struct FrameHeader {
    std::uint16_t version{kProtocolVersion};
    MessageType type{MessageType::Invalid};
    BodyCodec codec{BodyCodec::None};
    std::uint8_t flags{static_cast<std::uint8_t>(FrameFlag::None)};
    std::uint32_t bodyLength{0};   ///< on the wire, after compression
    std::uint32_t plainLength{0};  ///< after decompression; == bodyLength for None
    std::uint32_t crc32c{0};       ///< over the body as it appears on the wire

    [[nodiscard]] bool hasFlag(FrameFlag flag) const noexcept {
        return (flags & static_cast<std::uint8_t>(flag)) != 0U;
    }
};

/// Encode a header into exactly kFrameHeaderSize bytes.
void encodeHeader(const FrameHeader& header, std::span<std::byte> out) noexcept;

/// Decode and validate a header.
///
/// Validation happens here, before a caller can act on bodyLength: a bad magic,
/// an impossible length, or a codec/length combination that cannot be true is
/// refused with a Status, never returned for the caller to check later. This is
/// the function that stands between a hostile socket and an allocation.
[[nodiscard]] Result<FrameHeader> decodeHeader(std::span<const std::byte> in);

/// CRC-32C (Castagnoli). Used for the body checksum.
///
/// Implemented here rather than taken from zlib because zlib's crc32 is the
/// other polynomial, and because zlib is optional in this build - a checksum
/// that disappears when a compression library is absent is not a checksum.
[[nodiscard]] std::uint32_t crc32c(std::span<const std::byte> data,
                                   std::uint32_t seed = 0) noexcept;

/// A complete frame, header and body, ready to write.
struct Frame {
    FrameHeader header;
    std::vector<std::byte> body;  ///< as it goes on the wire, i.e. compressed
};

/// Build a frame from a plain (uncompressed) body, compressing with @p codec if
/// that actually makes it smaller.
///
/// Falling back to None when compression does not help is not an optimisation;
/// it is correctness for small frames, where a deflate stream is reliably
/// *larger* than its input and a naive encoder would inflate every Ping.
[[nodiscard]] Result<Frame> makeFrame(
    MessageType type, std::span<const std::byte> plainBody,
    BodyCodec codec = BodyCodec::None,
    std::uint8_t flags = static_cast<std::uint8_t>(FrameFlag::None));

/// Verify the checksum and decompress. Refuses a body whose decompressed size
/// does not match plainLength - a mismatch means corruption that the CRC
/// happened to miss, or a sender and receiver disagreeing about the codec.
[[nodiscard]] Result<std::vector<std::byte>> decodeBody(const FrameHeader& header,
                                                        std::span<const std::byte> body);

/// Serialise a frame to a contiguous buffer. Convenience for tests and for the
/// spool, which stores whole frames; the session writes the header and body as
/// two buffers to avoid the copy.
[[nodiscard]] std::vector<std::byte> serialize(const Frame& frame);

}  // namespace otgate::wire

#endif  // OTGATE_WIRE_FRAME_HPP
