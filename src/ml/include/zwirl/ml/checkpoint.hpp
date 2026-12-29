#pragma once

#include "zwirl/core/error.hpp"
#include "zwirl/core/hash.hpp"
#include "zwirl/store/object_store.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace zwirl::ml {

enum class CheckpointFormat {
    Generic,
    Safetensors,
    PyTorchZip
};

struct CheckpointValidation {
    bool valid{false};
    CheckpointFormat format{CheckpointFormat::Generic};
    std::string reason;
    std::uint64_t size_bytes{0};
};

struct CheckpointRecord {
    std::string id;
    std::string run_id;
    std::int64_t step{0};
    std::string path;
    core::Blake3Hash hash;
    std::string hash_algo{"blake3"};
    std::string hash_hex;
    CheckpointFormat format{CheckpointFormat::Generic};
    std::uint64_t size_bytes{0};
    bool pinned{false};
    double metric_value{0.0};
};

/// Validates ML checkpoint files before registration (Section 5.4):
/// - `safetensors`: 8-byte little-endian header length + JSON header must agree with file size.
/// - PyTorch `.pt`/`.pth`/`.ckpt` zip: must end with valid ZIP End-of-Central-Directory (PK\x05\x06).
/// - Generic: non-empty regular file.
class CheckpointValidator {
public:
    [[nodiscard]] static CheckpointValidation validate(const std::filesystem::path& file_path);
};

}  // namespace zwirl::ml
