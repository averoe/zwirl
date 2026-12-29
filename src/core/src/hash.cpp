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

namespace {

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u};

constexpr std::uint32_t rotr(std::uint32_t x, unsigned n) noexcept {
    return (x >> n) | (x << (32 - n));
}

struct Sha256State {
    std::array<std::uint32_t, 8> h{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                   0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    std::array<std::uint8_t, 64> buf{};
    std::size_t buf_len{0};
    std::uint64_t total_bits{0};

    void compress(const std::uint8_t* blk) noexcept {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(blk[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(blk[i * 4 + 3]);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (std::size_t i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ ((~e) & g);
            const std::uint32_t temp1 = hh + S1 + ch + kSha256K[i] + w[i];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    }

    void update(const std::uint8_t* data, std::size_t len) noexcept {
        total_bits += static_cast<std::uint64_t>(len) * 8ULL;
        std::size_t pos = 0;
        if (buf_len > 0) {
            const std::size_t take = std::min(64 - buf_len, len);
            std::copy(data, data + take, buf.data() + buf_len);
            buf_len += take;
            pos += take;
            if (buf_len == 64) {
                compress(buf.data());
                buf_len = 0;
            }
        }
        while (pos + 64 <= len) {
            compress(data + pos);
            pos += 64;
        }
        if (pos < len) {
            buf_len = len - pos;
            std::copy(data + pos, data + len, buf.data());
        }
    }

    std::string finalize_hex() noexcept {
        buf[buf_len++] = 0x80;
        if (buf_len > 56) {
            std::fill(buf.begin() + static_cast<std::ptrdiff_t>(buf_len), buf.end(), 0);
            compress(buf.data());
            buf_len = 0;
        }
        std::fill(buf.begin() + static_cast<std::ptrdiff_t>(buf_len), buf.begin() + 56, 0);
        for (int i = 0; i < 8; ++i) {
            buf[56 + static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((total_bits >> ((7 - i) * 8)) & 0xFFu);
        }
        compress(buf.data());
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (std::uint32_t word : h) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                out.push_back(kHex[(word >> shift) & 0x0Fu]);
            }
        }
        return out;
    }
};

}  // namespace

std::string sha256_hex(std::span<const std::byte> data) {
    Sha256State st;
    if (!data.empty()) {
        st.update(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    }
    return st.finalize_hex();
}

Result<std::string> sha256_file_hex(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return make_error(ErrorCode::IoError, "Failed to open file for SHA-256: " + path.string());
    }
    Sha256State st;
    std::array<char, 65536> buf{};
    while (file) {
        file.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto count = file.gcount();
        if (count > 0) {
            st.update(reinterpret_cast<const std::uint8_t*>(buf.data()),
                      static_cast<std::size_t>(count));
        }
    }
    if (file.bad()) {
        return make_error(ErrorCode::IoError, "Read error during SHA-256: " + path.string());
    }
    return st.finalize_hex();
}

}  // namespace zwirl::core
