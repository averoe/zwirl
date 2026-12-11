#pragma once

#include "zwirl/core/error.hpp"

#include <array>
#include <compare>
#include <cstdint>
#include <string>
#include <string_view>

namespace zwirl::core {

/// RFC 9562 UUIDv7 identifier (128-bit).
/// Timestamps are never used for ordering/identity; UUIDv7 is used for unique entity IDs.
class UuidV7 {
public:
    static constexpr std::size_t kByteSize = 16;

    constexpr UuidV7() noexcept = default;
    explicit constexpr UuidV7(std::array<std::uint8_t, kByteSize> bytes) noexcept
        : bytes_(bytes) {}

    /// Generates a new cryptographically random UUIDv7.
    [[nodiscard]] static UuidV7 generate();

    /// Parses canonical 36-character UUID string (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx).
    [[nodiscard]] static Result<UuidV7> parse(std::string_view text);

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] constexpr const std::array<std::uint8_t, kByteSize>& bytes() const noexcept {
        return bytes_;
    }
    [[nodiscard]] bool is_nil() const noexcept;

    auto operator<=>(const UuidV7&) const = default;

private:
    std::array<std::uint8_t, kByteSize> bytes_{};
};

}  // namespace zwirl::core
