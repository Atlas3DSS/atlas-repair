// End-to-end repair tests on generated geometry.

#include "atlas_repair/audit.hpp"
#include "atlas_repair/io.hpp"
#include "atlas_repair/pipeline.hpp"
#include "repair/mesh.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <vector>

using namespace atlas_repair;

namespace {

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::cerr << "CHECK FAILED at " << __FILE__ << ":" << __LINE__ << ": " #cond << "\n"; \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (0)

using P = std::array<float, 3>;
using Tris = std::vector<Tri3f>;

const double kPi = 3.14159265358979323846;

Tri3f tri(P a, P b, P c) { return Tri3f{{{a, b, c}}}; }

Tris make_box(float x0, float y0, float z0, float x1, float y1, float z1, bool invert = false) {
    const P v[8] = {
        {x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0},
        {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1},
    };
    const int idx[12][3] = {
        {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}, {0, 1, 5}, {0, 5, 4},
        {2, 3, 7}, {2, 7, 6}, {1, 2, 6}, {1, 6, 5}, {3, 0, 4}, {3, 4, 7},
    };
    Tris out;
    for (const auto& f : idx) {
        out.push_back(invert ? tri(v[f[0]], v[f[2]], v[f[1]]) : tri(v[f[0]], v[f[1]], v[f[2]]));
    }
    return out;
}

void append(Tris& dst, const Tris& src) { dst.insert(dst.end(), src.begin(), src.end()); }

// Rotates about the axis (1, 2, 3) and then translates. Rotation preserves volume.
Tris transformed(Tris t, double angle, P shift) {
    const double n = std::sqrt(14.0);
    const double ux = 1.0 / n, uy = 2.0 / n, uz = 3.0 / n;
    const double c = std::cos(angle), s = std::sin(angle), k = 1.0 - c;
    const double m[3][3] = {
        {c + ux * ux * k, ux * uy * k - uz * s, ux * uz * k + uy * s},
        {uy * ux * k + uz * s, c + uy * uy * k, uy * uz * k - ux * s},
        {uz * ux * k - uy * s, uz * uy * k + ux * s, c + uz * uz * k},
    };
    for (Tri3f& f : t) {
        for (P& p : f.v) {
            const double x = p[0], y = p[1], z = p[2];
            p = {static_cast<float>(m[0][0] * x + m[0][1] * y + m[0][2] * z + shift[0]),
                 static_cast<float>(m[1][0] * x + m[1][1] * y + m[1][2] * z + shift[1]),
                 static_cast<float>(m[2][0] * x + m[2][1] * y + m[2][2] * z + shift[2])};
        }
    }
    return t;
}

Tris make_icosphere(P centre, float radius, int subdivisions) {
    const float t = (1.0f + std::sqrt(5.0f)) / 2.0f;
    std::vector<std::array<double, 3>> verts = {
        {-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
        {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1},
    };
    std::vector<std::array<int, 3>> faces = {
        {0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4},
        {11, 10, 2}, {10, 7, 6}, {7, 1, 8}, {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8},
        {3, 8, 9}, {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1},
    };
    auto normalise = [](std::array<double, 3>& p) {
        const double len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        for (double& x : p) x /= len;
    };
    for (auto& p : verts) normalise(p);
    for (int s = 0; s < subdivisions; ++s) {
        std::map<std::pair<int, int>, int> midpoint;
        auto mid = [&](int a, int b) {
            const auto key = std::minmax(a, b);
            auto it = midpoint.find(key);
            if (it != midpoint.end()) return it->second;
            std::array<double, 3> p = {(verts[a][0] + verts[b][0]) / 2, (verts[a][1] + verts[b][1]) / 2,
                                       (verts[a][2] + verts[b][2]) / 2};
            normalise(p);
            verts.push_back(p);
            return midpoint[key] = static_cast<int>(verts.size()) - 1;
        };
        std::vector<std::array<int, 3>> next;
        for (const auto& f : faces) {
            const int ab = mid(f[0], f[1]), bc = mid(f[1], f[2]), ca = mid(f[2], f[0]);
            next.push_back({f[0], ab, ca});
            next.push_back({f[1], bc, ab});
            next.push_back({f[2], ca, bc});
            next.push_back({ab, bc, ca});
        }
        faces.swap(next);
    }
    auto place = [&](int i) {
        return P{static_cast<float>(centre[0] + radius * verts[i][0]), static_cast<float>(centre[1] + radius * verts[i][1]),
                 static_cast<float>(centre[2] + radius * verts[i][2])};
    };
    Tris out;
    for (const auto& f : faces) out.push_back(tri(place(f[0]), place(f[1]), place(f[2])));
    return out;
}

struct TempDir {
    std::filesystem::path dir;
    TempDir() {
        dir = std::filesystem::temp_directory_path() /
              ("atlas_repair_test_repair_" + std::to_string(std::random_device{}()));
        std::filesystem::create_directories(dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

int g_case = 0;

struct Run {
    PipelineResult res;
    Tris out;
    const DefectCounts& before() const { return res.audit_before.defects; }
    const DefectCounts& after() const { return res.audit_after.defects; }
};

Run run(const TempDir& tmp, const Tris& input, Mode mode, int threads = 4) {
    const std::string stem = "case" + std::to_string(g_case++);
    PipelineRequest req;
    req.input_path = tmp.dir / (stem + ".stl");
    write_binary_stl(req.input_path, input);
    req.options.mode = mode;
    req.options.threads = threads;
    if (mode != Mode::Audit) req.output_path = tmp.dir / (stem + "_out.stl");
    req.report_path = tmp.dir / (stem + ".json");
    Run r;
    r.res = run_pipeline(req);
    if (r.res.exit_code == 1) {
        std::cerr << "pipeline error: " << r.res.error_message << "\n";
    }
    if (r.res.output_written) {
        r.out = load_mesh(*req.output_path).raw_triangles;
        // The file on disk must audit exactly as the pipeline reported.
        Soup s;
        s.raw_triangles = r.out;
        const DefectCounts d = audit_soup(s, threads).defects;
        CHECK(d.triangles == r.after().triangles);
        CHECK(d.is_watertight_and_clean() == r.res.clean);
    }
    return r;
}

bool near(double a, double b, double tol) { return std::fabs(a - b) <= tol; }

void test_clean_input_is_written_back_unchanged(const TempDir& tmp) {
    const Tris cube = make_box(0, 0, 0, 10, 10, 10);
    const Run r = run(tmp, cube, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "none");
    CHECK(r.out.size() == cube.size());
    for (size_t i = 0; i < cube.size(); ++i) CHECK(r.out[i].v == cube[i].v);
}

void test_hole_is_capped(const TempDir& tmp) {
    Tris cube = make_box(0, 0, 0, 10, 10, 10);
    cube.erase(cube.begin() + 2, cube.begin() + 4); // remove the +z face
    const Run r = run(tmp, cube, Mode::Standard);
    CHECK(r.before().open_edges == 4);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "standard");
    CHECK(r.after().triangles == 12);
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
    // No existing vertex moves; the new face is reported as a closed hole instead.
    CHECK(r.res.surface_moved_max_mm == 0.0);
    CHECK(r.res.holes_closed == 1);
    CHECK(near(r.res.largest_hole_span_mm, std::sqrt(200.0), 1e-4));
}

void test_flipped_faces_are_reoriented(const TempDir& tmp) {
    Tris cube = make_box(0, 0, 0, 10, 10, 10);
    for (int f : {1, 6, 9}) std::swap(cube[f].v[1], cube[f].v[2]);
    const Run r = run(tmp, cube, Mode::Standard);
    CHECK(r.before().misoriented_edges > 0);
    CHECK(r.res.exit_code == 0);
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
}

void test_inside_out_model_is_turned(const TempDir& tmp) {
    const Run r = run(tmp, make_box(0, 0, 0, 10, 10, 10, true), Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "standard");
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
}

void test_cavity_is_kept(const TempDir& tmp) {
    Tris hollow = make_box(0, 0, 0, 10, 10, 10);
    append(hollow, make_box(2, 2, 2, 8, 8, 8, true));
    for (Mode mode : {Mode::Auto, Mode::Union}) {
        const Run r = run(tmp, hollow, mode);
        CHECK(r.res.exit_code == 0);
        CHECK(r.after().shells == 2);
        CHECK(near(r.after().signed_volume_mm3, 1000.0 - 216.0, 1e-6));
    }
    // An inside-out hollow model is the same shape with every face reversed.
    Tris reversed = make_box(0, 0, 0, 10, 10, 10, true);
    append(reversed, make_box(2, 2, 2, 8, 8, 8, false));
    const Run r = run(tmp, reversed, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(near(r.after().signed_volume_mm3, 1000.0 - 216.0, 1e-6));
}

void test_cavities_can_be_filled_and_thin_sheets_are_reported(const TempDir& tmp) {
    Tris hollow = make_box(0, 0, 0, 10, 10, 10);
    append(hollow, make_box(2, 2, 2, 8, 8, 8, true));

    PipelineRequest req;
    req.input_path = tmp.dir / "hollow.stl";
    write_binary_stl(req.input_path, hollow);
    req.output_path = tmp.dir / "hollow_filled.stl";
    req.options.mode = Mode::Union;
    req.options.threads = 4;
    req.options.fill_cavities = true;
    const PipelineResult filled = run_pipeline(req);
    CHECK(filled.exit_code == 0);
    CHECK(filled.audit_after.defects.shells == 1);
    CHECK(near(filled.audit_after.defects.signed_volume_mm3, 1000.0, 1e-6));

    // A single open square hovering 5 mm above a box encloses nothing. The standard
    // step caps it with its own mirror image, and the union then has nothing to keep.
    Tris scene = make_box(0, 0, 0, 10, 10, 10);
    scene.push_back(tri({2, 2, 15}, {8, 2, 15}, {8, 8, 15}));
    scene.push_back(tri({2, 2, 15}, {8, 8, 15}, {2, 8, 15}));
    const Run r = run(tmp, scene, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "union");
    CHECK(r.after().triangles == 12);
    CHECK(r.res.input_samples_outside == 6); // 4 corners and 2 face centroids
    CHECK(near(r.res.input_outside_max_mm, 5.0, 1e-6));
}

void test_doubled_skin_is_reduced_to_one(const TempDir& tmp) {
    Tris twice = make_box(0, 0, 0, 10, 10, 10);
    append(twice, make_box(0, 0, 0, 10, 10, 10));
    const Run r = run(tmp, twice, Mode::Auto);
    CHECK(r.before().duplicate_faces == 12);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().triangles == 12);
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
}

void test_t_junction_is_resolved(const TempDir& tmp) {
    // The -y face of the box is split at the midpoint of its top edge; the +z face is not.
    Tris cube = make_box(0, 0, 0, 10, 10, 10);
    cube.erase(cube.begin() + 4, cube.begin() + 6);
    const P a{0, 0, 0}, b{10, 0, 0}, c{10, 0, 10}, d{0, 0, 10}, m{5, 0, 10};
    cube.push_back(tri(a, b, c));
    cube.push_back(tri(a, c, m));
    cube.push_back(tri(a, m, d));
    const Run r = run(tmp, cube, Mode::Standard);
    CHECK(r.before().open_edges == 3);
    CHECK(r.res.exit_code == 0);
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
}

void test_overlapping_boxes_become_one_solid(const TempDir& tmp) {
    Tris two = make_box(0, 0, 0, 10, 10, 10);
    append(two, make_box(5, 5, 5, 15, 15, 15));
    const Run r = run(tmp, two, Mode::Auto);
    CHECK(r.before().self_intersecting_pairs > 0);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "union");
    CHECK(r.after().shells == 1);
    CHECK(near(r.after().signed_volume_mm3, 2000.0 - 125.0, 1e-6));
    CHECK(r.res.deviation_max_mm < 1e-6);
}

void test_boxes_sharing_a_wall_lose_the_wall(const TempDir& tmp) {
    // The two coincident walls are triangulated along different diagonals.
    Tris two = make_box(0, 0, 0, 10, 10, 10);
    append(two, make_box(10, 0, 0, 20, 10, 10));
    const Run r = run(tmp, two, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "union");
    CHECK(r.after().shells == 1);
    CHECK(near(r.after().signed_volume_mm3, 2000.0, 1e-6));
}

void test_solid_inside_solid_is_absorbed(const TempDir& tmp) {
    Tris nested = make_box(0, 0, 0, 10, 10, 10);
    append(nested, make_box(3, 3, 3, 7, 7, 7));
    const Run r = run(tmp, nested, Mode::Union);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().triangles == 12);
    CHECK(near(r.after().signed_volume_mm3, 1000.0, 1e-6));
}

void test_model_with_supports(const TempDir& tmp) {
    // A slab on a grid of square columns that reach into it, with a raft the columns stand in.
    Tris scene = make_box(0, 0, 10, 40, 40, 16);
    append(scene, make_box(-2, -2, 0, 42, 42, 1));
    double expected = 40.0 * 40.0 * 6.0 + 44.0 * 44.0 * 1.0;
    for (int ix = 0; ix < 6; ++ix) {
        for (int iy = 0; iy < 6; ++iy) {
            const float x = 3.0f + 6.5f * ix, y = 3.0f + 6.5f * iy;
            append(scene, make_box(x, y, 0.5f, x + 1.5f, y + 1.5f, 11.25f));
            expected += 1.5 * 1.5 * 9.0; // only the part between raft top (1) and slab bottom (10) is new
        }
    }
    const Run r = run(tmp, scene, Mode::Auto);
    CHECK(r.before().shells == 38);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "union");
    CHECK(r.after().shells == 1);
    CHECK(near(r.after().signed_volume_mm3, expected, 1e-3));
    CHECK(r.res.deviation_max_mm < 1e-4);
}

void test_edge_and_vertex_contacts_are_separated(const TempDir& tmp) {
    Tris edge = make_box(0, 0, 0, 10, 10, 10);
    append(edge, make_box(10, 10, 0, 20, 20, 10));
    Run r = run(tmp, edge, Mode::Auto);
    CHECK(r.before().non_manifold_edges == 1);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().shells == 2);
    // Four corner copies each move about half a micron into their box.
    CHECK(near(r.after().signed_volume_mm3, 2000.0, 0.5));
    CHECK(r.after().signed_volume_mm3 < 2000.0);
    CHECK(r.res.deviation_max_mm < 2e-3);

    Tris vertex = make_box(0, 0, 0, 10, 10, 10);
    append(vertex, make_box(10, 10, 10, 20, 20, 20));
    r = run(tmp, vertex, Mode::Auto);
    CHECK(r.before().non_manifold_vertices == 1);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().shells == 2);
    CHECK(r.res.deviation_max_mm < 2e-3);
}

void test_rotated_boxes_in_general_position(const TempDir& tmp) {
    // Nothing is axis-aligned, so intersection points are not representable in float32
    // and the result has to survive rounding.
    Tris scene;
    for (int i = 0; i < 6; ++i) {
        append(scene, transformed(make_box(-5, -4, -3, 5, 4, 3), 0.37 + 0.61 * i,
                                  P{1.3f * i, 0.9f * i - 2.0f, 0.4f * i}));
    }
    const Run r = run(tmp, scene, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.res.applied == "union");
    CHECK(r.after().shells == 1);
    const double one = 10.0 * 8.0 * 6.0;
    CHECK(r.after().signed_volume_mm3 > one);
    CHECK(r.after().signed_volume_mm3 < 6.0 * one);
    CHECK(r.res.deviation_max_mm < 1e-3);
}

void test_overlapping_spheres(const TempDir& tmp) {
    Tris scene = make_icosphere(P{0, 0, 0}, 5.0f, 3);
    append(scene, make_icosphere(P{6, 0.31f, 0.17f}, 5.0f, 3));
    Soup one;
    one.raw_triangles = make_icosphere(P{0, 0, 0}, 5.0f, 3);
    const double sphere = audit_soup(one, 1).defects.signed_volume_mm3;
    const double d = std::sqrt(36.0 + 0.31 * 0.31 + 0.17 * 0.17);
    const double lens = kPi / 12.0 * (4.0 * 5.0 + d) * (2.0 * 5.0 - d) * (2.0 * 5.0 - d);

    const Run r = run(tmp, scene, Mode::Auto);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().shells == 1);
    // The lens formula is for true spheres; the faceted ones are slightly smaller.
    CHECK(near(r.after().signed_volume_mm3, 2.0 * sphere - lens, 0.03 * sphere));
    CHECK(r.res.deviation_max_mm < 1e-3);
}

void test_self_intersecting_shell(const TempDir& tmp) {
    // One corner of the box is dragged out through the opposite side.
    Tris cube = make_box(0, 0, 0, 10, 10, 10);
    for (Tri3f& f : cube) {
        for (P& p : f.v) {
            if (p == P{10, 10, 10}) p = P{-6.5f, 3.25f, -4.75f};
        }
    }
    const Run r = run(tmp, cube, Mode::Auto);
    CHECK(r.before().self_intersecting_pairs > 0);
    CHECK(r.res.exit_code == 0);
    CHECK(r.after().signed_volume_mm3 > 0.0);
}

void test_thread_count_does_not_change_the_result(const TempDir& tmp) {
    Tris scene;
    for (int i = 0; i < 4; ++i) {
        append(scene, transformed(make_box(-5, -4, -3, 5, 4, 3), 0.2 + 0.9 * i, P{1.1f * i, 0.5f * i, 0.3f * i}));
    }
    const Run a = run(tmp, scene, Mode::Union, 1);
    const Run b = run(tmp, scene, Mode::Union, 4);
    CHECK(a.res.exit_code == 0 && b.res.exit_code == 0);
    CHECK(a.after().triangles == b.after().triangles);
    CHECK(a.after().vertices == b.after().vertices);
    CHECK(near(a.after().signed_volume_mm3, b.after().signed_volume_mm3, 1e-9));
    // The files are the same byte for byte.
    CHECK(a.out.size() == b.out.size());
    for (size_t i = 0; i < a.out.size(); ++i) CHECK(a.out[i].v == b.out[i].v);
    CHECK(a.res.output_sha256 == b.res.output_sha256);
}

// --- Holes with curved rims -------------------------------------------------------------

// A solid of revolution-like "puck": a top surface z = height(x, y) over the ring between
// radius 10 and 20, a wall down to z = -10 and a flat bottom. The middle of the top is
// missing, which leaves one hole with `k` edges whose rim follows the top surface.
template <class Height>
Tris make_puck_with_hole(int k, Height height, P shift = P{0, 0, 0}) {
    std::vector<double> radii{10.0};
    for (double step = 2.0 * kPi * 10.0 / k; radii.back() + step < 20.0 - 1e-9; step *= 1.6) radii.push_back(radii.back() + step);
    radii.push_back(20.0);
    auto top = [&](size_t ring, int i) {
        const double a = 2.0 * kPi * (i % k) / k;
        const double x = radii[ring] * std::cos(a), y = radii[ring] * std::sin(a);
        return P{static_cast<float>(x + shift[0]), static_cast<float>(y + shift[1]), static_cast<float>(height(x, y) + shift[2])};
    };
    Tris out;
    for (size_t ring = 0; ring + 1 < radii.size(); ++ring) {
        for (int i = 0; i < k; ++i) {
            out.push_back(tri(top(ring, i), top(ring + 1, i), top(ring + 1, i + 1)));
            out.push_back(tri(top(ring, i), top(ring + 1, i + 1), top(ring, i + 1)));
        }
    }
    const size_t last = radii.size() - 1;
    auto low = [&](int i) {
        P p = top(last, i);
        p[2] = -10.0f + shift[2];
        return p;
    };
    const P centre{shift[0], shift[1], -10.0f + shift[2]};
    for (int i = 0; i < k; ++i) {
        out.push_back(tri(top(last, i), low(i), low(i + 1)));
        out.push_back(tri(top(last, i), low(i + 1), top(last, i + 1)));
        out.push_back(tri(centre, low(i + 1), low(i)));
    }
    return out;
}

// An upright tube of radius 10, closed at the bottom, whose open top rim rises and falls.
Tris make_tube_with_wavy_rim(int k, P shift = P{0, 0, 0}) {
    auto at = [&](int i, bool upper) {
        const double a = 2.0 * kPi * (i % k) / k;
        const double z = upper ? 10.0 + 2.0 * std::sin(4.0 * a) : 0.0;
        return P{static_cast<float>(10.0 * std::cos(a) + shift[0]), static_cast<float>(10.0 * std::sin(a) + shift[1]),
                 static_cast<float>(z + shift[2])};
    };
    const P centre{shift[0], shift[1], shift[2]};
    Tris out;
    for (int i = 0; i < k; ++i) {
        out.push_back(tri(at(i, false), at(i + 1, false), at(i + 1, true)));
        out.push_back(tri(at(i, false), at(i + 1, true), at(i, true)));
        out.push_back(tri(centre, at(i + 1, false), at(i, false)));
    }
    return out;
}

// A closed cylinder of radius 10 with a window in its wall that runs three quarters of
// the way round. No plane sees the whole rim of that window without it folding over.
Tris make_cylinder_with_wrapped_window(int n, P shift = P{0, 0, 0}) {
    const double zs[] = {0.0, 10.0, 12.0, 14.0, 16.0, 18.0, 20.0, 30.0};
    const int rows = 7;
    auto at = [&](int i, double z) {
        const double a = 2.0 * kPi * (i % n) / n;
        return P{static_cast<float>(10.0 * std::cos(a) + shift[0]), static_cast<float>(10.0 * std::sin(a) + shift[1]),
                 static_cast<float>(z + shift[2])};
    };
    Tris out;
    for (int j = 0; j < rows; ++j) {
        for (int i = 0; i < n; ++i) {
            if (j >= 1 && j <= 5 && i < (3 * n) / 4) continue;
            out.push_back(tri(at(i, zs[j]), at(i + 1, zs[j]), at(i + 1, zs[j + 1])));
            out.push_back(tri(at(i, zs[j]), at(i + 1, zs[j + 1]), at(i, zs[j + 1])));
        }
    }
    const P bottom{shift[0], shift[1], shift[2]}, top{shift[0], shift[1], static_cast<float>(30.0 + shift[2])};
    for (int i = 0; i < n; ++i) {
        out.push_back(tri(bottom, at(i + 1, 0.0), at(i, 0.0)));
        out.push_back(tri(top, at(i, 30.0), at(i + 1, 30.0)));
    }
    return out;
}

double dome_height(double x, double y) { return std::sqrt(1600.0 - (x - 12.0) * (x - 12.0) - y * y) - 30.0; }
double saddle_height(double x, double y) { return 0.02 * (x * x - y * y); }
double centred_dome_height(double x, double y) { return std::sqrt(1600.0 - x * x - y * y) - 30.0; }

// How the standard step closed the holes.
uint64_t fills(const Run& r, const char* method) {
    uint64_t total = 0;
    for (const StepRecord& step : r.res.steps) {
        if (step.name == "standard" && step.changed.contains("fill_methods")) {
            total += step.changed["fill_methods"].value(method, uint64_t{0});
        }
    }
    return total;
}

uint64_t step_total(const Run& r, const char* key) {
    uint64_t total = 0;
    for (const StepRecord& step : r.res.steps) {
        if (step.name == "standard") total += step.changed.value(key, uint64_t{0});
    }
    return total;
}

std::array<P, 3> rotated_to_smallest(const Tri3f& t) {
    int first = 0;
    for (int c = 1; c < 3; ++c) {
        if (t.v[c] < t.v[first]) first = c;
    }
    return {t.v[first], t.v[(first + 1) % 3], t.v[(first + 2) % 3]};
}

// The triangles of `output` that are not in `input`; fails if an input triangle is gone.
Tris added_triangles(const Tris& input, const Tris& output) {
    std::vector<std::array<P, 3>> in;
    for (const Tri3f& t : input) in.push_back(rotated_to_smallest(t));
    std::sort(in.begin(), in.end());
    Tris added;
    size_t kept = 0;
    for (const Tri3f& t : output) {
        if (std::binary_search(in.begin(), in.end(), rotated_to_smallest(t))) {
            ++kept;
        } else {
            added.push_back(t);
        }
    }
    CHECK(kept == input.size());
    return added;
}

template <class Height>
double largest_distance_above_or_below(const Tris& patch, Height height) {
    double worst = 0.0;
    for (const Tri3f& t : patch) {
        double cx = 0, cy = 0, cz = 0;
        for (const P& p : t.v) {
            worst = std::max(worst, std::fabs(p[2] - height(p[0], p[1])));
            cx += p[0] / 3.0;
            cy += p[1] / 3.0;
            cz += p[2] / 3.0;
        }
        worst = std::max(worst, std::fabs(cz - height(cx, cy)));
    }
    return worst;
}

double smallest_angle_deg(const Tris& patch) {
    double smallest = 180.0;
    for (const Tri3f& t : patch) {
        for (int c = 0; c < 3; ++c) {
            double u[3], w[3], uu = 0, ww = 0, uw = 0;
            for (int a = 0; a < 3; ++a) {
                u[a] = static_cast<double>(t.v[(c + 1) % 3][a]) - t.v[c][a];
                w[a] = static_cast<double>(t.v[(c + 2) % 3][a]) - t.v[c][a];
                uu += u[a] * u[a];
                ww += w[a] * w[a];
                uw += u[a] * w[a];
            }
            smallest = std::min(smallest, std::acos(std::clamp(uw / std::sqrt(uu * ww), -1.0, 1.0)) * 180.0 / kPi);
        }
    }
    return smallest;
}

void test_curved_hole_continues_the_surface(const TempDir& tmp) {
    // The rim lies on a sphere and on a saddle. The surface around it runs on into the
    // hole, so the patch should follow it instead of cutting straight across.
    {
        const Tris input = make_puck_with_hole(96, dome_height);
        const Run r = run(tmp, input, Mode::Standard);
        CHECK(r.before().open_edges == 96);
        CHECK(r.res.exit_code == 0 && r.res.clean);
        CHECK(fills(r, "plate") == 1);
        CHECK(step_total(r, "fill_vertices_added") > 96);
        CHECK(r.res.surface_moved_max_mm == 0.0);
        const Tris patch = added_triangles(input, r.out);
        CHECK(patch.size() == r.out.size() - input.size());
        // Cutting straight across leaves the sphere by 1.19 mm.
        CHECK(largest_distance_above_or_below(patch, dome_height) < 0.2);
        CHECK(smallest_angle_deg(patch) > 10.0);
    }
    {
        const Tris input = make_puck_with_hole(96, saddle_height);
        const Run r = run(tmp, input, Mode::Standard);
        CHECK(r.res.exit_code == 0 && r.res.clean);
        CHECK(fills(r, "plate") == 1);
        CHECK(largest_distance_above_or_below(added_triangles(input, r.out), saddle_height) < 0.1);
    }
}

void test_planar_rim_is_closed_flat(const TempDir& tmp) {
    // The same sphere, but the hole is centred on its axis, so the rim is a planar
    // circle. A planar rim is a cut or a base and gets a flat cap without new vertices.
    const Tris input = make_puck_with_hole(96, centred_dome_height);
    const Run r = run(tmp, input, Mode::Standard);
    CHECK(r.res.exit_code == 0 && r.res.clean);
    CHECK(fills(r, "flat") == 1);
    CHECK(step_total(r, "fill_vertices_added") == 0);
    const Tris patch = added_triangles(input, r.out);
    CHECK(patch.size() == 94);
    const float rim_height = static_cast<float>(centred_dome_height(10.0, 0.0));
    for (const Tri3f& t : patch) {
        for (const P& p : t.v) CHECK(std::fabs(p[2] - rim_height) < 1e-4f);
    }
}

void test_rim_on_upright_walls_gets_a_membrane(const TempDir& tmp) {
    // The walls meet the opening at a right angle, so there is no slope to continue.
    // The patch then passes through the rim only and stays between its low and high points.
    const Tris input = make_tube_with_wavy_rim(96);
    const Run r = run(tmp, input, Mode::Standard);
    CHECK(r.res.exit_code == 0 && r.res.clean);
    CHECK(fills(r, "membrane") == 1);
    CHECK(r.res.surface_moved_max_mm == 0.0);
    for (const Tri3f& t : added_triangles(input, r.out)) {
        for (const P& p : t.v) CHECK(p[2] >= 8.0f - 1e-4f && p[2] <= 12.0f + 1e-4f);
    }
}

void test_wrapped_hole(const TempDir& tmp) {
    // Up to a few thousand edges the rim is bridged by the triangulation of least area,
    // which here puts the missing piece of wall back.
    {
        const Tris input = make_cylinder_with_wrapped_window(64);
        const Run r = run(tmp, input, Mode::Standard);
        CHECK(r.before().open_edges == 2 * 48 + 2 * 5);
        CHECK(r.res.exit_code == 0 && r.res.clean);
        CHECK(fills(r, "search") == 1);
        CHECK(step_total(r, "fill_vertices_added") == 0);
        for (const Tri3f& t : added_triangles(input, r.out)) {
            for (const P& p : t.v) CHECK(near(std::hypot(p[0], p[1]), 10.0, 1e-4));
        }
    }
    // Longer rims are unrolled onto a disc and closed with a membrane, which stays
    // within the rim's convex hull and so inside the cylinder.
    {
        const Tris input = make_cylinder_with_wrapped_window(2048);
        const Run r = run(tmp, input, Mode::Standard);
        CHECK(r.before().open_edges == 2 * 1536 + 2 * 5);
        CHECK(r.res.exit_code == 0 && r.res.clean);
        CHECK(fills(r, "unrolled") == 1);
        CHECK(r.res.surface_moved_max_mm == 0.0);
        for (const Tri3f& t : added_triangles(input, r.out)) {
            for (const P& p : t.v) CHECK(std::hypot(p[0], p[1]) <= 10.0 + 1e-4);
        }
    }
}

void test_patch_that_would_cross_the_model_is_not_used(const TempDir& tmp) {
    // A bar hangs through the middle of the hole. Any surface across the hole crosses
    // it, so the smooth patch is refused and the hole is closed the plain way; the
    // crossing is then left for the union to resolve.
    Tris input = make_puck_with_hole(96, saddle_height);
    append(input, make_box(-1, -1, -5, 1, 1, 5));
    const Run standard = run(tmp, input, Mode::Standard);
    CHECK(standard.after().open_edges == 0);
    CHECK(step_total(standard, "fill_chart_patches_rejected") >= 1);
    CHECK(fills(standard, "search") == 1);
    CHECK(fills(standard, "plate") == 0 && fills(standard, "membrane") == 0);
    CHECK(standard.after().self_intersecting_pairs > 0);
    const Run automatic = run(tmp, input, Mode::Auto);
    CHECK(automatic.res.exit_code == 0 && automatic.res.clean);
}

void test_hole_fill_does_not_depend_on_thread_count(const TempDir& tmp) {
    Tris scene = make_puck_with_hole(96, dome_height);
    append(scene, make_puck_with_hole(80, saddle_height, P{50, 0, 0}));
    append(scene, make_puck_with_hole(64, centred_dome_height, P{100, 0, 0}));
    append(scene, make_tube_with_wavy_rim(72, P{0, 50, 0}));
    append(scene, make_cylinder_with_wrapped_window(64, P{50, 50, 0}));
    append(scene, make_cylinder_with_wrapped_window(2048, P{0, 100, 0}));
    Tris cube = make_box(90, 40, 0, 110, 60, 20);
    cube.erase(cube.begin() + 2, cube.begin() + 4);
    append(scene, cube);
    const Run one = run(tmp, scene, Mode::Standard, 1);
    const Run many = run(tmp, scene, Mode::Standard, 8);
    CHECK(one.res.exit_code == 0 && many.res.exit_code == 0);
    CHECK(one.res.holes_closed == 7 && many.res.holes_closed == 7);
    CHECK(fills(one, "plate") == 2 && fills(one, "flat") == 1 && fills(one, "membrane") == 1 &&
          fills(one, "unrolled") == 1 && fills(one, "search") == 2);
    CHECK(one.out.size() == many.out.size());
    for (size_t i = 0; i < one.out.size(); ++i) CHECK(one.out[i].v == many.out[i].v);
    CHECK(one.res.output_sha256 == many.res.output_sha256);
}

void test_obj_input_and_audit_mode(const TempDir& tmp) {
    const auto obj = tmp.dir / "quads.obj";
    {
        std::ofstream out(obj);
        out << "v 0 0 0\nv 10 0 0\nv 10 10 0\nv 0 10 0\nv 0 0 10\nv 10 0 10\nv 10 10 10\nv 0 10 10\n"
            << "f 1 4 3 2\nf 5 6 7 8\nf 1 2 6 5\nf 3 4 8 7\nf 2 3 7 6\n"; // the -x face is missing
    }
    PipelineRequest audit;
    audit.input_path = obj;
    audit.options.mode = Mode::Audit;
    const PipelineResult a = run_pipeline(audit);
    CHECK(a.exit_code == 2);
    CHECK(!a.output_written);
    CHECK(a.audit_before.defects.open_edges == 4);
    CHECK(a.report_json.at("schema") == "atlas-repair.report.v1");
    CHECK(a.report_json.at("output").is_null());

    PipelineRequest fix;
    fix.input_path = obj;
    fix.output_path = tmp.dir / "quads_fixed.stl";
    fix.options.mode = Mode::Auto;
    const PipelineResult f = run_pipeline(fix);
    CHECK(f.exit_code == 0);
    CHECK(f.report_json.at("clean") == true);
    CHECK(near(f.audit_after.defects.signed_volume_mm3, 1000.0, 1e-6));

    PipelineRequest missing;
    missing.input_path = tmp.dir / "does_not_exist.stl";
    missing.output_path = tmp.dir / "never.stl";
    CHECK(run_pipeline(missing).exit_code == 1);
    CHECK(!std::filesystem::exists(*missing.output_path));
}

void test_contradicting_sliver_splits_are_left_alone() {
    // A sliver is removed by splitting the face across its long edge at the apex.
    repair::IndexedMesh plain;
    plain.vertices = {{0, 0, 0}, {2, 0, 0}, {1, 0.5e-3f, 0}, {1, 1, 0}, {1, -1, 0}};
    plain.faces = {{0, 1, 2}, {1, 0, 4}, {0, 2, 3}, {2, 1, 3}};
    CHECK(repair::resolve_collinear_faces(plain, 1e-3) == 1);
    CHECK(plain.faces.size() == 4);

    // At a height of 1e-3, vertex 2 counts as lying on edge 1-3 and vertex 1 on edge
    // 0-2, but vertex 1 does not lie on edge 0-3. Splitting face 0-3-1 at vertex 2 and
    // its piece 3-2-0 at vertex 1 gives face 0-3-1 again.
    repair::IndexedMesh cluster;
    cluster.vertices = {{0, 0, 0}, {1, 1.2e-3f, 0}, {2, 1.0e-3f, 0}, {3, 0, 0}};
    cluster.faces = {{0, 3, 1}, {1, 3, 2}, {0, 2, 1}};
    const std::vector<repair::Face> before = cluster.faces;
    CHECK(repair::resolve_collinear_faces(cluster, 1e-3) == 0);
    CHECK(cluster.faces == before);
}

} // namespace

int main() {
    TempDir tmp;
    test_clean_input_is_written_back_unchanged(tmp);
    test_hole_is_capped(tmp);
    test_flipped_faces_are_reoriented(tmp);
    test_inside_out_model_is_turned(tmp);
    test_cavity_is_kept(tmp);
    test_cavities_can_be_filled_and_thin_sheets_are_reported(tmp);
    test_doubled_skin_is_reduced_to_one(tmp);
    test_t_junction_is_resolved(tmp);
    test_overlapping_boxes_become_one_solid(tmp);
    test_boxes_sharing_a_wall_lose_the_wall(tmp);
    test_solid_inside_solid_is_absorbed(tmp);
    test_model_with_supports(tmp);
    test_edge_and_vertex_contacts_are_separated(tmp);
    test_rotated_boxes_in_general_position(tmp);
    test_overlapping_spheres(tmp);
    test_self_intersecting_shell(tmp);
    test_thread_count_does_not_change_the_result(tmp);
    test_curved_hole_continues_the_surface(tmp);
    test_planar_rim_is_closed_flat(tmp);
    test_rim_on_upright_walls_gets_a_membrane(tmp);
    test_wrapped_hole(tmp);
    test_patch_that_would_cross_the_model_is_not_used(tmp);
    test_hole_fill_does_not_depend_on_thread_count(tmp);
    test_obj_input_and_audit_mode(tmp);
    test_contradicting_sliver_splits_are_left_alone();
    std::cout << "[test_repair] passed\n";
    return 0;
}
