#include "atlas_repair/audit.hpp"

#include "../core/bvh.hpp"
#include "../core/predicates.hpp"
#include "../core/weld.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <tuple>
#include <vector>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>
#include <oneapi/tbb/task_arena.h>

namespace atlas_repair {

namespace {

struct Dsu {
    std::vector<uint32_t> parent;
    std::vector<uint8_t> rank;

    explicit Dsu(size_t n = 0) { init(n); }

    void init(size_t n) {
        parent.resize(n);
        std::iota(parent.begin(), parent.end(), uint32_t{0});
        rank.assign(n, 0u);
    }

    uint32_t find(uint32_t x) noexcept {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }

    bool unite(uint32_t a, uint32_t b) noexcept {
        a = find(a);
        b = find(b);
        if (a == b) {
            return false;
        }
        if (rank[a] < rank[b]) {
            std::swap(a, b);
        }
        parent[b] = a;
        if (rank[a] == rank[b]) {
            ++rank[a];
        }
        return true;
    }
};

template <typename RandomIt>
void sort_maybe_parallel(RandomIt begin, RandomIt end, int threads) {
    const auto n = std::distance(begin, end);
    if (threads <= 1 || n < 8192) {
        std::sort(begin, end);
        return;
    }
    if (oneapi::tbb::this_task_arena::max_concurrency() <= threads) {
        oneapi::tbb::parallel_sort(begin, end);
    } else {
        oneapi::tbb::task_arena arena(threads);
        arena.execute([&]() { oneapi::tbb::parallel_sort(begin, end); });
    }
}

struct SortedTriple {
    uint32_t a, b, c;
    bool operator<(const SortedTriple& o) const noexcept {
        if (a != o.a) return a < o.a;
        if (b != o.b) return b < o.b;
        return c < o.c;
    }
    bool operator==(const SortedTriple& o) const noexcept {
        return a == o.a && b == o.b && c == o.c;
    }
};

struct HalfEdgeRec {
    uint64_t edge_key;
    uint32_t he_idx;
    uint8_t forward;

    bool operator<(const HalfEdgeRec& o) const noexcept {
        if (edge_key != o.edge_key) return edge_key < o.edge_key;
        return he_idx < o.he_idx;
    }
};

inline void unite_halfedge_corners(Dsu& dsu,
                                   const std::vector<std::array<uint32_t, 3>>& live_faces,
                                   uint32_t he0,
                                   uint32_t he1) noexcept {
    const uint32_t lf0 = he0 / 3, k0 = he0 % 3;
    const uint32_t lf1 = he1 / 3, k1 = he1 % 3;
    const uint32_t c_tail0 = he0;
    const uint32_t c_head0 = lf0 * 3 + (k0 + 1) % 3;
    const uint32_t c_tail1 = he1;
    const uint32_t c_head1 = lf1 * 3 + (k1 + 1) % 3;

    if (live_faces[lf0][k0] != live_faces[lf1][k1]) {
        // Oppositely directed half-edges: tail0 == head1 and head0 == tail1
        dsu.unite(c_tail0, c_head1);
        dsu.unite(c_head0, c_tail1);
    } else {
        // Same-direction half-edges: tail0 == tail1 and head0 == head1
        dsu.unite(c_tail0, c_tail1);
        dsu.unite(c_head0, c_head1);
    }
}


} // namespace

AuditOutput audit_soup(const Soup& soup, int threads) {
    const auto t0 = std::chrono::steady_clock::now();
    AuditOutput out;
    threads = std::max(1, threads);

    const size_t tri_count = soup.raw_triangles.size();
    out.defects.triangles = static_cast<uint64_t>(tri_count);

    if (tri_count == 0) {
        out.defects.empty = true;
        out.audit_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        return out;
    }

    // Check finiteness across all coordinates
    for (size_t f = 0; f < tri_count; ++f) {
        const auto& v = soup.raw_triangles[f].v;
        for (int c = 0; c < 3; ++c) {
            if (!std::isfinite(v[c][0]) || !std::isfinite(v[c][1]) || !std::isfinite(v[c][2])) {
                out.defects.non_finite = true;
                out.audit_seconds =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                return out;
            }
        }
    }

    // 1. Exact vertex welding (-0.0f canonicalized to +0.0f, lexicographic float32 order)
    const core::WeldedMesh welded = core::weld_soup(soup.raw_triangles, threads);
    const size_t vcount = welded.vertices.size();
    out.defects.vertices = static_cast<uint64_t>(vcount);

    // 2. Bounding box (millimetres, never rescaled)
    {
        double bmin[3] = {
            static_cast<double>(welded.vertices[0][0]),
            static_cast<double>(welded.vertices[0][1]),
            static_cast<double>(welded.vertices[0][2]),
        };
        double bmax[3] = {bmin[0], bmin[1], bmin[2]};
        for (size_t v = 1; v < vcount; ++v) {
            for (int k = 0; k < 3; ++k) {
                const double val = static_cast<double>(welded.vertices[v][k]);
                if (val < bmin[k]) bmin[k] = val;
                if (val > bmax[k]) bmax[k] = val;
            }
        }
        out.defects.bbox_min = {bmin[0], bmin[1], bmin[2]};
        out.defects.bbox_max = {bmax[0], bmax[1], bmax[2]};
        const double dx = bmax[0] - bmin[0];
        const double dy = bmax[1] - bmin[1];
        const double dz = bmax[2] - bmin[2];
        out.defects.bbox_diagonal_mm = std::sqrt(dx * dx + dy * dy + dz * dz);
    }

    // 3. Deterministic fixed-chunk face classification (collapsed, EPICK collinear, area)
    constexpr size_t kFaceChunk = 4096;
    const size_t num_face_chunks = (tri_count + kFaceChunk - 1) / kFaceChunk;
    std::vector<uint8_t> face_state(tri_count, 0u); // 0 = non-degenerate, 1 = collapsed_index, 2 = collinear
    std::vector<uint64_t> chunk_collapsed(num_face_chunks, 0u);
    std::vector<uint64_t> chunk_collinear(num_face_chunks, 0u);
    std::vector<double> chunk_area(num_face_chunks, 0.0);

    auto classify_chunk = [&](size_t cid) {
        const size_t begin = cid * kFaceChunk;
        const size_t end = std::min(tri_count, begin + kFaceChunk);
        uint64_t local_col_idx = 0;
        uint64_t local_collinear = 0;
        double local_area = 0.0;

        for (size_t f = begin; f < end; ++f) {
            const auto& idx = welded.faces[f];
            if (idx[0] == idx[1] || idx[1] == idx[2] || idx[0] == idx[2]) {
                face_state[f] = 1u;
                ++local_col_idx;
                continue;
            }
            const auto& p0 = welded.vertices[idx[0]];
            const auto& p1 = welded.vertices[idx[1]];
            const auto& p2 = welded.vertices[idx[2]];

            if (core::exact_collinear(p0, p1, p2)) {
                face_state[f] = 2u;
                ++local_collinear;
            } else {
                face_state[f] = 0u;
            }

            const double ux = static_cast<double>(p1[0]) - static_cast<double>(p0[0]);
            const double uy = static_cast<double>(p1[1]) - static_cast<double>(p0[1]);
            const double uz = static_cast<double>(p1[2]) - static_cast<double>(p0[2]);
            const double vx = static_cast<double>(p2[0]) - static_cast<double>(p0[0]);
            const double vy = static_cast<double>(p2[1]) - static_cast<double>(p0[1]);
            const double vz = static_cast<double>(p2[2]) - static_cast<double>(p0[2]);
            const double cx = uy * vz - uz * vy;
            const double cy = uz * vx - ux * vz;
            const double cz = ux * vy - uy * vx;
            local_area += 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
        }
        chunk_collapsed[cid] = local_col_idx;
        chunk_collinear[cid] = local_collinear;
        chunk_area[cid] = local_area;
    };

    if (threads > 1 && num_face_chunks > 1) {
        auto run_chunks = [&]() {
            oneapi::tbb::parallel_for(
                oneapi::tbb::blocked_range<size_t>(0, num_face_chunks, 1),
                [&](const oneapi::tbb::blocked_range<size_t>& r) {
                    for (size_t cid = r.begin(); cid != r.end(); ++cid) {
                        classify_chunk(cid);
                    }
                });
        };
        if (oneapi::tbb::this_task_arena::max_concurrency() <= threads) {
            run_chunks();
        } else {
            oneapi::tbb::task_arena arena(threads);
            arena.execute(run_chunks);
        }
    } else {
        for (size_t cid = 0; cid < num_face_chunks; ++cid) {
            classify_chunk(cid);
        }
    }

    uint64_t total_collapsed = 0;
    uint64_t total_collinear = 0;
    double total_area = 0.0;
    for (size_t cid = 0; cid < num_face_chunks; ++cid) {
        total_collapsed += chunk_collapsed[cid];
        total_collinear += chunk_collinear[cid];
        total_area += chunk_area[cid];
    }

    out.defects.collapsed_index_faces = total_collapsed;
    out.defects.collinear_faces = total_collinear;
    out.defects.degenerate_faces = total_collapsed + total_collinear;
    out.defects.area_mm2 = total_area;

    // Build `live` faces (index-collapsed faces removed) and `non_degenerate` faces
    const size_t live_count = tri_count - static_cast<size_t>(total_collapsed);
    const size_t nd_count = tri_count - static_cast<size_t>(total_collapsed + total_collinear);

    std::vector<std::array<uint32_t, 3>> live_faces;
    std::vector<uint32_t> non_degenerate_faces;
    live_faces.reserve(live_count);
    non_degenerate_faces.reserve(nd_count);

    for (size_t f = 0; f < tri_count; ++f) {
        if (face_state[f] != 1u) {
            live_faces.push_back(welded.faces[f]);
            if (face_state[f] == 0u) {
                non_degenerate_faces.push_back(static_cast<uint32_t>(f));
            }
        }
    }

    // 4. Exact EPICK BVH Self-Intersections over non-degenerate triangles
    const core::BvhSelfIntersectionResult si_res =
        core::find_self_intersections(welded.vertices, welded.faces, non_degenerate_faces, threads);
    out.defects.self_intersecting_pairs = si_res.self_intersecting_pairs;
    out.defects.self_intersecting_faces = si_res.self_intersecting_faces;

    // 5. Duplicate faces, half-edge topology, non-manifold vertices, shells & signed volumes on `live`
    std::vector<HalfEdgeRec> hes;
    Dsu sheet_dsu;
    Dsu corner_dsu;

    if (live_count > 0) {
        // 5a. Duplicate faces (unordered vertex triples on live faces)
        {
            std::vector<SortedTriple> triples(live_count);
            for (size_t lf = 0; lf < live_count; ++lf) {
                uint32_t a = live_faces[lf][0];
                uint32_t b = live_faces[lf][1];
                uint32_t c = live_faces[lf][2];
                if (a > b) std::swap(a, b);
                if (b > c) std::swap(b, c);
                if (a > b) std::swap(a, b);
                triples[lf] = SortedTriple{a, b, c};
            }
            sort_maybe_parallel(triples.begin(), triples.end(), threads);
            size_t unique_triples = 1;
            for (size_t i = 1; i < live_count; ++i) {
                if (!(triples[i] == triples[i - 1])) {
                    ++unique_triples;
                }
            }
            out.defects.duplicate_faces = static_cast<uint64_t>(live_count - unique_triples);
        }

        // 5b. Directed half-edges of live faces
        const size_t he_count = live_count * 3;
        hes.resize(he_count);
        for (size_t lf = 0; lf < live_count; ++lf) {
            const auto& f = live_faces[lf];
            for (size_t k = 0; k < 3; ++k) {
                const uint32_t tail = f[k];
                const uint32_t head = f[(k + 1) % 3];
                const uint32_t u = std::min(tail, head);
                const uint32_t v = std::max(tail, head);
                const size_t he_idx = lf * 3 + k;
                hes[he_idx] = HalfEdgeRec{
                    (static_cast<uint64_t>(u) << 32) | static_cast<uint64_t>(v),
                    static_cast<uint32_t>(he_idx),
                    static_cast<uint8_t>(tail < head ? 1u : 0u),
                };
            }
        }
        sort_maybe_parallel(hes.begin(), hes.end(), threads);

        sheet_dsu.init(live_count);
        corner_dsu.init(he_count);

        uint64_t open_edges = 0;
        uint64_t nm_edges = 0;
        uint64_t misoriented = 0;

        size_t i = 0;
        while (i < he_count) {
            size_t j = i + 1;
            uint32_t fwd = hes[i].forward;
            while (j < he_count && hes[j].edge_key == hes[i].edge_key) {
                fwd += hes[j].forward;
                ++j;
            }
            const size_t uses = j - i;
            if (uses == 1) {
                ++open_edges;
            } else if (uses == 2) {
                if (fwd != 1u) {
                    ++misoriented;
                }
                const uint32_t he0 = hes[i].he_idx;
                const uint32_t he1 = hes[i + 1].he_idx;
                sheet_dsu.unite(he0 / 3, he1 / 3);
                unite_halfedge_corners(corner_dsu, live_faces, he0, he1);
            } else {
                ++nm_edges;
            }
            i = j;
        }

        out.defects.open_edges = open_edges;
        out.defects.non_manifold_edges = nm_edges;
        out.defects.misoriented_edges = misoriented;

        // 5c. Manifold sheet count (connected components across uses == 2 edges)
        uint64_t manifold_shells = 0;
        for (size_t lf = 0; lf < live_count; ++lf) {
            if (sheet_dsu.find(static_cast<uint32_t>(lf)) == static_cast<uint32_t>(lf)) {
                ++manifold_shells;
            }
        }
        out.defects.manifold_shells = manifold_shells;

        // 5d. Non-manifold vertices: vertices whose incident corners form > 1 fan across regular 2-face edges.
        // Because corner_dsu only unites corners at the same welded vertex, each DSU root c == find(c)
        // represents one distinct corner fan of vertex live_faces[c/3][c%3].
        {
            std::vector<uint32_t> vertex_fans(vcount, 0u);
            for (size_t c = 0; c < he_count; ++c) {
                if (corner_dsu.find(static_cast<uint32_t>(c)) == static_cast<uint32_t>(c)) {
                    const uint32_t v = live_faces[c / 3][c % 3];
                    ++vertex_fans[v];
                }
            }
            uint64_t nm_verts = 0;
            for (uint32_t fans : vertex_fans) {
                if (fans > 1u) {
                    ++nm_verts;
                }
            }
            out.defects.non_manifold_vertices = nm_verts;
        }

        // 5e. Vertex-connected shells & per-shell signed volumes
        {
            Dsu shell_dsu(live_count);
            constexpr uint32_t kNone = std::numeric_limits<uint32_t>::max();
            std::vector<uint32_t> first_face_at_v(vcount, kNone);
            for (size_t lf = 0; lf < live_count; ++lf) {
                for (int k = 0; k < 3; ++k) {
                    const uint32_t v = live_faces[lf][k];
                    if (first_face_at_v[v] == kNone) {
                        first_face_at_v[v] = static_cast<uint32_t>(lf);
                    } else {
                        shell_dsu.unite(first_face_at_v[v], static_cast<uint32_t>(lf));
                    }
                }
            }

            std::vector<uint32_t> root_to_shell(live_count, kNone);
            std::vector<long double> shell_vol6;
            for (size_t lf = 0; lf < live_count; ++lf) {
                const uint32_t r = shell_dsu.find(static_cast<uint32_t>(lf));
                uint32_t sid = root_to_shell[r];
                if (sid == kNone) {
                    sid = static_cast<uint32_t>(shell_vol6.size());
                    root_to_shell[r] = sid;
                    shell_vol6.push_back(0.0L);
                }

                const auto& f = live_faces[lf];
                const auto& p0 = welded.vertices[f[0]];
                const auto& p1 = welded.vertices[f[1]];
                const auto& p2 = welded.vertices[f[2]];
                const long double x0 = p0[0], y0 = p0[1], z0 = p0[2];
                const long double x1 = p1[0], y1 = p1[1], z1 = p1[2];
                const long double x2 = p2[0], y2 = p2[1], z2 = p2[2];
                const long double cx = y1 * z2 - z1 * y2;
                const long double cy = z1 * x2 - x1 * z2;
                const long double cz = x1 * y2 - y1 * x2;
                shell_vol6[sid] += (x0 * cx + y0 * cy + z0 * cz);
            }

            out.defects.shells = static_cast<uint64_t>(shell_vol6.size());
            long double total_vol6 = 0.0L;
            uint64_t inverted = 0;
            for (long double v6 : shell_vol6) {
                total_vol6 += v6;
                const double vol = static_cast<double>(v6 / 6.0L);
                if (vol <= 0.0) {
                    ++inverted;
                }
            }
            out.defects.signed_volume_mm3 = static_cast<double>(total_vol6 / 6.0L);
            out.defects.inverted_shells = inverted;
        }
    }

    out.audit_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    return out;
}

} // namespace atlas_repair
