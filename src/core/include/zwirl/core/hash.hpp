#pragma once

#include "zwirl/core/error.hpp"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>

namespace zwirl::core {

/// 256-bit BLAKE3 cryptographic digest.
class Blake3Hash {
public:
    static constexpr std::size_t kByteSize = 32;
    static constexpr std::string_view kPrefix = "b3:";

    constexpr Blake3Hash() noexcept = default;
    explicit constexpr Blake3Hash(std::array<std::uint8_t, kByteSize> bytes) noexcept
        : bytes_(bytes) {}

    [[nodiscard]] static Blake3Hash from_bytes(std::span<const std::byte> data);
    [[nodiscard]] static Blake3Hash from_string(std::string_view data);
    [[nodiscard]] static Result<Blake3Hash> from_file(const std::filesystem::path& path);

    /// Parses either 64-char hex or "b3:<64-char hex>".
    [[nodiscard]] static Result<Blake3Hash> parse(std::string_view text);

    /// Returns 64-char lowercase hex string.
    [[nodiscard]] std::string hex() const;

    /// Returns "b3:<64-char hex>".
    [[nodiscard]] std::string prefixed() const;

    /// Returns 2-char shard prefix used in `.zwirl/objects/<ab>/<rest>`.
    [[nodiscard]] std::string shard_dir() const;

    [[nodiscard]] constexpr const std::array<std::uint8_t, kByteSize>& bytes() const noexcept {
        return bytes_;
    }

    auto operator<=>(const Blake3Hash&) const = default;

private:
    std::array<std::uint8_t, kByteSize> bytes_{};
};

/// Computes lowercase hex SHA-256 digest of a byte span.
[[nodiscard]] std::string sha256_hex(std::span<const std::byte> data);

/// Computes lowercase hex SHA-256 digest of a file on disk.
[[nodiscard]] Result<std::string> sha256_file_hex(const std::filesystem::path& path);

}  // namespace zwirl::core
