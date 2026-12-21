// Range-checked conversion helpers shared by the TOML parsers.
#pragma once

#include <cstdint>
#include <optional>

namespace cfc {

// Validate the original integer before narrowing it to int. All callers pass
// explicit bounds, so a huge TOML value cannot wrap into an apparently valid
// setting before the range check sees it.
inline std::optional<int> checked_int(std::int64_t value, int min_value, int max_value) noexcept {
    if (value < min_value || value > max_value)
        return std::nullopt;
    return static_cast<int>(value);
}

} // namespace cfc
