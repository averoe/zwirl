#include "zwirl/ml/checkpoint.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstring>
#include <fstream>
#include <vector>

namespace zwirl::ml {

CheckpointValidation CheckpointValidator::validate(const std::filesystem::path& file_path) {
    CheckpointValidation res;
    std::error_code ec;
    if (!std::filesystem::exists(file_path, ec) ||
        !std::filesystem::is_regular_file(file_path, ec)) {
        res.reason = "checkpoint file does not exist or is not a regular file";
        return res;
    }

    const std::uint64_t size = std::filesystem::file_size(file_path, ec);
    res.size_bytes = size;
    if (size == 0) {
        res.reason = "checkpoint file is empty";
        return res;
    }

    const std::string ext = file_path.extension().string();
    std::ifstream in(file_path, std::ios::binary);
    if (!in) {
        res.reason = "failed to open checkpoint file";
        return res;
    }

    if (ext == ".safetensors") {
        res.format = CheckpointFormat::Safetensors;
        if (size < 8) {
            res.reason = "safetensors file smaller than 8-byte header";
            return res;
        }
        std::array<std::uint8_t, 8> hdr_len_bytes{};
        in.read(reinterpret_cast<char*>(hdr_len_bytes.data()), 8);
        std::uint64_t hdr_len = 0;
        for (std::size_t i = 0; i < 8; ++i) {
            hdr_len |= static_cast<std::uint64_t>(hdr_len_bytes[i]) << (i * 8);
        }
        if (hdr_len == 0 || hdr_len > 64ULL * 1024 * 1024 || 8 + hdr_len > size) {
            res.reason = "safetensors header length exceeds file size";
            return res;
        }

        std::string hdr_json(static_cast<std::size_t>(hdr_len), '\0');
        in.read(hdr_json.data(), static_cast<std::streamsize>(hdr_len));
        const auto parsed = nlohmann::json::parse(hdr_json, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            res.reason = "safetensors header is not valid JSON";
            return res;
        }

        // Verify every tensor's data_offsets fits inside [0, size - 8 - hdr_len]
        const std::uint64_t data_area = size - 8 - hdr_len;
        for (const auto& [key, val] : parsed.items()) {
            if (key == "__metadata__") continue;
            if (!val.is_object() || !val.contains("data_offsets") ||
                !val["data_offsets"].is_array() || val["data_offsets"].size() != 2) {
                res.reason = "safetensors tensor entry missing data_offsets: " + key;
                return res;
            }
            const auto start_off = val["data_offsets"][0].get<std::uint64_t>();
            const auto end_off = val["data_offsets"][1].get<std::uint64_t>();
            if (end_off < start_off || end_off > data_area) {
                res.reason = "safetensors tensor data_offsets out of bounds: " + key;
                return res;
            }
        }

        res.valid = true;
        return res;
    }

    if (ext == ".pt" || ext == ".pth" || ext == ".ckpt" || ext == ".zip") {
        res.format = CheckpointFormat::PyTorchZip;
        // Check for ZIP magic ("PK\x03\x04") or End-of-Central-Directory ("PK\x05\x06")
        if (size < 22) {
            res.reason = "PyTorch zip checkpoint too small";
            return res;
        }
        const std::uint64_t search_len = std::min<std::uint64_t>(size, 65557ULL);
        in.seekg(static_cast<std::streamoff>(size - search_len), std::ios::beg);
        std::vector<std::uint8_t> tail(static_cast<std::size_t>(search_len));
        in.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(search_len));
        bool found_eocd = false;
        for (std::size_t i = tail.size() >= 22 ? tail.size() - 22 : 0; i > 0; --i) {
            if (tail[i] == 0x50 && tail[i + 1] == 0x4B && tail[i + 2] == 0x05 &&
                tail[i + 3] == 0x06) {
                found_eocd = true;
                break;
            }
        }
        if (!found_eocd && tail.size() >= 4 && tail[0] == 0x50 && tail[1] == 0x4B &&
            tail[2] == 0x05 && tail[3] == 0x06) {
            found_eocd = true;
        }
        if (!found_eocd) {
            res.reason = "PyTorch zip missing End-of-Central-Directory record";
            return res;
        }
        res.valid = true;
        return res;
    }

    res.format = CheckpointFormat::Generic;
    res.valid = true;
    return res;
}

}  // namespace zwirl::ml
