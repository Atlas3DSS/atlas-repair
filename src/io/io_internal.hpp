#pragma once
#include "atlas_repair/types.hpp"
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstdint>
#include <cstring>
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

// Longest prefix of [p, end) that reads as a decimal number in the form std::from_chars
// accepts: [-] digits [. digits] [e [+-] digits], "inf", "infinity" or "nan". Returns
// one past it, or nullptr when there is none. Too large gives an infinity, too small
// gives zero. It converts with strtod, so the text is first rewritten with the decimal
// point of the current C locale; the result does not depend on that locale.
inline const char* parse_double_portable(const char* p, const char* end, double& out) noexcept {
    auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    const char* q = p;
    const bool negative = q < end && *q == '-';
    if (negative) ++q;
    auto word = [&](const char* w) {
        const char* s = q;
        for (; *w; ++w, ++s) {
            if (s >= end || (*s | 0x20) != *w) return false;
        }
        q = s;
        return true;
    };
    if (word("inf")) {
        word("inity");
        out = negative ? -HUGE_VAL : HUGE_VAL;
        return q;
    }
    if (word("nan")) {
        out = std::nan("");
        return q;
    }

    size_t digits = 0;
    while (q < end && is_digit(*q)) {
        ++q;
        ++digits;
    }
    const char* point = nullptr;
    if (q < end && *q == '.') {
        const char* s = q + 1;
        while (s < end && is_digit(*s)) {
            ++s;
            ++digits;
        }
        if (digits > 0) {
            point = q;
            q = s;
        }
    }
    if (digits == 0) return nullptr;
    if (q < end && (*q | 0x20) == 'e') {
        const char* s = q + 1;
        if (s < end && (*s == '+' || *s == '-')) ++s;
        if (s < end && is_digit(*s)) {
            while (s < end && is_digit(*s)) ++s;
            q = s;
        }
    }

    const char* decimal_point = std::localeconv()->decimal_point;
    if (!decimal_point || !*decimal_point) decimal_point = ".";
    const size_t point_len = std::strlen(decimal_point);
    const size_t needed = static_cast<size_t>(q - p) + point_len + 1;
    char stack_buffer[128];
    std::string heap_buffer;
    char* buffer = stack_buffer;
    if (needed > sizeof(stack_buffer)) {
        try {
            heap_buffer.resize(needed);
        } catch (...) {
            return nullptr;
        }
        buffer = heap_buffer.data();
    }
    char* w = buffer;
    for (const char* s = p; s < q; ++s) {
        if (s == point) {
            std::memcpy(w, decimal_point, point_len);
            w += point_len;
        } else {
            *w++ = *s;
        }
    }
    *w = '\0';
    out = std::strtod(buffer, nullptr);
    return q;
}

// Same contract as parse_double_portable, through std::from_chars where the standard
// library has it for floating point (Apple's libc++ does not).
inline const char* parse_double(const char* p, const char* end, double& out) noexcept {
#if defined(__cpp_lib_to_chars) && !defined(ATLAS_REPAIR_PORTABLE_FLOAT_PARSE)
    double val = 0.0;
    const auto [ptr, ec] = std::from_chars(p, end, val);
    if (ec == std::errc{}) {
        out = val;
        return ptr;
    }
    // Out of range: libraries differ on whether the value is written, so strtod decides.
    if (ec != std::errc::result_out_of_range) return nullptr;
#endif
    return parse_double_portable(p, end, out);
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
    // Underflow gives 0.0f; overflow gives an infinity, which the readers reject as non-finite.
    double val = 0.0;
    const char* ptr = parse_double(p, end, val);
    if (ptr) {
        p = ptr;
        out = static_cast<float>(val);
        return true;
    }
    p = start;
    return false;
}

} // namespace atlas_repair::detail
