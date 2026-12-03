#include "bvh.hpp"
#include "predicates.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <limits>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_invoke.h>
#include <oneapi/tbb/task_arena.h>

namespace atlas_repair::core {

namespace {

constexpr uint32_t kLeafSize = 8;

struct Aabb3f {
    float min_x, min_y, min_z;
    float max_x, max_y, max_z;
};

inline Aabb3f tri_aabb(const std::array<float, 3>& p0,
                       const std::array<float, 3>& p1,
                       const std::array<float, 3>& p2) noexcept {
    return Aabb3f{
        std::min({p0[0], p1[0], p2[0]}),
        std::min({p0[1], p1[1], p2[1]}),
        std::min({p0[2], p1[2], p2[2]}),
        std::max({p0[0], p1[0], p2[0]}),
        std::max({p0[1], p1[1], p2[1]}),
        std::max({p0[2], p1[2], p2[2]}),
    };
}

inline Aabb3f merge_aabb(const Aabb3f& a, const Aabb3f& b) noexcept {
    return Aabb3f{
        std::min(a.min_x, b.min_x),
        std::min(a.min_y, b.min_y),
        std::min(a.min_z, b.min_z),
        std::max(a.max_x, b.max_x),
        std::max(a.max_y, b.max_y),
        std::max(a.max_z, b.max_z),
    };
}

inline bool aabb_overlap(const Aabb3f& a, const Aabb3f& b) noexcept {
    return a.min_x <= b.max_x && b.min_x <= a.max_x &&
           a.min_y <= b.max_y && b.min_y <= a.max_y &&
           a.min_z <= b.max_z && b.min_z <= a.max_z;
}

struct BvhNode {
    Aabb3f bbox;
    uint32_t start = 0;
    uint32_t end = 0;
    uint32_t right_child = 0; // 0 => leaf; else left_child == node_idx + 1
};

size_t subtree_node_count(size_t count) noexcept {
    if (count <= kLeafSize) {
        return 1;
    }
    const size_t half = count / 2;
    return 1 + subtree_node_count(half) + subtree_node_count(count - half);
}

void build_bvh_recursive(std::vector<BvhNode>& nodes,
                         std::vector<uint32_t>& prim_ids,
                         const std::vector<Aabb3f>& prim_bbox,
                         const std::vector<std::array<double, 3>>& centroid2,
                         size_t node_idx,
                         size_t start,
                         size_t end,
                         bool allow_parallel) {
    const size_t count = end - start;
    if (count <= kLeafSize) {
        std::sort(prim_ids.begin() + static_cast<std::ptrdiff_t>(start),
                  prim_ids.begin() + static_cast<std::ptrdiff_t>(end));
        Aabb3f box = prim_bbox[prim_ids[start]];
        for (size_t i = start + 1; i < end; ++i) {
            box = merge_aabb(box, prim_bbox[prim_ids[i]]);
        }
        nodes[node_idx] = BvhNode{
            box,
            static_cast<uint32_t>(start),
            static_cast<uint32_t>(end),
            0u,
        };
        return;
    }

    // Compute centroid bounds to choose longest axis deterministically
    double cmin[3] = {
        std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::infinity(),
    };
    double cmax[3] = {
        -std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
    };
    for (size_t i = start; i < end; ++i) {
        const auto& c = centroid2[prim_ids[i]];
        for (int k = 0; k < 3; ++k) {
            if (c[k] < cmin[k]) cmin[k] = c[k];
            if (c[k] > cmax[k]) cmax[k] = c[k];
        }
    }
    const double span0 = cmax[0] - cmin[0];
    const double span1 = cmax[1] - cmin[1];
    const double span2 = cmax[2] - cmin[2];
    int axis = 0;
    double best_span = span0;
    if (span1 > best_span) {
        axis = 1;
        best_span = span1;
    }
    if (span2 > best_span) {
        axis = 2;
    }

    const size_t half = count / 2;
    const size_t mid = start + half;

    std::nth_element(
        prim_ids.begin() + static_cast<std::ptrdiff_t>(start),
        prim_ids.begin() + static_cast<std::ptrdiff_t>(mid),
        prim_ids.begin() + static_cast<std::ptrdiff_t>(end),
        [&](uint32_t a, uint32_t b) noexcept {
            const double ca = centroid2[a][axis];
            const double cb = centroid2[b][axis];
            if (ca != cb) return ca < cb;
            return a < b;
        });

    const size_t left_idx = node_idx + 1;
    const size_t left_nodes = subtree_node_count(half);
    const size_t right_idx = left_idx + left_nodes;

    if (allow_parallel && count >= 4096) {
        oneapi::tbb::parallel_invoke(
            [&]() {
                build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, left_idx, start, mid, true);
            },
            [&]() {
                build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, right_idx, mid, end, true);
            });
    } else {
        build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, left_idx, start, mid, false);
        build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, right_idx, mid, end, false);
    }

    nodes[node_idx] = BvhNode{
        merge_aabb(nodes[left_idx].bbox, nodes[right_idx].bbox),
        static_cast<uint32_t>(start),
        static_cast<uint32_t>(end),
        static_cast<uint32_t>(right_idx),
    };
}

} // namespace

BvhSelfIntersectionResult find_self_intersections(
    const std::vector<std::array<float, 3>>& vertices,
    const std::vector<std::array<uint32_t, 3>>& faces,
    const std::vector<uint32_t>& non_degenerate_faces,
    int threads) {
    BvhSelfIntersectionResult res;
    res.face_flags.assign(faces.size(), 0u);

    const size_t n_nd = non_degenerate_faces.size();
    if (n_nd < 2) {
        return res;
    }

    const bool use_parallel = (threads > 1 && n_nd >= 1024);

    std::vector<Aabb3f> prim_bbox(n_nd);
    std::vector<std::array<double, 3>> centroid2(n_nd);
    std::vector<uint32_t> prim_ids(n_nd);

    auto init_range = [&](size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const uint32_t fidx = non_degenerate_faces[i];
            const auto& f = faces[fidx];
            const Aabb3f box = tri_aabb(vertices[f[0]], vertices[f[1]], vertices[f[2]]);
            prim_bbox[i] = box;
            centroid2[i] = {
                static_cast<double>(box.min_x) + static_cast<double>(box.max_x),
                static_cast<double>(box.min_y) + static_cast<double>(box.max_y),
                static_cast<double>(box.min_z) + static_cast<double>(box.max_z),
            };
            prim_ids[i] = static_cast<uint32_t>(i);
        }
    };

    const size_t total_nodes = subtree_node_count(n_nd);
    std::vector<BvhNode> nodes(total_nodes);
    std::vector<uint32_t> ordered_face_idx(n_nd);
    std::vector<std::array<uint32_t, 3>> ordered_tri(n_nd);
    std::vector<Aabb3f> ordered_bbox(n_nd);
    std::vector<uint8_t> ordered_hit(n_nd, 0u);

    constexpr size_t kQueryChunk = 256;
    const size_t num_chunks = (n_nd + kQueryChunk - 1) / kQueryChunk;
    std::vector<uint64_t> chunk_pairs(num_chunks, 0u);

    auto query_chunk = [&](size_t chunk_id) {
        const size_t p_begin = chunk_id * kQueryChunk;
        const size_t p_end = std::min(n_nd, p_begin + kQueryChunk);
        uint64_t local_pairs = 0;
        uint32_t stack[64];

        for (size_t p = p_begin; p < p_end; ++p) {
            const uint32_t min_q = static_cast<uint32_t>(p + 1);
            if (min_q >= n_nd) {
                break;
            }
            const Aabb3f qbox = ordered_bbox[p];
            const auto& tri_p = ordered_tri[p];
            bool p_hit = false;

            int sp = 0;
            stack[sp++] = 0u;
            while (sp > 0) {
                const uint32_t nidx = stack[--sp];
                const BvhNode& node = nodes[nidx];
                if (node.end <= min_q || !aabb_overlap(qbox, node.bbox)) {
                    continue;
                }
                if (node.right_child == 0u) {
                    const uint32_t q_start = std::max(node.start, min_q);
                    for (uint32_t q = q_start; q < node.end; ++q) {
                        if (!aabb_overlap(qbox, ordered_bbox[q])) {
                            continue;
                        }
                        if (triangles_improperly_intersect(tri_p, ordered_tri[q], vertices)) {
                            ++local_pairs;
                            p_hit = true;
                            if (std::atomic_ref<uint8_t>(ordered_hit[q]).load(std::memory_order_relaxed) == 0u) {
                                std::atomic_ref<uint8_t>(ordered_hit[q]).store(1u, std::memory_order_relaxed);
                            }
                        }
                    }
                } else {
                    stack[sp++] = node.right_child;
                    const uint32_t left_child = nidx + 1u;
                    if (nodes[left_child].end > min_q) {
                        stack[sp++] = left_child;
                    }
                }
            }

            if (p_hit) {
                if (std::atomic_ref<uint8_t>(ordered_hit[p]).load(std::memory_order_relaxed) == 0u) {
                    std::atomic_ref<uint8_t>(ordered_hit[p]).store(1u, std::memory_order_relaxed);
                }
            }
        }
        chunk_pairs[chunk_id] = local_pairs;
    };

    if (!use_parallel) {
        init_range(0, n_nd);
        build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, 0, 0, n_nd, false);
        for (size_t p = 0; p < n_nd; ++p) {
            const uint32_t orig_i = prim_ids[p];
            const uint32_t fidx = non_degenerate_faces[orig_i];
            ordered_face_idx[p] = fidx;
            ordered_tri[p] = faces[fidx];
            ordered_bbox[p] = prim_bbox[orig_i];
        }
        for (size_t c = 0; c < num_chunks; ++c) {
            query_chunk(c);
        }
    } else {
        auto parallel_body = [&]() {
            oneapi::tbb::parallel_for(
                oneapi::tbb::blocked_range<size_t>(0, n_nd, 4096),
                [&](const oneapi::tbb::blocked_range<size_t>& r) {
                    init_range(r.begin(), r.end());
                });

            build_bvh_recursive(nodes, prim_ids, prim_bbox, centroid2, 0, 0, n_nd, true);

            oneapi::tbb::parallel_for(
                oneapi::tbb::blocked_range<size_t>(0, n_nd, 4096),
                [&](const oneapi::tbb::blocked_range<size_t>& r) {
                    for (size_t p = r.begin(); p != r.end(); ++p) {
                        const uint32_t orig_i = prim_ids[p];
                        const uint32_t fidx = non_degenerate_faces[orig_i];
                        ordered_face_idx[p] = fidx;
                        ordered_tri[p] = faces[fidx];
                        ordered_bbox[p] = prim_bbox[orig_i];
                    }
                });

            oneapi::tbb::parallel_for(
                oneapi::tbb::blocked_range<size_t>(0, num_chunks, 1),
                [&](const oneapi::tbb::blocked_range<size_t>& r) {
                    for (size_t c = r.begin(); c != r.end(); ++c) {
                        query_chunk(c);
                    }
                });
        };

        if (oneapi::tbb::this_task_arena::max_concurrency() <= threads) {
            parallel_body();
        } else {
            oneapi::tbb::task_arena arena(threads);
            arena.execute(parallel_body);
        }
    }

    uint64_t total_pairs = 0;
    for (uint64_t cp : chunk_pairs) {
        total_pairs += cp;
    }

    uint64_t total_faces = 0;
    for (size_t p = 0; p < n_nd; ++p) {
        if (ordered_hit[p] != 0u) {
            res.face_flags[ordered_face_idx[p]] = 1u;
            ++total_faces;
        }
    }

    res.self_intersecting_pairs = total_pairs;
    res.self_intersecting_faces = total_faces;
    return res;
}

} // namespace atlas_repair::core
