#include "zwirl/core/ids.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>

namespace zwirl::core {

namespace {

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

}  // namespace

UuidV7 UuidV7::generate() {
    std::array<std::uint8_t, kByteSize> bytes{};

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                            .count();
    const auto ts = static_cast<std::uint64_t>(now_ms);

    // 48-bit big-endian Unix timestamp in milliseconds
    bytes[0] = static_cast<std::uint8_t>((ts >> 40) & 0xFF);
    bytes[1] = static_cast<std::uint8_t>((ts >> 32) & 0xFF);
    bytes[2] = static_cast<std::uint8_t>((ts >> 24) & 0xFF);
    bytes[3] = static_cast<std::uint8_t>((ts >> 16) & 0xFF);
    bytes[4] = static_cast<std::uint8_t>((ts >> 8) & 0xFF);
    bytes[5] = static_cast<std::uint8_t>(ts & 0xFF);

    // Fill remaining 10 bytes with random data
    thread_local std::mt19937_64 rng{std::random_device{}()};
    const std::uint64_t r1 = rng();
    const std::uint64_t r2 = rng();

    bytes[6] = static_cast<std::uint8_t>((r1 >> 56) & 0xFF);
    bytes[7] = static_cast<std::uint8_t>((r1 >> 48) & 0xFF);
    for (std::size_t i = 0; i < 8; ++i) {
        bytes[8 + i] = static_cast<std::uint8_t>((r2 >> (56 - i * 8)) & 0xFF);
    }

    // Set version 7 (0111) in top 4 bits of byte 6
    bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0F) | 0x70);
    // Set RFC 9562 variant (10xx) in top 2 bits of byte 8
    bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3F) | 0x80);

    return UuidV7{bytes};
}

Result<UuidV7> UuidV7::parse(std::string_view text) {
    if (text.size() != 36) {
        return make_error(ErrorCode::InvalidArgument, "UUID must be 36 characters");
    }
    if (text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-') {
        return make_error(ErrorCode::InvalidArgument, "Invalid UUID hyphen placement");
    }

    std::array<std::uint8_t, kByteSize> out{};
    std::size_t byte_idx = 0;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '-') {
            ++i;
            continue;
        }
        const int hi = hex_val(text[i]);
        const int lo = hex_val(text[i + 1]);
        if (hi < 0 || lo < 0) {
            return make_error(ErrorCode::InvalidArgument, "Invalid hex digit in UUID");
        }
        out[byte_idx++] = static_cast<std::uint8_t>((hi << 4) | lo);
        i += 2;
    }

    return UuidV7{out};
}

std::string UuidV7::to_string() const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (std::size_t i = 0; i < kByteSize; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[(bytes_[i] >> 4) & 0x0F]);
        out.push_back(kHex[bytes_[i] & 0x0F]);
    }
    return out;
}

bool UuidV7::is_nil() const noexcept {
    return std::all_of(bytes_.begin(), bytes_.end(),
                       [](std::uint8_t b) { return b == 0; });
}

}  // namespace zwirl::core
