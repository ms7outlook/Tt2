#include "otgate/wire/compression.hpp"

#include <algorithm>
#include <cstring>
#include <string>

#if OTGATE_WIRE_HAVE_ZSTD
#include <zstd.h>
#endif

#if OTGATE_WIRE_HAVE_ZLIB
#include <zlib.h>
#endif

namespace otgate::wire {
namespace {

/// Compression level. 3 is zstd's default and the knee of its curve: level 1 is
/// barely faster and noticeably worse, and everything above 6 costs CPU on a
/// Connector that may be an industrial PC with four slow cores, for single
/// digit percentage gains on data that is already columnar.
constexpr int kZstdLevel = 3;

/// zlib level 6 for the same reason: 9 roughly doubles the CPU for ~1%.
constexpr int kDeflateLevel = 6;

}  // namespace

bool codecAvailable(BodyCodec codec) noexcept {
    // The two compressed branches read identically when a build has both
    // libraries, because both macros are then 1 - which clang-tidy reports as
    // duplicated branches. They are not: on a Connector built without zstd they
    // differ, and that is the configuration the negotiation exists for.
    // NOLINTBEGIN(bugprone-branch-clone)
    switch (codec) {
        case BodyCodec::None: return true;
        case BodyCodec::Deflate: return OTGATE_WIRE_HAVE_ZLIB != 0;
        case BodyCodec::Zstd: return OTGATE_WIRE_HAVE_ZSTD != 0;
    }
    // NOLINTEND(bugprone-branch-clone)
    return false;
}

std::vector<BodyCodec> supportedCodecs() {
    // Preference order: zstd compresses the columnar layout better and faster
    // than deflate at every level that matters, so it leads where present.
    std::vector<BodyCodec> codecs;
    if (codecAvailable(BodyCodec::Zstd)) {
        codecs.push_back(BodyCodec::Zstd);
    }
    if (codecAvailable(BodyCodec::Deflate)) {
        codecs.push_back(BodyCodec::Deflate);
    }
    codecs.push_back(BodyCodec::None);
    return codecs;
}

BodyCodec negotiateCodec(std::span<const BodyCodec> peerSupported) {
    for (const BodyCodec mine : supportedCodecs()) {
        if (std::ranges::find(peerSupported, mine) != peerSupported.end()) {
            return mine;
        }
    }
    // None is in everyone's list, so this is only reached if a peer sent an
    // empty or entirely unknown list - in which case uncompressed is still a
    // working link, which beats refusing the connection.
    return BodyCodec::None;
}

Result<std::vector<std::byte>> compress(BodyCodec codec,
                                        std::span<const std::byte> plain) {
    if (plain.size() > kMaxBodySize) {
        return Status{
            StatusCode::BadEncodingLimitsExceeded,
            "body of " + std::to_string(plain.size()) + " bytes exceeds the frame limit"};
    }

    switch (codec) {
        case BodyCodec::None: return std::vector<std::byte>{plain.begin(), plain.end()};

        case BodyCodec::Zstd: {
#if OTGATE_WIRE_HAVE_ZSTD
            const std::size_t bound = ZSTD_compressBound(plain.size());
            std::vector<std::byte> packed(bound);
            const std::size_t written = ZSTD_compress(
                packed.data(), packed.size(), plain.data(), plain.size(), kZstdLevel);
            if (ZSTD_isError(written) != 0U) {
                return Status{StatusCode::BadEncodingError,
                              std::string{"zstd: "} + ZSTD_getErrorName(written)};
            }
            packed.resize(written);
            return packed;
#else
            break;
#endif
        }

        case BodyCodec::Deflate: {
#if OTGATE_WIRE_HAVE_ZLIB
            uLongf bound = compressBound(plain.size());
            std::vector<std::byte> packed(bound);
            const int rc = compress2(reinterpret_cast<Bytef*>(packed.data()), &bound,
                                     reinterpret_cast<const Bytef*>(plain.data()),
                                     plain.size(), kDeflateLevel);
            if (rc != Z_OK) {
                return Status{StatusCode::BadEncodingError,
                              "deflate failed with zlib code " + std::to_string(rc)};
            }
            packed.resize(bound);
            return packed;
#else
            break;
#endif
        }
    }

    return Status{StatusCode::BadNotSupported, std::string{"codec "} +
                                                   std::string{bodyCodecName(codec)} +
                                                   " is not available in this build"};
}

Result<std::vector<std::byte>> decompress(BodyCodec codec,
                                          std::span<const std::byte> packed,
                                          std::uint32_t plainLength) {
    // Checked before any allocation: this is the decompression-bomb guard, and
    // it has to run even for None so a header cannot lie about a trivial frame.
    if (plainLength > kMaxBodySize) {
        return Status{StatusCode::BadEncodingLimitsExceeded,
                      "frame claims to decompress to " + std::to_string(plainLength) +
                          " bytes, over the limit"};
    }

    switch (codec) {
        case BodyCodec::None:
            if (packed.size() != plainLength) {
                return Status{StatusCode::BadDecodingError,
                              "uncompressed frame length " +
                                  std::to_string(packed.size()) + " != declared " +
                                  std::to_string(plainLength)};
            }
            return std::vector<std::byte>{packed.begin(), packed.end()};

        case BodyCodec::Zstd: {
#if OTGATE_WIRE_HAVE_ZSTD
            std::vector<std::byte> plain(plainLength);
            const std::size_t written =
                ZSTD_decompress(plain.data(), plain.size(), packed.data(), packed.size());
            if (ZSTD_isError(written) != 0U) {
                return Status{StatusCode::BadDecodingError,
                              std::string{"zstd: "} + ZSTD_getErrorName(written)};
            }
            // Exactly, not at most: a short result means the sender and this
            // reader disagree about the frame, and guessing which is right is
            // how a silently truncated value batch gets archived.
            if (written != plainLength) {
                return Status{StatusCode::BadDecodingError,
                              "zstd produced " + std::to_string(written) +
                                  " bytes, expected " + std::to_string(plainLength)};
            }
            return plain;
#else
            break;
#endif
        }

        case BodyCodec::Deflate: {
#if OTGATE_WIRE_HAVE_ZLIB
            std::vector<std::byte> plain(plainLength);
            uLongf produced = plainLength;
            const int rc =
                uncompress(reinterpret_cast<Bytef*>(plain.data()), &produced,
                           reinterpret_cast<const Bytef*>(packed.data()), packed.size());
            if (rc != Z_OK) {
                return Status{StatusCode::BadDecodingError,
                              "inflate failed with zlib code " + std::to_string(rc)};
            }
            if (produced != plainLength) {
                return Status{StatusCode::BadDecodingError,
                              "inflate produced " + std::to_string(produced) +
                                  " bytes, expected " + std::to_string(plainLength)};
            }
            return plain;
#else
            break;
#endif
        }
    }

    return Status{StatusCode::BadNotSupported, std::string{"codec "} +
                                                   std::string{bodyCodecName(codec)} +
                                                   " is not available in this build"};
}

}  // namespace otgate::wire
