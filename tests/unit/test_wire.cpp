// The wire protocol: framing, the columnar value codec, compression
// negotiation, control messages, and the store-and-forward spool.
//
// The framing tests are deliberately adversarial. This is the one surface that
// accepts bytes from a plant network, so a truncated frame, a corrupt CRC and
// an oversized length header all have to be refused *before* anything is
// allocated from them - and the only way to know that is to hand it those
// bytes.

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <random>
#include <vector>

#include <unistd.h>

#include <catch2/catch_test_macros.hpp>

#include "otgate/wire/codec_values.hpp"
#include "otgate/wire/compression.hpp"
#include "otgate/wire/frame.hpp"
#include "otgate/wire/messages.hpp"
#include "otgate/wire/spool.hpp"

using namespace otgate;
using namespace otgate::wire;

namespace {

/// A timestamp well clear of the epoch, because nanosecond 0 means "no
/// timestamp" everywhere in this codebase.
constexpr std::int64_t kBase = 1'767'225'600'000'000'000LL;

[[nodiscard]] Timestamp at(std::int64_t offsetNanos) {
    return Timestamp{std::chrono::nanoseconds{kBase + offsetNanos}};
}

[[nodiscard]] std::vector<std::byte> bytesOf(std::string_view text) {
    std::vector<std::byte> out;
    out.reserve(text.size());
    for (const char c : text) {
        out.push_back(static_cast<std::byte>(c));
    }
    return out;
}

[[nodiscard]] BatchSample sample(std::uint64_t id, Variant value,
                                 std::int64_t offsetNanos,
                                 StatusCode quality = StatusCode::Good) {
    BatchSample out;
    out.objectId = ObjectId{id};
    out.value.value = std::move(value);
    out.value.quality = quality;
    out.value.sourceTime = at(offsetNanos);
    out.value.serverTime = at(offsetNanos);
    return out;
}

/// A scratch directory that cleans up after itself, so a failing test does not
/// leave a spool behind for the next run to recover.
class TempDir {
public:
    TempDir() {
        static std::atomic<int> g_counter{0};
        path_ = std::filesystem::temp_directory_path() /
                ("otgate-spool-" + std::to_string(::getpid()) + "-" +
                 std::to_string(g_counter.fetch_add(1)));
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    TempDir& operator=(TempDir&&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace

// ---------------------------------------------------------------------------
// CRC
// ---------------------------------------------------------------------------

TEST_CASE("crc32c matches the published vectors", "[wire][frame]") {
    // Known answers from the Castagnoli definition (RFC 3720 appendix B / the
    // iSCSI vectors). Checked against published values rather than against
    // itself, because a subtly wrong CRC still round-trips perfectly within one
    // process - every encode agrees with every decode, and only a vector from
    // outside the codebase catches it.
    REQUIRE(crc32c(bytesOf("")) == 0x00000000U);
    REQUIRE(crc32c(bytesOf("a")) == 0xC1D04330U);
    REQUIRE(crc32c(bytesOf("123456789")) == 0xE3069283U);

    SECTION("a single flipped bit changes the checksum") {
        auto data = bytesOf("the quick brown fox");
        const auto before = crc32c(data);
        data[4] ^= std::byte{0x01};
        REQUIRE(crc32c(data) != before);
    }
}

// ---------------------------------------------------------------------------
// Framing
// ---------------------------------------------------------------------------

TEST_CASE("frames round-trip", "[wire][frame]") {
    const auto payload = bytesOf("a control message body");

    SECTION("uncompressed") {
        auto frame = makeFrame(MessageType::Ping, payload, BodyCodec::None);
        REQUIRE(frame.hasValue());
        REQUIRE(frame->header.type == MessageType::Ping);
        REQUIRE(frame->header.codec == BodyCodec::None);
        REQUIRE(frame->header.bodyLength == payload.size());
        REQUIRE(frame->header.plainLength == payload.size());

        const auto wire = serialize(*frame);
        REQUIRE(wire.size() == kFrameHeaderSize + payload.size());

        const auto header = decodeHeader(wire);
        REQUIRE(header.hasValue());
        REQUIRE(header->type == MessageType::Ping);
        REQUIRE(header->crc32c == frame->header.crc32c);

        const auto body = decodeBody(*header, std::span{wire}.subspan(kFrameHeaderSize));
        REQUIRE(body.hasValue());
        REQUIRE(*body == payload);
    }

    SECTION("through every available codec") {
        // Something actually compressible: a small random payload would grow,
        // and the fallback below is a separate case.
        std::vector<std::byte> repetitive(8192, std::byte{0x42});
        for (const BodyCodec codec : supportedCodecs()) {
            INFO("codec " << bodyCodecName(codec));
            auto frame = makeFrame(MessageType::ValueBatch, repetitive, codec);
            REQUIRE(frame.hasValue());
            REQUIRE(frame->header.plainLength == repetitive.size());

            const auto wire = serialize(*frame);
            const auto header = decodeHeader(wire);
            REQUIRE(header.hasValue());
            const auto body =
                decodeBody(*header, std::span{wire}.subspan(kFrameHeaderSize));
            REQUIRE(body.hasValue());
            REQUIRE(*body == repetitive);

            if (codec != BodyCodec::None) {
                REQUIRE(frame->header.bodyLength < repetitive.size());
            }
        }
    }

    SECTION("compression that would grow the frame falls back to none") {
        // Deflate reliably inflates a payload this small. Without the fallback,
        // every Ping on the link would get bigger - which is the opposite of
        // what enabling compression is for.
        const auto tiny = bytesOf("x");
        for (const BodyCodec codec : supportedCodecs()) {
            if (codec == BodyCodec::None) {
                continue;
            }
            auto frame = makeFrame(MessageType::Ping, tiny, codec);
            REQUIRE(frame.hasValue());
            REQUIRE(frame->header.codec == BodyCodec::None);
            REQUIRE(frame->body.size() == tiny.size());
        }
    }

    SECTION("an empty body is legal") {
        auto frame = makeFrame(MessageType::Pong, {}, BodyCodec::None);
        REQUIRE(frame.hasValue());
        REQUIRE(frame->header.bodyLength == 0);
        const auto wire = serialize(*frame);
        REQUIRE(wire.size() == kFrameHeaderSize);
        const auto header = decodeHeader(wire);
        REQUIRE(header.hasValue());
        const auto body = decodeBody(*header, {});
        REQUIRE(body.hasValue());
        REQUIRE(body->empty());
    }
}

TEST_CASE("malformed frames are refused before anything is allocated", "[wire][frame]") {
    const auto payload = bytesOf("body");
    auto good = makeFrame(MessageType::Ping, payload, BodyCodec::None);
    REQUIRE(good.hasValue());
    const auto wire = serialize(*good);

    SECTION("a short header") {
        for (std::size_t length = 0; length < kFrameHeaderSize; ++length) {
            INFO("length " << length);
            const auto header = decodeHeader(std::span{wire}.first(length));
            REQUIRE_FALSE(header.hasValue());
            REQUIRE(header.code() == StatusCode::BadDecodingError);
        }
    }

    SECTION("wrong magic - a port scanner, an HTTP request, a TLS hello") {
        // All three really do arrive on an open port, and all three must cost
        // one comparison rather than an allocation.
        for (const auto& junk :
             {bytesOf("GET / HTTP/1.1\r\nHost: x\r\n\r\n01234"),
              bytesOf(std::string(32, '\x16')), bytesOf(std::string(32, '\0'))}) {
            const auto header = decodeHeader(junk);
            REQUIRE_FALSE(header.hasValue());
            REQUIRE(header.code() == StatusCode::BadDecodingError);
        }
    }

    SECTION("a wrong protocol version") {
        auto corrupt = wire;
        corrupt[4] = std::byte{0xFE};
        corrupt[5] = std::byte{0x00};
        const auto header = decodeHeader(corrupt);
        REQUIRE_FALSE(header.hasValue());
        REQUIRE(header.code() == StatusCode::BadNotSupported);
    }

    SECTION("an oversized body length") {
        // The important one: a reader that trusted this would allocate 4 GiB
        // from a 24-byte header, which is the cheapest denial of service there
        // is against a Core listening on a plant network.
        auto corrupt = wire;
        corrupt[12] = std::byte{0xFF};
        corrupt[13] = std::byte{0xFF};
        corrupt[14] = std::byte{0xFF};
        corrupt[15] = std::byte{0xFF};
        const auto header = decodeHeader(corrupt);
        REQUIRE_FALSE(header.hasValue());
        REQUIRE(header.code() == StatusCode::BadEncodingLimitsExceeded);
    }

    SECTION("an oversized plain length - the decompression bomb") {
        auto corrupt = wire;
        corrupt[8] = static_cast<std::byte>(BodyCodec::Zstd);
        corrupt[16] = std::byte{0xFF};
        corrupt[17] = std::byte{0xFF};
        corrupt[18] = std::byte{0xFF};
        corrupt[19] = std::byte{0x7F};
        const auto header = decodeHeader(corrupt);
        REQUIRE_FALSE(header.hasValue());
        REQUIRE(header.code() == StatusCode::BadEncodingLimitsExceeded);
    }

    SECTION("an uncompressed frame whose two lengths disagree") {
        auto corrupt = wire;
        corrupt[16] = std::byte{0x99};  // plainLength != bodyLength, codec None
        const auto header = decodeHeader(corrupt);
        REQUIRE_FALSE(header.hasValue());
        REQUIRE(header.code() == StatusCode::BadDecodingError);
    }

    SECTION("an unknown codec") {
        auto corrupt = wire;
        corrupt[8] = std::byte{0x7F};
        const auto header = decodeHeader(corrupt);
        REQUIRE_FALSE(header.hasValue());
        REQUIRE(header.code() == StatusCode::BadDecodingError);
    }

    SECTION("a corrupt CRC") {
        const auto header = decodeHeader(wire);
        REQUIRE(header.hasValue());
        auto corruptBody = payload;
        corruptBody[0] ^= std::byte{0xFF};
        const auto body = decodeBody(*header, corruptBody);
        REQUIRE_FALSE(body.hasValue());
        REQUIRE(body.code() == StatusCode::BadDecodingError);
    }

    SECTION("a body shorter than the header claims") {
        const auto header = decodeHeader(wire);
        REQUIRE(header.hasValue());
        const auto body = decodeBody(*header, std::span{payload}.first(2));
        REQUIRE_FALSE(body.hasValue());
        REQUIRE(body.code() == StatusCode::BadDecodingError);
    }

    SECTION("sending an unknown message type is refused at the sender") {
        const auto frame = makeFrame(static_cast<MessageType>(9999), payload);
        REQUIRE_FALSE(frame.hasValue());
        REQUIRE(frame.code() == StatusCode::BadInvalidArgument);
    }

    SECTION("an unknown message type on the wire is recognised as unknown") {
        // The receiving side must be able to skip it by length rather than
        // desynchronising, which is what makes adding a message type later a
        // non-breaking change.
        REQUIRE_FALSE(isKnownMessageType(static_cast<MessageType>(9999)));
        REQUIRE(isKnownMessageType(MessageType::Ping));
    }
}

// ---------------------------------------------------------------------------
// Compression
// ---------------------------------------------------------------------------

TEST_CASE("codec negotiation falls back rather than failing", "[wire][compression]") {
    REQUIRE(codecAvailable(BodyCodec::None));
    const auto mine = supportedCodecs();
    REQUIRE_FALSE(mine.empty());
    REQUIRE(mine.back() == BodyCodec::None);

    SECTION("a peer that supports everything gets our first preference") {
        const std::vector<BodyCodec> everything{BodyCodec::Zstd, BodyCodec::Deflate,
                                                BodyCodec::None};
        REQUIRE(negotiateCodec(everything) == mine.front());
    }

    SECTION("a peer that supports only none gets none") {
        const std::vector<BodyCodec> only{BodyCodec::None};
        REQUIRE(negotiateCodec(only) == BodyCodec::None);
    }

    SECTION("a peer offering nothing or nonsense still gets a working link") {
        // Refusing the connection over a codec list would turn a cosmetic
        // mismatch into an outage; uncompressed always works.
        REQUIRE(negotiateCodec({}) == BodyCodec::None);
        const std::vector<BodyCodec> nonsense{static_cast<BodyCodec>(200)};
        REQUIRE(negotiateCodec(nonsense) == BodyCodec::None);
    }

    SECTION("an unavailable codec refuses rather than pretending") {
        for (const BodyCodec codec : {BodyCodec::Zstd, BodyCodec::Deflate}) {
            if (codecAvailable(codec)) {
                continue;
            }
            const auto packed = compress(codec, bytesOf("data"));
            REQUIRE_FALSE(packed.hasValue());
            REQUIRE(packed.code() == StatusCode::BadNotSupported);
        }
    }

    SECTION("decompression to the wrong length is refused") {
        for (const BodyCodec codec : supportedCodecs()) {
            if (codec == BodyCodec::None) {
                continue;
            }
            const std::vector<std::byte> plain(4096, std::byte{0x7E});
            const auto packed = compress(codec, plain);
            REQUIRE(packed.hasValue());
            // A sender and receiver disagreeing about the length means one of
            // them is wrong, and guessing which is how a truncated value batch
            // gets archived as if it were complete.
            const auto wrong = decompress(codec, *packed, 4095);
            REQUIRE_FALSE(wrong.hasValue());
            REQUIRE(wrong.code() == StatusCode::BadDecodingError);
        }
    }
}

// ---------------------------------------------------------------------------
// Varints
// ---------------------------------------------------------------------------

TEST_CASE("varints round-trip and refuse malformed input", "[wire][codec]") {
    SECTION("unsigned, across every byte-length boundary") {
        for (const std::uint64_t value : {0ULL, 1ULL, 127ULL, 128ULL, 16383ULL, 16384ULL,
                                          1ULL << 31U, 1ULL << 62U, ~0ULL}) {
            std::vector<std::byte> buffer;
            putVarUInt(buffer, value);
            std::size_t offset = 0;
            const auto decoded = getVarUInt(buffer, offset);
            INFO("value " << value);
            REQUIRE(decoded.hasValue());
            REQUIRE(*decoded == value);
            REQUIRE(offset == buffer.size());
        }
    }

    SECTION("small values really do cost one byte") {
        // The whole reason the delta columns pay off.
        std::vector<std::byte> buffer;
        putVarUInt(buffer, 127);
        REQUIRE(buffer.size() == 1);
    }

    SECTION("signed, where zigzag matters") {
        const std::vector<std::int64_t> signedValues{
            0,
            -1,
            1,
            -64,
            63,
            -1'000'000,
            1'000'000,
            std::numeric_limits<std::int64_t>::min(),
            std::numeric_limits<std::int64_t>::max()};
        for (const std::int64_t value : signedValues) {
            std::vector<std::byte> buffer;
            putVarInt(buffer, value);
            std::size_t offset = 0;
            const auto decoded = getVarInt(buffer, offset);
            INFO("value " << value);
            REQUIRE(decoded.hasValue());
            REQUIRE(*decoded == value);
        }
    }

    SECTION("a small negative delta costs one byte, not ten") {
        // Without zigzag a backwards step - an out-of-order sample, a
        // renumbered id - would cost ten bytes and defeat the delta column.
        std::vector<std::byte> buffer;
        putVarInt(buffer, -1);
        REQUIRE(buffer.size() == 1);
    }

    SECTION("a truncated varint is refused, not read past the end") {
        const std::vector<std::byte> truncated{std::byte{0x80}, std::byte{0x80}};
        std::size_t offset = 0;
        const auto decoded = getVarUInt(truncated, offset);
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(decoded.code() == StatusCode::BadDecodingError);
    }

    SECTION("an over-long varint is refused rather than spinning") {
        // A run of continuation bytes would otherwise loop and shift past 64.
        const std::vector<std::byte> overlong(32, std::byte{0xFF});
        std::size_t offset = 0;
        const auto decoded = getVarUInt(overlong, offset);
        REQUIRE_FALSE(decoded.hasValue());
    }

    SECTION("reading from an empty buffer is refused") {
        std::size_t offset = 0;
        REQUIRE_FALSE(getVarUInt({}, offset).hasValue());
    }
}

// ---------------------------------------------------------------------------
// The columnar value batch
// ---------------------------------------------------------------------------

TEST_CASE("value batches round-trip over every data type", "[wire][codec]") {
    ValueBatchMessage batch;
    batch.sequence = 42;
    batch.datasourceId = ObjectId{7};

    const std::vector<Variant> values{
        Variant{},
        Variant::fromBool(true),
        Variant::fromBool(false),
        Variant::fromSByte(-128),
        Variant::fromByte(255),
        Variant::fromInt16(-32768),
        Variant::fromUInt16(65535),
        Variant::fromInt32(-2147483648),
        Variant::fromUInt32(4294967295U),
        Variant::fromInt64(-9223372036854775807LL - 1),
        Variant::fromUInt64(18446744073709551615ULL),
        Variant::fromFloat(3.5F),
        Variant::fromDouble(std::numbers::e),
        Variant::fromString("a string with \"quotes\" and a \t tab"),
        Variant::fromString(""),
        Variant::fromTable(R"({"nested":{"a":1}})"),
        Variant::fromDateTime(at(123)),
        Variant::fromByteString(ByteString{std::byte{0x00}, std::byte{0xFF},
                                           std::byte{0x00}, std::byte{0x7F}}),
        Variant::fromBoolArray({true, false, true, true}),
        Variant::fromBoolArray({}),
        Variant::fromInt64Array({-1, 0, 1, 1'000'000}, DataType::Int64),
        Variant::fromInt64Array({-128, 127}, DataType::SByte),
        Variant::fromUInt64Array({0, 65535}, DataType::UInt16),
        Variant::fromDoubleArray({1.5, -2.5, 0.0}, DataType::Double),
        Variant::fromDoubleArray({1.5, -2.5}, DataType::Float),
        Variant::fromStringArray({"a", "", "ccc"}),
        Variant::fromStringArray({}),
        Variant::fromDateTimeArray({at(1), at(2), at(3)}),
    };

    for (std::size_t i = 0; i < values.size(); ++i) {
        batch.samples.push_back(
            sample(1000 + i, values[i], static_cast<std::int64_t>(i) * 1'000'000));
    }

    const auto encoded = encodeValueBatch(batch);
    REQUIRE(encoded.hasValue());

    const auto decoded = decodeValueBatch(*encoded);
    INFO(decoded.status().toString());
    REQUIRE(decoded.hasValue());
    REQUIRE(decoded->sequence == batch.sequence);
    REQUIRE(decoded->datasourceId == batch.datasourceId);
    REQUIRE(decoded->samples.size() == batch.samples.size());

    for (std::size_t i = 0; i < batch.samples.size(); ++i) {
        INFO("sample " << i << " type "
                       << dataTypeName(batch.samples[i].value.value.type()));
        REQUIRE(decoded->samples[i].objectId == batch.samples[i].objectId);
        REQUIRE(decoded->samples[i].value.quality == batch.samples[i].value.quality);
        REQUIRE(decoded->samples[i].value.value.type() ==
                batch.samples[i].value.value.type());
        REQUIRE(decoded->samples[i].value.value.isArray() ==
                batch.samples[i].value.value.isArray());
        REQUIRE(decoded->samples[i].value.value == batch.samples[i].value.value);
    }
}

TEST_CASE("value batches preserve timing and quality exactly", "[wire][codec]") {
    SECTION("nanosecond precision survives") {
        // The historian stores a sub-millisecond remainder, so a codec that
        // rounded here would silently take that precision away before the
        // archive ever saw it.
        ValueBatchMessage batch;
        batch.sequence = 1;
        batch.samples.push_back(sample(1, Variant::fromDouble(1.0), 1));
        batch.samples.push_back(sample(2, Variant::fromDouble(2.0), 999'999));
        batch.samples.push_back(sample(3, Variant::fromDouble(3.0), 1'000'001));

        const auto encoded = encodeValueBatch(batch);
        REQUIRE(encoded.hasValue());
        const auto decoded = decodeValueBatch(*encoded);
        REQUIRE(decoded.hasValue());
        for (std::size_t i = 0; i < batch.samples.size(); ++i) {
            REQUIRE(decoded->samples[i].value.sourceTime.nanoseconds() ==
                    batch.samples[i].value.sourceTime.nanoseconds());
        }
    }

    SECTION("an absent server time stays absent") {
        ValueBatchMessage batch;
        batch.sequence = 1;
        auto one = sample(1, Variant::fromDouble(1.0), 0);
        one.value.serverTime = Timestamp::none();
        batch.samples.push_back(one);

        const auto decoded = decodeValueBatch(*encodeValueBatch(batch));
        REQUIRE(decoded.hasValue());
        REQUIRE_FALSE(decoded->samples[0].value.serverTime.hasValue());
        REQUIRE(decoded->samples[0].value.sourceTime.hasValue());
    }

    SECTION("a server time that differs from the source time is kept") {
        ValueBatchMessage batch;
        batch.sequence = 1;
        auto one = sample(1, Variant::fromDouble(1.0), 0);
        one.value.serverTime = at(5'000'000);
        batch.samples.push_back(one);

        const auto decoded = decodeValueBatch(*encodeValueBatch(batch));
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->samples[0].value.serverTime.nanoseconds() ==
                at(5'000'000).nanoseconds());
        REQUIRE(decoded->samples[0].value.sourceTime.nanoseconds() ==
                at(0).nanoseconds());
    }

    SECTION("mixed qualities survive the run-length column") {
        ValueBatchMessage batch;
        batch.sequence = 1;
        batch.samples.push_back(sample(1, Variant::fromDouble(1.0), 0, StatusCode::Good));
        batch.samples.push_back(
            sample(2, Variant::fromDouble(2.0), 1'000'000, StatusCode::BadDeviceFailure));
        batch.samples.push_back(
            sample(3, Variant::fromDouble(3.0), 2'000'000, StatusCode::BadDeviceFailure));
        batch.samples.push_back(sample(4, Variant::fromDouble(4.0), 3'000'000,
                                       StatusCode::UncertainLastUsableValue));
        batch.samples.push_back(
            sample(5, Variant::fromDouble(5.0), 4'000'000, StatusCode::Good));

        const auto decoded = decodeValueBatch(*encodeValueBatch(batch));
        REQUIRE(decoded.hasValue());
        for (std::size_t i = 0; i < batch.samples.size(); ++i) {
            REQUIRE(decoded->samples[i].value.quality == batch.samples[i].value.quality);
        }
    }

    SECTION("an empty batch round-trips") {
        ValueBatchMessage batch;
        batch.sequence = 9;
        const auto decoded = decodeValueBatch(*encodeValueBatch(batch));
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->samples.empty());
        REQUIRE(decoded->sequence == 9);
    }
}

TEST_CASE("the columnar layout actually compresses", "[wire][codec]") {
    // The claim the whole design rests on. If a columnar batch of healthy
    // samples does not collapse under compression, the layout is costing
    // complexity for nothing - so it is asserted rather than assumed.
    ValueBatchMessage batch;
    batch.sequence = 1;
    batch.datasourceId = ObjectId{1};
    for (int i = 0; i < 5000; ++i) {
        batch.samples.push_back(sample(1000U + static_cast<std::uint64_t>(i % 500),
                                       Variant::fromDouble(20.0 + (i % 100) * 0.1),
                                       static_cast<std::int64_t>(i) * 1'000'000));
    }

    const auto encoded = encodeValueBatch(batch);
    REQUIRE(encoded.hasValue());

    // A naive record-per-sample encoding carries 8 bytes of id, 8 of source
    // time, 8 of server time, 4 of quality and 8 of value: 36 bytes minimum.
    const std::size_t naive = batch.samples.size() * 36;
    INFO("columnar " << encoded->size() << " vs naive " << naive);
    REQUIRE(encoded->size() < naive);

    for (const BodyCodec codec : supportedCodecs()) {
        if (codec == BodyCodec::None) {
            continue;
        }
        const auto packed = compress(codec, *encoded);
        REQUIRE(packed.hasValue());
        INFO("codec " << bodyCodecName(codec) << ": " << packed->size() << " bytes");
        // Three bytes a sample, all in: ids and timestamps are varint deltas and
        // the 5000 Good qualities are one run.
        REQUIRE(packed->size() < batch.samples.size() * 3);
    }
}

TEST_CASE("a malformed value batch is refused, not partially trusted", "[wire][codec]") {
    ValueBatchMessage batch;
    batch.sequence = 5;
    for (int i = 0; i < 20; ++i) {
        batch.samples.push_back(sample(100U + static_cast<std::uint64_t>(i),
                                       Variant::fromDouble(i),
                                       static_cast<std::int64_t>(i) * 1'000'000));
    }
    const auto encoded = encodeValueBatch(batch);
    REQUIRE(encoded.hasValue());

    SECTION("truncated at every length") {
        // Every prefix must fail cleanly. A decoder that happens to succeed on
        // some prefix would hand up a short batch that looks complete, and the
        // missing samples would be a gap nothing reports.
        for (std::size_t length = 0; length < encoded->size(); ++length) {
            const auto decoded = decodeValueBatch(std::span{*encoded}.first(length));
            INFO("length " << length << " of " << encoded->size());
            REQUIRE_FALSE(decoded.hasValue());
            REQUIRE(isBad(decoded.code()));
        }
    }

    SECTION("trailing bytes are refused rather than ignored") {
        auto extended = *encoded;
        extended.push_back(std::byte{0x00});
        const auto decoded = decodeValueBatch(extended);
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(decoded.code() == StatusCode::BadDecodingError);
    }

    SECTION("an unknown layout version is refused") {
        auto corrupt = *encoded;
        corrupt[0] = std::byte{0xFE};
        const auto decoded = decodeValueBatch(corrupt);
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(decoded.code() == StatusCode::BadNotSupported);
    }

    SECTION("an absurd sample count does not become an allocation") {
        std::vector<std::byte> crafted;
        crafted.push_back(static_cast<std::byte>(kValueBatchLayoutVersion));
        putVarUInt(crafted, 1);                // sequence
        putVarUInt(crafted, 1);                // datasource
        putVarUInt(crafted, 0xFFFFFFFFFFULL);  // "a trillion samples"
        const auto decoded = decodeValueBatch(crafted);
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(decoded.code() == StatusCode::BadDecodingError);
    }

    SECTION("random bytes never decode into something plausible") {
        // A FIXED seed, deliberately. A failure here has to be reproducible
        // from the test name alone: a random seed would turn "the decoder
        // crashed on some bytes" into a bug nobody can chase.
        // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp)
        std::mt19937 rng{20261230};
        std::uniform_int_distribution<int> byte{0, 255};
        for (int attempt = 0; attempt < 500; ++attempt) {
            std::vector<std::byte> noise(1 + static_cast<std::size_t>(attempt % 64));
            noise[0] = static_cast<std::byte>(kValueBatchLayoutVersion);
            for (std::size_t i = 1; i < noise.size(); ++i) {
                noise[i] = static_cast<std::byte>(byte(rng));
            }
            // Not asserting it always fails - a short random buffer can be a
            // valid empty batch - only that it never crashes or hangs, which is
            // what this is really testing.
            const auto decoded = decodeValueBatch(noise);
            if (decoded.hasValue()) {
                REQUIRE(decoded->samples.size() < 1000);
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Control messages
// ---------------------------------------------------------------------------

TEST_CASE("control messages round-trip", "[wire][messages]") {
    SECTION("Hello and Welcome") {
        Hello hello;
        hello.connectorId = "connector-a1";
        hello.connectorName = "Line 3 Connector";
        hello.softwareVersion = "0.1.0";
        hello.hostname = "plc-gw-01";
        hello.codecs = {BodyCodec::Zstd, BodyCodec::None};
        hello.drivers = {"mock", "modbus", "opcua-client"};
        hello.configVersion = 17;
        hello.spooledSamples = 4321;

        const auto decoded = decodeHello(encode(hello));
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->connectorId == hello.connectorId);
        REQUIRE(decoded->connectorName == hello.connectorName);
        REQUIRE(decoded->hostname == hello.hostname);
        REQUIRE(decoded->codecs == hello.codecs);
        REQUIRE(decoded->drivers == hello.drivers);
        REQUIRE(decoded->configVersion == 17);
        REQUIRE(decoded->spooledSamples == 4321);

        Welcome welcome;
        welcome.sessionId = "s-1";
        welcome.coreVersion = "0.1.0";
        welcome.codec = BodyCodec::Zstd;
        welcome.heartbeatInterval = std::chrono::milliseconds{5000};
        welcome.maxBatchSamples = 25000;
        welcome.accepted = Status::ok();

        const auto back = decodeWelcome(encode(welcome));
        REQUIRE(back.hasValue());
        REQUIRE(back->sessionId == welcome.sessionId);
        REQUIRE(back->codec == welcome.codec);
        REQUIRE(back->heartbeatInterval == welcome.heartbeatInterval);
        REQUIRE(back->maxBatchSamples == welcome.maxBatchSamples);
        REQUIRE(back->accepted);
    }

    SECTION("a Hello with no connector id is refused") {
        // The one field with no safe default: without it a reconnect looks like
        // a brand new Connector and re-sends its entire spool.
        Hello hello;
        hello.connectorName = "nameless";
        const auto decoded = decodeHello(encode(hello));
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(decoded.code() == StatusCode::BadDecodingError);
    }

    SECTION("a Welcome carrying a refusal keeps its reason") {
        Welcome welcome;
        welcome.accepted = Status{StatusCode::BadUserAccessDenied,
                                  "connector is not registered with this core"};
        const auto decoded = decodeWelcome(encode(welcome));
        REQUIRE(decoded.hasValue());
        REQUIRE_FALSE(decoded->accepted);
        REQUIRE(decoded->accepted.code() == StatusCode::BadUserAccessDenied);
        REQUIRE(decoded->accepted.detail() ==
                "connector is not registered with this core");
    }

    SECTION("a Welcome with a zero heartbeat is corrected, not obeyed") {
        // A zero would disable the heartbeat entirely and leave a dead link
        // looking healthy forever.
        Welcome welcome;
        welcome.heartbeatInterval = std::chrono::milliseconds{0};
        welcome.maxBatchSamples = 0;
        const auto decoded = decodeWelcome(encode(welcome));
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->heartbeatInterval.count() > 0);
        REQUIRE(decoded->maxBatchSamples > 0);
    }

    SECTION("ApplyConfig carries objects with their properties intact") {
        Object datasource;
        datasource.id = ObjectId{10};
        datasource.kind = ObjectKind::Datasource;
        datasource.path = *ObjectPath::parse("/Core1/Conn1/Plc1");
        datasource.parent = ObjectId{2};
        datasource.children = {ObjectId{11}, ObjectId{12}};
        datasource.description = "the mixer PLC";
        datasource.setProperty("driver", Variant::fromString("modbus"));
        datasource.setProperty("port", Variant::fromInt32(502));
        datasource.setProperty("timeoutMs", Variant::fromUInt32(3000));
        datasource.setProperty("writable", Variant::fromBool(false));
        datasource.state = ObjectState::Operational;
        datasource.configVersion = 17;

        ApplyConfig config;
        config.configVersion = 17;
        config.authoritative = true;
        config.objects = {datasource};

        const auto decoded = decodeApplyConfig(encode(config));
        INFO(decoded.status().toString());
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->configVersion == 17);
        REQUIRE(decoded->authoritative);
        REQUIRE(decoded->objects.size() == 1);

        const Object& back = decoded->objects[0];
        REQUIRE(back.id == datasource.id);
        REQUIRE(back.kind == datasource.kind);
        REQUIRE(back.path == datasource.path);
        REQUIRE(back.parent == datasource.parent);
        REQUIRE(back.children == datasource.children);
        REQUIRE(back.description == datasource.description);
        REQUIRE(back.state == datasource.state);
        REQUIRE(back.configVersion == datasource.configVersion);
        REQUIRE(back.properties.size() == datasource.properties.size());
        // Declared types, not just values: a port that came back as a Double
        // would fail a driver's intSetting and look like a config error.
        REQUIRE(back.property("port")->type() == DataType::Int32);
        REQUIRE(back.property("timeoutMs")->type() == DataType::UInt32);
        REQUIRE(back.stringProperty("driver") == "modbus");
        REQUIRE(back.boolProperty("writable") == false);
    }

    SECTION("an ApplyConfig with an unparseable path fails the whole push") {
        // Applying the rest would leave the Connector running a configuration
        // the Core does not believe it has, while configVersion claims they
        // agree - which is worse than refusing.
        //
        // The bad path has to be injected into the encoded body: ObjectPath
        // cannot hold an invalid value, which is the point of that type, so an
        // Object cannot be built with one. Replacing the path in place keeps the
        // MessagePack string length correct.
        Object object;
        object.id = ObjectId{1};
        object.kind = ObjectKind::Folder;
        object.path = *ObjectPath::parse("/Core1/Conn1");

        ApplyConfig config;
        config.objects = {object};
        auto body = encode(config);

        const auto needle = bytesOf("/Core1/Conn1");
        const auto found =
            std::search(body.begin(), body.end(), needle.begin(), needle.end());
        REQUIRE(found != body.end());
        // "//Core1/Conn1" - an empty first segment, same byte count.
        const auto replacement = bytesOf("//Core1/Conn");
        std::ranges::copy(replacement, found);

        const auto decoded = decodeApplyConfig(body);
        REQUIRE_FALSE(decoded.hasValue());
        REQUIRE(isBad(decoded.code()));
    }

    SECTION("ConfigAck names which objects were rejected") {
        ConfigAck ack;
        ack.configVersion = 18;
        ack.status = Status{StatusCode::BadConfigurationError, "2 of 40 rejected"};
        ack.rejected = {
            {ObjectId{11}, Status{StatusCode::BadNotFound, "no driver 'snap7'"}},
            {ObjectId{12}, Status{StatusCode::BadConfigurationError, "no endpoint"}},
        };

        const auto decoded = decodeConfigAck(encode(ack));
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->configVersion == 18);
        REQUIRE_FALSE(decoded->status);
        REQUIRE(decoded->rejected.size() == 2);
        REQUIRE(decoded->rejected[0].first == ObjectId{11});
        REQUIRE(decoded->rejected[0].second.detail() == "no driver 'snap7'");
    }

    SECTION("write request and response keep their order and per-item status") {
        WriteRequestMessage request;
        request.requestId = 99;
        request.items = {
            WriteItem{ObjectId{1}, Variant::fromDouble(22.5)},
            WriteItem{ObjectId{2}, Variant::fromBool(true)},
            WriteItem{ObjectId{3}, Variant::fromString("AUTO")},
        };
        const auto decodedRequest = decodeWriteRequest(encode(request));
        REQUIRE(decodedRequest.hasValue());
        REQUIRE(decodedRequest->requestId == 99);
        REQUIRE(decodedRequest->items.size() == 3);
        for (std::size_t i = 0; i < request.items.size(); ++i) {
            REQUIRE(decodedRequest->items[i].objectId == request.items[i].objectId);
            REQUIRE(decodedRequest->items[i].value == request.items[i].value);
        }

        WriteResponseMessage response;
        response.requestId = 99;
        response.statuses = {Status::ok(),
                             Status{StatusCode::BadNotWritable, "read-only register"},
                             Status::ok()};
        const auto decodedResponse = decodeWriteResponse(encode(response));
        REQUIRE(decodedResponse.hasValue());
        REQUIRE(decodedResponse->statuses.size() == 3);
        REQUIRE(decodedResponse->statuses[0]);
        REQUIRE_FALSE(decodedResponse->statuses[1]);
        REQUIRE(decodedResponse->statuses[1].detail() == "read-only register");
        REQUIRE(decodedResponse->statuses[2]);
    }

    SECTION("read request and response") {
        ReadRequestMessage request;
        request.requestId = 7;
        request.objectIds = {ObjectId{1}, ObjectId{2}};
        const auto decodedRequest = decodeReadRequest(encode(request));
        REQUIRE(decodedRequest.hasValue());
        REQUIRE(decodedRequest->objectIds == request.objectIds);

        ReadResponseMessage response;
        response.requestId = 7;
        response.values = {VQT{Variant::fromDouble(1.5), StatusCode::Good, at(0), at(0)},
                           VQT::bad(StatusCode::BadDeviceFailure)};
        const auto decodedResponse = decodeReadResponse(encode(response));
        REQUIRE(decodedResponse.hasValue());
        REQUIRE(decodedResponse->values.size() == 2);
        REQUIRE(decodedResponse->values[0].value == response.values[0].value);
        REQUIRE(decodedResponse->values[0].sourceTime.nanoseconds() ==
                response.values[0].sourceTime.nanoseconds());
        REQUIRE(decodedResponse->values[1].quality == StatusCode::BadDeviceFailure);
    }

    SECTION("browse request and response") {
        BrowseRequestMessage request;
        request.requestId = 3;
        request.datasourceId = ObjectId{10};
        request.parentAddress = "/Plant/Line1";
        request.cursor = "4";
        const auto decodedRequest = decodeBrowseRequest(encode(request));
        REQUIRE(decodedRequest.hasValue());
        REQUIRE(decodedRequest->datasourceId == request.datasourceId);
        REQUIRE(decodedRequest->parentAddress == request.parentAddress);
        REQUIRE(decodedRequest->cursor == request.cursor);

        BrowseResponseMessage response;
        response.requestId = 3;
        response.nextCursor = "8";
        response.nodes = {
            BrowsedNode{"/Plant/Line1/T1", "T1", DataType::Double, false, true, true},
            BrowsedNode{"/Plant/Line1/Sub", "Sub", DataType::Null, true, false, false},
        };
        const auto decodedResponse = decodeBrowseResponse(encode(response));
        REQUIRE(decodedResponse.hasValue());
        REQUIRE(decodedResponse->nextCursor == "8");
        REQUIRE(decodedResponse->nodes.size() == 2);
        REQUIRE(decodedResponse->nodes[0].address == "/Plant/Line1/T1");
        REQUIRE(decodedResponse->nodes[0].type == DataType::Double);
        REQUIRE(decodedResponse->nodes[0].writable);
        REQUIRE(decodedResponse->nodes[1].hasChildren);
        REQUIRE_FALSE(decodedResponse->nodes[1].isValue);
    }

    SECTION("ping, pong and bye") {
        Ping ping;
        ping.token = 12345;
        ping.sentAt = at(0);
        const auto decodedPing = decodePing(encode(ping));
        REQUIRE(decodedPing.hasValue());
        REQUIRE(decodedPing->token == 12345);
        REQUIRE(decodedPing->sentAt.nanoseconds() == at(0).nanoseconds());

        Pong pong;
        pong.token = 12345;
        pong.sentAt = at(0);
        pong.repliedAt = at(1'000'000);
        const auto decodedPong = decodePong(encode(pong));
        REQUIRE(decodedPong.hasValue());
        REQUIRE(decodedPong->repliedAt.nanoseconds() == at(1'000'000).nanoseconds());

        Bye bye;
        bye.reason = Status{StatusCode::BadShutdown, "operator stopped the service"};
        bye.reconnecting = true;
        const auto decodedBye = decodeBye(encode(bye));
        REQUIRE(decodedBye.hasValue());
        REQUIRE(decodedBye->reconnecting);
        REQUIRE(decodedBye->reason.code() == StatusCode::BadShutdown);
    }

    SECTION("a malformed body is refused rather than throwing") {
        // nlohmann throws on bad MessagePack, and this input comes off a
        // socket - nothing above the codec may see an exception from a peer.
        const auto junk = bytesOf("this is not messagepack at all, not even close");
        REQUIRE_FALSE(decodeHello(junk).hasValue());
        REQUIRE_FALSE(decodeWelcome(junk).hasValue());
        REQUIRE_FALSE(decodeApplyConfig(junk).hasValue());
        REQUIRE_FALSE(decodePing(junk).hasValue());
        REQUIRE_FALSE(decodeBye(junk).hasValue());
        REQUIRE_FALSE(decodeValueBatchAck(junk).hasValue());
    }

    SECTION("an absent field takes its default instead of failing") {
        // The compatibility rule: an older peer that does not send a key must
        // not break a newer one. Proven by decoding a deliberately minimal
        // body rather than by trusting the helper.
        std::vector<std::byte> minimal;
        {
            // {"cid": "x"} in MessagePack: fixmap(1), fixstr(3) "cid",
            // fixstr(1) "x".
            const std::vector<std::uint8_t> raw{0x81U, 0xA3U, 'c', 'i', 'd', 0xA1U, 'x'};
            for (const std::uint8_t b : raw) {
                minimal.push_back(static_cast<std::byte>(b));
            }
        }
        const auto decoded = decodeHello(minimal);
        REQUIRE(decoded.hasValue());
        REQUIRE(decoded->connectorId == "x");
        REQUIRE(decoded->codecs.empty());
        REQUIRE(decoded->configVersion == 0);
    }

    SECTION("frameFor pairs each message with the right type") {
        const auto frame = frameFor(Ping{});
        REQUIRE(frame.hasValue());
        REQUIRE(frame->header.type == MessageType::Ping);
        const auto config = frameFor(ApplyConfig{});
        REQUIRE(config.hasValue());
        REQUIRE(config->header.type == MessageType::ApplyConfig);
    }
}

// ---------------------------------------------------------------------------
// The spool
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] ValueBatchMessage batchOf(std::uint64_t sequence, std::size_t samples,
                                        std::int64_t timeBaseNanos = 0) {
    ValueBatchMessage batch;
    batch.sequence = sequence;
    batch.datasourceId = ObjectId{1};
    for (std::size_t i = 0; i < samples; ++i) {
        batch.samples.push_back(
            sample(1000 + i, Variant::fromDouble(static_cast<double>(i)),
                   timeBaseNanos + static_cast<std::int64_t>(i) * 1'000'000));
    }
    return batch;
}

}  // namespace

TEST_CASE("the spool holds, releases and survives", "[wire][spool]") {
    SECTION("memory only: append, peek, acknowledge") {
        SpoolConfig config;
        config.maxMemorySamples = 1000;
        Spool spool{config};
        REQUIRE(spool.open());
        REQUIRE(spool.empty());
        REQUIRE(spool.nextSequence() == 1);

        REQUIRE(spool.append(batchOf(1, 10)));
        REQUIRE(spool.append(batchOf(2, 10)));
        REQUIRE_FALSE(spool.empty());
        REQUIRE(spool.nextSequence() == 3);

        auto pending = spool.peek(10);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() == 2);
        REQUIRE((*pending)[0].sequence == 1);
        REQUIRE((*pending)[1].sequence == 2);

        // Peek does not consume: a batch is released only when the Core says it
        // is durable.
        pending = spool.peek(10);
        REQUIRE(pending->size() == 2);

        REQUIRE(spool.acknowledge(1));
        pending = spool.peek(10);
        REQUIRE(pending->size() == 1);
        REQUIRE((*pending)[0].sequence == 2);

        REQUIRE(spool.acknowledge(2));
        REQUIRE(spool.empty());
    }

    SECTION("samples survive the round trip through the spool exactly") {
        SpoolConfig config;
        config.maxMemorySamples = 1000;
        Spool spool{config};
        REQUIRE(spool.open());

        auto original = batchOf(1, 5);
        original.samples[2].value.quality = StatusCode::BadDeviceFailure;
        original.samples[3].value.value = Variant::fromString("a string value");
        REQUIRE(spool.append(original));

        const auto pending = spool.peek(1);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() == 1);
        REQUIRE((*pending)[0].samples.size() == original.samples.size());
        for (std::size_t i = 0; i < original.samples.size(); ++i) {
            REQUIRE((*pending)[0].samples[i].objectId == original.samples[i].objectId);
            REQUIRE((*pending)[0].samples[i].value.value ==
                    original.samples[i].value.value);
            REQUIRE((*pending)[0].samples[i].value.quality ==
                    original.samples[i].value.quality);
        }
    }

    SECTION("a full spool refuses all-or-nothing and counts it") {
        // The branch that differs from inmation, which purges the oldest
        // records instead. Backpressure an operator can see beats data loss
        // discovered months later.
        SpoolConfig config;
        config.maxMemorySamples = 100;
        Spool spool{config};  // no directory: memory only
        REQUIRE(spool.open());

        REQUIRE(spool.append(batchOf(1, 60)));
        REQUIRE(spool.append(batchOf(2, 40)));

        const auto refused = spool.append(batchOf(3, 10));
        REQUIRE_FALSE(refused);
        REQUIRE(refused.code() == StatusCode::BadResourceUnavailable);

        const auto stats = spool.stats();
        REQUIRE(stats.refusedAppends == 1);
        REQUIRE(stats.refusedSamples == 10);
        REQUIRE(stats.memorySamples == 100);

        // And nothing older was destroyed to make room, which is the point.
        const auto pending = spool.peek(10);
        REQUIRE(pending->size() == 2);
        REQUIRE((*pending)[0].sequence == 1);

        // Room again once the Core catches up.
        REQUIRE(spool.acknowledge(1));
        REQUIRE(spool.append(batchOf(3, 10)));
    }

    SECTION("a stale or duplicate acknowledgement is harmless") {
        SpoolConfig const config;
        Spool spool{config};
        REQUIRE(spool.open());
        REQUIRE(spool.append(batchOf(1, 5)));
        REQUIRE(spool.append(batchOf(2, 5)));
        REQUIRE(spool.acknowledge(2));
        REQUIRE(spool.acknowledge(2));
        REQUIRE(spool.acknowledge(1));
        REQUIRE(spool.empty());
    }

    SECTION("an acknowledgement beyond what was sent is refused") {
        // The two ends disagreeing about the session; dropping data on that
        // claim would be unrecoverable.
        SpoolConfig const config;
        Spool spool{config};
        REQUIRE(spool.open());
        REQUIRE(spool.append(batchOf(1, 5)));
        const auto bad = spool.acknowledge(99);
        REQUIRE_FALSE(bad);
        REQUIRE(bad.code() == StatusCode::BadInvalidArgument);
        REQUIRE_FALSE(spool.empty());
    }

    SECTION("re-appending an acknowledged sequence is refused") {
        SpoolConfig const config;
        Spool spool{config};
        REQUIRE(spool.open());
        REQUIRE(spool.append(batchOf(1, 5)));
        REQUIRE(spool.acknowledge(1));
        const auto again = spool.append(batchOf(1, 5));
        REQUIRE_FALSE(again);
        REQUIRE(again.code() == StatusCode::BadInvalidArgument);
    }
}

TEST_CASE("the spool spills to disk and recovers", "[wire][spool]") {
    SECTION("spilling preserves order across the memory and disk boundary") {
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 50;
        config.segmentBytes = 4096;

        Spool spool{config};
        REQUIRE(spool.open());
        for (std::uint64_t seq = 1; seq <= 20; ++seq) {
            INFO("sequence " << seq);
            REQUIRE(spool.append(batchOf(seq, 10)));
        }

        const auto stats = spool.stats();
        INFO("memory " << stats.memorySamples << " disk " << stats.diskBatches);
        REQUIRE(stats.diskBatches > 0);
        REQUIRE(stats.refusedAppends == 0);

        // Oldest first, regardless of which side of the boundary they are on.
        // Sending newer values before older ones would make the Core's ack
        // watermark meaningless.
        const auto pending = spool.peek(100);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() == 20);
        for (std::size_t i = 0; i < pending->size(); ++i) {
            REQUIRE((*pending)[i].sequence == i + 1);
        }
    }

    SECTION("a clean restart resumes with nothing lost") {
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 50;

        {
            Spool spool{config};
            REQUIRE(spool.open());
            for (std::uint64_t seq = 1; seq <= 10; ++seq) {
                REQUIRE(spool.append(batchOf(seq, 10)));
            }
            REQUIRE(spool.acknowledge(3));
            REQUIRE(spool.flush());
        }

        Spool reopened{config};
        REQUIRE(reopened.open());
        const auto pending = reopened.peek(100);
        REQUIRE(pending.hasValue());
        // Exactly what was not acknowledged: no gaps, no duplicates.
        REQUIRE(pending->size() == 7);
        REQUIRE((*pending)[0].sequence == 4);
        REQUIRE((*pending)[6].sequence == 10);
        REQUIRE(reopened.nextSequence() == 11);
    }

    SECTION("a torn tail from an unclean shutdown is truncated, not refused") {
        // An industrial PC next to a line loses power as a matter of routine,
        // so this is the expected case rather than an exceptional one.
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 1;  // force everything to disk

        {
            Spool spool{config};
            REQUIRE(spool.open());
            for (std::uint64_t seq = 1; seq <= 6; ++seq) {
                REQUIRE(spool.append(batchOf(seq, 5)));
            }
            REQUIRE(spool.flush());
        }

        // Chop the last few bytes, exactly as a power cut mid-write would.
        std::filesystem::path segment;
        for (const auto& item : std::filesystem::directory_iterator{dir.path()}) {
            if (item.path().extension() == ".log") {
                segment = item.path();
            }
        }
        REQUIRE_FALSE(segment.empty());
        const auto size = std::filesystem::file_size(segment);
        REQUIRE(size > 20);
        std::filesystem::resize_file(segment, size - 7);

        Spool reopened{config};
        const auto opened = reopened.open();
        INFO(opened.toString());
        REQUIRE(opened);

        const auto stats = reopened.stats();
        REQUIRE(stats.recoveredTruncations == 1);

        // Everything before the tear survived, and what survived is readable -
        // which is the entire reason for a length and a CRC per record.
        const auto pending = reopened.peek(100);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() >= 5);
        for (std::size_t i = 0; i < pending->size(); ++i) {
            REQUIRE((*pending)[i].sequence == i + 1);
            REQUIRE((*pending)[i].samples.size() == 5);
        }
    }

    SECTION("a corrupt record in the middle is reported, not silently skipped") {
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 1;

        {
            Spool spool{config};
            REQUIRE(spool.open());
            for (std::uint64_t seq = 1; seq <= 6; ++seq) {
                REQUIRE(spool.append(batchOf(seq, 5)));
            }
            REQUIRE(spool.flush());
        }

        std::filesystem::path segment;
        for (const auto& item : std::filesystem::directory_iterator{dir.path()}) {
            if (item.path().extension() == ".log") {
                segment = item.path();
            }
        }
        REQUIRE_FALSE(segment.empty());

        // Flip a bit well inside the file, which a tail truncation cannot
        // explain. Treating this as a torn tail would silently discard every
        // record after it.
        {
            std::fstream file{segment, std::ios::binary | std::ios::in | std::ios::out};
            REQUIRE(file);
            file.seekg(40);
            char byte = 0;
            file.read(&byte, 1);
            byte = static_cast<char>(byte ^ 0x5A);
            file.seekp(40);
            file.write(&byte, 1);
        }

        Spool reopened{config};
        const auto opened = reopened.open();
        // Either the open repairs it as a tail (reporting the truncation) or a
        // read refuses it - but never a silent success that loses records with
        // no trace.
        if (opened) {
            const auto stats = reopened.stats();
            const auto pending = reopened.peek(100);
            const bool reported = stats.recoveredTruncations > 0 || !pending.hasValue();
            INFO("truncations " << stats.recoveredTruncations);
            REQUIRE(reported);
        } else {
            REQUIRE(isBad(opened.code()));
        }
    }

    SECTION("a full disk refuses rather than purging the oldest records") {
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 10;
        config.maxDiskBytes = 2048;
        config.segmentBytes = 1024;

        Spool spool{config};
        REQUIRE(spool.open());

        std::uint64_t accepted = 0;
        for (std::uint64_t seq = 1; seq <= 200; ++seq) {
            if (spool.append(batchOf(seq, 10))) {
                ++accepted;
            } else {
                break;
            }
        }
        REQUIRE(accepted > 0);
        REQUIRE(accepted < 200);

        const auto stats = spool.stats();
        REQUIRE(stats.refusedAppends >= 1);
        REQUIRE(stats.refusedSamples >= 10);

        // The oldest batch is still there: nothing was destroyed to make room.
        const auto pending = spool.peek(1);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() == 1);
        REQUIRE((*pending)[0].sequence == 1);
    }

    SECTION("acknowledged segments are deleted so disk is reclaimed") {
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 1;
        config.segmentBytes = 512;

        Spool spool{config};
        REQUIRE(spool.open());
        for (std::uint64_t seq = 1; seq <= 40; ++seq) {
            REQUIRE(spool.append(batchOf(seq, 5)));
        }

        const auto before = spool.stats().diskBytes;
        REQUIRE(before > 0);
        REQUIRE(spool.acknowledge(35));
        const auto after = spool.stats().diskBytes;
        INFO("disk " << before << " -> " << after);
        REQUIRE(after < before);

        const auto pending = spool.peek(100);
        REQUIRE(pending.hasValue());
        for (const auto& batch : *pending) {
            REQUIRE(batch.sequence > 35);
        }
    }

    SECTION("a batch larger than the memory cap still spools to disk") {
        // Otherwise it would be refused forever however much disk is free,
        // because there is nothing left to spill out of the way.
        const TempDir dir;
        SpoolConfig config;
        config.directory = dir.path();
        config.maxMemorySamples = 10;
        config.segmentBytes = 1024ULL * 1024ULL;

        Spool spool{config};
        REQUIRE(spool.open());
        const auto status = spool.append(batchOf(1, 500));
        INFO(status.toString());
        REQUIRE(status);

        const auto pending = spool.peek(10);
        REQUIRE(pending.hasValue());
        REQUIRE(pending->size() == 1);
        REQUIRE((*pending)[0].samples.size() == 500);
    }

    SECTION("appending before open is refused") {
        SpoolConfig const config;
        Spool spool{config};
        const auto status = spool.append(batchOf(1, 1));
        REQUIRE_FALSE(status);
        REQUIRE(status.code() == StatusCode::BadInvalidState);
    }
}
