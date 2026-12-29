#include "otgate/common/status.hpp"

#include <algorithm>
#include <array>
#include <string_view>

#include <fmt/format.h>

namespace otgate {
namespace {

struct Entry {
    std::uint32_t value;
    std::string_view name;
    std::string_view description;
};

// Count the table entries so the array is exactly sized.
constexpr std::size_t kEntryCount = 0
#define OTGATE_STATUSCODE(name, value, desc) +1
#include "otgate/common/statuscode_table.inc"  // NOLINT(bugprone-suspicious-include)
#undef OTGATE_STATUSCODE
    ;

/// Built sorted by value at compile time so lookups are a binary search with no
/// runtime initialisation and no static-init-order concerns. std::sort is
/// constexpr in C++20, so this costs nothing at run time.
constexpr std::array<Entry, kEntryCount> makeSortedTable() {
    std::array<Entry, kEntryCount> table{{
#define OTGATE_STATUSCODE(name, value, desc) Entry{value, #name, desc},
#include "otgate/common/statuscode_table.inc"  // NOLINT(bugprone-suspicious-include)
#undef OTGATE_STATUSCODE
    }};
    std::sort(table.begin(), table.end(),
              [](const Entry& a, const Entry& b) { return a.value < b.value; });
    return table;
}

constexpr std::array<Entry, kEntryCount> kTable = makeSortedTable();

// The generator rejects duplicate values, so adjacent entries must differ.
// Re-check here: this file and the generator could drift independently.
static_assert(kEntryCount > 0, "status code table is empty");
static_assert(
    [] {
        for (std::size_t i = 1; i < kTable.size(); ++i) {
            if (kTable[i - 1].value >= kTable[i].value) {
                return false;
            }
        }
        return true;
    }(),
    "status code table is not strictly sorted - duplicate values?");

const Entry* lookup(StatusCode code) noexcept {
    const auto raw = rawValue(code);
    const auto* const it =
        std::lower_bound(kTable.begin(), kTable.end(), raw,
                         [](const Entry& e, std::uint32_t v) { return e.value < v; });
    if (it != kTable.end() && it->value == raw) {
        return &*it;
    }
    return nullptr;
}

}  // namespace

std::string_view statusName(StatusCode code) noexcept {
    const Entry* e = lookup(code);
    return e ? e->name : std::string_view{"Unknown"};
}

std::string_view statusDescription(StatusCode code) noexcept {
    const Entry* e = lookup(code);
    return e ? e->description : std::string_view{};
}

bool isKnownStatus(StatusCode code) noexcept {
    return lookup(code) != nullptr;
}

std::string toString(StatusCode code) {
    return fmt::format("{} (0x{:08X})", statusName(code), rawValue(code));
}

std::string Status::toString() const {
    if (detail_ && !detail_->empty()) {
        return fmt::format("{} (0x{:08X}): {}", statusName(code_), rawValue(code_),
                           *detail_);
    }
    return otgate::toString(code_);
}

}  // namespace otgate
