#include "atlas_repair/io.hpp"
#include "io_internal.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace atlas_repair {

namespace {

constexpr size_t kBinaryStlHeaderBytes = 84;
constexpr size_t kBinaryStlRecordBytes = 50;

inline uint32_t read_u32_le(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(uint32_t));
    return v; // every supported target is little-endian
}

inline char ascii_lower(uint8_t b) noexcept {
    return (b >= 'A' && b <= 'Z') ? static_cast<char>(b + ('a' - 'A')) : static_cast<char>(b);
}

inline bool is_ascii_stl_text_byte(uint8_t b) noexcept {
    return b == 9 || b == 10 || b == 13 || (b >= 32 && b <= 126);
}

bool looks_like_stale_ascii_stl_tail(const uint8_t* data, size_t offset, size_t size) {
    if (size <= offset) return false;
    const size_t trailing_size = size - offset;
    if (trailing_size < 32) return false;
    const size_t sample_size = std::min<size_t>(4096, trailing_size);

    std::string beginning(sample_size, '\0');
    for (size_t i = 0; i < sample_size; ++i) {
        const uint8_t b = data[offset + i];
        if (!is_ascii_stl_text_byte(b)) return false;
        beginning[i] = ascii_lower(b);
    }

    const size_t end_start = std::max(offset, size - sample_size);
    const size_t end_len = size - end_start;
    std::string ending(end_len, '\0');
    for (size_t i = 0; i < end_len; ++i) {
        const uint8_t b = data[end_start + i];
        if (!is_ascii_stl_text_byte(b)) return false;
        ending[i] = ascii_lower(b);
    }

    const bool has_marker =
        beginning.find("facet normal") != std::string::npos ||
        beginning.find("outer loop") != std::string::npos ||
        beginning.find("vertex ") != std::string::npos ||
        beginning.find("endfacet") != std::string::npos;

    return has_marker && (ending.find("endsolid") != std::string::npos);
}

// Some exporters overwrite an ASCII STL with a shorter binary one without truncating,
// leaving ASCII text after the binary records. Locate where that stale tail begins.
std::optional<size_t> find_stale_ascii_stl_tail(const uint8_t* data, size_t declared_size, size_t size) {
    if (size <= declared_size) return std::nullopt;
    const size_t trailing_size = size - declared_size;
    if (trailing_size < 32) return std::nullopt;

    const size_t required_run = std::min<size_t>(4096, trailing_size);
    const size_t max_scan_extra = 16ULL * 1024ULL * 1024ULL + required_run;
    const size_t scan_limit = (size - declared_size > max_scan_extra) ? (declared_size + max_scan_extra) : size;

    std::optional<size_t> run_start;
    size_t run_length = 0;

    for (size_t pos = declared_size; pos < scan_limit; ++pos) {
        if (is_ascii_stl_text_byte(data[pos])) {
            if (!run_start.has_value()) {
                run_start = pos;
            }
            ++run_length;
            if (run_length >= required_run) {
                const size_t start = *run_start;
                if (start >= kBinaryStlHeaderBytes &&
                    ((start - kBinaryStlHeaderBytes) % kBinaryStlRecordBytes == 0) &&
                    looks_like_stale_ascii_stl_tail(data, start, size)) {
                    return start;
                }
            }
        } else {
            run_start.reset();
            run_length = 0;
        }
    }
    return std::nullopt;
}

bool match_ci_keyword(const char*& p, const char* end, std::string_view kw) noexcept {
    const size_t len = kw.size();
    if (static_cast<size_t>(end - p) < len) return false;
    for (size_t i = 0; i < len; ++i) {
        if (ascii_lower(static_cast<uint8_t>(p[i])) != kw[i]) return false;
    }
    if (static_cast<size_t>(end - p) > len) {
        const char next = p[len];
        if (!detail::is_ascii_space(next) && next != '\0') {
            return false;
        }
    }
    p += len;
    return true;
}

void skip_to_eol(const char*& p, const char* end) noexcept {
    const void* nl = std::memchr(p, '\n', static_cast<size_t>(end - p));
    if (nl) {
        p = static_cast<const char*>(nl) + 1;
    } else {
        p = end;
    }
}

void skip_ws(const char*& p, const char* end) noexcept {
    while (p < end && detail::is_ascii_space(*p)) {
        ++p;
    }
}

// Structured ASCII STL parser. Rejects any embedded NUL bytes so binary STLs whose 80-byte
// header starts with "solid" (including stale-ASCII-tail hybrids) fail immediately and cleanly.
std::optional<Soup> try_parse_ascii_stl(const uint8_t* raw, size_t size) {
    if (size < 15) return std::nullopt;

    // Trim single trailing NUL if present; reject any interior NUL byte immediately.
    size_t clean_size = size;
    while (clean_size > 0 && raw[clean_size - 1] == 0) {
        --clean_size;
    }
    if (clean_size == 0 || std::memchr(raw, 0, clean_size) != nullptr) {
        return std::nullopt;
    }

    const char* p = reinterpret_cast<const char*>(raw);
    const char* end = p + clean_size;

    // Skip optional UTF-8 BOM
    if (clean_size >= 3 &&
        static_cast<uint8_t>(p[0]) == 0xEF &&
        static_cast<uint8_t>(p[1]) == 0xBB &&
        static_cast<uint8_t>(p[2]) == 0xBF) {
        p += 3;
    }

    skip_ws(p, end);
    if (!match_ci_keyword(p, end, "solid")) {
        return std::nullopt;
    }

    Soup soup;
    soup.provenance.format = "stl_ascii";

    // Parse one or more `solid ... endsolid` blocks
    while (true) {
        skip_to_eol(p, end); // skip solid name on header line

        bool saw_endsolid = false;
        while (p < end) {
            skip_ws(p, end);
            if (p >= end) break;

            if (match_ci_keyword(p, end, "endsolid")) {
                skip_to_eol(p, end);
                saw_endsolid = true;
                break;
            }

            if (!match_ci_keyword(p, end, "facet")) {
                return std::nullopt;
            }
            skip_ws(p, end);
            if (match_ci_keyword(p, end, "normal")) {
                float nx = 0.0f, ny = 0.0f, nz = 0.0f;
                if (!detail::parse_float32_via_f64(p, end, nx) ||
                    !detail::parse_float32_via_f64(p, end, ny) ||
                    !detail::parse_float32_via_f64(p, end, nz)) {
                    return std::nullopt;
                }
            }
            skip_ws(p, end);
            if (!match_ci_keyword(p, end, "outer")) return std::nullopt;
            skip_ws(p, end);
            if (!match_ci_keyword(p, end, "loop")) return std::nullopt;

            Tri3f tri{};
            for (int corner = 0; corner < 3; ++corner) {
                skip_ws(p, end);
                if (!match_ci_keyword(p, end, "vertex")) return std::nullopt;
                for (int axis = 0; axis < 3; ++axis) {
                    if (!detail::parse_float32_via_f64(p, end, tri.v[corner][axis])) {
                        return std::nullopt;
                    }
                    if (!std::isfinite(tri.v[corner][axis])) {
                        throw std::runtime_error("ASCII STL contains non-finite vertex coordinates");
                    }
                }
            }

            skip_ws(p, end);
            if (!match_ci_keyword(p, end, "endloop")) return std::nullopt;
            skip_ws(p, end);
            if (!match_ci_keyword(p, end, "endfacet")) return std::nullopt;

            soup.raw_triangles.push_back(tri);
        }

        if (!saw_endsolid) {
            return std::nullopt;
        }

        skip_ws(p, end);
        if (p >= end) break;
        if (!match_ci_keyword(p, end, "solid")) {
            return std::nullopt;
        }
    }

    if (soup.raw_triangles.empty()) {
        throw std::runtime_error("ASCII STL contains no triangles");
    }
    return soup;
}

std::vector<Tri3f> decode_binary_records(const uint8_t* records_ptr,
                                         size_t count,
                                         bool check_normals_finite,
                                         const std::filesystem::path& path) {
    if (count == 0) {
        throw std::runtime_error("Binary STL contains 0 triangles: " + path.string());
    }
    std::vector<Tri3f> tris(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* rec = records_ptr + i * kBinaryStlRecordBytes;
        if (check_normals_finite) {
            float n[3];
            std::memcpy(n, rec, 12);
            if (!std::isfinite(n[0]) || !std::isfinite(n[1]) || !std::isfinite(n[2])) {
                throw std::runtime_error("Recovered binary STL contains non-finite face normal: " + path.string());
            }
        }
        Tri3f& t = tris[i];
        std::memcpy(t.v.data(), rec + 12, 36); // exact 9 IEEE-754 float32 values untouched
        for (int c = 0; c < 3; ++c) {
            for (int a = 0; a < 3; ++a) {
                if (!std::isfinite(t.v[c][a])) {
                    throw std::runtime_error("Binary STL contains non-finite vertex coordinates: " + path.string());
                }
            }
        }
    }
    return tris;
}

} // namespace

namespace detail {

Soup load_stl(const std::filesystem::path& path) {
    const FileBytes mf(path, "STL");
    const uint8_t* data = mf.data();
    const size_t size = mf.size();

    if (size == 0) {
        throw std::runtime_error("Empty STL file: " + path.string());
    }

    // 1. Standard exact-size binary STL (size == 84 + 50 * count)
    if (size >= kBinaryStlHeaderBytes) {
        const uint32_t declared = read_u32_le(data + 80);
        const uint64_t expected_size =
            static_cast<uint64_t>(kBinaryStlHeaderBytes) +
            static_cast<uint64_t>(declared) * static_cast<uint64_t>(kBinaryStlRecordBytes);
        if (expected_size == static_cast<uint64_t>(size) && declared > 0) {
            Soup soup;
            soup.provenance.format = "stl_binary";
            soup.provenance.declared_triangles = declared;
            soup.provenance.header_count_mismatch = false;
            soup.provenance.stale_tail_bytes = 0;
            soup.raw_triangles = decode_binary_records(data + kBinaryStlHeaderBytes, declared, false, path);
            return soup;
        }
    }

    // 2. Standard ASCII STL (before malformed binary recovery so valid ASCII files whose size % 50 == 34
    //    are never misread as binary records)
    if (auto ascii_soup = try_parse_ascii_stl(data, size)) {
        return std::move(*ascii_soup);
    }

    // 3. Malformed binary STL recovery:
    //    (a) Binary payload followed by stale ASCII STL tail
    //    (b) Complete 50-byte binary records with mismatched 32-bit header triangle count
    if (size < kBinaryStlHeaderBytes) {
        throw std::runtime_error("STL payload is shorter than binary header and not valid ASCII: " + path.string());
    }

    const uint32_t declared = read_u32_le(data + 80);
    const uint64_t declared_size_u64 =
        static_cast<uint64_t>(kBinaryStlHeaderBytes) +
        static_cast<uint64_t>(declared) * static_cast<uint64_t>(kBinaryStlRecordBytes);

    std::optional<size_t> stale_ascii_offset;
    if (declared_size_u64 < static_cast<uint64_t>(size)) {
        stale_ascii_offset = find_stale_ascii_stl_tail(data, static_cast<size_t>(declared_size_u64), size);
    }

    size_t payload_count = 0;
    uint64_t stale_tail_bytes = 0;
    if (stale_ascii_offset.has_value()) {
        payload_count = (*stale_ascii_offset - kBinaryStlHeaderBytes) / kBinaryStlRecordBytes;
        stale_tail_bytes = static_cast<uint64_t>(size - *stale_ascii_offset);
    } else if ((size - kBinaryStlHeaderBytes) % kBinaryStlRecordBytes == 0) {
        payload_count = (size - kBinaryStlHeaderBytes) / kBinaryStlRecordBytes;
        if (payload_count == static_cast<size_t>(declared)) {
            throw std::runtime_error("STL contains 0 triangles: " + path.string());
        }
    } else {
        throw std::runtime_error("Malformed STL file (neither valid ASCII nor complete binary facets): " +
                                 path.string());
    }

    if (payload_count == 0) {
        throw std::runtime_error("Recovered binary STL has 0 triangles: " + path.string());
    }

    Soup soup;
    soup.provenance.format = "stl_binary_recovered";
    soup.provenance.declared_triangles = declared;
    soup.provenance.header_count_mismatch = (payload_count != static_cast<size_t>(declared));
    soup.provenance.stale_tail_bytes = stale_tail_bytes;
    soup.raw_triangles = decode_binary_records(data + kBinaryStlHeaderBytes, payload_count, true, path);
    return soup;
}

} // namespace detail

void write_binary_stl(const std::filesystem::path& path, const std::vector<Tri3f>& triangles) {
    if (triangles.size() > static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
        throw std::runtime_error("Triangle count exceeds binary STL uint32 limit");
    }

    if (path.has_parent_path() && !path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path());
    }

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("Cannot open output path for binary STL write: " + path.string());
    }

    // 80-byte zero-padded header. It must not start with "solid", which readers take for ASCII.
    uint8_t header[kBinaryStlHeaderBytes]{};
    static constexpr char kBanner[] = "atlas-repair binary STL";
    std::memcpy(header, kBanner, sizeof(kBanner) - 1);
    const uint32_t count_u32 = static_cast<uint32_t>(triangles.size());
    std::memcpy(header + 80, &count_u32, sizeof(uint32_t));
    out.write(reinterpret_cast<const char*>(header), kBinaryStlHeaderBytes);

    constexpr size_t kBatchRecords = 65536;
    std::vector<uint8_t> buf(std::min(triangles.size(), kBatchRecords) * kBinaryStlRecordBytes);

    size_t idx = 0;
    while (idx < triangles.size()) {
        const size_t batch = std::min(kBatchRecords, triangles.size() - idx);
        for (size_t b = 0; b < batch; ++b) {
            const Tri3f& tri = triangles[idx + b];
            const double ax = static_cast<double>(tri.v[0][0]);
            const double ay = static_cast<double>(tri.v[0][1]);
            const double az = static_cast<double>(tri.v[0][2]);
            const double e1x = static_cast<double>(tri.v[1][0]) - ax;
            const double e1y = static_cast<double>(tri.v[1][1]) - ay;
            const double e1z = static_cast<double>(tri.v[1][2]) - az;
            const double e2x = static_cast<double>(tri.v[2][0]) - ax;
            const double e2y = static_cast<double>(tri.v[2][1]) - ay;
            const double e2z = static_cast<double>(tri.v[2][2]) - az;

            const double cx = e1y * e2z - e1z * e2y;
            const double cy = e1z * e2x - e1x * e2z;
            const double cz = e1x * e2y - e1y * e2x;
            const double len = std::sqrt(cx * cx + cy * cy + cz * cz);

            float normal[3]{0.0f, 0.0f, 0.0f};
            if (len > 0.0 && std::isfinite(len)) {
                normal[0] = static_cast<float>(cx / len);
                normal[1] = static_cast<float>(cy / len);
                normal[2] = static_cast<float>(cz / len);
            }

            uint8_t* rec = buf.data() + b * kBinaryStlRecordBytes;
            std::memcpy(rec, normal, 12);
            std::memcpy(rec + 12, tri.v.data(), 36); // bit-for-bit untouched Tri3f::v
            rec[48] = 0;
            rec[49] = 0;
        }

        out.write(reinterpret_cast<const char*>(buf.data()),
                  static_cast<std::streamsize>(batch * kBinaryStlRecordBytes));
        idx += batch;
    }

    out.flush();
    if (!out) {
        throw std::runtime_error("Failed writing binary STL file: " + path.string());
    }
}

} // namespace atlas_repair
