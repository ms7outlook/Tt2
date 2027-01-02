// ObjectPath - the address of an object in the gateway's namespace.
//
//   /System/Core/Connector1/PlantA/Line3/Temperature
//
// Paths are the human-facing identity: they appear in the UI, in Lua scripts, in
// CLI arguments and in UA BrowseNames. They are validated on construction
// rather than on use, because a path with a '/' inside a segment would silently
// re-root a tag somewhere else in the tree - and the place that notices is the
// historian, months later, with the data already in the wrong series.

#ifndef OTGATE_MODEL_OBJECT_PATH_HPP
#define OTGATE_MODEL_OBJECT_PATH_HPP

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "otgate/common/status.hpp"

namespace otgate {

class ObjectPath {
public:
    static constexpr char kSeparator = '/';

    /// Caps chosen to keep a path usable as a MongoDB index key and a UA
    /// BrowseName chain. Deep enough for any real plant hierarchy.
    static constexpr std::size_t kMaxSegmentLength = 128;
    static constexpr std::size_t kMaxDepth = 32;
    static constexpr std::size_t kMaxTotalLength = 1024;

    ObjectPath() = default;

    /// Parse and validate. Rejects: an empty path, a relative path (no leading
    /// '/'), empty segments (`//`), segments that are only whitespace, control
    /// characters, over-long segments, and excessive depth.
    ///
    /// Accepts spaces and most punctuation inside a segment: real plants have
    /// tags called "Tank 3 Level" and renaming them is not an option.
    [[nodiscard]] static Result<ObjectPath> parse(std::string_view text);

    /// Build from already-validated segments.
    [[nodiscard]] static Result<ObjectPath> fromSegments(
        std::vector<std::string> segments);

    /// The root, "/". Every absolute path descends from it.
    [[nodiscard]] static ObjectPath root() { return ObjectPath{}; }

    [[nodiscard]] bool isRoot() const noexcept { return segments_.empty(); }
    [[nodiscard]] std::size_t depth() const noexcept { return segments_.size(); }

    [[nodiscard]] const std::vector<std::string>& segments() const noexcept {
        return segments_;
    }

    /// The last segment - the object's own name. Empty for the root.
    [[nodiscard]] std::string_view name() const noexcept {
        return segments_.empty() ? std::string_view{}
                                 : std::string_view{segments_.back()};
    }

    /// The containing path. The root's parent is the root.
    [[nodiscard]] ObjectPath parent() const;

    /// Append one segment, validating it.
    [[nodiscard]] Result<ObjectPath> child(std::string_view segment) const;

    /// True when @p other is this path or lies beneath it. The root contains
    /// everything. Compares segment-wise, not textually, so "/Plant" does not
    /// spuriously contain "/PlantB".
    [[nodiscard]] bool contains(const ObjectPath& other) const;

    /// Canonical text, always with a leading '/' and no trailing one.
    [[nodiscard]] std::string toString() const;

    /// Whether a single segment is acceptable, with the reason when not.
    [[nodiscard]] static Status validateSegment(std::string_view segment);

    friend bool operator==(const ObjectPath& a, const ObjectPath& b) {
        return a.segments_ == b.segments_;
    }

    /// Lexicographic by segment. Gives a stable, hierarchy-respecting sort:
    /// a parent always sorts immediately before its children.
    friend auto operator<=>(const ObjectPath& a, const ObjectPath& b) {
        return a.segments_ <=> b.segments_;
    }

private:
    explicit ObjectPath(std::vector<std::string> segments)
        : segments_(std::move(segments)) {}

    std::vector<std::string> segments_;
};

}  // namespace otgate

template<>
struct std::hash<otgate::ObjectPath> {
    [[nodiscard]] std::size_t operator()(const otgate::ObjectPath& path) const noexcept {
        // Hash the canonical text: cheap to reason about, and paths are not
        // hashed on a hot path (lookups go through ObjectId).
        return std::hash<std::string>{}(path.toString());
    }
};

#endif  // OTGATE_MODEL_OBJECT_PATH_HPP
