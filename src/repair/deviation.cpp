#include "repair.hpp"

#include "winding.hpp"

#include <CGAL/AABB_traits_3.h>
#include <CGAL/AABB_tree.h>
#include <CGAL/AABB_triangle_primitive_3.h>
#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_reduce.h>

#include <algorithm>
#include <cmath>
#include <vector>

namespace atlas_repair::repair {

namespace {

using Epick = CGAL::Exact_predicates_inexact_constructions_kernel;
using Triangle = Epick::Triangle_3;
using Primitive = CGAL::AABB_triangle_primitive_3<Epick, std::vector<Triangle>::const_iterator>;
using Tree = CGAL::AABB_tree<CGAL::AABB_traits_3<Epick, Primitive>>;

struct Acc {
    double max_sq = 0.0;
    double max_vertex_sq = 0.0;
    double sum_sq = 0.0;
};

struct Outside {
    uint64_t count = 0;
    double max_sq = 0.0;
};

inline Epick::Point_3 to_point(const Vec3f& p) {
    return Epick::Point_3(p[0], p[1], p[2]);
}

} // namespace

Deviation measure_deviation(const std::vector<Tri3f>& input, const IndexedMesh& output, bool measure_input_outside,
                            const std::vector<Vec3f>* patch_vertices) {
    Deviation result;
    std::vector<Triangle> triangles;
    triangles.reserve(input.size());
    for (const Tri3f& t : input) {
        const Triangle tri(to_point(t.v[0]), to_point(t.v[1]), to_point(t.v[2]));
        if (!tri.is_degenerate()) triangles.push_back(tri);
    }
    if (triangles.empty() || output.faces.empty()) {
        return result;
    }

    // Build everything before the parallel queries; the tree is read-only afterwards.
    Tree tree(triangles.cbegin(), triangles.cend());
    tree.build();
    tree.accelerate_distance_queries();

    const size_t nv = output.vertices.size();
    const size_t nf = output.faces.size();

    // Output vertices that a hole patch put there, found by position.
    std::vector<uint8_t> in_patch(nv, 0);
    if (patch_vertices != nullptr && !patch_vertices->empty()) {
        std::vector<Vec3f> sorted = *patch_vertices;
        std::sort(sorted.begin(), sorted.end());
        for (size_t i = 0; i < nv; ++i) {
            in_patch[i] = std::binary_search(sorted.begin(), sorted.end(), output.vertices[i]) ? 1 : 0;
        }
    }
    auto sample = [&](size_t i) {
        if (i < nv) {
            return to_point(output.vertices[i]);
        }
        const Face& f = output.faces[i - nv];
        const Vec3f& a = output.vertices[f[0]];
        const Vec3f& b = output.vertices[f[1]];
        const Vec3f& c = output.vertices[f[2]];
        return Epick::Point_3((static_cast<double>(a[0]) + b[0] + c[0]) / 3.0, (static_cast<double>(a[1]) + b[1] + c[1]) / 3.0,
                              (static_cast<double>(a[2]) + b[2] + c[2]) / 3.0);
    };

    const Acc total = oneapi::tbb::parallel_reduce(
        oneapi::tbb::blocked_range<size_t>(0, nv + nf, 4096), Acc{},
        [&](const oneapi::tbb::blocked_range<size_t>& r, Acc acc) {
            for (size_t i = r.begin(); i != r.end(); ++i) {
                const double sq = tree.squared_distance(sample(i));
                acc.max_sq = std::max(acc.max_sq, sq);
                if (i < nv && !in_patch[i]) acc.max_vertex_sq = std::max(acc.max_vertex_sq, sq);
                acc.sum_sq += sq;
            }
            return acc;
        },
        [](const Acc& a, const Acc& b) {
            return Acc{std::max(a.max_sq, b.max_sq), std::max(a.max_vertex_sq, b.max_vertex_sq), a.sum_sq + b.sum_sq};
        });

    result.samples = nv + nf;
    result.max_mm = std::sqrt(total.max_sq);
    result.max_vertex_mm = std::sqrt(total.max_vertex_sq);
    result.rms_mm = std::sqrt(total.sum_sq / static_cast<double>(result.samples));

    if (!measure_input_outside) {
        return result;
    }

    // Winding number of the output at every distinct input vertex and every input face
    // centroid. A point on the output surface has no winding number; the ray test
    // reports it as undecided and it is skipped, which is right because its distance
    // is zero.
    const IndexedMesh in_mesh = index_soup(input, 1);
    std::vector<Epick::Point_3> out_points;
    out_points.reserve(nv);
    for (const Vec3f& p : output.vertices) out_points.push_back(to_point(p));
    std::vector<Epick::Point_3> queries;
    queries.reserve(in_mesh.vertices.size() + in_mesh.faces.size());
    for (const Vec3f& p : in_mesh.vertices) queries.push_back(to_point(p));
    for (const Face& f : in_mesh.faces) {
        const Vec3f& a = in_mesh.vertices[f[0]];
        const Vec3f& b = in_mesh.vertices[f[1]];
        const Vec3f& c = in_mesh.vertices[f[2]];
        queries.emplace_back((static_cast<double>(a[0]) + b[0] + c[0]) / 3.0, (static_cast<double>(a[1]) + b[1] + c[1]) / 3.0,
                             (static_cast<double>(a[2]) + b[2] + c[2]) / 3.0);
    }
    const std::vector<uint32_t> no_source(queries.size(), 0xFFFFFFFFu);
    std::vector<int32_t> winding;
    std::vector<uint8_t> ok;
    stab_winding<Epick>(out_points, output.faces, {}, no_source, queries, winding, ok);

    std::vector<Triangle> out_triangles;
    out_triangles.reserve(nf);
    for (const Face& f : output.faces) {
        const Triangle tri(out_points[f[0]], out_points[f[1]], out_points[f[2]]);
        if (!tri.is_degenerate()) out_triangles.push_back(tri);
    }
    Tree out_tree(out_triangles.cbegin(), out_triangles.cend());
    out_tree.build();
    out_tree.accelerate_distance_queries();

    const Outside outside = oneapi::tbb::parallel_reduce(
        oneapi::tbb::blocked_range<size_t>(0, queries.size(), 4096), Outside{},
        [&](const oneapi::tbb::blocked_range<size_t>& r, Outside acc) {
            for (size_t i = r.begin(); i != r.end(); ++i) {
                if (!ok[i] || winding[i] >= 1) continue;
                const double sq = out_tree.squared_distance(queries[i]);
                // Points a hair outside are ordinary rounding and sliver cleanup; count
                // only those further than a hundredth of a millimetre.
                if (sq > 1e-4) ++acc.count;
                acc.max_sq = std::max(acc.max_sq, sq);
            }
            return acc;
        },
        [](const Outside& a, const Outside& b) { return Outside{a.count + b.count, std::max(a.max_sq, b.max_sq)}; });
    result.input_samples_outside = outside.count;
    result.input_outside_max_mm = std::sqrt(outside.max_sq);
    return result;
}

} // namespace atlas_repair::repair
