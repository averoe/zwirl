#include "zwirl/core/hash.hpp"

#include <blake3.h>

#include <array>
#include <fstream>
#include <vector>

namespace zwirl::core {

namespace {

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

}  // namespace

Blake3Hash Blake3Hash::from_bytes(std::span<const std::byte> data) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    if (!data.empty()) {
        blake3_hasher_update(&hasher, data.data(), data.size());
    }
    std::array<std::uint8_t, kByteSize> out{};
    blake3_hasher_finalize(&hasher, out.data(), out.size());
    return Blake3Hash{out};
}

Blake3Hash Blake3Hash::from_string(std::string_view data) {
    return from_bytes(std::as_bytes(std::span{data.data(), data.size()}));
}

Result<Blake3Hash> Blake3Hash::from_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return make_error(ErrorCode::IoError, "Failed to open file for hashing: " + path.string());
    }

    blake3_hasher hasher;
    blake3_hasher_init(&hasher);

    std::array<char, 65536> buf{};
    while (file) {
        file.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto count = file.gcount();
        if (count > 0) {
            blake3_hasher_update(&hasher, buf.data(), static_cast<std::size_t>(count));
        }
    }

    if (file.bad()) {
        return make_error(ErrorCode::IoError, "Read error while hashing: " + path.string());
    }

    std::array<std::uint8_t, kByteSize> out{};
    blake3_hasher_finalize(&hasher, out.data(), out.size());
    return Blake3Hash{out};
}

Result<Blake3Hash> Blake3Hash::parse(std::string_view text) {
    if (text.starts_with(kPrefix)) {
        text.remove_prefix(kPrefix.size());
    }
    if (text.size() != kByteSize * 2) {
        return make_error(ErrorCode::InvalidArgument, "BLAKE3 hex must be 64 characters");
    }

    std::array<std::uint8_t, kByteSize> out{};
    for (std::size_t i = 0; i < kByteSize; ++i) {
        const int hi = hex_val(text[i * 2]);
        const int lo = hex_val(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return make_error(ErrorCode::InvalidArgument, "Invalid hex digit in BLAKE3 hash");
        }
        out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return Blake3Hash{out};
}

std::string Blake3Hash::hex() const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(kByteSize * 2);
    for (std::uint8_t b : bytes_) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

std::string Blake3Hash::prefixed() const {
    return std::string(kPrefix) + hex();
}

std::string Blake3Hash::shard_dir() const {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(2);
    out.push_back(kHex[(bytes_[0] >> 4) & 0x0F]);
    out.push_back(kHex[bytes_[0] & 0x0F]);
    return out;
}

}  // namespace zwirl::core
