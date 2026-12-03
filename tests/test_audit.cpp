#include "atlas_repair/audit.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

using namespace atlas_repair;

namespace {

#define CHECK(cond)                                                                             \
    do {                                                                                        \
        if (!(cond)) {                                                                          \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " << #cond     \
                      << "\n";                                                                  \
            std::exit(1);                                                                       \
        }                                                                                       \
    } while (0)

Tri3f make_tri(std::array<float, 3> a, std::array<float, 3> b, std::array<float, 3> c) {
    return Tri3f{{{a, b, c}}};
}

std::vector<Tri3f> make_box(float x0, float y0, float z0, float x1, float y1, float z1, bool invert = false) {
    const std::array<float, 3> v[8] = {
        {x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0},
        {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1},
    };
    const int idx[12][3] = {
        {0, 2, 1}, {0, 3, 2}, // -z
        {4, 5, 6}, {4, 6, 7}, // +z
        {0, 1, 5}, {0, 5, 4}, // -y
        {2, 3, 7}, {2, 7, 6}, // +y
        {1, 2, 6}, {1, 6, 5}, // +x
        {3, 0, 4}, {3, 4, 7}, // -x
    };
    std::vector<Tri3f> out;
    out.reserve(12);
    for (const auto& f : idx) {
        if (!invert) {
            out.push_back(make_tri(v[f[0]], v[f[1]], v[f[2]]));
        } else {
            out.push_back(make_tri(v[f[0]], v[f[2]], v[f[1]]));
        }
    }
    return out;
}

std::vector<Tri3f> make_tetra(std::array<float, 3> p0,
                              std::array<float, 3> p1,
                              std::array<float, 3> p2,
                              std::array<float, 3> p3) {
    // Outward-oriented assuming (p1-p0) x (p2-p0) . (p3-p0) > 0
    return {
        make_tri(p0, p2, p1),
        make_tri(p0, p1, p3),
        make_tri(p1, p2, p3),
        make_tri(p2, p0, p3),
    };
}

void test_empty_and_non_finite() {
    Soup empty_soup;
    const auto r_empty = audit_soup(empty_soup, 1);
    CHECK(r_empty.defects.empty);
    CHECK(!r_empty.defects.non_finite);
    CHECK(r_empty.defects.triangles == 0);
    CHECK(!r_empty.defects.is_watertight_and_clean());

    Soup nan_soup;
    nan_soup.raw_triangles = make_box(0.0f, 0.0f, 0.0f, 10.0f, 10.0f, 10.0f);
    nan_soup.raw_triangles[3].v[1][2] = std::numeric_limits<float>::quiet_NaN();
    const auto r_nan = audit_soup(nan_soup, 1);
    CHECK(!r_nan.defects.empty);
    CHECK(r_nan.defects.non_finite);
    CHECK(r_nan.defects.triangles == 12);
    CHECK(!r_nan.defects.is_watertight_and_clean());

    Soup inf_soup;
    inf_soup.raw_triangles = {make_tri({0, 0, 0}, {1, 0, 0}, {0, std::numeric_limits<float>::infinity(), 0})};
    const auto r_inf = audit_soup(inf_soup, 1);
    CHECK(r_inf.defects.non_finite);
    CHECK(!r_inf.defects.is_watertight_and_clean());
}

void test_clean_and_inverted_cube() {
    Soup clean_cube;
    clean_cube.raw_triangles = make_box(0.0f, 0.0f, 0.0f, 10.0f, 10.0f, 10.0f, false);
    const auto r = audit_soup(clean_cube, 1);
    const auto& d = r.defects;
    CHECK(d.is_watertight_and_clean());
    CHECK(d.triangles == 12);
    CHECK(d.vertices == 8);
    CHECK(d.open_edges == 0);
    CHECK(d.non_manifold_edges == 0);
    CHECK(d.degenerate_faces == 0);
    CHECK(d.collapsed_index_faces == 0);
    CHECK(d.collinear_faces == 0);
    CHECK(d.duplicate_faces == 0);
    CHECK(d.misoriented_edges == 0);
    CHECK(d.non_manifold_vertices == 0);
    CHECK(d.self_intersecting_pairs == 0);
    CHECK(d.self_intersecting_faces == 0);
    CHECK(d.shells == 1);
    CHECK(d.manifold_shells == 1);
    CHECK(d.inverted_shells == 0);
    CHECK(std::abs(d.area_mm2 - 600.0) < 1e-6);
    CHECK(std::abs(d.signed_volume_mm3 - 1000.0) < 1e-6);
    CHECK(std::abs(d.bbox_diagonal_mm - std::sqrt(300.0)) < 1e-6);

    // Inverted cube
    Soup inv_cube;
    inv_cube.raw_triangles = make_box(0.0f, 0.0f, 0.0f, 10.0f, 10.0f, 10.0f, true);
    const auto r_inv = audit_soup(inv_cube, 1);
    // Shell orientation is reported separately; an inward shell can be a cavity.
    CHECK(r_inv.defects.is_watertight_and_clean());
    CHECK(r_inv.defects.inverted_shells == 1);
    CHECK(std::abs(r_inv.defects.signed_volume_mm3 + 1000.0) < 1e-6);
}

void test_negative_zero_seam() {
    const float neg_zero = std::bit_cast<float>(0x80000000u);
    const float pos_zero = std::bit_cast<float>(0x00000000u);

    Soup s;
    s.raw_triangles = make_box(pos_zero, pos_zero, pos_zero, 5.0f, 5.0f, 5.0f, false);
    // Replace +0.0f with -0.0f on half of the triangles to create a -0.0f / +0.0f seam
    for (size_t i = 0; i < s.raw_triangles.size(); i += 2) {
        for (int c = 0; c < 3; ++c) {
            for (int k = 0; k < 3; ++k) {
                if (s.raw_triangles[i].v[c][k] == 0.0f) {
                    s.raw_triangles[i].v[c][k] = neg_zero;
                }
            }
        }
    }
    const auto r = audit_soup(s, 1);
    CHECK(r.defects.vertices == 8);
    CHECK(r.defects.open_edges == 0);
    CHECK(r.defects.is_watertight_and_clean());
}

void test_pinched_vertex_and_tjunction_edge() {
    // Two outward-oriented tetrahedra kissing ONLY at shared apex (0,0,0)
    Soup two_cones;
    auto t1 = make_tetra({0, 0, 0}, {2, 0, 1}, {0, 2, 1}, {0, 0, 3});
    auto t2 = make_tetra({0, 0, 0}, {-2, 0, -1}, {0, -2, -1}, {0, 0, -3});
    two_cones.raw_triangles.insert(two_cones.raw_triangles.end(), t1.begin(), t1.end());
    two_cones.raw_triangles.insert(two_cones.raw_triangles.end(), t2.begin(), t2.end());

    const auto r_cones = audit_soup(two_cones, 1);
    CHECK(r_cones.defects.open_edges == 0);
    CHECK(r_cones.defects.non_manifold_edges == 0);
    CHECK(r_cones.defects.non_manifold_vertices == 1);
    CHECK(r_cones.defects.shells == 1);          // vertex-connected: 1 shell
    CHECK(r_cones.defects.manifold_shells == 2); // 2-face edge-connected: 2 sheets
    CHECK(r_cones.defects.self_intersecting_pairs == 0);
    CHECK(!r_cones.defects.is_watertight_and_clean());

    // 3-face non-manifold edge (cube + internal fin sharing edge (0,0,0)-(10,0,0))
    Soup fin_soup;
    fin_soup.raw_triangles = make_box(0, 0, 0, 10, 10, 10, false);
    fin_soup.raw_triangles.push_back(make_tri({0, 0, 0}, {10, 0, 0}, {5, 5, 5}));
    const auto r_fin = audit_soup(fin_soup, 1);
    CHECK(r_fin.defects.non_manifold_edges == 1);
    CHECK(r_fin.defects.open_edges == 2);
    CHECK(r_fin.defects.self_intersecting_pairs == 0);
}

void test_collinear_collapsed_duplicate() {
    Soup s;
    s.raw_triangles = make_box(0, 0, 0, 10, 10, 10, false);
    // 1. Add a combinatorially collapsed sliver along manifold edge (0,0,10)-(10,0,10) (not touched by face 0)
    s.raw_triangles.push_back(make_tri({0, 0, 10}, {0, 0, 10}, {10, 0, 10}));
    // 2. Add an exact collinear non-collapsed zero-area needle with distinct vertices
    s.raw_triangles.push_back(make_tri({20, 0, 0}, {21, 0, 0}, {22, 0, 0}));
    // 3. Add an exact duplicate of face 0
    s.raw_triangles.push_back(s.raw_triangles[0]);

    const auto r = audit_soup(s, 1);
    CHECK(r.defects.collapsed_index_faces == 1);
    CHECK(r.defects.collinear_faces == 1);
    CHECK(r.defects.degenerate_faces == 2);
    CHECK(r.defects.duplicate_faces == 1);
    CHECK(r.defects.self_intersecting_pairs == 0); // exact duplicate face is not counted as crossing

}

void test_self_intersection_cases() {
    // (a) Edge-sharing clean coplanar faces (opposite sides of shared edge) -> 0 crossings
    {
        Soup s;
        s.raw_triangles = {
            make_tri({0, 0, 0}, {2, 0, 0}, {0, 2, 0}),
            make_tri({2, 0, 0}, {0, 0, 0}, {0, -2, 0}),
        };
        const auto r = audit_soup(s, 1);
        CHECK(r.defects.self_intersecting_pairs == 0);
        CHECK(r.defects.self_intersecting_faces == 0);
    }

    // (b) Edge-sharing FOLDED coplanar faces (same side of shared edge) -> 1 pair, 2 faces
    {
        Soup s;
        s.raw_triangles = {
            make_tri({0, 0, 0}, {2, 0, 0}, {0, 2, 0}),
            make_tri({0, 0, 0}, {2, 0, 0}, {0.5f, 0.5f, 0.0f}),
        };
        const auto r = audit_soup(s, 1);
        CHECK(r.defects.self_intersecting_pairs == 1);
        CHECK(r.defects.self_intersecting_faces == 2);
    }

    // (c) 1 shared vertex: clean kissing vs opposite-edge piercing vs coplanar overlap
    {
        Soup clean_1v;
        clean_1v.raw_triangles = {
            make_tri({0, 0, 0}, {2, 0, 0}, {0, 2, 0}),
            make_tri({0, 0, 0}, {-2, 0, 0}, {0, -2, 1}),
        };
        CHECK(audit_soup(clean_1v, 1).defects.self_intersecting_pairs == 0);

        Soup pierce_1v;
        pierce_1v.raw_triangles = {
            make_tri({0, 0, 0}, {2, 0, 0}, {0, 2, 0}),
            make_tri({0, 0, 0}, {0.5f, 0.5f, -1.0f}, {0.5f, 0.5f, 1.0f}),
        };
        const auto r_p1 = audit_soup(pierce_1v, 1);
        CHECK(r_p1.defects.self_intersecting_pairs == 1);
        CHECK(r_p1.defects.self_intersecting_faces == 2);

        Soup coplanar_1v;
        coplanar_1v.raw_triangles = {
            make_tri({0, 0, 0}, {1, 0, 0}, {0, 1, 0}),
            make_tri({0, 0, 0}, {5, 1, 0}, {1, 5, 0}),
        };
        const auto r_c1 = audit_soup(coplanar_1v, 1);
        CHECK(r_c1.defects.self_intersecting_pairs == 1);
        CHECK(r_c1.defects.self_intersecting_faces == 2);
    }

    // (d) 0 shared vertices: piercing non-adjacent triangle
    {
        Soup pierce_0v;
        pierce_0v.raw_triangles = {
            make_tri({0, 0, 0}, {4, 0, 0}, {0, 4, 0}),
            make_tri({1, 1, -2}, {1, 1, 2}, {3, 1, 0}),
        };
        const auto r = audit_soup(pierce_0v, 1);
        CHECK(r.defects.self_intersecting_pairs == 1);
        CHECK(r.defects.self_intersecting_faces == 2);
    }
}

void test_thread_determinism() {
    // Build a synthetic mesh > 10,000 triangles exercising all parallel TBB thresholds
    Soup big;
    big.raw_triangles.reserve(12500);

    // 1000 disjoint/grid boxes = 12,000 triangles
    for (int ix = 0; ix < 10; ++ix) {
        for (int iy = 0; iy < 10; ++iy) {
            for (int iz = 0; iz < 10; ++iz) {
                const float bx = static_cast<float>(ix) * 3.0f;
                const float by = static_cast<float>(iy) * 3.0f;
                const float bz = static_cast<float>(iz) * 3.0f;
                const bool inv = ((ix + iy + iz) == 7);
                auto box = make_box(bx, by, bz, bx + 1.5f, by + 1.5f, bz + 1.5f, inv);
                if (ix == 0 && iy == 0 && iz == 0) {
                    // Inject -0.0f on first box
                    box[0].v[0][0] = std::bit_cast<float>(0x80000000u);
                }
                if (ix == 3 && iy == 4 && iz == 5) {
                    // Unwelded 5e-4 mm seam on one box
                    for (int c = 0; c < 3; ++c) {
                        box[2].v[c][2] += 5e-4f;
                        box[3].v[c][2] += 5e-4f;
                    }
                }
                big.raw_triangles.insert(big.raw_triangles.end(), box.begin(), box.end());
            }
        }
    }

    // Add intersecting pair, collinear face, collapsed face, duplicate face, and 3-face fin
    big.raw_triangles.push_back(make_tri({0.2f, 0.2f, -0.5f}, {0.2f, 0.2f, 2.0f}, {1.2f, 0.5f, 0.5f}));
    big.raw_triangles.push_back(make_tri({50.0f, 0.0f, 0.0f}, {51.0f, 0.0f, 0.0f}, {52.0f, 0.0f, 0.0f}));
    big.raw_triangles.push_back(make_tri({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.5f, 0.0f, 0.0f}));
    big.raw_triangles.push_back(big.raw_triangles[24]);
    big.raw_triangles.push_back(make_tri({3.0f, 0.0f, 0.0f}, {4.5f, 0.0f, 0.0f}, {3.75f, 0.75f, 0.75f}));

    const AuditOutput r1 = audit_soup(big, 1);
    const AuditOutput r8 = audit_soup(big, 8);

    // Exact bit-for-bit equality check on every field (except audit_seconds)
    CHECK(r1.defects.triangles == r8.defects.triangles);
    CHECK(r1.defects.vertices == r8.defects.vertices);
    CHECK(r1.defects.open_edges == r8.defects.open_edges);
    CHECK(r1.defects.non_manifold_edges == r8.defects.non_manifold_edges);
    CHECK(r1.defects.degenerate_faces == r8.defects.degenerate_faces);
    CHECK(r1.defects.collapsed_index_faces == r8.defects.collapsed_index_faces);
    CHECK(r1.defects.collinear_faces == r8.defects.collinear_faces);
    CHECK(r1.defects.duplicate_faces == r8.defects.duplicate_faces);
    CHECK(r1.defects.misoriented_edges == r8.defects.misoriented_edges);
    CHECK(r1.defects.non_manifold_vertices == r8.defects.non_manifold_vertices);
    CHECK(r1.defects.self_intersecting_pairs == r8.defects.self_intersecting_pairs);
    CHECK(r1.defects.self_intersecting_faces == r8.defects.self_intersecting_faces);
    CHECK(r1.defects.shells == r8.defects.shells);
    CHECK(r1.defects.manifold_shells == r8.defects.manifold_shells);
    CHECK(r1.defects.inverted_shells == r8.defects.inverted_shells);
    CHECK(std::bit_cast<uint64_t>(r1.defects.area_mm2) == std::bit_cast<uint64_t>(r8.defects.area_mm2));
    CHECK(std::bit_cast<uint64_t>(r1.defects.signed_volume_mm3) ==
          std::bit_cast<uint64_t>(r8.defects.signed_volume_mm3));
    CHECK(r1.defects.bbox_min == r8.defects.bbox_min);
    CHECK(r1.defects.bbox_max == r8.defects.bbox_max);
    CHECK(std::bit_cast<uint64_t>(r1.defects.bbox_diagonal_mm) ==
          std::bit_cast<uint64_t>(r8.defects.bbox_diagonal_mm));

}

} // namespace

int main() {
    test_empty_and_non_finite();
    test_clean_and_inverted_cube();
    test_negative_zero_seam();
    test_pinched_vertex_and_tjunction_edge();
    test_collinear_collapsed_duplicate();
    test_self_intersection_cases();
    test_thread_determinism();

    std::cout << "[test_audit] passed\n";
    return 0;
}
