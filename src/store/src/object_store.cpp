#include "zwirl/store/object_store.hpp"

#include "zwirl/core/ids.hpp"
#include "zwirl/store/chunker.hpp"

#include <blake3.h>
#include <zstd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace zwirl::store {

namespace {

constexpr int kZstdLevel = 3;

struct FileCloser {
    void operator()(std::FILE* fp) const noexcept {
        if (fp != nullptr) {
            std::fclose(fp);
        }
    }
};
using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;

core::Result<void> flush_and_sync_file(std::FILE* fp) {
    if (std::fflush(fp) != 0) {
        return core::make_error(core::ErrorCode::IoError, "fflush failed");
    }
    static const bool strict_fsync = []() {
        const char* v = std::getenv("ZWIRL_FSYNC");
        return v != nullptr && std::string_view(v) == "1";
    }();
    if (strict_fsync) {
#ifdef _WIN32
        if (_commit(_fileno(fp)) != 0) {
            return core::make_error(core::ErrorCode::IoError, "_commit failed");
        }
#else
        if (::fsync(fileno(fp)) != 0) {
            return core::make_error(core::ErrorCode::IoError, "fsync failed");
        }
#endif
    }
    return core::ok();
}

void sync_directory([[maybe_unused]] const std::filesystem::path& dir) {
#ifndef _WIN32
    const int fd = ::open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)::fsync(fd);
        (void)::close(fd);
    }
#endif
}

core::Result<std::vector<std::byte>> read_all_bytes(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return core::make_error(core::ErrorCode::NotFound,
                                "Failed to open file: " + path.string());
    }
    const auto end_pos = file.tellg();
    if (end_pos < 0) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to determine size of: " + path.string());
    }
    const auto size = static_cast<std::size_t>(end_pos);
    file.seekg(0, std::ios::beg);

    std::vector<std::byte> buffer(size);
    if (size > 0) {
        file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(size));
        if (!file) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Failed to read file: " + path.string());
        }
    }
    return buffer;
}

}  // namespace

ObjectStore::ObjectStore(std::filesystem::path zwirl_dir)
    : zwirl_dir_(std::move(zwirl_dir)),
      objects_dir_(zwirl_dir_ / "objects"),
      tmp_dir_(zwirl_dir_ / "tmp") {}

core::Result<void> ObjectStore::init() {
    std::error_code ec;
    std::filesystem::create_directories(objects_dir_, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create objects dir: " + ec.message());
    }
    std::filesystem::create_directories(tmp_dir_, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create tmp dir: " + ec.message());
    }
    return core::ok();
}

std::filesystem::path ObjectStore::object_path(const core::Blake3Hash& hash) const {
    const std::string hex = hash.hex();
    return objects_dir_ / hex.substr(0, 2) / hex.substr(2);
}

bool ObjectStore::exists(const core::Blake3Hash& hash) const noexcept {
    std::error_code ec;
    return std::filesystem::exists(object_path(hash), ec);
}

core::Result<core::Blake3Hash> ObjectStore::put_bytes(std::span<const std::byte> data) {
    const auto hash = core::Blake3Hash::from_bytes(data);
    const auto dest = object_path(hash);

    if (exists(hash)) {
        return hash;
    }

    std::error_code ec;
    const auto shard_path = dest.parent_path();
    std::filesystem::create_directories(shard_path, ec);
    if (ec) {
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to create object shard dir: " + ec.message());
    }

    // Compress using zstd
    const std::size_t bound = ZSTD_compressBound(data.size());
    std::vector<std::byte> compressed(bound);
    const std::size_t compressed_size = ZSTD_compress(
        compressed.data(),
        bound,
        data.empty() ? "" : reinterpret_cast<const void*>(data.data()),
        data.size(),
        kZstdLevel);

    if (ZSTD_isError(compressed_size)) {
        return core::make_error(core::ErrorCode::CompressionError,
                                std::string("zstd compress failed: ") +
                                    ZSTD_getErrorName(compressed_size));
    }

    // 1. Write to temporary file
    const auto tmp_path = tmp_dir_ / (core::UuidV7::generate().to_string() + ".tmp");
    {
#ifdef _WIN32
        std::FILE* raw_fp = _wfopen(tmp_path.c_str(), L"wb");
#else
        std::FILE* raw_fp = std::fopen(tmp_path.c_str(), "wb");
#endif
        if (raw_fp == nullptr) {
            return core::make_error(core::ErrorCode::IoError,
                                    "Failed to create temp object file: " + tmp_path.string());
        }
        UniqueFile fp(raw_fp);

        if (compressed_size > 0) {
            const std::size_t written = std::fwrite(compressed.data(), 1, compressed_size, fp.get());
            if (written != compressed_size) {
                return core::make_error(core::ErrorCode::IoError,
                                        "Short write to temp object file");
            }
        }

        // 2. Flush & fsync temp file
        auto sync_res = flush_and_sync_file(fp.get());
        if (!sync_res) {
            return sync_res.error();
        }
    }

    // 3. Atomic rename into place
    std::filesystem::rename(tmp_path, dest, ec);
    if (ec) {
        // Another writer might have placed the exact same content-addressed object
        std::filesystem::remove(tmp_path, ec);
        if (exists(hash)) {
            return hash;
        }
        return core::make_error(core::ErrorCode::IoError,
                                "Failed to rename object into place: " + ec.message());
    }

    // 4. Sync parent directory where OS requires it
    sync_directory(shard_path);

    return hash;
}

core::Result<core::Blake3Hash> ObjectStore::put_file(const std::filesystem::path& file_path) {
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(file_path, ec);
    if (!ec && fsize > ChunkConfig{}.large_file_threshold) {
        return FastCdcChunker::put_file_chunked(*this, file_path);
    }
    auto bytes_res = read_all_bytes(file_path);
    if (!bytes_res) {
        return bytes_res.error();
    }
    return put_bytes(bytes_res.value());
}

core::Result<std::vector<std::byte>> ObjectStore::get_bytes(const core::Blake3Hash& hash) const {
    const auto path = object_path(hash);
    auto compressed_res = read_all_bytes(path);
    if (!compressed_res) {
        return compressed_res.error();
    }

    const auto& compressed = compressed_res.value();
    const unsigned long long frame_size = ZSTD_getFrameContentSize(
        compressed.data(), compressed.size());

    if (frame_size == ZSTD_CONTENTSIZE_ERROR) {
        return core::make_error(core::ErrorCode::CorruptObject,
                                "Not a valid zstd frame: " + hash.prefixed());
    }
    if (frame_size == ZSTD_CONTENTSIZE_UNKNOWN) {
        return core::make_error(core::ErrorCode::CorruptObject,
                                "Unknown zstd content size: " + hash.prefixed());
    }

    std::vector<std::byte> out(static_cast<std::size_t>(frame_size));
    const std::size_t decompressed_size = ZSTD_decompress(
        out.empty() ? nullptr : out.data(),
        out.size(),
        compressed.data(),
        compressed.size());

    if (ZSTD_isError(decompressed_size)) {
        return core::make_error(core::ErrorCode::CorruptObject,
                                std::string("zstd decompress failed: ") +
                                    ZSTD_getErrorName(decompressed_size));
    }

    out.resize(decompressed_size);

    const auto actual_hash = core::Blake3Hash::from_bytes(out);
    if (actual_hash != hash) {
        return core::make_error(core::ErrorCode::HashMismatch,
                                "Corrupt object: expected " + hash.prefixed() +
                                    ", got " + actual_hash.prefixed());
    }

    return out;
}

core::Result<void> ObjectStore::verify(const core::Blake3Hash& hash) const {
    const auto path = object_path(hash);
#ifdef _WIN32
    std::FILE* raw_fp = _wfopen(path.c_str(), L"rb");
#else
    std::FILE* raw_fp = std::fopen(path.c_str(), "rb");
#endif
    if (raw_fp == nullptr) {
        return core::make_error(core::ErrorCode::NotFound, "Failed to open object: " + path.string());
    }
    UniqueFile fp(raw_fp);

    ZSTD_DStream* dstream = ZSTD_createDStream();
    if (dstream == nullptr) {
        return core::make_error(core::ErrorCode::CorruptObject, "ZSTD_createDStream failed");
    }
    struct DStreamGuard {
        ZSTD_DStream* s;
        ~DStreamGuard() { ZSTD_freeDStream(s); }
    } ds_guard{dstream};

    ZSTD_initDStream(dstream);
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);

    std::array<std::byte, 65536> in_buf{};
    std::array<std::byte, 65536> out_buf{};
    std::size_t last_ret = 0;

    while (true) {
        const std::size_t n = std::fread(in_buf.data(), 1, in_buf.size(), fp.get());
        if (n == 0) break;
        ZSTD_inBuffer input{in_buf.data(), n, 0};
        while (input.pos < input.size) {
            ZSTD_outBuffer output{out_buf.data(), out_buf.size(), 0};
            last_ret = ZSTD_decompressStream(dstream, &output, &input);
            if (ZSTD_isError(last_ret)) {
                return core::make_error(core::ErrorCode::CorruptObject,
                                        std::string("zstd decompress failed: ") +
                                            ZSTD_getErrorName(last_ret));
            }
            if (output.pos > 0) {
                blake3_hasher_update(&hasher, out_buf.data(), output.pos);
            }
        }
    }
    if (std::ferror(fp.get())) {
        return core::make_error(core::ErrorCode::IoError, "Read error verifying: " + path.string());
    }
    if (last_ret != 0) {
        return core::make_error(core::ErrorCode::CorruptObject,
                                "Truncated zstd frame: " + hash.prefixed());
    }

    std::array<std::uint8_t, core::Blake3Hash::kByteSize> digest{};
    blake3_hasher_finalize(&hasher, digest.data(), digest.size());
    const core::Blake3Hash actual(digest);
    if (actual != hash) {
        return core::make_error(core::ErrorCode::HashMismatch,
                                "Corrupt object: expected " + hash.prefixed() +
                                    ", got " + actual.prefixed());
    }
    return core::ok();
}

core::Result<std::size_t> ObjectStore::gc(const std::set<core::Blake3Hash>& reachable) {
    std::error_code ec;
    if (!std::filesystem::exists(objects_dir_, ec)) {
        return std::size_t{0};
    }

    std::size_t removed = 0;
    for (const auto& shard : std::filesystem::directory_iterator(objects_dir_, ec)) {
        if (!shard.is_directory(ec)) continue;
        const std::string prefix = shard.path().filename().string();
        if (prefix.size() != 2) continue;

        for (const auto& obj : std::filesystem::directory_iterator(shard.path(), ec)) {
            if (!obj.is_regular_file(ec)) continue;
            const std::string hex = prefix + obj.path().filename().string();
            auto h = core::Blake3Hash::parse(hex);
            if (h && !reachable.contains(h.value())) {
                if (std::filesystem::remove(obj.path(), ec)) {
                    ++removed;
                }
            }
        }
    }
    return removed;
}

}  // namespace zwirl::store
