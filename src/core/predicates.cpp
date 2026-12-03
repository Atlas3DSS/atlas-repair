#include "predicates.hpp"

#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>
#include <algorithm>

namespace atlas_repair::core {

namespace {

using Kernel = CGAL::Exact_predicates_inexact_constructions_kernel;
using Point_3 = Kernel::Point_3;
using Segment_3 = Kernel::Segment_3;
using Triangle_3 = Kernel::Triangle_3;

inline Point_3 to_point3(const std::array<float, 3>& p) noexcept {
    return Point_3(static_cast<double>(p[0]),
                   static_cast<double>(p[1]),
                   static_cast<double>(p[2]));
}

// Exact over R^3 because float min/max of exact float32 vertices incurs zero rounding.
inline bool seg_tri_bbox_overlap(const std::array<float, 3>& s0,
                                 const std::array<float, 3>& s1,
                                 const std::array<float, 3>& t0,
                                 const std::array<float, 3>& t1,
                                 const std::array<float, 3>& t2) noexcept {
    for (int k = 0; k < 3; ++k) {
        const float s_min = std::min(s0[k], s1[k]);
        const float s_max = std::max(s0[k], s1[k]);
        const float t_min = std::min({t0[k], t1[k], t2[k]});
        const float t_max = std::max({t0[k], t1[k], t2[k]});
        if (s_max < t_min || t_max < s_min) {
            return false;
        }
    }
    return true;
}

} // namespace

bool exact_collinear(const std::array<float, 3>& p0,
                     const std::array<float, 3>& p1,
                     const std::array<float, 3>& p2) {
    return CGAL::collinear(to_point3(p0), to_point3(p1), to_point3(p2));
}

bool triangles_improperly_intersect(const std::array<uint32_t, 3>& f1,
                                    const std::array<uint32_t, 3>& f2,
                                    const std::vector<std::array<float, 3>>& vertices) {
    // Identify shared welded vertex indices between f1 and f2 (both have 3 distinct indices).
    int shared_count = 0;
    uint8_t f1_shared_mask = 0;
    uint8_t f2_shared_mask = 0;

    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            if (f1[i] == f2[j]) {
                ++shared_count;
                f1_shared_mask |= static_cast<uint8_t>(1u << i);
                f2_shared_mask |= static_cast<uint8_t>(1u << j);
                break;
            }
        }
    }

    if (shared_count == 0) {
        const Triangle_3 t1(to_point3(vertices[f1[0]]),
                            to_point3(vertices[f1[1]]),
                            to_point3(vertices[f1[2]]));
        const Triangle_3 t2(to_point3(vertices[f2[0]]),
                            to_point3(vertices[f2[1]]),
                            to_point3(vertices[f2[2]]));
        return CGAL::do_intersect(t1, t2);
    }

    if (shared_count == 1) {
        // Extract shared vertex and the two non-shared (opposite-edge) vertices in each triangle
        uint32_t v_shared = 0;
        uint32_t a1 = 0, b1 = 0;
        int idx1 = 0;
        for (int i = 0; i < 3; ++i) {
            if (f1_shared_mask & (1u << i)) {
                v_shared = f1[i];
            } else {
                if (idx1 == 0) a1 = f1[i];
                else b1 = f1[i];
                ++idx1;
            }
        }

        uint32_t a2 = 0, b2 = 0;
        int idx2 = 0;
        for (int j = 0; j < 3; ++j) {
            if (!(f2_shared_mask & (1u << j))) {
                if (idx2 == 0) a2 = f2[j];
                else b2 = f2[j];
                ++idx2;
            }
        }

        const auto& pv = vertices[v_shared];
        const auto& pa1 = vertices[a1];
        const auto& pb1 = vertices[b1];
        const auto& pa2 = vertices[a2];
        const auto& pb2 = vertices[b2];

        const bool check_e1_t2 = seg_tri_bbox_overlap(pa1, pb1, pv, pa2, pb2);
        const bool check_e2_t1 = seg_tri_bbox_overlap(pa2, pb2, pv, pa1, pb1);
        if (!check_e1_t2 && !check_e2_t1) {
            return false;
        }

        const Point_3 gv = to_point3(pv);
        const Point_3 ga1 = to_point3(pa1);
        const Point_3 gb1 = to_point3(pb1);
        const Point_3 ga2 = to_point3(pa2);
        const Point_3 gb2 = to_point3(pb2);

        if (check_e1_t2) {
            const Segment_3 opp1(ga1, gb1);
            const Triangle_3 t2(gv, ga2, gb2);
            if (CGAL::do_intersect(opp1, t2)) {
                return true;
            }
        }
        if (check_e2_t1) {
            const Segment_3 opp2(ga2, gb2);
            const Triangle_3 t1(gv, ga1, gb1);
            if (CGAL::do_intersect(opp2, t1)) {
                return true;
            }
        }
        return false;
    }

    if (shared_count == 2) {
        // Shared edge (u, v) and opposite vertices w1 (in f1), w2 (in f2).
        uint32_t u = 0, v = 0, w1 = 0, w2 = 0;
        int su = 0;
        for (int i = 0; i < 3; ++i) {
            if (f1_shared_mask & (1u << i)) {
                if (su == 0) u = f1[i];
                else v = f1[i];
                ++su;
            } else {
                w1 = f1[i];
            }
        }
        for (int j = 0; j < 3; ++j) {
            if (!(f2_shared_mask & (1u << j))) {
                w2 = f2[j];
                break;
            }
        }

        const Point_3 gu = to_point3(vertices[u]);
        const Point_3 gv = to_point3(vertices[v]);
        const Point_3 gw1 = to_point3(vertices[w1]);
        const Point_3 gw2 = to_point3(vertices[w2]);

        if (!CGAL::coplanar(gu, gv, gw1, gw2)) {
            return false;
        }
        // Coplanar: improper overlap iff w1 and w2 lie strictly on the SAME side of line(u, v).
        return CGAL::coplanar_orientation(gu, gv, gw1, gw2) == CGAL::POSITIVE;
    }

    // shared_count == 3: exact duplicate face (same 3 welded vertices); tracked in duplicate_faces.
    return false;
}

} // namespace atlas_repair::core
