#include "io_internal.hpp"
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace atlas_repair::detail {

namespace {

// Advance `cursor` across one logical OBJ line (merging `\` + `\r?\n` line continuations and
// stripping `#` comments). When no continuation is needed, returns a zero-copy view `[out_begin, out_end)`.
bool next_logical_line(const char*& cursor,
                       const char* file_end,
                       std::string& scratch,
                       const char*& out_begin,
                       const char*& out_end) {
    if (cursor >= file_end) return false;

    const void* nl_ptr = std::memchr(cursor, '\n', static_cast<size_t>(file_end - cursor));
    const char* line_end = nl_ptr ? static_cast<const char*>(nl_ptr) : file_end;
    const char* next_cursor = nl_ptr ? (line_end + 1) : file_end;

    const char* trimmed_end = line_end;
    if (trimmed_end > cursor && trimmed_end[-1] == '\r') {
        --trimmed_end;
    }

    // Fast path (99.99% of lines): no trailing backslash continuation
    const void* hash_ptr =
        (trimmed_end > cursor) ? std::memchr(cursor, '#', static_cast<size_t>(trimmed_end - cursor)) : nullptr;
    if (!hash_ptr && !(trimmed_end > cursor && trimmed_end[-1] == '\\')) {
        out_begin = cursor;
        out_end = trimmed_end;
        cursor = next_cursor;
        return true;
    }
    if (hash_ptr) {
        out_begin = cursor;
        out_end = static_cast<const char*>(hash_ptr);
        cursor = next_cursor;
        return true;
    }

    // Continuation path: join `\`-terminated lines
    scratch.assign(cursor, static_cast<size_t>(trimmed_end - cursor - 1));
    scratch.push_back(' ');
    cursor = next_cursor;

    while (cursor < file_end) {
        const void* nl2 = std::memchr(cursor, '\n', static_cast<size_t>(file_end - cursor));
        const char* le2 = nl2 ? static_cast<const char*>(nl2) : file_end;
        const char* nc2 = nl2 ? (le2 + 1) : file_end;
        const char* te2 = le2;
        if (te2 > cursor && te2[-1] == '\r') {
            --te2;
        }
        const void* h2 =
            (te2 > cursor) ? std::memchr(cursor, '#', static_cast<size_t>(te2 - cursor)) : nullptr;
        if (h2) {
            scratch.append(cursor, static_cast<size_t>(static_cast<const char*>(h2) - cursor));
            cursor = nc2;
            break;
        }
        if (te2 > cursor && te2[-1] == '\\') {
            scratch.append(cursor, static_cast<size_t>(te2 - cursor - 1));
            scratch.push_back(' ');
            cursor = nc2;
        } else {
            scratch.append(cursor, static_cast<size_t>(te2 - cursor));
            cursor = nc2;
            break;
        }
    }

    out_begin = scratch.data();
    out_end = scratch.data() + scratch.size();
    return true;
}

} // namespace

Soup load_obj(const std::filesystem::path& path) {
    const FileBytes mf(path, "OBJ");
    if (mf.size() == 0) {
        throw std::runtime_error("Empty OBJ file: " + path.string());
    }

    const char* cursor = reinterpret_cast<const char*>(mf.data());
    const char* file_end = cursor + mf.size();

    // Skip optional UTF-8 BOM
    if (mf.size() >= 3 &&
        static_cast<uint8_t>(cursor[0]) == 0xEF &&
        static_cast<uint8_t>(cursor[1]) == 0xBB &&
        static_cast<uint8_t>(cursor[2]) == 0xBF) {
        cursor += 3;
    }

    std::vector<std::array<float, 3>> vertices;
    vertices.reserve(mf.size() / 64 + 64);

    Soup soup;
    soup.provenance.format = "obj";
    soup.raw_triangles.reserve(mf.size() / 64 + 64);

    std::string continuation_scratch;
    std::vector<size_t> face_indices;
    face_indices.reserve(16);

    const char* p = nullptr;
    const char* line_end = nullptr;

    while (next_logical_line(cursor, file_end, continuation_scratch, p, line_end)) {
        while (p < line_end && is_horiz_space(*p)) {
            ++p;
        }
        if (p >= line_end) continue;

        const char c0 = *p;
        if (c0 == 'v' && (p + 1 < line_end) && is_horiz_space(p[1])) {
            p += 2;
            std::array<float, 3> pos{};
            if (!parse_float32_via_f64(p, line_end, pos[0]) ||
                !parse_float32_via_f64(p, line_end, pos[1]) ||
                !parse_float32_via_f64(p, line_end, pos[2])) {
                throw std::runtime_error("Malformed OBJ vertex line in: " + path.string());
            }
            if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
                throw std::runtime_error("OBJ contains non-finite vertex coordinates: " + path.string());
            }
            // Optional [w] or [r g b] trailing columns are ignored
            vertices.push_back(pos);
        } else if (c0 == 'f' && (p + 1 < line_end) && is_horiz_space(p[1])) {
            p += 2;
            face_indices.clear();

            while (p < line_end) {
                while (p < line_end && is_horiz_space(*p)) {
                    ++p;
                }
                if (p >= line_end) break;

                int64_t raw_idx = 0;
                auto [ptr, ec] = std::from_chars(p, line_end, raw_idx);
                if (ec != std::errc{} || raw_idx == 0) {
                    throw std::runtime_error("Malformed OBJ face vertex index in: " + path.string());
                }
                p = ptr;

                // Advance past optional /vt, //vn, or /vt/vn attributes of this corner token
                while (p < line_end && !is_horiz_space(*p)) {
                    ++p;
                }

                int64_t resolved = 0;
                if (raw_idx > 0) {
                    resolved = raw_idx - 1;
                } else {
                    resolved = static_cast<int64_t>(vertices.size()) + raw_idx;
                }
                if (resolved < 0 || static_cast<size_t>(resolved) >= vertices.size()) {
                    throw std::runtime_error("OBJ face vertex index out of bounds in: " + path.string());
                }
                face_indices.push_back(static_cast<size_t>(resolved));
            }

            if (face_indices.size() < 3) {
                throw std::runtime_error("OBJ face has fewer than 3 vertices in: " + path.string());
            }

            // Fan triangulation (v0, v_i, v_{i+1})
            const auto& v0 = vertices[face_indices[0]];
            for (size_t i = 1; i + 1 < face_indices.size(); ++i) {
                Tri3f tri{};
                tri.v[0] = v0;
                tri.v[1] = vertices[face_indices[i]];
                tri.v[2] = vertices[face_indices[i + 1]];
                soup.raw_triangles.push_back(tri);
            }
        }
    }

    if (soup.raw_triangles.empty()) {
        throw std::runtime_error("OBJ contains no triangles: " + path.string());
    }

    return soup;
}

} // namespace atlas_repair::detail
