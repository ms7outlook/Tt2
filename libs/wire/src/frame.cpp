#include "otgate/wire/frame.hpp"

#include <algorithm>
#include <string>

#include "otgate/wire/compression.hpp"

namespace otgate::wire {
namespace {

// --- little-endian primitives ----------------------------------------------
//
// Written field by field. A memcpy of a packed struct would be shorter and
// would be wrong on a big-endian build and fragile under any compiler's idea
// of layout; a protocol's bytes are not a struct's bytes.

void put8(std::span<std::byte> out, std::size_t at, std::uint8_t value) noexcept {
    out[at] = static_cast<std::byte>(value);
}

void put16(std::span<std::byte> out, std::size_t at, std::uint16_t value) noexcept {
    out[at] = static_cast<std::byte>(value & 0xFFU);
    out[at + 1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
}

void put32(std::span<std::byte> out, std::size_t at, std::uint32_t value) noexcept {
    out[at] = static_cast<std::byte>(value & 0xFFU);
    out[at + 1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    out[at + 2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    out[at + 3] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

[[nodiscard]] std::uint8_t get8(std::span<const std::byte> in, std::size_t at) noexcept {
    return static_cast<std::uint8_t>(in[at]);
}

[[nodiscard]] std::uint16_t get16(std::span<const std::byte> in,
                                  std::size_t at) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(get8(in, at)) |
                                      static_cast<std::uint16_t>(get8(in, at + 1)) << 8U);
}

[[nodiscard]] std::uint32_t get32(std::span<const std::byte> in,
                                  std::size_t at) noexcept {
    return static_cast<std::uint32_t>(get8(in, at)) |
           static_cast<std::uint32_t>(get8(in, at + 1)) << 8U |
           static_cast<std::uint32_t>(get8(in, at + 2)) << 16U |
           static_cast<std::uint32_t>(get8(in, at + 3)) << 24U;
}

// --- CRC-32C ---------------------------------------------------------------

/// Castagnoli polynomial, reflected. The same one iSCSI, SCTP and ext4 use,
/// chosen over zlib's CRC-32 because it detects more multi-bit burst errors at
/// the frame sizes here and because it is what a hardware instruction
/// implements, if this ever needs to be fast.
constexpr std::uint32_t kCrc32cPoly = 0x82F63B78U;

/// Built at compile time, so there is no lazy-init race and no static
/// initialisation order to think about.
constexpr std::array<std::uint32_t, 256> makeCrcTable() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t crc = i;
        for (int bit = 0; bit < 8; ++bit) {
            crc = ((crc & 1U) != 0U) ? (crc >> 1U) ^ kCrc32cPoly : crc >> 1U;
        }
        table[i] = crc;
    }
    return table;
}

constexpr std::array<std::uint32_t, 256> kCrcTable = makeCrcTable();

// Known-answer checks, at compile time. A CRC that is subtly wrong still looks
// like a CRC: it produces stable, random-looking values and every round trip in
// one process agrees with itself. Only a published vector catches it, and only
// a check that runs catches a later edit.
static_assert(kCrcTable[1] == 0xF26B8303U, "CRC-32C table is wrong");

}  // namespace

std::string_view messageTypeName(MessageType type) noexcept {
    switch (type) {
        case MessageType::Hello: return "Hello";
        case MessageType::Welcome: return "Welcome";
        case MessageType::ApplyConfig: return "ApplyConfig";
        case MessageType::ConfigAck: return "ConfigAck";
        case MessageType::ValueBatch: return "ValueBatch";
        case MessageType::ValueBatchAck: return "ValueBatchAck";
        case MessageType::WriteRequest: return "WriteRequest";
        case MessageType::WriteResponse: return "WriteResponse";
        case MessageType::BrowseRequest: return "BrowseRequest";
        case MessageType::BrowseResponse: return "BrowseResponse";
        case MessageType::ReadRequest: return "ReadRequest";
        case MessageType::ReadResponse: return "ReadResponse";
        case MessageType::Ping: return "Ping";
        case MessageType::Pong: return "Pong";
        case MessageType::Bye: return "Bye";
        case MessageType::Invalid: break;
    }
    return "Unknown";
}

bool isKnownMessageType(MessageType type) noexcept {
    return type != MessageType::Invalid && messageTypeName(type) != "Unknown";
}

std::string_view bodyCodecName(BodyCodec codec) noexcept {
    switch (codec) {
        case BodyCodec::None: return "none";
        case BodyCodec::Deflate: return "deflate";
        case BodyCodec::Zstd: return "zstd";
    }
    return "unknown";
}

std::uint32_t crc32c(std::span<const std::byte> data, std::uint32_t seed) noexcept {
    std::uint32_t crc = ~seed;
    for (const std::byte b : data) {
        crc = kCrcTable[(crc ^ static_cast<std::uint8_t>(b)) & 0xFFU] ^ (crc >> 8U);
    }
    return ~crc;
}

// ---------------------------------------------------------------------------
// Header
// ---------------------------------------------------------------------------
//
//   offset  size  field
//        0     4  magic
//        4     2  version
//        6     2  type
//        8     1  codec
//        9     1  flags
//       10     2  reserved (zero; a field to grow into without a version bump)
//       12     4  body_length
//       16     4  plain_length
//       20     4  crc32c
//                 = 24

void encodeHeader(const FrameHeader& header, std::span<std::byte> out) noexcept {
    put32(out, 0, kFrameMagic);
    put16(out, 4, header.version);
    put16(out, 6, static_cast<std::uint16_t>(header.type));
    put8(out, 8, static_cast<std::uint8_t>(header.codec));
    put8(out, 9, header.flags);
    put16(out, 10, 0);
    put32(out, 12, header.bodyLength);
    put32(out, 16, header.plainLength);
    put32(out, 20, header.crc32c);
}

Result<FrameHeader> decodeHeader(std::span<const std::byte> in) {
    if (in.size() < kFrameHeaderSize) {
        return Status{StatusCode::BadDecodingError,
                      "frame header is " + std::to_string(in.size()) + " bytes, need " +
                          std::to_string(kFrameHeaderSize)};
    }

    // Magic first, and refused before anything else is even read. A port
    // scanner, a stray HTTP request or a TLS ClientHello that reaches this port
    // must cost one comparison, not an allocation.
    const std::uint32_t magic = get32(in, 0);
    if (magic != kFrameMagic) {
        return Status{StatusCode::BadDecodingError,
                      "not an otgate frame: magic 0x" + [magic] {
                          std::string hex(8, '0');
                          for (int i = 7; i >= 0; --i) {
                              hex[static_cast<std::size_t>(i)] =
                                  "0123456789ABCDEF"[(magic >> ((7 - i) * 4)) & 0xFU];
                          }
                          return hex;
                      }()};
    }

    FrameHeader header;
    header.version = get16(in, 4);
    header.type = static_cast<MessageType>(get16(in, 6));
    header.codec = static_cast<BodyCodec>(get8(in, 8));
    header.flags = get8(in, 9);
    header.bodyLength = get32(in, 12);
    header.plainLength = get32(in, 16);
    header.crc32c = get32(in, 20);

    if (header.version != kProtocolVersion) {
        return Status{StatusCode::BadNotSupported,
                      "protocol version " + std::to_string(header.version) +
                          ", this build speaks " + std::to_string(kProtocolVersion)};
    }

    // Both lengths are bounded before the caller can allocate on either.
    if (header.bodyLength > kMaxBodySize) {
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "frame body of " + std::to_string(header.bodyLength) +
                          " bytes exceeds the limit of " + std::to_string(kMaxBodySize)};
    }
    if (header.plainLength > kMaxBodySize) {
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "frame claims to decompress to " +
                          std::to_string(header.plainLength) + " bytes, over the limit"};
    }

    // An uncompressed frame whose two lengths disagree is self-contradictory,
    // and the contradiction is what a crafted header uses to get a reader to
    // allocate plainLength and then fill it from bodyLength bytes.
    if (header.codec == BodyCodec::None && header.bodyLength != header.plainLength) {
        return Status{StatusCode::BadDecodingError,
                      "uncompressed frame declares body " +
                          std::to_string(header.bodyLength) + " and plain " +
                          std::to_string(header.plainLength)};
    }

    // An empty body cannot have been compressed into something; a frame saying
    // so is corrupt.
    if (header.bodyLength == 0 && header.plainLength != 0) {
        return Status{StatusCode::BadDecodingError,
                      "frame has an empty body but declares " +
                          std::to_string(header.plainLength) + " plain bytes"};
    }

    if (static_cast<std::uint8_t>(header.codec) >
        static_cast<std::uint8_t>(BodyCodec::Zstd)) {
        return Status{
            StatusCode::BadDecodingError,
            "unknown body codec " + std::to_string(static_cast<unsigned>(header.codec))};
    }

    return header;
}

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

Result<Frame> makeFrame(MessageType type, std::span<const std::byte> plainBody,
                        BodyCodec codec, std::uint8_t flags) {
    if (!isKnownMessageType(type)) {
        return Status{StatusCode::BadInvalidArgument,
                      "refusing to send an unknown message type " +
                          std::to_string(static_cast<unsigned>(type))};
    }
    if (plainBody.size() > kMaxBodySize) {
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "message body of " + std::to_string(plainBody.size()) +
                          " bytes exceeds the frame limit"};
    }

    Frame frame;
    frame.header.type = type;
    frame.header.flags = flags;
    frame.header.plainLength = static_cast<std::uint32_t>(plainBody.size());

    BodyCodec chosen = codec;
    if (chosen != BodyCodec::None) {
        auto packed = compress(chosen, plainBody);
        if (!packed) {
            return packed.status();
        }
        // Compression that made the frame bigger is not compression. Deflate
        // reliably does this below ~100 bytes, so without this every Ping and
        // every Pong would grow.
        if (packed->size() < plainBody.size()) {
            frame.body = std::move(*packed);
        } else {
            chosen = BodyCodec::None;
        }
    }
    if (chosen == BodyCodec::None) {
        frame.body.assign(plainBody.begin(), plainBody.end());
    }

    frame.header.codec = chosen;
    frame.header.bodyLength = static_cast<std::uint32_t>(frame.body.size());
    frame.header.crc32c = crc32c(frame.body);
    return frame;
}

Result<std::vector<std::byte>> decodeBody(const FrameHeader& header,
                                          std::span<const std::byte> body) {
    if (body.size() != header.bodyLength) {
        return Status{StatusCode::BadDecodingError,
                      "frame body is " + std::to_string(body.size()) +
                          " bytes, header says " + std::to_string(header.bodyLength)};
    }

    // Checksum before decompression, always. Feeding a corrupt stream to a
    // decompressor is how a bit flip becomes an out-of-bounds write inside
    // somebody else's library.
    const std::uint32_t actual = crc32c(body);
    if (actual != header.crc32c) {
        return Status{StatusCode::BadDecodingError,
                      "frame checksum mismatch on a " +
                          std::string{messageTypeName(header.type)} + " frame"};
    }

    return decompress(header.codec, body, header.plainLength);
}

std::vector<std::byte> serialize(const Frame& frame) {
    std::vector<std::byte> out(kFrameHeaderSize + frame.body.size());
    encodeHeader(frame.header, std::span<std::byte>{out}.first(kFrameHeaderSize));
    std::ranges::copy(frame.body, out.begin() + kFrameHeaderSize);
    return out;
}

}  // namespace otgate::wire
