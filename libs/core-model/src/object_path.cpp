#include "otgate/model/object_path.hpp"

#include <algorithm>
#include <cctype>

#include <fmt/format.h>

namespace otgate {
namespace {

bool isControlChar(char c) {
    const auto byte = static_cast<unsigned char>(c);
    // Reject C0 controls and DEL. Bytes >= 0x80 are left alone: they are UTF-8
    // continuation bytes, and plants in Germany have tags with umlauts in them.
    return byte < 0x20 || byte == 0x7F;
}

bool isAllWhitespace(std::string_view text) {
    return std::ranges::all_of(
        text, [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; });
}

}  // namespace

Status ObjectPath::validateSegment(std::string_view segment) {
    if (segment.empty()) {
        return Status{StatusCode::BadInvalidArgument, "path segment is empty"};
    }
    if (segment.size() > kMaxSegmentLength) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path segment exceeds {} characters: '{}'",
                                  kMaxSegmentLength, segment.substr(0, 32))};
    }
    if (segment.find(kSeparator) != std::string_view::npos) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path segment contains a separator: '{}'", segment)};
    }
    if (isAllWhitespace(segment)) {
        return Status{StatusCode::BadInvalidArgument, "path segment is only whitespace"};
    }
    // Leading or trailing whitespace makes two visually identical paths
    // distinct, which turns into an unfindable duplicate tag.
    if (std::isspace(static_cast<unsigned char>(segment.front())) != 0 ||
        std::isspace(static_cast<unsigned char>(segment.back())) != 0) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path segment has leading or trailing whitespace: "
                                  "'{}'",
                                  segment)};
    }
    if (std::ranges::any_of(segment, isControlChar)) {
        return Status{StatusCode::BadInvalidArgument,
                      "path segment contains a control character"};
    }
    // "." and ".." would invite relative-path handling that this namespace does
    // not have; rejecting them keeps every path unambiguously absolute.
    if (segment == "." || segment == "..") {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path segment '{}' is reserved", segment)};
    }
    return Status::ok();
}

Result<ObjectPath> ObjectPath::parse(std::string_view text) {
    if (text.empty()) {
        return Status{StatusCode::BadInvalidArgument, "path is empty"};
    }
    if (text.size() > kMaxTotalLength) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path exceeds {} characters", kMaxTotalLength)};
    }
    if (text.front() != kSeparator) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path must be absolute (start with '/'): '{}'", text)};
    }

    if (text == "/") {
        return ObjectPath{};
    }

    // A trailing separator is accepted and normalised away: "/A/B/" and "/A/B"
    // name the same object, and rejecting the former only annoys people typing
    // paths into the CLI.
    if (text.back() == kSeparator) {
        text.remove_suffix(1);
    }

    std::vector<std::string> segments;
    std::size_t start = 1;  // skip the leading separator
    while (start <= text.size()) {
        const std::size_t end = text.find(kSeparator, start);
        const std::string_view segment = (end == std::string_view::npos)
                                             ? text.substr(start)
                                             : text.substr(start, end - start);

        if (const Status st = validateSegment(segment); !st) {
            return st.withDetail(fmt::format("{} (in path '{}')", st.detail(), text));
        }
        segments.emplace_back(segment);

        if (segments.size() > kMaxDepth) {
            return Status{StatusCode::BadInvalidArgument,
                          fmt::format("path exceeds depth {}", kMaxDepth)};
        }

        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }

    return ObjectPath{std::move(segments)};
}

Result<ObjectPath> ObjectPath::fromSegments(std::vector<std::string> segments) {
    if (segments.size() > kMaxDepth) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path exceeds depth {}", kMaxDepth)};
    }
    for (const auto& segment : segments) {
        if (const Status st = validateSegment(segment); !st) {
            return st;
        }
    }
    return ObjectPath{std::move(segments)};
}

ObjectPath ObjectPath::parent() const {
    if (segments_.empty()) {
        return ObjectPath{};
    }
    std::vector<std::string> parentSegments(segments_.begin(), segments_.end() - 1);
    return ObjectPath{std::move(parentSegments)};
}

Result<ObjectPath> ObjectPath::child(std::string_view segment) const {
    if (Status st = validateSegment(segment); !st) {
        return st;
    }
    if (segments_.size() + 1 > kMaxDepth) {
        return Status{StatusCode::BadInvalidArgument,
                      fmt::format("path would exceed depth {}", kMaxDepth)};
    }

    std::vector<std::string> childSegments = segments_;
    childSegments.emplace_back(segment);
    return ObjectPath{std::move(childSegments)};
}

bool ObjectPath::contains(const ObjectPath& other) const {
    if (other.segments_.size() < segments_.size()) {
        return false;
    }
    // Segment-wise, so "/Plant" does not appear to contain "/PlantB" - which a
    // string prefix check would get wrong, and which would silently widen the
    // scope of anything driven by subtree matching, such as a discovery
    // auto-commit policy.
    return std::equal(segments_.begin(), segments_.end(), other.segments_.begin());
}

std::string ObjectPath::toString() const {
    if (segments_.empty()) {
        return "/";
    }
    std::string out;
    out.reserve(segments_.size() * 16);
    for (const auto& segment : segments_) {
        out.push_back(kSeparator);
        out.append(segment);
    }
    return out;
}

}  // namespace otgate
