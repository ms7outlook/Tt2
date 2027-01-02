#include "otgate/wire/codec_values.hpp"

#include <bit>
#include <cstring>
#include <string>

#include "otgate/wire/frame.hpp"

namespace otgate::wire {
namespace {

/// A varint never exceeds ten bytes for a 64-bit value. Bounded explicitly so a
/// buffer of 0xFF bytes cannot spin the decoder.
constexpr std::size_t kMaxVarIntBytes = 10;

/// Per-sample value encoding. These numbers are on the wire, so they are
/// explicit and never reordered - only appended to.
enum class ValueTag : std::uint8_t {
    Null = 0,
    False = 1,        ///< Boolean false, with no payload at all
    True = 2,         ///< Boolean true, likewise - booleans are most of a PLC
    Double = 5,       ///< 8 raw bytes; a double does not varint usefully
    Float = 6,        ///< 4 raw bytes
    String = 7,       ///< varint length + bytes
    Table = 8,        ///< varint length + JSON text
    DateTime = 9,     ///< zigzag varint nanoseconds
    ByteString = 10,  ///< varint length + bytes
    Array = 11,       ///< declared element type + varint count + elements

    // One tag per integer width rather than a single Signed/Unsigned pair.
    //
    // The declared width HAS to travel: a Variant that goes out as an SByte and
    // comes back as an Int64 has lost the type the northbound OPC UA address
    // space declares for that node, and a UA client that read Int64 from a node
    // typed SByte gets a type mismatch it cannot explain. Spending a distinct
    // tag value instead of an extra byte per sample keeps the hot path the same
    // size, since the tag byte is there either way.
    SByte = 12,   ///< zigzag varint
    Int16 = 13,   ///< zigzag varint
    Int32 = 14,   ///< zigzag varint
    Int64 = 15,   ///< zigzag varint
    Byte = 16,    ///< varint
    UInt16 = 17,  ///< varint
    UInt32 = 18,  ///< varint
    UInt64 = 19,  ///< varint
};

void putRaw(std::vector<std::byte>& out, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::byte*>(data);
    out.insert(out.end(), bytes, bytes + size);
}

[[nodiscard]] Status needBytes(std::span<const std::byte> in, std::size_t offset,
                               std::size_t count, std::string_view what) {
    if (offset + count > in.size() || offset + count < offset) {
        return Status{StatusCode::BadDecodingError,
                      "truncated value batch: need " + std::to_string(count) +
                          " bytes for " + std::string{what} + " at offset " +
                          std::to_string(offset) + " of " + std::to_string(in.size())};
    }
    return Status::ok();
}

// --- value column ----------------------------------------------------------

[[nodiscard]] ValueTag scalarTagFor(DataType type, bool boolValue) noexcept {
    switch (type) {
        case DataType::Boolean: return boolValue ? ValueTag::True : ValueTag::False;
        case DataType::SByte: return ValueTag::SByte;
        case DataType::Int16: return ValueTag::Int16;
        case DataType::Int32: return ValueTag::Int32;
        case DataType::Int64: return ValueTag::Int64;
        case DataType::Byte: return ValueTag::Byte;
        case DataType::UInt16: return ValueTag::UInt16;
        case DataType::UInt32: return ValueTag::UInt32;
        case DataType::UInt64: return ValueTag::UInt64;
        case DataType::Float: return ValueTag::Float;
        case DataType::Double: return ValueTag::Double;
        case DataType::String: return ValueTag::String;
        case DataType::Table: return ValueTag::Table;
        case DataType::DateTime: return ValueTag::DateTime;
        case DataType::ByteString: return ValueTag::ByteString;
        case DataType::Null: break;
    }
    return ValueTag::Null;
}

void encodeScalar(std::vector<std::byte>& out, const Variant& value);

void encodeValue(std::vector<std::byte>& out, const Variant& value) {
    if (value.isArray()) {
        out.push_back(static_cast<std::byte>(ValueTag::Array));
        // The declared element type travels once for the whole array, not per
        // element: that is the point of an array.
        out.push_back(static_cast<std::byte>(value.type()));
        putVarUInt(out, value.size());

        // Elements are written through the scalar path so an array of doubles
        // and a double are byte-identical in their payloads - one encoding
        // rule, which is what keeps the two decode paths from drifting.
        std::visit(
            [&out, &value](const auto& held) {
                using T = std::decay_t<decltype(held)>;
                if constexpr (std::is_same_v<T, std::vector<bool>>) {
                    for (const bool element : held) {
                        out.push_back(static_cast<std::byte>(element ? ValueTag::True
                                                                     : ValueTag::False));
                    }
                } else if constexpr (std::is_same_v<T, std::vector<std::int64_t>>) {
                    for (const std::int64_t element : held) {
                        putVarInt(out, element);
                    }
                } else if constexpr (std::is_same_v<T, std::vector<std::uint64_t>>) {
                    for (const std::uint64_t element : held) {
                        putVarUInt(out, element);
                    }
                } else if constexpr (std::is_same_v<T, std::vector<double>>) {
                    for (const double element : held) {
                        if (value.type() == DataType::Float) {
                            const auto narrowed = static_cast<float>(element);
                            putRaw(out, &narrowed, sizeof(narrowed));
                        } else {
                            putRaw(out, &element, sizeof(element));
                        }
                    }
                } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                    for (const auto& element : held) {
                        putVarUInt(out, element.size());
                        putRaw(out, element.data(), element.size());
                    }
                } else if constexpr (std::is_same_v<T, std::vector<Timestamp>>) {
                    for (const auto& element : held) {
                        putVarInt(out, element.nanoseconds());
                    }
                }
            },
            value.storage());
        return;
    }
    encodeScalar(out, value);
}

void encodeScalar(std::vector<std::byte>& out, const Variant& value) {
    const bool asBool = value.asBool().value_or(false);
    const ValueTag tag = scalarTagFor(value.type(), asBool);
    out.push_back(static_cast<std::byte>(tag));

    switch (tag) {
        case ValueTag::Null:
        case ValueTag::False:
        case ValueTag::True:
            // The tag is the whole value. A boolean costs one byte on the wire,
            // which matters because most of a PLC's tags are booleans.
            break;
        case ValueTag::SByte:
        case ValueTag::Int16:
        case ValueTag::Int32:
        case ValueTag::Int64: putVarInt(out, value.asInt64().value_or(0)); break;
        case ValueTag::Byte:
        case ValueTag::UInt16:
        case ValueTag::UInt32:
        case ValueTag::UInt64: putVarUInt(out, value.asUInt64().value_or(0)); break;
        case ValueTag::Double: {
            const double held = value.asDouble().value_or(0.0);
            putRaw(out, &held, sizeof(held));
            break;
        }
        case ValueTag::Float: {
            const auto held = static_cast<float>(value.asDouble().value_or(0.0));
            putRaw(out, &held, sizeof(held));
            break;
        }
        case ValueTag::String:
        case ValueTag::Table: {
            const auto text = value.asString().value_or(std::string{});
            putVarUInt(out, text.size());
            putRaw(out, text.data(), text.size());
            break;
        }
        case ValueTag::DateTime:
            putVarInt(out, value.asDateTime().value_or(Timestamp::none()).nanoseconds());
            break;
        case ValueTag::ByteString: {
            const ByteString* bytes = value.asByteString();
            const std::size_t size = bytes != nullptr ? bytes->size() : 0;
            putVarUInt(out, size);
            if (bytes != nullptr && size > 0) {
                putRaw(out, bytes->data(), size);
            }
            break;
        }
        case ValueTag::Array:
            // Unreachable: encodeValue dispatches arrays before calling here.
            break;
    }
}

[[nodiscard]] Result<Variant> decodeValue(std::span<const std::byte> in,
                                          std::size_t& offset);

/// Read a length-prefixed byte run, checking the length against what is left
/// BEFORE reserving anything for it.
[[nodiscard]] Result<std::string> decodeText(std::span<const std::byte> in,
                                             std::size_t& offset) {
    const auto size = getVarUInt(in, offset);
    if (!size) {
        return size.status();
    }
    if (const auto ok = needBytes(in, offset, *size, "string payload"); !ok) {
        return ok;
    }
    std::string text(*size, '\0');
    if (*size > 0) {
        std::memcpy(text.data(), in.data() + offset, *size);
    }
    offset += *size;
    return text;
}

[[nodiscard]] Result<Variant> decodeArray(std::span<const std::byte> in,
                                          std::size_t& offset) {
    if (const auto ok = needBytes(in, offset, 1, "array element type"); !ok) {
        return ok;
    }
    const auto elementType = static_cast<DataType>(static_cast<std::uint8_t>(in[offset]));
    ++offset;

    const auto count = getVarUInt(in, offset);
    if (!count) {
        return count.status();
    }
    // A count larger than the bytes that remain cannot be real, and reserving
    // for it is exactly the allocation a crafted body is trying to provoke. One
    // byte per element is the floor for every element encoding here.
    if (*count > in.size() - offset) {
        return Status{StatusCode::BadDecodingError,
                      "value batch declares an array of " + std::to_string(*count) +
                          " elements with only " + std::to_string(in.size() - offset) +
                          " bytes left"};
    }
    const auto n = static_cast<std::size_t>(*count);

    switch (elementType) {
        case DataType::Boolean: {
            std::vector<bool> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                if (const auto ok = needBytes(in, offset, 1, "array element"); !ok) {
                    return ok;
                }
                values.push_back(static_cast<ValueTag>(static_cast<std::uint8_t>(
                                     in[offset])) == ValueTag::True);
                ++offset;
            }
            return Variant::fromBoolArray(std::move(values));
        }
        case DataType::SByte:
        case DataType::Int16:
        case DataType::Int32:
        case DataType::Int64: {
            std::vector<std::int64_t> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const auto element = getVarInt(in, offset);
                if (!element) {
                    return element.status();
                }
                values.push_back(*element);
            }
            return Variant::fromInt64Array(std::move(values), elementType);
        }
        case DataType::Byte:
        case DataType::UInt16:
        case DataType::UInt32:
        case DataType::UInt64: {
            std::vector<std::uint64_t> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const auto element = getVarUInt(in, offset);
                if (!element) {
                    return element.status();
                }
                values.push_back(*element);
            }
            return Variant::fromUInt64Array(std::move(values), elementType);
        }
        case DataType::Float:
        case DataType::Double: {
            const std::size_t width =
                elementType == DataType::Float ? sizeof(float) : sizeof(double);
            std::vector<double> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                if (const auto ok = needBytes(in, offset, width, "array element"); !ok) {
                    return ok;
                }
                if (elementType == DataType::Float) {
                    float element = 0;
                    std::memcpy(&element, in.data() + offset, sizeof(element));
                    values.push_back(static_cast<double>(element));
                } else {
                    double element = 0;
                    std::memcpy(&element, in.data() + offset, sizeof(element));
                    values.push_back(element);
                }
                offset += width;
            }
            return Variant::fromDoubleArray(std::move(values), elementType);
        }
        case DataType::String:
        case DataType::Table: {
            std::vector<std::string> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                auto element = decodeText(in, offset);
                if (!element) {
                    return element.status();
                }
                values.push_back(std::move(*element));
            }
            return Variant::fromStringArray(std::move(values));
        }
        case DataType::DateTime: {
            std::vector<Timestamp> values;
            values.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const auto element = getVarInt(in, offset);
                if (!element) {
                    return element.status();
                }
                values.emplace_back(std::chrono::nanoseconds{*element});
            }
            return Variant::fromDateTimeArray(std::move(values));
        }
        case DataType::ByteString:
        case DataType::Null: break;
    }
    return Status{StatusCode::BadDecodingError,
                  "value batch declares an array of an unsupported element type " +
                      std::to_string(static_cast<unsigned>(elementType))};
}

Result<Variant> decodeValue(std::span<const std::byte> in, std::size_t& offset) {
    if (const auto ok = needBytes(in, offset, 1, "value tag"); !ok) {
        return ok;
    }
    const auto tag = static_cast<ValueTag>(static_cast<std::uint8_t>(in[offset]));
    ++offset;

    switch (tag) {
        case ValueTag::Null: return Variant{};
        case ValueTag::False: return Variant::fromBool(false);
        case ValueTag::True: return Variant::fromBool(true);
        case ValueTag::SByte:
        case ValueTag::Int16:
        case ValueTag::Int32:
        case ValueTag::Int64: {
            const auto value = getVarInt(in, offset);
            if (!value) {
                return value.status();
            }
            // Narrowed back to the declared width, so the Variant that comes
            // out carries the type the sender declared rather than the widest
            // one that happens to hold the number.
            switch (tag) {
                case ValueTag::SByte:
                    return Variant::fromSByte(static_cast<std::int8_t>(*value));
                case ValueTag::Int16:
                    return Variant::fromInt16(static_cast<std::int16_t>(*value));
                case ValueTag::Int32:
                    return Variant::fromInt32(static_cast<std::int32_t>(*value));
                default: return Variant::fromInt64(*value);
            }
        }
        case ValueTag::Byte:
        case ValueTag::UInt16:
        case ValueTag::UInt32:
        case ValueTag::UInt64: {
            const auto value = getVarUInt(in, offset);
            if (!value) {
                return value.status();
            }
            switch (tag) {
                case ValueTag::Byte:
                    return Variant::fromByte(static_cast<std::uint8_t>(*value));
                case ValueTag::UInt16:
                    return Variant::fromUInt16(static_cast<std::uint16_t>(*value));
                case ValueTag::UInt32:
                    return Variant::fromUInt32(static_cast<std::uint32_t>(*value));
                default: return Variant::fromUInt64(*value);
            }
        }
        case ValueTag::Double: {
            if (const auto ok = needBytes(in, offset, sizeof(double), "double"); !ok) {
                return ok;
            }
            double value = 0;
            std::memcpy(&value, in.data() + offset, sizeof(value));
            offset += sizeof(value);
            return Variant::fromDouble(value);
        }
        case ValueTag::Float: {
            if (const auto ok = needBytes(in, offset, sizeof(float), "float"); !ok) {
                return ok;
            }
            float value = 0;
            std::memcpy(&value, in.data() + offset, sizeof(value));
            offset += sizeof(value);
            return Variant::fromFloat(value);
        }
        case ValueTag::String: {
            auto text = decodeText(in, offset);
            if (!text) {
                return text.status();
            }
            return Variant::fromString(std::move(*text));
        }
        case ValueTag::Table: {
            auto text = decodeText(in, offset);
            if (!text) {
                return text.status();
            }
            return Variant::fromTable(std::move(*text));
        }
        case ValueTag::DateTime: {
            const auto nanos = getVarInt(in, offset);
            if (!nanos) {
                return nanos.status();
            }
            return Variant::fromDateTime(Timestamp{std::chrono::nanoseconds{*nanos}});
        }
        case ValueTag::ByteString: {
            auto text = decodeText(in, offset);
            if (!text) {
                return text.status();
            }
            ByteString bytes;
            bytes.reserve(text->size());
            for (const char c : *text) {
                bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
            }
            return Variant::fromByteString(std::move(bytes));
        }
        case ValueTag::Array: return decodeArray(in, offset);
    }

    return Status{StatusCode::BadDecodingError,
                  "value batch has an unknown value tag " +
                      std::to_string(static_cast<unsigned>(tag))};
}

}  // namespace

// ---------------------------------------------------------------------------
// Varints
// ---------------------------------------------------------------------------

void putVarUInt(std::vector<std::byte>& out, std::uint64_t value) {
    while (value >= 0x80U) {
        out.push_back(static_cast<std::byte>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.push_back(static_cast<std::byte>(value));
}

void putVarInt(std::vector<std::byte>& out, std::int64_t value) {
    // Zigzag: small negatives become small positives, so a delta column that
    // steps backwards (an out-of-order sample, a renumbered id) still costs one
    // byte instead of ten.
    const auto zigzag = static_cast<std::uint64_t>((value << 1U) ^ (value >> 63U));
    putVarUInt(out, zigzag);
}

Result<std::uint64_t> getVarUInt(std::span<const std::byte> in, std::size_t& offset) {
    std::uint64_t value = 0;
    unsigned shift = 0;
    for (std::size_t read = 0; read < kMaxVarIntBytes; ++read) {
        if (offset >= in.size()) {
            return Status{StatusCode::BadDecodingError,
                          "truncated varint at offset " + std::to_string(offset)};
        }
        const auto byte = static_cast<std::uint8_t>(in[offset]);
        ++offset;
        value |= static_cast<std::uint64_t>(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0U) {
            return value;
        }
        shift += 7;
    }
    // Bounded, so a run of 0xFF cannot spin here forever or shift past 64.
    return Status{StatusCode::BadDecodingError,
                  "varint longer than " + std::to_string(kMaxVarIntBytes) + " bytes"};
}

Result<std::int64_t> getVarInt(std::span<const std::byte> in, std::size_t& offset) {
    const auto zigzag = getVarUInt(in, offset);
    if (!zigzag) {
        return zigzag.status();
    }
    return static_cast<std::int64_t>((*zigzag >> 1U)) ^
           -static_cast<std::int64_t>(*zigzag & 1U);
}

// ---------------------------------------------------------------------------
// ValueBatch
// ---------------------------------------------------------------------------
//
// Body layout:
//
//   u8      layout version
//   varint  sequence
//   varint  datasource id
//   varint  sample count
//   -- id column:          varint count, then zigzag deltas from the previous id
//   -- source time column:  varint base, then zigzag deltas
//   -- server time column:  u8 mode, then per mode (see below)
//   -- quality column:     run-length pairs: varint run, u32 code
//   -- value column:       one tagged value per sample
//
// The columns are in that order because it is the order a reader needs them:
// ids and timestamps size everything else, and the value column - the only one
// whose per-sample length is not fixed - comes last, so a truncated frame fails
// in the value column rather than halfway through a count.

namespace {

/// How the server-time column is stored. Almost always Absent or SameAsSource
/// in practice, and both cost one byte for the entire batch.
enum class ServerTimeMode : std::uint8_t {
    Absent = 0,        ///< no server timestamps at all
    SameAsSource = 1,  ///< identical to the source column
    Explicit = 2,      ///< its own delta column
};

}  // namespace

Result<std::vector<std::byte>> encodeValueBatch(const ValueBatchMessage& batch) {
    std::vector<std::byte> out;
    // One varint id + one varint time + one quality + one value byte is about
    // six bytes a sample; reserving for that avoids a dozen reallocations on a
    // 50,000-sample batch without over-committing.
    out.reserve(16 + batch.samples.size() * 6);

    out.push_back(static_cast<std::byte>(kValueBatchLayoutVersion));
    putVarUInt(out, batch.sequence);
    putVarUInt(out, batch.datasourceId.value());
    putVarUInt(out, batch.samples.size());

    // --- id column
    {
        std::uint64_t previous = 0;
        for (const auto& sample : batch.samples) {
            putVarInt(out, static_cast<std::int64_t>(sample.objectId.value()) -
                               static_cast<std::int64_t>(previous));
            previous = sample.objectId.value();
        }
    }

    // --- source time column
    {
        std::int64_t previous = 0;
        for (const auto& sample : batch.samples) {
            const std::int64_t nanos = sample.value.sourceTime.nanoseconds();
            putVarInt(out, nanos - previous);
            previous = nanos;
        }
    }

    // --- server time column
    {
        bool anyPresent = false;
        bool allMatchSource = true;
        for (const auto& sample : batch.samples) {
            if (sample.value.serverTime.hasValue()) {
                anyPresent = true;
            }
            if (sample.value.serverTime.nanoseconds() !=
                sample.value.sourceTime.nanoseconds()) {
                allMatchSource = false;
            }
        }

        // Three-way, so an if-chain rather than nested conditionals: this
        // decides how a whole column is encoded, and a reader has to be able to
        // see at a glance which case produced it.
        ServerTimeMode mode = ServerTimeMode::Explicit;
        if (!anyPresent) {
            mode = ServerTimeMode::Absent;
        } else if (allMatchSource) {
            mode = ServerTimeMode::SameAsSource;
        }
        out.push_back(static_cast<std::byte>(mode));
        if (mode == ServerTimeMode::Explicit) {
            std::int64_t previous = 0;
            for (const auto& sample : batch.samples) {
                const std::int64_t nanos = sample.value.serverTime.nanoseconds();
                putVarInt(out, nanos - previous);
                previous = nanos;
            }
        }
    }

    // --- quality column, run-length encoded
    //
    // A healthy batch is one run. This is the column where the columnar layout
    // pays for itself most visibly: 50,000 Good qualities become three bytes.
    {
        std::size_t index = 0;
        std::vector<std::pair<std::uint64_t, std::uint32_t>> runs;
        while (index < batch.samples.size()) {
            const auto code =
                static_cast<std::uint32_t>(batch.samples[index].value.quality);
            std::uint64_t run = 0;
            while (index < batch.samples.size() &&
                   static_cast<std::uint32_t>(batch.samples[index].value.quality) ==
                       code) {
                ++run;
                ++index;
            }
            runs.emplace_back(run, code);
        }
        putVarUInt(out, runs.size());
        for (const auto& [run, code] : runs) {
            putVarUInt(out, run);
            putVarUInt(out, code);
        }
    }

    // --- value column
    for (const auto& sample : batch.samples) {
        encodeValue(out, sample.value.value);
    }

    if (out.size() > kMaxBodySize) {
        // The caller's cue to split the batch. Returning a Status rather than
        // truncating matters: a silently truncated batch is lost data that
        // nothing downstream can detect.
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "value batch of " + std::to_string(batch.samples.size()) +
                          " samples encodes to " + std::to_string(out.size()) +
                          " bytes, over the frame limit; split it"};
    }
    return out;
}

Result<ValueBatchMessage> decodeValueBatch(std::span<const std::byte> body) {
    std::size_t offset = 0;
    if (const auto ok = needBytes(body, offset, 1, "layout version"); !ok) {
        return ok;
    }
    const auto layout = static_cast<std::uint8_t>(body[offset]);
    ++offset;
    if (layout != kValueBatchLayoutVersion) {
        return Status{StatusCode::BadNotSupported,
                      "value batch layout version " + std::to_string(layout) +
                          ", this build reads " +
                          std::to_string(kValueBatchLayoutVersion)};
    }

    ValueBatchMessage batch;

    const auto sequence = getVarUInt(body, offset);
    if (!sequence) {
        return sequence.status();
    }
    batch.sequence = *sequence;

    const auto datasourceId = getVarUInt(body, offset);
    if (!datasourceId) {
        return datasourceId.status();
    }
    batch.datasourceId = ObjectId{*datasourceId};

    const auto count = getVarUInt(body, offset);
    if (!count) {
        return count.status();
    }
    // The floor for one sample is one byte of id delta, one of time delta and
    // one value tag, so a count of more than a third of what remains cannot be
    // honest - and reserving for it is the allocation a crafted body wants.
    if (*count > (body.size() - offset) / 3 + 1) {
        return Status{StatusCode::BadDecodingError,
                      "value batch declares " + std::to_string(*count) +
                          " samples but only " + std::to_string(body.size() - offset) +
                          " bytes remain"};
    }
    const auto n = static_cast<std::size_t>(*count);
    batch.samples.resize(n);

    // --- id column
    {
        std::int64_t previous = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto delta = getVarInt(body, offset);
            if (!delta) {
                return delta.status();
            }
            previous += *delta;
            if (previous < 0) {
                return Status{StatusCode::BadDecodingError,
                              "value batch decodes to a negative object id"};
            }
            batch.samples[i].objectId = ObjectId{static_cast<std::uint64_t>(previous)};
        }
    }

    // --- source time column
    {
        std::int64_t previous = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const auto delta = getVarInt(body, offset);
            if (!delta) {
                return delta.status();
            }
            previous += *delta;
            batch.samples[i].value.sourceTime =
                Timestamp{std::chrono::nanoseconds{previous}};
        }
    }

    // --- server time column
    {
        if (const auto ok = needBytes(body, offset, 1, "server time mode"); !ok) {
            return ok;
        }
        const auto mode =
            static_cast<ServerTimeMode>(static_cast<std::uint8_t>(body[offset]));
        ++offset;
        switch (mode) {
            case ServerTimeMode::Absent:
                for (auto& sample : batch.samples) {
                    sample.value.serverTime = Timestamp::none();
                }
                break;
            case ServerTimeMode::SameAsSource:
                for (auto& sample : batch.samples) {
                    sample.value.serverTime = sample.value.sourceTime;
                }
                break;
            case ServerTimeMode::Explicit: {
                std::int64_t previous = 0;
                for (std::size_t i = 0; i < n; ++i) {
                    const auto delta = getVarInt(body, offset);
                    if (!delta) {
                        return delta.status();
                    }
                    previous += *delta;
                    batch.samples[i].value.serverTime =
                        Timestamp{std::chrono::nanoseconds{previous}};
                }
                break;
            }
            default:
                return Status{StatusCode::BadDecodingError,
                              "value batch has an unknown server time mode " +
                                  std::to_string(static_cast<unsigned>(mode))};
        }
    }

    // --- quality column
    {
        const auto runCount = getVarUInt(body, offset);
        if (!runCount) {
            return runCount.status();
        }
        // Two varints per run, so a run count beyond half of what remains is a
        // lie.
        if (*runCount > body.size() - offset + 1) {
            return Status{StatusCode::BadDecodingError,
                          "value batch declares " + std::to_string(*runCount) +
                              " quality runs with " +
                              std::to_string(body.size() - offset) + " bytes left"};
        }

        std::size_t filled = 0;
        for (std::uint64_t r = 0; r < *runCount; ++r) {
            const auto run = getVarUInt(body, offset);
            if (!run) {
                return run.status();
            }
            const auto code = getVarUInt(body, offset);
            if (!code) {
                return code.status();
            }
            if (*run > n - filled) {
                return Status{StatusCode::BadDecodingError,
                              "value batch quality runs cover more samples than it has"};
            }
            for (std::uint64_t i = 0; i < *run; ++i) {
                batch.samples[filled + i].value.quality =
                    static_cast<StatusCode>(static_cast<std::uint32_t>(*code));
            }
            filled += static_cast<std::size_t>(*run);
        }
        // Every sample must have a quality. A short quality column would leave
        // samples at whatever the default is, which is Good - i.e. a corrupt
        // frame would archive bad readings as good ones.
        if (filled != n) {
            return Status{StatusCode::BadDecodingError,
                          "value batch quality runs cover " + std::to_string(filled) +
                              " of " + std::to_string(n) + " samples"};
        }
    }

    // --- value column
    for (std::size_t i = 0; i < n; ++i) {
        auto value = decodeValue(body, offset);
        if (!value) {
            return value.status();
        }
        batch.samples[i].value.value = std::move(*value);
    }

    // Trailing bytes mean the sender and this reader disagree about the layout.
    // Ignoring them is how a version skew goes unnoticed until it corrupts
    // something.
    if (offset != body.size()) {
        return Status{StatusCode::BadDecodingError,
                      "value batch has " + std::to_string(body.size() - offset) +
                          " trailing bytes after " + std::to_string(n) + " samples"};
    }

    return batch;
}

}  // namespace otgate::wire
