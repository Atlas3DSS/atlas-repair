#include "weld.hpp"

#include <algorithm>
#include <cstddef>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_scan.h>
#include <oneapi/tbb/parallel_sort.h>
#include <oneapi/tbb/task_arena.h>

namespace atlas_repair::core {

namespace {

struct CornerKey {
    uint32_t kx;
    uint32_t ky;
    uint32_t kz;
    uint32_t corner_idx;

    bool operator<(const CornerKey& o) const noexcept {
        if (kx != o.kx) return kx < o.kx;
        if (ky != o.ky) return ky < o.ky;
        if (kz != o.kz) return kz < o.kz;
        return corner_idx < o.corner_idx;
    }

    bool same_pos(const CornerKey& o) const noexcept {
        return kx == o.kx && ky == o.ky && kz == o.kz;
    }
};

} // namespace

WeldedMesh weld_soup(const std::vector<Tri3f>& raw_triangles, int threads) {
    WeldedMesh out;
    const size_t tri_count = raw_triangles.size();
    if (tri_count == 0) {
        return out;
    }

    const size_t corner_count = tri_count * 3;
    out.faces.resize(tri_count);
    std::vector<CornerKey> keys(corner_count);

    const bool use_parallel = (threads > 1 && tri_count >= 4096);

    if (!use_parallel) {
        for (size_t f = 0; f < tri_count; ++f) {
            const auto& tri = raw_triangles[f].v;
            for (size_t c = 0; c < 3; ++c) {
                const size_t idx = f * 3 + c;
                keys[idx] = CornerKey{
                    float_to_sortable_u32(tri[c][0]),
                    float_to_sortable_u32(tri[c][1]),
                    float_to_sortable_u32(tri[c][2]),
                    static_cast<uint32_t>(idx),
                };
            }
        }

        std::sort(keys.begin(), keys.end());

        // Count unique vertices first so we reserve exact capacity
        size_t unique_count = 1;
        for (size_t i = 1; i < corner_count; ++i) {
            if (!keys[i].same_pos(keys[i - 1])) {
                ++unique_count;
            }
        }

        out.vertices.resize(unique_count);
        uint32_t cur_vid = 0;
        out.vertices[0] = {
            sortable_u32_to_float(keys[0].kx),
            sortable_u32_to_float(keys[0].ky),
            sortable_u32_to_float(keys[0].kz),
        };
        out.faces[keys[0].corner_idx / 3][keys[0].corner_idx % 3] = 0;

        for (size_t i = 1; i < corner_count; ++i) {
            if (!keys[i].same_pos(keys[i - 1])) {
                ++cur_vid;
                out.vertices[cur_vid] = {
                    sortable_u32_to_float(keys[i].kx),
                    sortable_u32_to_float(keys[i].ky),
                    sortable_u32_to_float(keys[i].kz),
                };
            }
            const uint32_t cidx = keys[i].corner_idx;
            out.faces[cidx / 3][cidx % 3] = cur_vid;
        }
        return out;
    }

    auto parallel_body = [&]() {
        oneapi::tbb::parallel_for(
            oneapi::tbb::blocked_range<size_t>(0, tri_count, 4096),
            [&](const oneapi::tbb::blocked_range<size_t>& r) {
                for (size_t f = r.begin(); f != r.end(); ++f) {
                    const auto& tri = raw_triangles[f].v;
                    for (size_t c = 0; c < 3; ++c) {
                        const size_t idx = f * 3 + c;
                        keys[idx] = CornerKey{
                            float_to_sortable_u32(tri[c][0]),
                            float_to_sortable_u32(tri[c][1]),
                            float_to_sortable_u32(tri[c][2]),
                            static_cast<uint32_t>(idx),
                        };
                    }
                }
            });

        oneapi::tbb::parallel_sort(keys.begin(), keys.end());

        // Inclusive prefix sum of is_new_vertex flags in [0..corner_count)
        std::vector<uint32_t> prefix_vid(corner_count);
        const uint32_t total_unique = oneapi::tbb::parallel_scan(
            oneapi::tbb::blocked_range<size_t>(0, corner_count, 16384),
            uint32_t{0},
            [&](const oneapi::tbb::blocked_range<size_t>& r, uint32_t sum, bool is_final_scan) -> uint32_t {
                uint32_t acc = sum;
                for (size_t i = r.begin(); i != r.end(); ++i) {
                    const uint32_t is_new = (i == 0 || !keys[i].same_pos(keys[i - 1])) ? 1u : 0u;
                    acc += is_new;
                    if (is_final_scan) {
                        prefix_vid[i] = acc - 1u;
                    }
                }
                return acc;
            },
            [](uint32_t left, uint32_t right) -> uint32_t { return left + right; });

        out.vertices.resize(total_unique);

        oneapi::tbb::parallel_for(
            oneapi::tbb::blocked_range<size_t>(0, corner_count, 16384),
            [&](const oneapi::tbb::blocked_range<size_t>& r) {
                for (size_t i = r.begin(); i != r.end(); ++i) {
                    const uint32_t vid = prefix_vid[i];
                    if (i == 0 || !keys[i].same_pos(keys[i - 1])) {
                        out.vertices[vid] = {
                            sortable_u32_to_float(keys[i].kx),
                            sortable_u32_to_float(keys[i].ky),
                            sortable_u32_to_float(keys[i].kz),
                        };
                    }
                    const uint32_t cidx = keys[i].corner_idx;
                    out.faces[cidx / 3][cidx % 3] = vid;
                }
            });
    };

    if (oneapi::tbb::this_task_arena::max_concurrency() <= threads) {
        parallel_body();
    } else {
        oneapi::tbb::task_arena arena(threads);
        arena.execute(parallel_body);
    }

    return out;
}

} // namespace atlas_repair::core
