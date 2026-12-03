#pragma once
#include "atlas_repair/types.hpp"
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace atlas_repair::detail {

// Whole-file read through std::ifstream, so paths with non-ASCII characters open
// correctly on every platform (std::filesystem::path carries the native encoding).
class FileBytes {
public:
    FileBytes(const std::filesystem::path& path, const char* kind) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(path, ec)) {
            throw std::runtime_error(std::string("Not a regular ") + kind + " file: " + path.string());
        }
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            throw std::runtime_error(std::string("Cannot open ") + kind + " file: " + path.string());
        }
        const std::streamoff end = in.tellg();
        if (end < 0) {
            throw std::runtime_error(std::string("Cannot size ") + kind + " file: " + path.string());
        }
        bytes_.resize(static_cast<size_t>(end));
        in.seekg(0, std::ios::beg);
        if (!bytes_.empty()) {
            in.read(reinterpret_cast<char*>(bytes_.data()), static_cast<std::streamsize>(bytes_.size()));
            if (static_cast<size_t>(in.gcount()) != bytes_.size()) {
                throw std::runtime_error(std::string("Short read on ") + kind + " file: " + path.string());
            }
        }
    }

    const uint8_t* data() const noexcept { return bytes_.data(); }
    size_t size() const noexcept { return bytes_.size(); }

private:
    std::vector<uint8_t> bytes_;
};

Soup load_stl(const std::filesystem::path& path);
Soup load_obj(const std::filesystem::path& path);

inline bool is_horiz_space(char c) noexcept {
    return c == ' ' || c == '\t';
}

inline bool is_ascii_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

// Parse a decimal float via IEEE-754 float64 -> float32, locale-independent. Advances `p` past the parsed token; returns false on failure.
inline bool parse_float32_via_f64(const char*& p, const char* end, float& out) noexcept {
    while (p < end && is_horiz_space(*p)) {
        ++p;
    }
    if (p >= end) {
        return false;
    }
    const char* start = p;
    if (*p == '+') {
        ++p;
        if (p >= end || !((*p >= '0' && *p <= '9') || *p == '.')) {
            p = start;
            return false;
        }
    }
    double val = 0.0;
    auto [ptr, ec] = std::from_chars(p, end, val);
    if (ec == std::errc{}) {
        p = ptr;
        out = static_cast<float>(val);
        return true;
    }
    if (ec == std::errc::result_out_of_range && ptr > p) {
        // Underflow to 0.0 in double -> 0.0f; overflow -> +/-inf (caught by isfinite check)
        p = ptr;
        out = static_cast<float>(val);
        return true;
    }
    p = start;
    return false;
}

} // namespace atlas_repair::detail
