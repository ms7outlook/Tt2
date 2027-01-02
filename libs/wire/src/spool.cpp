#include "otgate/wire/spool.hpp"

#include <algorithm>
#include <cstdio>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>

#include "otgate/common/log.hpp"
#include "otgate/wire/frame.hpp"

namespace otgate::wire {
namespace {

/// On-disk record: a 16-byte header then the encoded batch.
///
///   offset size field
///        0    4 magic (catches a file that is not a spool segment)
///        4    4 payload length
///        8    4 crc32c of the payload
///       12    4 reserved, zero
///
/// Length AND checksum, not one or the other: a length alone catches a torn
/// write only when the tear happens to leave a short file, and a checksum alone
/// cannot be reached without first trusting a length.
constexpr std::uint32_t kRecordMagic = 0x4C505353U;  // "SSPL"
constexpr std::size_t kRecordHeaderSize = 16;

constexpr std::string_view kSegmentPrefix = "spool-";
constexpr std::string_view kSegmentSuffix = ".log";
constexpr std::string_view kWatermarkFile = "ack";

void put32le(std::array<std::byte, kRecordHeaderSize>& out, std::size_t at,
             std::uint32_t value) noexcept {
    out[at] = static_cast<std::byte>(value & 0xFFU);
    out[at + 1] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    out[at + 2] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    out[at + 3] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

[[nodiscard]] std::uint32_t get32le(std::span<const std::byte> in,
                                    std::size_t at) noexcept {
    return static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[at])) |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[at + 1])) << 8U |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[at + 2])) << 16U |
           static_cast<std::uint32_t>(static_cast<std::uint8_t>(in[at + 3])) << 24U;
}

[[nodiscard]] std::filesystem::path segmentPath(const std::filesystem::path& directory,
                                                std::uint64_t index) {
    // Zero-padded so `ls` sorts the same way the spool reads them. A spool that
    // replays segments in lexicographic order while numbering them in decimal
    // would replay segment 10 before segment 2.
    std::string name{kSegmentPrefix};
    const std::string digits = std::to_string(index);
    name.append(20 - std::min<std::size_t>(20, digits.size()), '0');
    name += digits;
    name += kSegmentSuffix;
    return directory / name;
}

[[nodiscard]] std::optional<std::uint64_t> segmentIndexOf(
    const std::filesystem::path& path) {
    const std::string name = path.filename().string();
    if (!name.starts_with(kSegmentPrefix) || !name.ends_with(kSegmentSuffix)) {
        return std::nullopt;
    }
    const std::string digits =
        name.substr(kSegmentPrefix.size(),
                    name.size() - kSegmentPrefix.size() - kSegmentSuffix.size());
    if (digits.empty() || !std::ranges::all_of(digits, [](unsigned char c) {
            return std::isdigit(c) != 0;
        })) {
        return std::nullopt;
    }
    return std::stoull(digits);
}

/// One batch held in memory, with what the spool needs to account for it
/// without decoding it again.
struct Entry {
    std::uint64_t sequence{0};
    std::uint64_t samples{0};
    std::vector<std::byte> encoded;
};

}  // namespace

// ---------------------------------------------------------------------------

struct Spool::Impl {
    explicit Impl(SpoolConfig cfg) : config(std::move(cfg)) {}

    SpoolConfig config;
    mutable std::mutex mutex;
    bool opened{false};

    /// Newest batches, still in memory. Oldest at the front.
    std::deque<Entry> memory;
    std::uint64_t memorySamples{0};

    /// Segment indices on disk, oldest first. A segment's records are all older
    /// than anything in `memory`.
    std::deque<std::uint64_t> segments;
    std::uint64_t nextSegmentIndex{0};
    std::uint64_t diskBytes{0};
    std::uint64_t diskBatches{0};

    std::uint64_t ackedSequence{0};
    std::uint64_t highestSequence{0};
    std::uint64_t refusedAppends{0};
    std::uint64_t refusedSamples{0};
    std::uint64_t recoveredTruncations{0};

    [[nodiscard]] bool diskEnabled() const { return !config.directory.empty(); }

    [[nodiscard]] static std::shared_ptr<spdlog::logger> log() {
        return ::otgate::log::get("wire.spool");
    }

    // --- disk ------------------------------------------------------------

    /// Append one record to the newest segment, rolling first if it is full.
    [[nodiscard]] Status writeRecord(const Entry& entry) {
        const std::uint64_t recordSize = kRecordHeaderSize + entry.encoded.size();

        if (segments.empty() ||
            std::filesystem::file_size(segmentPath(config.directory, segments.back())) +
                    recordSize >
                config.segmentBytes) {
            segments.push_back(nextSegmentIndex++);
            std::ofstream const create{segmentPath(config.directory, segments.back()),
                                       std::ios::binary | std::ios::trunc};
            if (!create) {
                segments.pop_back();
                --nextSegmentIndex;
                return Status{
                    StatusCode::BadResourceUnavailable,
                    "cannot create spool segment in " + config.directory.string()};
            }
        }

        const auto path = segmentPath(config.directory, segments.back());
        std::ofstream out{path, std::ios::binary | std::ios::app};
        if (!out) {
            return Status{StatusCode::BadResourceUnavailable,
                          "cannot open spool segment " + path.string()};
        }

        std::array<std::byte, kRecordHeaderSize> header{};
        put32le(header, 0, kRecordMagic);
        put32le(header, 4, static_cast<std::uint32_t>(entry.encoded.size()));
        put32le(header, 8, crc32c(entry.encoded));
        put32le(header, 12, 0);

        out.write(reinterpret_cast<const char*>(header.data()),
                  static_cast<std::streamsize>(header.size()));
        out.write(reinterpret_cast<const char*>(entry.encoded.data()),
                  static_cast<std::streamsize>(entry.encoded.size()));
        out.flush();
        if (!out) {
            // A failed write may have left a partial record. That is exactly
            // what the per-record CRC is for, so the file is left as it is and
            // recovery truncates it on the next open - rather than attempting a
            // rollback that could itself fail halfway.
            return Status{StatusCode::BadResourceUnavailable,
                          "write to spool segment " + path.string() + " failed"};
        }

        diskBytes += recordSize;
        ++diskBatches;
        return Status::ok();
    }

    /// Read records from the oldest segments, skipping acknowledged ones.
    [[nodiscard]] Result<std::vector<ValueBatchMessage>> readFromDisk(
        std::size_t maxBatches) {
        std::vector<ValueBatchMessage> batches;
        if (!diskEnabled()) {
            return batches;
        }

        for (const std::uint64_t index : segments) {
            if (batches.size() >= maxBatches) {
                break;
            }
            const auto path = segmentPath(config.directory, index);
            std::ifstream in{path, std::ios::binary};
            if (!in) {
                return Status{StatusCode::BadResourceUnavailable,
                              "cannot read spool segment " + path.string()};
            }
            while (batches.size() < maxBatches) {
                std::array<std::byte, kRecordHeaderSize> header{};
                in.read(reinterpret_cast<char*>(header.data()),
                        static_cast<std::streamsize>(header.size()));
                if (in.gcount() != static_cast<std::streamsize>(kRecordHeaderSize)) {
                    break;  // end of this segment
                }
                if (get32le(header, 0) != kRecordMagic) {
                    return Status{StatusCode::BadDecodingError,
                                  "spool segment " + path.string() +
                                      " has a corrupt record header"};
                }
                const std::uint32_t length = get32le(header, 4);
                if (length > kMaxBodySize) {
                    return Status{
                        StatusCode::BadDecodingError,
                        "spool record claims " + std::to_string(length) + " bytes"};
                }
                std::vector<std::byte> payload(length);
                in.read(reinterpret_cast<char*>(payload.data()),
                        static_cast<std::streamsize>(length));
                if (in.gcount() != static_cast<std::streamsize>(length)) {
                    break;  // torn tail; recovery will truncate it
                }
                if (crc32c(payload) != get32le(header, 8)) {
                    return Status{
                        StatusCode::BadDecodingError,
                        "spool record in " + path.string() + " failed its checksum"};
                }

                auto batch = decodeValueBatch(payload);
                if (!batch) {
                    return batch.status();
                }
                // Skip what the Core already has. Reading past it rather than
                // seeking is simplest and costs one pass over a segment that is
                // about to be deleted anyway.
                if (batch->sequence > ackedSequence) {
                    batches.push_back(std::move(*batch));
                }
            }
        }
        return batches;
    }

    /// Scan a segment, returning the offset just past the last good record and
    /// how many records it holds, plus its highest sequence.
    struct ScanResult {
        std::uint64_t goodBytes{0};
        std::uint64_t records{0};
        std::uint64_t highestSequence{0};
        bool truncated{false};
    };

    [[nodiscard]] static Result<ScanResult> scanSegment(
        const std::filesystem::path& path) {
        ScanResult result;
        std::ifstream in{path, std::ios::binary};
        if (!in) {
            return Status{StatusCode::BadResourceUnavailable,
                          "cannot read spool segment " + path.string()};
        }

        for (;;) {
            std::array<std::byte, kRecordHeaderSize> header{};
            in.read(reinterpret_cast<char*>(header.data()),
                    static_cast<std::streamsize>(header.size()));
            if (in.gcount() == 0) {
                break;  // clean end
            }
            if (in.gcount() != static_cast<std::streamsize>(kRecordHeaderSize) ||
                get32le(header, 0) != kRecordMagic) {
                result.truncated = true;
                break;
            }
            const std::uint32_t length = get32le(header, 4);
            if (length > kMaxBodySize) {
                result.truncated = true;
                break;
            }
            std::vector<std::byte> payload(length);
            in.read(reinterpret_cast<char*>(payload.data()),
                    static_cast<std::streamsize>(length));
            if (in.gcount() != static_cast<std::streamsize>(length) ||
                crc32c(payload) != get32le(header, 8)) {
                // The torn tail of an unclean shutdown. Everything before it is
                // intact, which is the entire point of per-record framing.
                result.truncated = true;
                break;
            }

            if (const auto batch = decodeValueBatch(payload); batch) {
                result.highestSequence =
                    std::max(result.highestSequence, batch->sequence);
            } else {
                result.truncated = true;
                break;
            }

            result.goodBytes += kRecordHeaderSize + length;
            ++result.records;
        }
        return result;
    }
};

// ---------------------------------------------------------------------------

Spool::Spool(SpoolConfig config) : impl_(std::make_unique<Impl>(std::move(config))) {}
Spool::~Spool() = default;

Status Spool::open() {
    const std::lock_guard lock{impl_->mutex};
    if (impl_->opened) {
        return Status::ok();
    }
    if (!impl_->diskEnabled()) {
        impl_->opened = true;
        return Status::ok();
    }

    std::error_code ec;
    std::filesystem::create_directories(impl_->config.directory, ec);
    if (ec && !std::filesystem::is_directory(impl_->config.directory)) {
        return Status{StatusCode::BadResourceUnavailable,
                      "cannot create spool directory " +
                          impl_->config.directory.string() + ": " + ec.message()};
    }

    // Watermark first, so recovery knows what is already acknowledged.
    {
        std::ifstream in{impl_->config.directory / kWatermarkFile};
        if (in) {
            std::uint64_t acked = 0;
            if (in >> acked) {
                impl_->ackedSequence = acked;
            }
        }
    }

    std::vector<std::uint64_t> found;
    for (const auto& item :
         std::filesystem::directory_iterator{impl_->config.directory, ec}) {
        if (const auto index = segmentIndexOf(item.path())) {
            found.push_back(*index);
        }
    }
    std::ranges::sort(found);

    auto log = impl_->log();
    for (const std::uint64_t index : found) {
        const auto path = segmentPath(impl_->config.directory, index);
        auto scan = impl_->scanSegment(path);
        if (!scan) {
            return scan.status();
        }

        if (scan->truncated) {
            // Truncate to the last good record. A spool left half-written by a
            // power cut is the expected case on an industrial PC, not an
            // exceptional one - so it is repaired and reported, not refused.
            ++impl_->recoveredTruncations;
            std::filesystem::resize_file(path, scan->goodBytes, ec);
            if (ec) {
                return Status{StatusCode::BadResourceUnavailable,
                              "cannot truncate a torn spool segment " + path.string() +
                                  ": " + ec.message()};
            }
            log->warn(
                "spool: truncated {} to {} bytes after an unclean shutdown; "
                "{} records recovered",
                path.filename().string(), scan->goodBytes, scan->records);
        }

        if (scan->records == 0) {
            std::filesystem::remove(path, ec);
            continue;
        }

        // A segment entirely below the watermark is already in MongoDB.
        if (scan->highestSequence <= impl_->ackedSequence) {
            std::filesystem::remove(path, ec);
            continue;
        }

        impl_->segments.push_back(index);
        impl_->diskBytes += scan->goodBytes;
        impl_->diskBatches += scan->records;
        impl_->highestSequence = std::max(impl_->highestSequence, scan->highestSequence);
        impl_->nextSegmentIndex = std::max(impl_->nextSegmentIndex, index + 1);
    }

    impl_->opened = true;
    if (impl_->diskBatches > 0) {
        log->info(
            "spool: recovered {} batches ({} bytes) from {}, acknowledged "
            "through sequence {}",
            impl_->diskBatches, impl_->diskBytes, impl_->config.directory.string(),
            impl_->ackedSequence);
    }
    return Status::ok();
}

Status Spool::append(const ValueBatchMessage& batch) {
    if (batch.samples.empty()) {
        return Status::ok();
    }

    auto encoded = encodeValueBatch(batch);
    if (!encoded) {
        return encoded.status();
    }

    const std::lock_guard lock{impl_->mutex};
    if (!impl_->opened) {
        return Status{StatusCode::BadInvalidState, "spool is not open"};
    }
    if (batch.sequence <= impl_->ackedSequence) {
        return Status{StatusCode::BadInvalidArgument,
                      "spool: sequence " + std::to_string(batch.sequence) +
                          " is at or below the acknowledged watermark " +
                          std::to_string(impl_->ackedSequence)};
    }

    Entry entry;
    entry.sequence = batch.sequence;
    entry.samples = batch.samples.size();
    entry.encoded = std::move(*encoded);

    // Spill the oldest memory batches to make room. Oldest first, so the fast
    // in-memory path stays warm for the data most likely to be sent next.
    while (impl_->memorySamples + entry.samples > impl_->config.maxMemorySamples &&
           !impl_->memory.empty()) {
        if (!impl_->diskEnabled()) {
            break;  // handled by the refusal below
        }
        const Entry& oldest = impl_->memory.front();
        const std::uint64_t wouldBe =
            impl_->diskBytes + kRecordHeaderSize + oldest.encoded.size();
        if (wouldBe > impl_->config.maxDiskBytes) {
            break;  // handled by the refusal below
        }
        if (const auto written = impl_->writeRecord(oldest); !written) {
            return written;
        }
        impl_->memorySamples -= oldest.samples;
        impl_->memory.pop_front();
    }

    // A single batch larger than the whole memory cap would otherwise be
    // refused forever, however much disk is free - the spill loop above has
    // nothing left to spill. Memory is now empty, so writing it straight to
    // disk keeps the on-disk order correct.
    if (impl_->memory.empty() && entry.samples > impl_->config.maxMemorySamples &&
        impl_->diskEnabled() &&
        impl_->diskBytes + kRecordHeaderSize + entry.encoded.size() <=
            impl_->config.maxDiskBytes) {
        if (const auto written = impl_->writeRecord(entry); !written) {
            return written;
        }
        impl_->highestSequence = std::max(impl_->highestSequence, entry.sequence);
        return Status::ok();
    }

    // Still no room: refuse, all or nothing, and count it.
    //
    // This is the branch that differs from inmation, which purges the oldest
    // records instead. A refusal is backpressure the driver layer can see and
    // an operator can alarm on; a purge is silent data loss discovered when a
    // report over that window comes out wrong.
    const bool memoryFull =
        impl_->memorySamples + entry.samples > impl_->config.maxMemorySamples;
    if (memoryFull) {
        ++impl_->refusedAppends;
        impl_->refusedSamples += entry.samples;
        return Status{StatusCode::BadResourceUnavailable,
                      "spool is full: " + std::to_string(impl_->memorySamples) +
                          " samples in memory and " + std::to_string(impl_->diskBytes) +
                          " bytes on disk; refusing " + std::to_string(entry.samples) +
                          " samples rather than "
                          "discarding older ones"};
    }

    impl_->memorySamples += entry.samples;
    impl_->highestSequence = std::max(impl_->highestSequence, entry.sequence);
    impl_->memory.push_back(std::move(entry));
    return Status::ok();
}

Result<std::vector<ValueBatchMessage>> Spool::peek(std::size_t maxBatches) {
    const std::lock_guard lock{impl_->mutex};
    if (!impl_->opened) {
        return Status{StatusCode::BadInvalidState, "spool is not open"};
    }
    if (maxBatches == 0) {
        return std::vector<ValueBatchMessage>{};
    }

    // Disk first: it holds everything older than memory, and sending newer
    // values before older ones would make the Core's ack watermark meaningless.
    auto batches = impl_->readFromDisk(maxBatches);
    if (!batches) {
        return batches.status();
    }

    for (const auto& entry : impl_->memory) {
        if (batches->size() >= maxBatches) {
            break;
        }
        if (entry.sequence <= impl_->ackedSequence) {
            continue;
        }
        auto decoded = decodeValueBatch(entry.encoded);
        if (!decoded) {
            return decoded.status();
        }
        batches->push_back(std::move(*decoded));
    }
    return batches;
}

Status Spool::acknowledge(std::uint64_t sequence) {
    const std::lock_guard lock{impl_->mutex};
    if (!impl_->opened) {
        return Status{StatusCode::BadInvalidState, "spool is not open"};
    }
    if (sequence <= impl_->ackedSequence) {
        return Status::ok();  // a duplicate or stale ack; harmless
    }
    if (sequence > impl_->highestSequence) {
        // The Core claiming to have more than was ever sent means the two ends
        // disagree about the session. Dropping data on that claim would be
        // unrecoverable, so it is refused.
        return Status{StatusCode::BadInvalidArgument,
                      "spool: acknowledged sequence " + std::to_string(sequence) +
                          " is beyond the highest spooled sequence " +
                          std::to_string(impl_->highestSequence)};
    }

    impl_->ackedSequence = sequence;

    // Drop memory entries at or below the watermark.
    while (!impl_->memory.empty() && impl_->memory.front().sequence <= sequence) {
        impl_->memorySamples -= impl_->memory.front().samples;
        impl_->memory.pop_front();
    }

    // Drop whole segments whose every record is covered, and advance the read
    // offset within the oldest one that is not.
    if (impl_->diskEnabled()) {
        std::error_code ec;
        while (!impl_->segments.empty()) {
            const auto path =
                segmentPath(impl_->config.directory, impl_->segments.front());
            auto scan = impl_->scanSegment(path);
            if (!scan) {
                return scan.status();
            }
            if (scan->highestSequence > sequence) {
                break;
            }
            std::filesystem::remove(path, ec);
            impl_->diskBytes -= std::min(impl_->diskBytes, scan->goodBytes);
            impl_->diskBatches -= std::min(impl_->diskBatches, scan->records);
            impl_->segments.pop_front();
        }
    }

    // Watermark written AFTER the records it covers are gone. The other order
    // would risk a crash in between leaving a watermark that hides records
    // still on disk - a permanent gap. This way the worst case is a replay,
    // which the archive's unique key absorbs.
    if (impl_->diskEnabled()) {
        const auto path = impl_->config.directory / kWatermarkFile;
        std::ofstream out{path, std::ios::trunc};
        if (!out) {
            return Status{StatusCode::BadResourceUnavailable,
                          "cannot write the spool watermark " + path.string()};
        }
        out << impl_->ackedSequence << '\n';
        out.flush();
        if (!out) {
            return Status{StatusCode::BadResourceUnavailable,
                          "writing the spool watermark failed"};
        }
    }

    return Status::ok();
}

Status Spool::flush() {
    const std::lock_guard lock{impl_->mutex};
    if (!impl_->opened || !impl_->diskEnabled()) {
        return Status::ok();
    }

    // Everything still in memory goes to disk, so a planned restart resumes
    // with no loss at all rather than relying on the Core to re-request.
    while (!impl_->memory.empty()) {
        const Entry& oldest = impl_->memory.front();
        if (impl_->diskBytes + kRecordHeaderSize + oldest.encoded.size() >
            impl_->config.maxDiskBytes) {
            return Status{StatusCode::BadResourceUnavailable,
                          "spool: no disk room to flush " +
                              std::to_string(impl_->memory.size()) +
                              " in-memory batches"};
        }
        if (const auto written = impl_->writeRecord(oldest); !written) {
            return written;
        }
        impl_->memorySamples -= oldest.samples;
        impl_->memory.pop_front();
    }
    return Status::ok();
}

SpoolStats Spool::stats() const {
    const std::lock_guard lock{impl_->mutex};
    SpoolStats out;
    out.memoryBatches = impl_->memory.size();
    out.memorySamples = impl_->memorySamples;
    out.diskBatches = impl_->diskBatches;
    out.diskBytes = impl_->diskBytes;
    out.ackedSequence = impl_->ackedSequence;
    out.newestSequence = impl_->highestSequence;
    out.refusedAppends = impl_->refusedAppends;
    out.refusedSamples = impl_->refusedSamples;
    out.recoveredTruncations = impl_->recoveredTruncations;

    if (impl_->diskBatches > 0) {
        out.oldestSequence = impl_->ackedSequence + 1;
    } else if (!impl_->memory.empty()) {
        out.oldestSequence = impl_->memory.front().sequence;
    }
    return out;
}

bool Spool::empty() const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->memory.empty() && impl_->diskBatches == 0;
}

std::uint64_t Spool::nextSequence() const {
    const std::lock_guard lock{impl_->mutex};
    return impl_->highestSequence + 1;
}

}  // namespace otgate::wire
