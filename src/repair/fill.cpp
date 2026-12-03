#include "fill.hpp"

#include "../core/bvh.hpp"
#include "../core/predicates.hpp"

#include <CGAL/AABB_segment_primitive_3.h>
#include <CGAL/AABB_traits_3.h>
#include <CGAL/AABB_tree.h>
#include <CGAL/Constrained_Delaunay_triangulation_2.h>
#include <CGAL/Constrained_triangulation_face_base_2.h>
#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>
#include <CGAL/Polygon_mesh_processing/triangulate_hole.h>
#include <CGAL/Triangulation_face_base_with_info_2.h>
#include <CGAL/Triangulation_vertex_base_with_info_2.h>
#include <CGAL/utility.h>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Closing a boundary loop.
//
// A loop of three edges is one triangle. Longer loops are flattened to a 2D chart,
// triangulated there in O(k log k) and carried back to 3D:
//
//   * The chart is the projection onto the loop's mean plane whenever that projection
//     is a simple polygon that does not fold the rim over itself. A rim that lies in
//     the plane gets a flat cap on its own vertices. For a curved rim, interior
//     vertices are added on a graded lattice and their height above the plane is
//     solved for, so the patch is a height field and cannot cross itself. The height
//     is a clamped plate that continues the slope of the surface around the rim where
//     that surface runs on into the hole, and a membrane through the rim otherwise.
//   * A rim that folds over in its mean plane is bridged by the search described below
//     while it is short enough for that, and otherwise unrolled onto a disc by arc
//     length, with all three coordinates of the interior vertices solved for as a
//     membrane.
//
// A chart patch is kept only if exact tests show that it has no degenerate face and
// crosses neither itself nor the surface around it. Otherwise, and for very short
// loops, the rim vertices are triangulated by CGAL's search for the best triangulation
// without new vertices, and past the size that search can handle by a fan.

namespace atlas_repair::repair {

namespace {

using Epick = CGAL::Exact_predicates_inexact_constructions_kernel;
using Point2 = Epick::Point_2;
using Point3 = Epick::Point_3;
using Segment3 = Epick::Segment_3;

using Vec2 = std::array<double, 2>;
using Vec3 = std::array<double, 3>;

constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kAmbiguous = 0xFFFFFFFEu;

// Loops up to this many edges are triangulated by search straight away: it is cheap at
// that size and adds no vertices.
constexpr size_t kSearchOnlyLoop = 8;
// The search is superlinear in the loop length; longer loops that no chart closes get a fan.
constexpr size_t kMaxSearchLoop = 50000;
// A rim that folds over itself in its mean plane is given to the search first up to
// this length, where it takes a few seconds at most: the triangulation of least area
// it finds bridges such a rim better than a membrane does.
constexpr size_t kSearchFirstFoldedLoop = 3000;
// How fast the spacing of added vertices grows with distance from the rim.
constexpr double kGrading = 0.5;
// The surface around the rim counts as running on into the hole where it leaves the
// chart plane by less than 60 degrees.
constexpr double kContinuingCos = 0.5;
// A plane chart is used only if no two rim vertices it puts side by side are more than
// four times further apart in space: otherwise the rim folds over itself in that plane.
constexpr double kMinChordRatio = 0.25;

inline Vec3 to_vec(const Vec3f& p) {
    return Vec3{static_cast<double>(p[0]), static_cast<double>(p[1]), static_cast<double>(p[2])};
}
inline Vec3 sub(const Vec3& a, const Vec3& b) { return Vec3{a[0] - b[0], a[1] - b[1], a[2] - b[2]}; }
inline double dot(const Vec3& a, const Vec3& b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
inline Vec3 cross(const Vec3& a, const Vec3& b) {
    return Vec3{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
inline double norm(const Vec3& a) { return std::sqrt(dot(a, a)); }

enum class Method : uint8_t { triangle, flat, membrane, plate, unrolled, search, fan };

// A patch in loop-local indices: i < k is loop[i], k + j is new_vertices[j].
struct Patch {
    std::vector<Vec3f> new_vertices;
    std::vector<Face> faces;
    Method method = Method::search;
    uint32_t solver_iterations = 0;
    uint32_t rejected = 0;
};

// ---------------------------------------------------------------------------------
// Faces near a box, for the acceptance test. Faces are sorted by their lower bound
// along the longest axis of the mesh.
// ---------------------------------------------------------------------------------
struct Box {
    float lo[3] = {0, 0, 0};
    float hi[3] = {0, 0, 0};

    void start(const Vec3f& p) {
        for (int a = 0; a < 3; ++a) lo[a] = hi[a] = p[a];
    }
    void add(const Vec3f& p) {
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::min(lo[a], p[a]);
            hi[a] = std::max(hi[a], p[a]);
        }
    }
    bool overlaps(const Box& o) const {
        return lo[0] <= o.hi[0] && o.lo[0] <= hi[0] && lo[1] <= o.hi[1] && o.lo[1] <= hi[1] && lo[2] <= o.hi[2] &&
               o.lo[2] <= hi[2];
    }
};

inline Box face_box(const IndexedMesh& mesh, const Face& f) {
    Box b;
    b.start(mesh.vertices[f[0]]);
    b.add(mesh.vertices[f[1]]);
    b.add(mesh.vertices[f[2]]);
    return b;
}

class FaceIndex {
public:
    explicit FaceIndex(const IndexedMesh& mesh) : mesh_(mesh) {
        const size_t nf = mesh.faces.size();
        if (nf == 0) return;
        Box all = face_box(mesh, mesh.faces[0]);
        for (const Vec3f& v : mesh.vertices) all.add(v);
        axis_ = 0;
        for (int a = 1; a < 3; ++a) {
            if (all.hi[a] - all.lo[a] > all.hi[axis_] - all.lo[axis_]) axis_ = a;
        }
        std::vector<std::pair<float, uint32_t>> keyed(nf);
        for (size_t f = 0; f < nf; ++f) {
            const Box b = face_box(mesh, mesh.faces[f]);
            keyed[f] = {b.lo[axis_], static_cast<uint32_t>(f)};
            max_extent_ = std::max(max_extent_, b.hi[axis_] - b.lo[axis_]);
        }
        std::sort(keyed.begin(), keyed.end());
        lower_.resize(nf);
        order_.resize(nf);
        for (size_t i = 0; i < nf; ++i) {
            lower_[i] = keyed[i].first;
            order_[i] = keyed[i].second;
        }
    }

    // Faces whose box overlaps `box`, in increasing face index.
    void query(const Box& box, std::vector<uint32_t>& out) const {
        out.clear();
        const auto first = std::lower_bound(lower_.begin(), lower_.end(), box.lo[axis_] - max_extent_);
        const auto last = std::upper_bound(lower_.begin(), lower_.end(), box.hi[axis_]);
        for (auto it = first; it < last; ++it) {
            const uint32_t f = order_[static_cast<size_t>(it - lower_.begin())];
            if (face_box(mesh_, mesh_.faces[f]).overlaps(box)) out.push_back(f);
        }
        std::sort(out.begin(), out.end());
    }

private:
    const IndexedMesh& mesh_;
    int axis_ = 0;
    float max_extent_ = 0.0f;
    std::vector<float> lower_;
    std::vector<uint32_t> order_;
};

// What every loop's fill can read. Built once, before the loops are filled in parallel.
struct Context {
    const IndexedMesh* mesh = nullptr;
    const FaceIndex* faces = nullptr;
    // Directed edge of an existing face (from << 32 | to) that lies on some loop -> that face.
    const std::unordered_map<uint64_t, uint32_t>* rim_faces = nullptr;
    int inner_threads = 1;
};

inline uint64_t directed_key(uint32_t from, uint32_t to) {
    return (static_cast<uint64_t>(from) << 32) | static_cast<uint64_t>(to);
}

// ---------------------------------------------------------------------------------
// Triangulating the rim vertices alone, and the fan: the two fills without a chart.
// ---------------------------------------------------------------------------------
bool fill_by_search(const IndexedMesh& mesh, const std::vector<uint32_t>& loop, Patch& patch) {
    const size_t k = loop.size();
    try {
        std::vector<Point3> polyline;
        polyline.reserve(k);
        for (uint32_t v : loop) {
            polyline.emplace_back(mesh.vertices[v][0], mesh.vertices[v][1], mesh.vertices[v][2]);
        }
        std::vector<CGAL::Triple<int, int, int>> found;
        CGAL::Polygon_mesh_processing::triangulate_hole_polyline(
            polyline, std::back_inserter(found), CGAL::parameters::use_2d_constrained_delaunay_triangulation(true));
        if (found.size() != k - 2) return false;
        patch.new_vertices.clear();
        patch.faces.clear();
        patch.faces.reserve(found.size());
        for (const auto& t : found) {
            patch.faces.push_back(Face{static_cast<uint32_t>(t.first), static_cast<uint32_t>(t.second),
                                       static_cast<uint32_t>(t.third)});
        }
        patch.method = Method::search;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

void fill_by_fan(const IndexedMesh& mesh, const std::vector<uint32_t>& loop, Patch& patch) {
    const size_t k = loop.size();
    double c[3] = {0.0, 0.0, 0.0};
    for (uint32_t v : loop) {
        for (int a = 0; a < 3; ++a) c[a] += static_cast<double>(mesh.vertices[v][a]);
    }
    patch.new_vertices.assign(1, Vec3f{static_cast<float>(c[0] / static_cast<double>(k)),
                                       static_cast<float>(c[1] / static_cast<double>(k)),
                                       static_cast<float>(c[2] / static_cast<double>(k))});
    patch.faces.clear();
    patch.faces.reserve(k);
    const uint32_t centre = static_cast<uint32_t>(k);
    for (size_t i = 0; i < k; ++i) {
        patch.faces.push_back(Face{static_cast<uint32_t>(i), static_cast<uint32_t>((i + 1) % k), centre});
    }
    patch.method = Method::fan;
}

// ---------------------------------------------------------------------------------
// Distance from a chart point to the rim.
// ---------------------------------------------------------------------------------
class RimIndex {
public:
    explicit RimIndex(const std::vector<Vec2>& rim) {
        const size_t k = rim.size();
        segments_.reserve(k);
        for (size_t i = 0; i < k; ++i) {
            const Vec2& a = rim[i];
            const Vec2& b = rim[(i + 1) % k];
            segments_.emplace_back(Point3(a[0], a[1], 0.0), Point3(b[0], b[1], 0.0));
        }
        tree_.insert(segments_.cbegin(), segments_.cend());
        tree_.build();
        tree_.accelerate_distance_queries();
    }

    struct Hit {
        double distance = 0.0;
        uint32_t segment = 0;
        Vec2 point{0.0, 0.0};
    };

    Hit closest(const Vec2& p) const {
        const auto found = tree_.closest_point_and_primitive(Point3(p[0], p[1], 0.0));
        Hit hit;
        hit.point = Vec2{found.first.x(), found.first.y()};
        hit.segment = static_cast<uint32_t>(found.second - segments_.cbegin());
        hit.distance = std::hypot(p[0] - hit.point[0], p[1] - hit.point[1]);
        return hit;
    }

private:
    using Primitive = CGAL::AABB_segment_primitive_3<Epick, std::vector<Segment3>::const_iterator>;
    using Tree = CGAL::AABB_tree<CGAL::AABB_traits_3<Epick, Primitive>>;
    std::vector<Segment3> segments_;
    Tree tree_;
};

// ---------------------------------------------------------------------------------
// Chart triangulation.
// ---------------------------------------------------------------------------------
using VertexBase = CGAL::Triangulation_vertex_base_with_info_2<uint32_t, Epick>;
using FaceInfoBase = CGAL::Triangulation_face_base_with_info_2<int, Epick>;
using FaceBase = CGAL::Constrained_triangulation_face_base_2<Epick, FaceInfoBase>;
using Tds = CGAL::Triangulation_data_structure_2<VertexBase, FaceBase>;
using Cdt = CGAL::Constrained_Delaunay_triangulation_2<Epick, Tds,
                                                        CGAL::No_constraint_intersection_requiring_constructions_tag>;

// Gives every face the number of constrained edges between it and the outside.
void mark_domain(Cdt& cdt) {
    for (auto f = cdt.all_faces_begin(); f != cdt.all_faces_end(); ++f) f->info() = -1;
    std::vector<Cdt::Face_handle> current{cdt.infinite_face()}, next, stack;
    int level = 0;
    while (!current.empty()) {
        next.clear();
        for (Cdt::Face_handle seed : current) {
            if (seed->info() != -1) continue;
            seed->info() = level;
            stack.assign(1, seed);
            while (!stack.empty()) {
                const Cdt::Face_handle f = stack.back();
                stack.pop_back();
                for (int e = 0; e < 3; ++e) {
                    const Cdt::Face_handle g = f->neighbor(e);
                    if (g->info() != -1) continue;
                    if (f->is_constrained(e)) {
                        next.push_back(g);
                    } else {
                        g->info() = level;
                        stack.push_back(g);
                    }
                }
            }
        }
        current.swap(next);
        ++level;
    }
}

// Rim edge lengths, limited so that they change along the rim no faster than the
// spacing of added vertices is allowed to change.
std::vector<double> graded_edge_lengths(const std::vector<Vec2>& rim) {
    const size_t k = rim.size();
    std::vector<double> length(k);
    for (size_t i = 0; i < k; ++i) {
        const Vec2& a = rim[i];
        const Vec2& b = rim[(i + 1) % k];
        length[i] = std::hypot(b[0] - a[0], b[1] - a[1]);
    }
    std::vector<double> size = length;
    for (int pass = 0; pass < 2; ++pass) {
        for (size_t i = 0; i < k; ++i) {
            const size_t prev = (i + k - 1) % k;
            size[i] = std::min(size[i], size[prev] + kGrading * 0.5 * (length[prev] + length[i]));
        }
        for (size_t n = 0; n < k; ++n) {
            const size_t i = k - 1 - n;
            const size_t next = (i + 1) % k;
            size[i] = std::min(size[i], size[next] + kGrading * 0.5 * (length[next] + length[i]));
        }
    }
    return size;
}

// Candidate interior vertices: the corners of a quadtree over the rim's bounding square
// whose cells are as large as the wanted spacing, which is the nearby rim edge length
// plus a share of the distance to the rim. The order is the tree's own, so neighbours
// in the list are neighbours in the plane.
std::vector<Vec2> lattice_points(const std::vector<Vec2>& rim, const RimIndex& index, const std::vector<double>& size,
                                 size_t budget) {
    std::vector<Vec2> points;
    double lo[2] = {rim[0][0], rim[0][1]}, hi[2] = {rim[0][0], rim[0][1]};
    for (const Vec2& p : rim) {
        for (int a = 0; a < 2; ++a) {
            lo[a] = std::min(lo[a], p[a]);
            hi[a] = std::max(hi[a], p[a]);
        }
    }
    const double width = std::max(hi[0] - lo[0], hi[1] - lo[1]);
    if (!(width > 0.0)) return points;
    const double smallest = *std::min_element(size.begin(), size.end());
    const double h0 = std::max(smallest, std::ldexp(width, -30));
    int top = 0;
    while (std::ldexp(h0, top) < width) ++top;

    struct Cell {
        int level;
        int64_t ix, iy;
    };
    std::vector<Cell> stack{Cell{top, 0, 0}};
    while (!stack.empty()) {
        const Cell cell = stack.back();
        stack.pop_back();
        const double h = std::ldexp(h0, cell.level);
        const Vec2 corner{lo[0] + static_cast<double>(cell.ix) * h, lo[1] + static_cast<double>(cell.iy) * h};
        if (cell.level > 0) {
            const Vec2 centre{corner[0] + 0.5 * h, corner[1] + 0.5 * h};
            const RimIndex::Hit hit = index.closest(centre);
            const double wanted = size[hit.segment] + kGrading * hit.distance;
            // Allow for the wanted spacing dropping towards the cell's corners.
            const double least = wanted - kGrading * 0.70710678118654752 * h;
            if (h > least) {
                // Pushed in reverse so that the children are visited in a fixed Z order.
                for (int child = 3; child >= 0; --child) {
                    stack.push_back(Cell{cell.level - 1, cell.ix * 2 + (child & 1), cell.iy * 2 + (child >> 1)});
                }
                continue;
            }
        }
        if (corner[0] > hi[0] || corner[1] > hi[1]) continue;
        const RimIndex::Hit hit = index.closest(corner);
        const double wanted = size[hit.segment] + kGrading * hit.distance;
        if (hit.distance >= 0.6 * wanted) {
            if (points.size() >= budget) {
                points.clear();
                return points;
            }
            points.push_back(corner);
        }
    }
    return points;
}

struct ChartMesh {
    std::vector<Vec2> uv;                       // the k rim vertices, then the added ones
    std::vector<std::array<uint32_t, 3>> faces; // counter-clockwise in the chart
};

// Triangulates the inside of the rim polygon, which must be counter-clockwise. With
// `refine`, interior vertices are added first. With `rim_space`, the chart is refused
// if it brings rim vertices together that are far apart in space. Returns false if the
// polygon is not simple or the triangulation is not a disc bounded by exactly the rim.
bool triangulate_chart(const std::vector<Vec2>& rim, bool refine, const RimIndex* index,
                       const std::vector<Vec3>* rim_space, ChartMesh& out) {
    const size_t k = rim.size();
    std::vector<Point2> polygon;
    polygon.reserve(k);
    double twice_area = 0.0;
    for (size_t i = 0; i < k; ++i) {
        polygon.emplace_back(rim[i][0], rim[i][1]);
        const Vec2& next = rim[(i + 1) % k];
        twice_area += rim[i][0] * next[1] - next[0] * rim[i][1];
    }
    if (!(twice_area > 0.0)) return false;

    try {
        Cdt cdt;
        std::vector<Cdt::Vertex_handle> handle(k);
        Cdt::Face_handle hint;
        for (size_t i = 0; i < k; ++i) {
            const size_t before = cdt.number_of_vertices();
            handle[i] = cdt.insert(polygon[i], hint);
            if (cdt.number_of_vertices() != before + 1) return false;
            handle[i]->info() = static_cast<uint32_t>(i);
            hint = handle[i]->face();
        }
        // The polygon is simple exactly when no two rim vertices coincide (checked
        // above), no two edges cross (inserting the second one throws) and no edge runs
        // through a vertex or along another edge (which would split it into more
        // constrained edges than the rim has).
        for (size_t i = 0; i < k; ++i) cdt.insert_constraint(handle[i], handle[(i + 1) % k]);
        size_t constrained = 0;
        for (auto e = cdt.finite_edges_begin(); e != cdt.finite_edges_end(); ++e) {
            if (cdt.is_constrained(*e)) ++constrained;
        }
        if (constrained != k) return false;
        mark_domain(cdt);

        if (rim_space != nullptr) {
            for (auto f = cdt.finite_faces_begin(); f != cdt.finite_faces_end(); ++f) {
                if (f->info() != 1) continue;
                for (int e = 0; e < 3; ++e) {
                    if (f->is_constrained(e)) continue;
                    const uint32_t a = f->vertex(Cdt::cw(e))->info(), b = f->vertex(Cdt::ccw(e))->info();
                    const double in_chart = std::hypot(rim[a][0] - rim[b][0], rim[a][1] - rim[b][1]);
                    if (in_chart < kMinChordRatio * norm(sub((*rim_space)[a], (*rim_space)[b]))) return false;
                }
            }
        }

        out.uv = rim;
        if (refine && index != nullptr) {
            const std::vector<double> size = graded_edge_lengths(rim);
            const std::vector<Vec2> candidates = lattice_points(rim, *index, size, 64 * k + 8192);
            // Classified against the rim-only triangulation first, because inserting a
            // point changes the faces the marks are on.
            std::vector<Vec2> inside;
            inside.reserve(candidates.size());
            hint = Cdt::Face_handle();
            for (const Vec2& p : candidates) {
                Cdt::Locate_type type;
                int li = 0;
                const Cdt::Face_handle f = cdt.locate(Point2(p[0], p[1]), type, li, hint);
                if (f == Cdt::Face_handle()) continue;
                hint = f;
                const bool in_face = type == Cdt::FACE && f->info() == 1;
                const bool on_edge = type == Cdt::EDGE && !f->is_constrained(li) && f->info() == 1;
                if (in_face || on_edge) inside.push_back(p);
            }
            hint = Cdt::Face_handle();
            for (const Vec2& p : inside) {
                const size_t before = cdt.number_of_vertices();
                const Cdt::Vertex_handle v = cdt.insert(Point2(p[0], p[1]), hint);
                hint = v->face();
                if (cdt.number_of_vertices() != before + 1) continue;
                v->info() = static_cast<uint32_t>(out.uv.size());
                out.uv.push_back(p);
            }
            mark_domain(cdt);
        }

        out.faces.clear();
        for (auto f = cdt.finite_faces_begin(); f != cdt.finite_faces_end(); ++f) {
            if (f->info() != 1) continue;
            out.faces.push_back({f->vertex(0)->info(), f->vertex(1)->info(), f->vertex(2)->info()});
        }
        // A disc with k rim vertices and m interior ones has k - 2 + 2m triangles.
        return out.faces.size() == k - 2 + 2 * (out.uv.size() - k);
    } catch (const std::exception&) {
        return false;
    }
}

// ---------------------------------------------------------------------------------
// The cotangent Laplacian of a chart triangulation and the two solves that use it.
// ---------------------------------------------------------------------------------
// The solves below run their loops over rows in parallel. Sums are added up in fixed
// blocks, so a result does not depend on how the blocks were shared out between threads.
// The loop bodies are passed as std::function to keep one copy of the parallel loop in
// the binary; a body handles thousands of rows per call.
constexpr size_t kRowBlock = 8192;

void for_blocks(size_t begin, size_t end, size_t block, const std::function<void(size_t, size_t)>& body) {
    if (end - begin < 4 * block) {
        body(begin, end);
        return;
    }
    oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<size_t>(begin, end, block),
                              [&](const oneapi::tbb::blocked_range<size_t>& r) { body(r.begin(), r.end()); });
}

void for_rows(size_t begin, size_t end, const std::function<void(size_t, size_t)>& body) {
    for_blocks(begin, end, kRowBlock, body);
}

double block_dot(const std::vector<double>& a, const std::vector<double>& b) {
    const size_t n = a.size();
    const size_t blocks = (n + kRowBlock - 1) / kRowBlock;
    std::vector<double> partial(blocks, 0.0);
    for_blocks(0, blocks, 1, [&](size_t first, size_t last) {
        for (size_t block = first; block < last; ++block) {
            double s = 0.0;
            const size_t stop = std::min(n, (block + 1) * kRowBlock);
            for (size_t i = block * kRowBlock; i < stop; ++i) s += a[i] * b[i];
            partial[block] = s;
        }
    });
    double total = 0.0;
    for (double p : partial) total += p;
    return total;
}

struct Laplacian {
    size_t rim = 0; // rows below this index are rim vertices and are never solved for
    std::vector<uint32_t> row_begin;
    std::vector<uint32_t> column;
    std::vector<double> weight; // off-diagonal, positive
    std::vector<double> diagonal;
    std::vector<double> mass;

    explicit Laplacian(const ChartMesh& chart, size_t rim_count) : rim(rim_count) {
        const size_t n = chart.uv.size();
        struct Entry {
            uint32_t a, b;
            double w;
        };
        std::vector<Entry> entries;
        entries.reserve(chart.faces.size() * 6);
        mass.assign(n, 0.0);
        for (const auto& f : chart.faces) {
            const double twice_area = (chart.uv[f[1]][0] - chart.uv[f[0]][0]) * (chart.uv[f[2]][1] - chart.uv[f[0]][1]) -
                                      (chart.uv[f[1]][1] - chart.uv[f[0]][1]) * (chart.uv[f[2]][0] - chart.uv[f[0]][0]);
            if (!(twice_area > 0.0)) continue;
            for (int c = 0; c < 3; ++c) {
                const Vec2& p = chart.uv[f[c]];
                const Vec2& q = chart.uv[f[(c + 1) % 3]];
                const Vec2& r = chart.uv[f[(c + 2) % 3]];
                // Half the cotangent of the angle at p, for the edge opposite p.
                const double w = 0.5 * ((q[0] - p[0]) * (r[0] - p[0]) + (q[1] - p[1]) * (r[1] - p[1])) / twice_area;
                entries.push_back(Entry{f[(c + 1) % 3], f[(c + 2) % 3], w});
                entries.push_back(Entry{f[(c + 2) % 3], f[(c + 1) % 3], w});
                mass[f[c]] += twice_area / 6.0;
            }
        }
        std::sort(entries.begin(), entries.end(), [](const Entry& x, const Entry& y) {
            if (x.a != y.a) return x.a < y.a;
            if (x.b != y.b) return x.b < y.b;
            return x.w < y.w;
        });
        row_begin.assign(n + 1, 0);
        diagonal.assign(n, 0.0);
        for (size_t i = 0; i < entries.size();) {
            size_t j = i;
            double w = 0.0;
            while (j < entries.size() && entries[j].a == entries[i].a && entries[j].b == entries[i].b) {
                w += entries[j].w;
                ++j;
            }
            // Every edge with a solved-for end is locally Delaunay, so its weight is not
            // negative; rounding can still leave a tiny negative value.
            w = std::max(w, 0.0);
            column.push_back(entries[i].b);
            weight.push_back(w);
            diagonal[entries[i].a] += w;
            ++row_begin[entries[i].a + 1];
            i = j;
        }
        for (size_t v = 0; v < n; ++v) row_begin[v + 1] += row_begin[v];
    }

    size_t size() const { return diagonal.size(); }

    // out = L z on the rows from `rim` on; rim rows are set to zero.
    void apply(const std::vector<double>& z, std::vector<double>& out) const {
        for (size_t i = 0; i < rim; ++i) out[i] = 0.0;
        for_rows(rim, size(), [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) {
                double s = diagonal[i] * z[i];
                for (uint32_t e = row_begin[i]; e < row_begin[i + 1]; ++e) s -= weight[e] * z[column[e]];
                out[i] = s;
            }
        });
    }
};

struct Solve {
    uint32_t iterations = 0;
    bool converged = false;
};

// Conjugate gradients with a diagonal preconditioner. Rows whose `inverse_diagonal` is
// zero are not unknowns; `apply` must leave them zero.
template <class Apply>
Solve conjugate_gradient(const Apply& apply, const std::vector<double>& b, const std::vector<double>& inverse_diagonal,
                         std::vector<double>& x) {
    const size_t n = b.size();
    x.assign(n, 0.0);
    std::vector<double> r = b, z(n, 0.0), p(n, 0.0), q(n, 0.0);
    size_t unknowns = 0;
    double b2 = 0.0;
    for (size_t i = 0; i < n; ++i) {
        if (inverse_diagonal[i] == 0.0) {
            r[i] = 0.0;
            continue;
        }
        ++unknowns;
        b2 += b[i] * b[i];
    }
    Solve solve;
    if (unknowns == 0 || b2 == 0.0) {
        solve.converged = true;
        return solve;
    }
    for_rows(0, n, [&](size_t first, size_t last) {
        for (size_t i = first; i < last; ++i) {
            z[i] = r[i] * inverse_diagonal[i];
            p[i] = z[i];
        }
    });
    double rz = block_dot(r, z);
    const double target = 1e-24 * b2; // relative residual 1e-12
    const uint32_t limit = static_cast<uint32_t>(std::min<size_t>(40000, 20 * unknowns + 200));
    double r2 = b2;
    while (solve.iterations < limit) {
        apply(p, q);
        const double pq = block_dot(p, q);
        if (!(pq > 0.0)) break;
        const double alpha = rz / pq;
        for_rows(0, n, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) {
                x[i] += alpha * p[i];
                r[i] -= alpha * q[i];
            }
        });
        r2 = block_dot(r, r);
        ++solve.iterations;
        if (r2 <= target) break;
        for_rows(0, n, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) z[i] = r[i] * inverse_diagonal[i];
        });
        const double rz_next = block_dot(r, z);
        const double beta = rz_next / rz;
        rz = rz_next;
        for_rows(0, n, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) p[i] = z[i] + beta * p[i];
        });
    }
    // A residual a million times smaller than the right-hand side is far below the
    // float32 precision of the output.
    solve.converged = r2 <= 1e-12 * b2;
    return solve;
}

// Membrane: every interior value is the weighted mean of its neighbours. `value` holds
// the rim values on entry and the whole solution on return.
Solve solve_membrane(const Laplacian& lap, std::vector<double>& value) {
    const size_t n = lap.size();
    std::vector<double> fixed(n, 0.0), b(n, 0.0), inverse(n, 0.0), x;
    for (size_t i = 0; i < lap.rim; ++i) fixed[i] = value[i];
    lap.apply(fixed, b);
    for (size_t i = lap.rim; i < n; ++i) {
        b[i] = -b[i];
        inverse[i] = lap.diagonal[i] > 0.0 ? 1.0 / lap.diagonal[i] : 0.0;
        if (inverse[i] == 0.0) b[i] = 0.0;
    }
    const Solve solve = conjugate_gradient(
        [&](const std::vector<double>& in, std::vector<double>& out) {
            lap.apply(in, out);
            for (size_t i = lap.rim; i < n; ++i) {
                if (inverse[i] == 0.0) out[i] = 0.0;
            }
        },
        b, inverse, x);
    for (size_t i = lap.rim; i < n; ++i) value[i] = x[i];
    return solve;
}

// Clamped plate: minimises the squared Laplacian over the interior, with the rim and
// the vertices next to it (`clamped`) held. Holding two rings fixes both the position
// and the slope at the rim. `value` holds the held values on entry.
Solve solve_plate(const Laplacian& lap, const std::vector<uint8_t>& clamped, std::vector<double>& value) {
    const size_t n = lap.size();
    std::vector<double> fixed(n, 0.0), tmp(n, 0.0), b(n, 0.0), inverse(n, 0.0), x;
    for (size_t i = 0; i < n; ++i) {
        if (i < lap.rim || clamped[i]) fixed[i] = value[i];
    }
    auto bilaplacian = [&](const std::vector<double>& in, std::vector<double>& out) {
        lap.apply(in, tmp);
        for_rows(lap.rim, n, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) tmp[i] = lap.mass[i] > 0.0 ? tmp[i] / lap.mass[i] : 0.0;
        });
        lap.apply(tmp, out);
        for_rows(lap.rim, n, [&](size_t first, size_t last) {
            for (size_t i = first; i < last; ++i) {
                if (clamped[i]) out[i] = 0.0;
            }
        });
    };
    bilaplacian(fixed, b);
    for (size_t i = lap.rim; i < n; ++i) {
        if (clamped[i]) continue;
        b[i] = -b[i];
        double d = lap.mass[i] > 0.0 ? lap.diagonal[i] * lap.diagonal[i] / lap.mass[i] : 0.0;
        for (uint32_t e = lap.row_begin[i]; e < lap.row_begin[i + 1]; ++e) {
            const uint32_t j = lap.column[e];
            if (j >= lap.rim && lap.mass[j] > 0.0) d += lap.weight[e] * lap.weight[e] / lap.mass[j];
        }
        inverse[i] = d > 0.0 ? 1.0 / d : 0.0;
        if (inverse[i] == 0.0) b[i] = 0.0;
    }
    const Solve solve = conjugate_gradient(
        [&](const std::vector<double>& in, std::vector<double>& out) {
            bilaplacian(in, out);
            for (size_t i = lap.rim; i < n; ++i) {
                if (inverse[i] == 0.0) out[i] = 0.0;
            }
        },
        b, inverse, x);
    for (size_t i = lap.rim; i < n; ++i) {
        if (!clamped[i]) value[i] = x[i];
    }
    return solve;
}

// ---------------------------------------------------------------------------------
// Acceptance test for a chart patch.
// ---------------------------------------------------------------------------------
struct PositionHash {
    size_t operator()(const std::array<uint32_t, 3>& bits) const noexcept {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t b : bits) {
            h ^= b;
            h *= 1099511628211ull;
        }
        return static_cast<size_t>(h);
    }
};

inline std::array<uint32_t, 3> position_bits(const Vec3f& p) {
    std::array<uint32_t, 3> bits{};
    for (int a = 0; a < 3; ++a) {
        const float value = p[a] == 0.0f ? 0.0f : p[a]; // one key for both zeros
        std::memcpy(&bits[a], &value, sizeof(float));
    }
    return bits;
}

// True if the patch has no degenerate face, no vertex on top of another, and adds no
// crossing: neither within itself nor with the faces of the mesh near it.
bool patch_is_clean(const Context& ctx, const std::vector<uint32_t>& loop, const Patch& patch) {
    const IndexedMesh& mesh = *ctx.mesh;
    const size_t k = loop.size();
    if (patch.faces.empty()) return false;

    Box box;
    box.start(mesh.vertices[loop[0]]);
    for (uint32_t v : loop) box.add(mesh.vertices[v]);
    for (const Vec3f& p : patch.new_vertices) box.add(p);

    std::vector<uint32_t> nearby;
    ctx.faces->query(box, nearby);

    // One vertex array for the nearby faces and the patch.
    std::vector<Vec3f> vertices;
    std::unordered_map<uint32_t, uint32_t> local;
    auto local_index = [&](uint32_t v) {
        auto [it, inserted] = local.emplace(v, static_cast<uint32_t>(vertices.size()));
        if (inserted) vertices.push_back(mesh.vertices[v]);
        return it->second;
    };
    std::vector<Face> faces;
    faces.reserve(nearby.size() + patch.faces.size());
    for (uint32_t f : nearby) {
        const Face& g = mesh.faces[f];
        if (core::exact_collinear(mesh.vertices[g[0]], mesh.vertices[g[1]], mesh.vertices[g[2]])) continue;
        faces.push_back(Face{local_index(g[0]), local_index(g[1]), local_index(g[2])});
    }
    const size_t existing = faces.size();
    std::vector<uint32_t> rim_local(k);
    for (size_t i = 0; i < k; ++i) rim_local[i] = local_index(loop[i]);
    const uint32_t first_new = static_cast<uint32_t>(vertices.size());
    vertices.insert(vertices.end(), patch.new_vertices.begin(), patch.new_vertices.end());

    std::unordered_set<std::array<uint32_t, 3>, PositionHash> positions;
    positions.reserve(vertices.size() * 2);
    for (const Vec3f& p : vertices) {
        if (!positions.insert(position_bits(p)).second) return false;
    }

    for (const Face& f : patch.faces) {
        Face g{};
        for (int c = 0; c < 3; ++c) {
            g[c] = f[c] < k ? rim_local[f[c]] : first_new + (f[c] - static_cast<uint32_t>(k));
        }
        if (core::exact_collinear(vertices[g[0]], vertices[g[1]], vertices[g[2]])) return false;
        faces.push_back(g);
    }

    std::vector<uint32_t> subset(existing);
    for (size_t i = 0; i < existing; ++i) subset[i] = static_cast<uint32_t>(i);
    const uint64_t before = core::find_self_intersections(vertices, faces, subset, ctx.inner_threads).self_intersecting_pairs;
    subset.resize(faces.size());
    for (size_t i = existing; i < faces.size(); ++i) subset[i] = static_cast<uint32_t>(i);
    const uint64_t after = core::find_self_intersections(vertices, faces, subset, ctx.inner_threads).self_intersecting_pairs;
    return after == before;
}

// ---------------------------------------------------------------------------------
// Chart fills.
// ---------------------------------------------------------------------------------
struct Frame {
    Vec3 origin{0, 0, 0};
    Vec3 u{1, 0, 0}, v{0, 1, 0}, n{0, 0, 1};

    Vec3 to_chart(const Vec3& p) const {
        const Vec3 d = sub(p, origin);
        return Vec3{dot(d, u), dot(d, v), dot(d, n)};
    }
    Vec3f to_space(double x, double y, double h) const {
        return Vec3f{static_cast<float>(origin[0] + x * u[0] + y * v[0] + h * n[0]),
                     static_cast<float>(origin[1] + x * u[1] + y * v[1] + h * n[1]),
                     static_cast<float>(origin[2] + x * u[2] + y * v[2] + h * n[2])};
    }
};

// The mean plane of the loop: through its centroid, facing the way the loop turns.
bool mean_plane(const std::vector<Vec3>& rim, Frame& frame) {
    const size_t k = rim.size();
    Vec3 centre{0, 0, 0};
    for (const Vec3& p : rim) {
        for (int a = 0; a < 3; ++a) centre[a] += p[a];
    }
    for (int a = 0; a < 3; ++a) centre[a] /= static_cast<double>(k);
    Vec3 normal{0, 0, 0};
    for (size_t i = 0; i < k; ++i) {
        const Vec3 c = cross(sub(rim[i], centre), sub(rim[(i + 1) % k], centre));
        for (int a = 0; a < 3; ++a) normal[a] += c[a];
    }
    const double length = norm(normal);
    if (!(length > 0.0)) return false;
    for (int a = 0; a < 3; ++a) normal[a] /= length;
    int least = 0;
    for (int a = 1; a < 3; ++a) {
        if (std::fabs(normal[a]) < std::fabs(normal[least])) least = a;
    }
    Vec3 axis{0, 0, 0};
    axis[least] = 1.0;
    Vec3 u = cross(axis, normal);
    const double ul = norm(u);
    if (!(ul > 0.0)) return false;
    for (int a = 0; a < 3; ++a) u[a] /= ul;
    frame.origin = centre;
    frame.n = normal;
    frame.u = u;
    frame.v = cross(normal, u);
    return true;
}

// Slope of the surrounding surface at each rim vertex, as the gradient of its height
// in the chart. Returns false unless every rim edge has exactly one face on its other
// side and all of those faces leave the chart plane at a shallow angle.
bool rim_slopes(const Context& ctx, const std::vector<uint32_t>& loop, const Frame& frame, std::vector<Vec2>& slope) {
    const IndexedMesh& mesh = *ctx.mesh;
    const size_t k = loop.size();
    std::vector<Vec2> edge_slope(k);
    for (size_t i = 0; i < k; ++i) {
        // The loop runs the way the missing side of each edge does; the face that is
        // there runs the other way.
        const auto it = ctx.rim_faces->find(directed_key(loop[(i + 1) % k], loop[i]));
        if (it == ctx.rim_faces->end() || it->second == kNone || it->second == kAmbiguous) return false;
        const Face& f = mesh.faces[it->second];
        const Vec3 a = frame.to_chart(to_vec(mesh.vertices[f[0]]));
        const Vec3 b = frame.to_chart(to_vec(mesh.vertices[f[1]]));
        const Vec3 c = frame.to_chart(to_vec(mesh.vertices[f[2]]));
        const Vec3 m = cross(sub(b, a), sub(c, a));
        const double length = norm(m);
        if (!(length > 0.0) || m[2] < kContinuingCos * length) return false;
        edge_slope[i] = Vec2{-m[0] / m[2], -m[1] / m[2]};
    }
    slope.resize(k);
    for (size_t i = 0; i < k; ++i) {
        const Vec2& before = edge_slope[(i + k - 1) % k];
        const Vec2& after = edge_slope[i];
        slope[i] = Vec2{0.5 * (before[0] + after[0]), 0.5 * (before[1] + after[1])};
    }
    return true;
}

void copy_faces(const ChartMesh& chart, Patch& patch) {
    patch.faces.assign(chart.faces.begin(), chart.faces.end());
}

// Fills through the projection onto the mean plane. Returns false if no patch passed;
// `planar` then tells whether the rim lies in that plane.
bool fill_in_mean_plane(const Context& ctx, const std::vector<uint32_t>& loop, const std::vector<Vec3>& rim,
                        Patch& patch, bool& planar) {
    const size_t k = loop.size();
    planar = false;
    Frame frame;
    if (!mean_plane(rim, frame)) return false;

    std::vector<Vec2> rim_uv(k);
    std::vector<double> rim_height(k);
    double reach = 0.0, off_plane = 0.0, lo[3] = {rim[0][0], rim[0][1], rim[0][2]}, hi[3] = {rim[0][0], rim[0][1], rim[0][2]};
    for (size_t i = 0; i < k; ++i) {
        const Vec3 c = frame.to_chart(rim[i]);
        rim_uv[i] = Vec2{c[0], c[1]};
        rim_height[i] = c[2];
        off_plane = std::max(off_plane, std::fabs(c[2]));
        for (int a = 0; a < 3; ++a) {
            reach = std::max(reach, std::fabs(rim[i][a]));
            lo[a] = std::min(lo[a], rim[i][a]);
            hi[a] = std::max(hi[a], rim[i][a]);
        }
    }
    const double span = std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                                  (hi[2] - lo[2]) * (hi[2] - lo[2]));
    // Vertices computed on a plane sit within a few float32 steps of it. A rim that
    // close to its mean plane is a cut or a flat face and is closed flat.
    planar = off_plane <= 1e-6 * std::max(reach, span);

    ChartMesh chart;
    if (planar) {
        if (!triangulate_chart(rim_uv, false, nullptr, nullptr, chart)) return false;
        patch.new_vertices.clear();
        copy_faces(chart, patch);
        patch.method = Method::flat;
        if (patch_is_clean(ctx, loop, patch)) return true;
        ++patch.rejected;
        return false;
    }

    const RimIndex index(rim_uv);
    if (!triangulate_chart(rim_uv, true, &index, &rim, chart)) return false;
    const size_t n = chart.uv.size();
    const Laplacian lap(chart, k);

    auto lift = [&](const std::vector<double>& height) {
        patch.new_vertices.resize(n - k);
        for (size_t i = k; i < n; ++i) patch.new_vertices[i - k] = frame.to_space(chart.uv[i][0], chart.uv[i][1], height[i]);
        copy_faces(chart, patch);
    };

    std::vector<Vec2> slope;
    if (n > k && rim_slopes(ctx, loop, frame, slope)) {
        // Vertices next to the rim are put on the surrounding surface's tangent planes.
        std::vector<uint8_t> clamped(n, 0);
        for (size_t i = k; i < n; ++i) {
            for (uint32_t e = lap.row_begin[i]; e < lap.row_begin[i + 1]; ++e) {
                if (lap.column[e] < k) {
                    clamped[i] = 1;
                    break;
                }
            }
        }
        std::vector<double> height(n, 0.0);
        for (size_t i = 0; i < k; ++i) height[i] = rim_height[i];
        for (size_t i = k; i < n; ++i) {
            if (!clamped[i]) continue;
            const RimIndex::Hit hit = index.closest(chart.uv[i]);
            const size_t a = hit.segment, b = (hit.segment + 1) % k;
            const double edge = std::hypot(rim_uv[b][0] - rim_uv[a][0], rim_uv[b][1] - rim_uv[a][1]);
            const double along = std::hypot(hit.point[0] - rim_uv[a][0], hit.point[1] - rim_uv[a][1]);
            const double t = edge > 0.0 ? std::clamp(along / edge, 0.0, 1.0) : 0.0;
            const Vec2& p = chart.uv[i];
            const double ha = rim_height[a] + slope[a][0] * (p[0] - rim_uv[a][0]) + slope[a][1] * (p[1] - rim_uv[a][1]);
            const double hb = rim_height[b] + slope[b][0] * (p[0] - rim_uv[b][0]) + slope[b][1] * (p[1] - rim_uv[b][1]);
            height[i] = (1.0 - t) * ha + t * hb;
        }
        const Solve solve = solve_plate(lap, clamped, height);
        patch.solver_iterations = std::max(patch.solver_iterations, solve.iterations);
        if (solve.converged) {
            lift(height);
            patch.method = Method::plate;
            if (patch_is_clean(ctx, loop, patch)) return true;
        }
        ++patch.rejected;
    }

    std::vector<double> height(n, 0.0);
    for (size_t i = 0; i < k; ++i) height[i] = rim_height[i];
    const Solve solve = solve_membrane(lap, height);
    patch.solver_iterations = std::max(patch.solver_iterations, solve.iterations);
    if (solve.converged) {
        lift(height);
        patch.method = Method::membrane;
        if (patch_is_clean(ctx, loop, patch)) return true;
    }
    ++patch.rejected;
    return false;
}

// Fills through a disc chart: the rim is laid on a circle by arc length. Used when the
// rim folds over itself in its mean plane.
bool fill_unrolled(const Context& ctx, const std::vector<uint32_t>& loop, const std::vector<Vec3>& rim, Patch& patch) {
    const size_t k = loop.size();
    std::vector<double> along(k + 1, 0.0);
    for (size_t i = 0; i < k; ++i) along[i + 1] = along[i] + norm(sub(rim[(i + 1) % k], rim[i]));
    const double total = along[k];
    if (!(total > 0.0)) return false;
    const double two_pi = 6.283185307179586476925;
    const double radius = total / two_pi;
    std::vector<Vec2> rim_uv(k);
    for (size_t i = 0; i < k; ++i) {
        const double angle = two_pi * along[i] / total;
        rim_uv[i] = Vec2{radius * std::cos(angle), radius * std::sin(angle)};
    }
    const RimIndex index(rim_uv);
    ChartMesh chart;
    if (!triangulate_chart(rim_uv, true, &index, nullptr, chart)) return false;
    const size_t n = chart.uv.size();
    const Laplacian lap(chart, k);

    Vec3 centre{0, 0, 0};
    for (const Vec3& p : rim) {
        for (int a = 0; a < 3; ++a) centre[a] += p[a];
    }
    for (int a = 0; a < 3; ++a) centre[a] /= static_cast<double>(k);

    std::array<std::vector<double>, 3> coordinate;
    for (int a = 0; a < 3; ++a) {
        coordinate[a].assign(n, 0.0);
        for (size_t i = 0; i < k; ++i) coordinate[a][i] = rim[i][a] - centre[a];
        const Solve solve = solve_membrane(lap, coordinate[a]);
        patch.solver_iterations = std::max(patch.solver_iterations, solve.iterations);
        if (!solve.converged) {
            ++patch.rejected;
            return false;
        }
    }
    patch.new_vertices.resize(n - k);
    for (size_t i = k; i < n; ++i) {
        patch.new_vertices[i - k] = Vec3f{static_cast<float>(centre[0] + coordinate[0][i]),
                                          static_cast<float>(centre[1] + coordinate[1][i]),
                                          static_cast<float>(centre[2] + coordinate[2][i])};
    }
    copy_faces(chart, patch);
    patch.method = Method::unrolled;
    if (patch_is_clean(ctx, loop, patch)) return true;
    ++patch.rejected;
    return false;
}

Patch fill_loop(const Context& ctx, const std::vector<uint32_t>& loop) {
    const IndexedMesh& mesh = *ctx.mesh;
    const size_t k = loop.size();
    Patch patch;
    if (k == 3) {
        patch.faces.assign(1, Face{0, 1, 2});
        patch.method = Method::triangle;
        return patch;
    }

    Patch found;
    bool searched = false, search_found = false;
    if (k > kSearchOnlyLoop && ctx.faces != nullptr) {
        std::vector<Vec3> rim(k);
        for (size_t i = 0; i < k; ++i) rim[i] = to_vec(mesh.vertices[loop[i]]);
        bool planar = false;
        if (fill_in_mean_plane(ctx, loop, rim, patch, planar)) return patch;
        if (!planar) {
            if (k <= kSearchFirstFoldedLoop) {
                searched = true;
                search_found = fill_by_search(mesh, loop, found);
                if (search_found && patch_is_clean(ctx, loop, found)) {
                    found.rejected = patch.rejected;
                    found.solver_iterations = patch.solver_iterations;
                    return found;
                }
            }
            if (fill_unrolled(ctx, loop, rim, patch)) return patch;
        }
    }

    // No chart patch passed. The search result is used as it is, crossings included:
    // the surface is closed, and the union resolves what crosses.
    const uint32_t rejected = patch.rejected;
    const uint32_t iterations = patch.solver_iterations;
    if (searched && search_found) {
        patch = std::move(found);
    } else if (k > kMaxSearchLoop || searched || !fill_by_search(mesh, loop, patch)) {
        fill_by_fan(mesh, loop, patch);
    }
    patch.rejected = rejected;
    patch.solver_iterations = iterations;
    return patch;
}

double loop_span(const IndexedMesh& mesh, const std::vector<uint32_t>& loop) {
    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (uint32_t v : loop) {
        for (int a = 0; a < 3; ++a) {
            lo[a] = std::min(lo[a], static_cast<double>(mesh.vertices[v][a]));
            hi[a] = std::max(hi[a], static_cast<double>(mesh.vertices[v][a]));
        }
    }
    return std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                     (hi[2] - lo[2]) * (hi[2] - lo[2]));
}

} // namespace

FillStats fill_loops(IndexedMesh& mesh, const std::vector<std::vector<uint32_t>>& loops, int threads,
                     std::vector<Vec3f>* added_vertices) {
    FillStats stats;
    std::vector<size_t> todo;
    bool any_chart = false;
    for (size_t i = 0; i < loops.size(); ++i) {
        if (loops[i].size() < 3) continue;
        todo.push_back(i);
        any_chart = any_chart || loops[i].size() > kSearchOnlyLoop;
    }
    if (todo.empty()) return stats;

    std::unordered_map<uint64_t, uint32_t> rim_faces;
    std::unique_ptr<FaceIndex> face_index;
    Context ctx;
    ctx.mesh = &mesh;
    ctx.rim_faces = &rim_faces;
    ctx.inner_threads = todo.size() == 1 ? std::max(1, threads) : 1;
    if (any_chart) {
        std::vector<uint8_t> on_rim(mesh.vertices.size(), 0);
        for (size_t i : todo) {
            const std::vector<uint32_t>& loop = loops[i];
            if (loop.size() <= kSearchOnlyLoop) continue;
            for (size_t e = 0; e < loop.size(); ++e) {
                rim_faces.emplace(directed_key(loop[(e + 1) % loop.size()], loop[e]), kNone);
                on_rim[loop[e]] = 1;
            }
        }
        for (size_t f = 0; f < mesh.faces.size(); ++f) {
            const Face& face = mesh.faces[f];
            for (int c = 0; c < 3; ++c) {
                const uint32_t a = face[c], b = face[(c + 1) % 3];
                if (!on_rim[a] || !on_rim[b]) continue;
                const auto it = rim_faces.find(directed_key(a, b));
                if (it == rim_faces.end()) continue;
                it->second = it->second == kNone ? static_cast<uint32_t>(f) : kAmbiguous;
            }
        }
        face_index = std::make_unique<FaceIndex>(mesh);
        ctx.faces = face_index.get();
    }

    std::vector<Patch> patches(todo.size());
    auto fill_range = [&](const oneapi::tbb::blocked_range<size_t>& range) {
        for (size_t t = range.begin(); t != range.end(); ++t) patches[t] = fill_loop(ctx, loops[todo[t]]);
    };
    if (threads > 1 && todo.size() > 1) {
        oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<size_t>(0, todo.size(), 1), fill_range);
    } else {
        fill_range(oneapi::tbb::blocked_range<size_t>(0, todo.size(), 1));
    }

    for (size_t t = 0; t < todo.size(); ++t) {
        const std::vector<uint32_t>& loop = loops[todo[t]];
        const Patch& patch = patches[t];
        const size_t k = loop.size();
        const uint32_t base = static_cast<uint32_t>(mesh.vertices.size());
        mesh.vertices.insert(mesh.vertices.end(), patch.new_vertices.begin(), patch.new_vertices.end());
        if (added_vertices != nullptr) {
            added_vertices->insert(added_vertices->end(), patch.new_vertices.begin(), patch.new_vertices.end());
        }
        for (const Face& f : patch.faces) {
            Face g{};
            for (int c = 0; c < 3; ++c) g[c] = f[c] < k ? loop[f[c]] : base + (f[c] - static_cast<uint32_t>(k));
            mesh.faces.push_back(g);
        }
        ++stats.loops;
        stats.faces_added += patch.faces.size();
        stats.vertices_added += patch.new_vertices.size();
        stats.largest_loop_edges = std::max<uint64_t>(stats.largest_loop_edges, k);
        stats.largest_loop_span_mm = std::max(stats.largest_loop_span_mm, loop_span(mesh, loop));
        stats.chart_patches_rejected += patch.rejected;
        stats.solver_iterations = std::max<uint64_t>(stats.solver_iterations, patch.solver_iterations);
        switch (patch.method) {
            case Method::triangle: ++stats.single_triangle; break;
            case Method::flat: ++stats.flat; break;
            case Method::membrane: ++stats.membrane; break;
            case Method::plate: ++stats.plate; break;
            case Method::unrolled: ++stats.unrolled; break;
            case Method::search: ++stats.search; break;
            case Method::fan: ++stats.fan; break;
        }
    }
    return stats;
}

} // namespace atlas_repair::repair
