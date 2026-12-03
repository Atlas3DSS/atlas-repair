#include "repair.hpp"

#include "../core/bvh.hpp"
#include "../core/predicates.hpp"
#include "winding.hpp"

#include <CGAL/Exact_predicates_exact_constructions_kernel.h>
#include <CGAL/Polygon_mesh_processing/autorefinement.h>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_sort.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace atlas_repair::repair {

namespace {

using Epeck = CGAL::Exact_predicates_exact_constructions_kernel;
using Point = Epeck::Point_3;
namespace PMP = CGAL::Polygon_mesh_processing;

constexpr uint32_t kNone = 0xFFFFFFFFu;

struct HalfEdge {
    uint64_t key;
    uint32_t face;
    uint8_t forward;  // 1 if the face runs low vertex -> high vertex along this edge
    uint8_t corner;   // corner index of the vertex opposite the edge

    bool operator<(const HalfEdge& o) const noexcept {
        if (key != o.key) return key < o.key;
        return face < o.face;
    }
};

// A face to start a winding ray from, ranked by the area of its yz projection.
struct Candidate {
    double area = 0.0;
    uint32_t face = kNone;
};

// One step across a face from one region into the next, and the change in winding number.
struct Step {
    uint32_t region;
    int32_t delta;
};

// Each face has two sides. Seen along its edge from low to high vertex, a forward face
// has its front (the side its normal points to) on the counterclockwise side.
inline uint32_t front_side(uint32_t face) noexcept { return 2 * face; }
inline uint32_t back_side(uint32_t face) noexcept { return 2 * face + 1; }
inline uint32_t ccw_side(const HalfEdge& h) noexcept { return h.forward ? front_side(h.face) : back_side(h.face); }
inline uint32_t cw_side(const HalfEdge& h) noexcept { return h.forward ? back_side(h.face) : front_side(h.face); }

// Sorts the faces around one edge counterclockwise about the axis low -> high, starting
// at the first entry. Uses exact orientation tests only.
void radial_sort(HalfEdge* begin, HalfEdge* end, const std::vector<Point>& points, const std::vector<Face>& faces) {
    const uint32_t u = static_cast<uint32_t>(begin->key >> 32);
    const uint32_t v = static_cast<uint32_t>(begin->key & 0xFFFFFFFFu);
    const Point& U = points[u];
    const Point& V = points[v];
    auto opposite = [&](const HalfEdge& h) -> const Point& { return points[faces[h.face][h.corner]]; };
    const Point& ref = opposite(*begin);

    struct Item { HalfEdge he; int bucket; };
    std::vector<Item> items;
    items.reserve(static_cast<size_t>(end - begin));
    items.push_back(Item{*begin, 0});
    for (HalfEdge* h = begin + 1; h != end; ++h) {
        const Point& c = opposite(*h);
        int bucket;
        switch (CGAL::orientation(U, V, ref, c)) {
            case CGAL::POSITIVE: bucket = 1; break;                     // angle in (0, pi)
            case CGAL::NEGATIVE: bucket = 3; break;                     // angle in (pi, 2 pi)
            default:
                bucket = (CGAL::coplanar_orientation(U, V, ref, c) == CGAL::POSITIVE) ? 0 : 2; // angle 0 or pi
        }
        items.push_back(Item{*h, bucket});
    }
    std::sort(items.begin() + 1, items.end(), [&](const Item& a, const Item& b) {
        if (a.bucket != b.bucket) return a.bucket < b.bucket;
        if (a.bucket == 1 || a.bucket == 3) {
            return CGAL::orientation(U, V, opposite(a.he), opposite(b.he)) == CGAL::POSITIVE;
        }
        return false;
    });
    for (size_t i = 0; i < items.size(); ++i) begin[i] = items[i].he;
}

// Float32 rounding leaves slivers a few rounding steps wide: needles with two corners
// almost on top of each other, and caps with a corner almost on the opposite edge. They
// cross their neighbours again after every pass, and they stop touching parts from
// being moved apart. Around faces that still intersect and around places where the
// surface touches itself, this reroutes edges through cap apexes and merges vertices
// closer than `radius`. Both keep a closed surface closed and move nothing further
// than `radius`. Returns the number of faces and vertices changed.
uint64_t clean_slivers_near_defects(IndexedMesh& mesh, int threads, double radius) {
    std::vector<uint32_t> all(mesh.faces.size());
    std::iota(all.begin(), all.end(), uint32_t{0});
    const core::BvhSelfIntersectionResult si = core::find_self_intersections(mesh.vertices, mesh.faces, all, threads);

    std::vector<uint8_t> seed = non_manifold_vertex_mask(mesh);
    for (size_t f = 0; f < mesh.faces.size(); ++f) {
        if (!si.face_flags[f]) continue;
        for (uint32_t v : mesh.faces[f]) seed[v] = 1;
    }
    if (std::find(seed.begin(), seed.end(), uint8_t{1}) == seed.end()) return 0;

    // Caps first: this changes faces only, so `seed` stays valid for the merge below.
    const uint64_t caps = resolve_collinear_faces(mesh, radius, &seed);

    struct Cell {
        int64_t x, y, z;
        bool operator==(const Cell& o) const noexcept { return x == o.x && y == o.y && z == o.z; }
    };
    struct CellHash {
        size_t operator()(const Cell& c) const noexcept {
            uint64_t h = static_cast<uint64_t>(c.x) * 0x9E3779B97F4A7C15ull;
            h ^= static_cast<uint64_t>(c.y) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
            h ^= static_cast<uint64_t>(c.z) * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
            return static_cast<size_t>(h);
        }
    };
    auto cell_of = [&](const Vec3f& p) {
        return Cell{static_cast<int64_t>(std::floor(p[0] / radius)), static_cast<int64_t>(std::floor(p[1] / radius)),
                    static_cast<int64_t>(std::floor(p[2] / radius))};
    };

    // Only cells around a seed can hold a merge partner, so only those are indexed.
    std::unordered_map<Cell, std::vector<uint32_t>, CellHash> grid;
    for (uint32_t v = 0; v < mesh.vertices.size(); ++v) {
        if (!seed[v]) continue;
        const Cell c = cell_of(mesh.vertices[v]);
        for (int64_t dx = -1; dx <= 1; ++dx)
            for (int64_t dy = -1; dy <= 1; ++dy)
                for (int64_t dz = -1; dz <= 1; ++dz) grid.try_emplace(Cell{c.x + dx, c.y + dy, c.z + dz});
    }
    for (uint32_t v = 0; v < mesh.vertices.size(); ++v) {
        auto it = grid.find(cell_of(mesh.vertices[v]));
        if (it != grid.end()) it->second.push_back(v);
    }

    Dsu clusters(mesh.vertices.size());
    const double radius_sq = radius * radius;
    for (uint32_t v = 0; v < mesh.vertices.size(); ++v) {
        if (!seed[v]) continue;
        const Vec3f& p = mesh.vertices[v];
        const Cell c = cell_of(p);
        for (int64_t dx = -1; dx <= 1; ++dx) {
            for (int64_t dy = -1; dy <= 1; ++dy) {
                for (int64_t dz = -1; dz <= 1; ++dz) {
                    auto it = grid.find(Cell{c.x + dx, c.y + dy, c.z + dz});
                    if (it == grid.end()) continue;
                    for (uint32_t w : it->second) {
                        const Vec3f& q = mesh.vertices[w];
                        const double ex = static_cast<double>(p[0]) - q[0];
                        const double ey = static_cast<double>(p[1]) - q[1];
                        const double ez = static_cast<double>(p[2]) - q[2];
                        if (ex * ex + ey * ey + ez * ez <= radius_sq) clusters.unite(v, w);
                    }
                }
            }
        }
    }
    uint64_t moved = 0;
    for (uint32_t v = 0; v < mesh.vertices.size(); ++v) {
        const uint32_t root = clusters.find(v); // the lowest index, so the choice is deterministic
        if (root != v) ++moved;
    }
    for (Face& f : mesh.faces) {
        for (uint32_t& v : f) v = clusters.find(v);
    }
    return moved + caps;
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

} // namespace

nlohmann::json union_pass(IndexedMesh& mesh, int threads, double merge_radius_mm, const Progress& progress) {
    const auto t0 = std::chrono::steady_clock::now();
    auto report = [&](std::string_view stage, double fraction) {
        if (progress) progress(stage, fraction);
    };
    nlohmann::json stats;
    stats["input_faces"] = mesh.faces.size();

    if (merge_radius_mm > 0.0) {
        const uint64_t moved = clean_slivers_near_defects(mesh, threads, merge_radius_mm);
        stats["slivers_cleaned"] = moved;
        stats["sliver_radius_mm"] = merge_radius_mm;
        if (moved > 0) {
            reindex(mesh, threads);
            cancel_duplicate_faces(mesh, true);
            resolve_collinear_faces(mesh);
        }
    }

    // 1. Exact arrangement: afterwards two faces meet only in a shared vertex or edge.
    report("Resolving intersections", 0.0);
    std::vector<Point> points;
    points.reserve(mesh.vertices.size());
    for (const Vec3f& v : mesh.vertices) points.emplace_back(v[0], v[1], v[2]);
    std::vector<std::array<std::size_t, 3>> soup(mesh.faces.size());
    for (size_t f = 0; f < mesh.faces.size(); ++f) {
        soup[f] = {mesh.faces[f][0], mesh.faces[f][1], mesh.faces[f][2]};
    }
    PMP::autorefine_triangle_soup(points, soup, CGAL::parameters::concurrency_tag(CGAL::Parallel_tag()));
    stats["arrangement_faces"] = soup.size();
    stats["arrangement_seconds"] = seconds_since(t0);

    // Evaluate every coordinate exactly once, up front. Later predicates then only read
    // the points, and their interval filters are as tight as doubles allow.
    report("Classifying regions", 0.0);
    std::vector<std::array<double, 3>> approx(points.size());
    oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<size_t>(0, points.size(), 1024),
                              [&](const oneapi::tbb::blocked_range<size_t>& r) {
                                  for (size_t i = r.begin(); i != r.end(); ++i) {
                                      points[i].x().exact();
                                      points[i].y().exact();
                                      points[i].z().exact();
                                      approx[i] = {CGAL::to_double(points[i].x()), CGAL::to_double(points[i].y()),
                                                   CGAL::to_double(points[i].z())};
                                  }
                              });

    // 2. One face per distinct vertex triple, weighted by how many copies it stands for.
    //    Opposite copies cancel: two solids that share a wall lose the wall.
    std::vector<Face> faces;
    std::vector<int32_t> weights;
    {
        struct Rec { uint32_t a, b, c; int32_t sign; };
        std::vector<Rec> recs;
        recs.reserve(soup.size());
        for (const auto& t : soup) {
            uint32_t a = static_cast<uint32_t>(t[0]), b = static_cast<uint32_t>(t[1]), c = static_cast<uint32_t>(t[2]);
            if (a == b || b == c || a == c) continue;
            int32_t sign = 1;
            if (a > b) { std::swap(a, b); sign = -sign; }
            if (b > c) { std::swap(b, c); sign = -sign; }
            if (a > b) { std::swap(a, b); sign = -sign; }
            recs.push_back(Rec{a, b, c, sign});
        }
        soup.clear();
        soup.shrink_to_fit();
        oneapi::tbb::parallel_sort(recs.begin(), recs.end(), [](const Rec& x, const Rec& y) {
            if (x.a != y.a) return x.a < y.a;
            if (x.b != y.b) return x.b < y.b;
            return x.c < y.c;
        });
        for (size_t i = 0; i < recs.size();) {
            size_t j = i;
            int32_t net = 0;
            while (j < recs.size() && recs[j].a == recs[i].a && recs[j].b == recs[i].b && recs[j].c == recs[i].c) {
                net += recs[j].sign;
                ++j;
            }
            if (net > 0) {
                faces.push_back(Face{recs[i].a, recs[i].b, recs[i].c});
                weights.push_back(net);
            } else if (net < 0) {
                faces.push_back(Face{recs[i].a, recs[i].c, recs[i].b});
                weights.push_back(-net);
            }
            i = j;
        }
    }
    const size_t nf = faces.size();
    if (nf == 0) {
        mesh = IndexedMesh{};
        stats["classified"] = true;
        stats["output_faces"] = 0;
        return stats;
    }

    // 3. Regions. Walking around an edge, each face's trailing side and the next face's
    //    leading side border the same region. Uniting those pairs over all edges leaves
    //    one set of face sides per region.
    std::vector<HalfEdge> hes(nf * 3);
    oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<size_t>(0, nf, 4096),
                              [&](const oneapi::tbb::blocked_range<size_t>& r) {
                                  for (size_t f = r.begin(); f != r.end(); ++f) {
                                      for (int k = 0; k < 3; ++k) {
                                          const uint32_t a = faces[f][k];
                                          const uint32_t b = faces[f][(k + 1) % 3];
                                          hes[f * 3 + k] = HalfEdge{edge_key(a, b), static_cast<uint32_t>(f),
                                                                    static_cast<uint8_t>(a < b ? 1 : 0),
                                                                    static_cast<uint8_t>((k + 2) % 3)};
                                      }
                                  }
                              });
    oneapi::tbb::parallel_sort(hes.begin(), hes.end());

    std::vector<std::pair<uint32_t, uint32_t>> fans; // edges with more than two faces
    for (size_t i = 0; i < hes.size();) {
        size_t j = i + 1;
        while (j < hes.size() && hes[j].key == hes[i].key) ++j;
        if (j - i > 2) fans.emplace_back(static_cast<uint32_t>(i), static_cast<uint32_t>(j));
        i = j;
    }
    oneapi::tbb::parallel_for(oneapi::tbb::blocked_range<size_t>(0, fans.size(), 64),
                              [&](const oneapi::tbb::blocked_range<size_t>& r) {
                                  for (size_t i = r.begin(); i != r.end(); ++i) {
                                      radial_sort(hes.data() + fans[i].first, hes.data() + fans[i].second, points, faces);
                                  }
                              });

    // Inside and outside are only defined if every edge is traversed equally often in
    // both directions. If not, nothing is classified and the caller closes the surface first.
    uint64_t unbalanced_edges = 0;
    for (size_t i = 0; i < hes.size();) {
        size_t j = i;
        int64_t net = 0;
        while (j < hes.size() && hes[j].key == hes[i].key) {
            net += hes[j].forward ? weights[hes[j].face] : -weights[hes[j].face];
            ++j;
        }
        if (net != 0) ++unbalanced_edges;
        i = j;
    }
    stats["unbalanced_edges_in_arrangement"] = unbalanced_edges;
    if (unbalanced_edges > 0) {
        stats["classified"] = false;
        return stats;
    }
    stats["classified"] = true;

    Dsu sides(2 * nf);
    for (size_t i = 0; i < hes.size();) {
        size_t j = i + 1;
        while (j < hes.size() && hes[j].key == hes[i].key) ++j;
        const size_t k = j - i;
        for (size_t n = 0; n < k; ++n) {
            sides.unite(ccw_side(hes[i + n]), cw_side(hes[i + (n + 1) % k]));
        }
        i = j;
    }
    hes.clear();
    hes.shrink_to_fit();

    std::vector<uint32_t> region_of_side(2 * nf);
    uint32_t regions = 0;
    {
        std::vector<uint32_t> id_of_root(2 * nf, kNone);
        for (uint32_t s = 0; s < 2 * nf; ++s) {
            const uint32_t root = sides.find(s);
            if (id_of_root[root] == kNone) id_of_root[root] = regions++;
            region_of_side[s] = id_of_root[root];
        }
    }

    // Regions that touch through a face form a group; winding numbers inside a group
    // follow from one known region by walking across faces.
    Dsu groups(regions);
    for (uint32_t f = 0; f < nf; ++f) {
        groups.unite(region_of_side[front_side(f)], region_of_side[back_side(f)]);
    }
    std::vector<uint32_t> group_of_region(regions);
    uint32_t group_count = 0;
    {
        std::vector<uint32_t> id_of_root(regions, kNone);
        for (uint32_t r = 0; r < regions; ++r) {
            const uint32_t root = groups.find(r);
            if (id_of_root[root] == kNone) id_of_root[root] = group_count++;
            group_of_region[r] = id_of_root[root];
        }
    }

    // 4. One exact ray per group fixes the winding number of one region.
    constexpr int kCandidates = 4;
    std::vector<std::array<Candidate, kCandidates>> candidates(group_count);
    for (uint32_t f = 0; f < nf; ++f) {
        const auto& a = approx[faces[f][0]];
        const auto& b = approx[faces[f][1]];
        const auto& c = approx[faces[f][2]];
        Candidate cand{std::fabs((b[1] - a[1]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[1] - a[1])), f};
        for (Candidate& slot : candidates[group_of_region[region_of_side[front_side(f)]]]) {
            if (cand.area > slot.area) std::swap(cand, slot);
        }
    }

    std::vector<int32_t> winding(regions, 0);
    std::vector<uint8_t> known(regions, 0);
    std::vector<uint32_t> seed_region(group_count, kNone);
    // Start points: the centroid first, then points pulled toward each corner.
    static constexpr int kBary[4][3] = {{1, 1, 1}, {2, 1, 1}, {1, 2, 1}, {1, 1, 2}};
    for (int attempt = 0; attempt < kCandidates * 4; ++attempt) {
        std::vector<uint32_t> source, query_group;
        std::vector<Point> start;
        std::vector<uint8_t> front_is_plus_x;
        bool pending = false;
        for (uint32_t g = 0; g < group_count; ++g) {
            if (seed_region[g] != kNone) continue;
            pending = true;
            const Candidate& cand = candidates[g][attempt % kCandidates];
            if (cand.face == kNone) continue;
            const Face& f = faces[cand.face];
            const Point& A = points[f[0]];
            const Point& B = points[f[1]];
            const Point& C = points[f[2]];
            const CGAL::Orientation o = CGAL::orientation(Epeck::Point_2(A.y(), A.z()), Epeck::Point_2(B.y(), B.z()),
                                                          Epeck::Point_2(C.y(), C.z()));
            if (o == CGAL::ZERO) continue;
            const int* w = kBary[attempt / kCandidates];
            source.push_back(cand.face);
            query_group.push_back(g);
            start.push_back(CGAL::barycenter(A, Epeck::FT(w[0]), B, Epeck::FT(w[1]), C, Epeck::FT(w[2])));
            start.back().x().exact(); // evaluate before the point is shared between threads
            front_is_plus_x.push_back(o == CGAL::POSITIVE ? 1 : 0);
        }
        if (!pending) break;
        if (source.empty()) continue;
        std::vector<int32_t> w_plus;
        std::vector<uint8_t> ok;
        stab_winding<Epeck>(points, faces, weights, source, start, w_plus, ok);
        for (size_t i = 0; i < source.size(); ++i) {
            if (!ok[i]) continue;
            const uint32_t side = front_is_plus_x[i] ? front_side(source[i]) : back_side(source[i]);
            const uint32_t region = region_of_side[side];
            winding[region] = w_plus[i];
            known[region] = 1;
            seed_region[query_group[i]] = region;
        }
    }

    // 5. Spread winding numbers through each group. Crossing a face from its front to
    //    its back adds the face's weight.
    std::vector<uint32_t> offsets(regions + 1, 0);
    for (uint32_t f = 0; f < nf; ++f) {
        ++offsets[region_of_side[front_side(f)] + 1];
        ++offsets[region_of_side[back_side(f)] + 1];
    }
    for (uint32_t r = 0; r < regions; ++r) offsets[r + 1] += offsets[r];
    std::vector<Step> steps(offsets[regions]);
    {
        std::vector<uint32_t> cursor(offsets.begin(), offsets.end() - 1);
        for (uint32_t f = 0; f < nf; ++f) {
            const uint32_t front = region_of_side[front_side(f)];
            const uint32_t back = region_of_side[back_side(f)];
            steps[cursor[front]++] = Step{back, weights[f]};
            steps[cursor[back]++] = Step{front, -weights[f]};
        }
    }
    uint64_t conflicts = 0;
    uint64_t unresolved_groups = 0;
    std::vector<uint32_t> queue;
    for (uint32_t g = 0; g < group_count; ++g) {
        if (seed_region[g] == kNone) {
            ++unresolved_groups;
            continue;
        }
        queue.assign(1, seed_region[g]);
        for (size_t head = 0; head < queue.size(); ++head) {
            const uint32_t r = queue[head];
            for (uint32_t s = offsets[r]; s < offsets[r + 1]; ++s) {
                const Step& step = steps[s];
                const int32_t w = winding[r] + step.delta;
                if (!known[step.region]) {
                    known[step.region] = 1;
                    winding[step.region] = w;
                    queue.push_back(step.region);
                } else if (winding[step.region] != w) {
                    ++conflicts;
                }
            }
        }
    }

    // 6. Keep the faces between outside (winding <= 0) and inside (winding >= 1), with
    //    the normal pointing outside.
    report("Building the outer surface", 0.0);
    std::vector<Tri3f> kept;
    kept.reserve(nf / 2);
    auto emit = [&](uint32_t a, uint32_t b, uint32_t c) {
        Tri3f t;
        const uint32_t idx[3] = {a, b, c};
        for (int k = 0; k < 3; ++k) {
            // Adding zero turns a negative zero into a positive one.
            for (int axis = 0; axis < 3; ++axis) t.v[k][axis] = static_cast<float>(approx[idx[k]][axis]) + 0.0f;
        }
        kept.push_back(t);
    };
    for (uint32_t f = 0; f < nf; ++f) {
        const uint32_t front = region_of_side[front_side(f)];
        const uint32_t back = region_of_side[back_side(f)];
        if (!known[front] || !known[back]) {
            emit(faces[f][0], faces[f][1], faces[f][2]); // no reference for this group: leave it as it was
            continue;
        }
        const bool front_inside = winding[front] >= 1;
        const bool back_inside = winding[back] >= 1;
        if (front_inside == back_inside) continue;
        if (back_inside) {
            emit(faces[f][0], faces[f][1], faces[f][2]);
        } else {
            emit(faces[f][0], faces[f][2], faces[f][1]);
        }
    }

    // The arrangement numbers its points in the order its threads happened to produce
    // them, so the faces come out in a different order on every run. Start each face at
    // its smallest corner and sort the faces, which makes the output the same for any
    // number of threads.
    for (Tri3f& t : kept) {
        int first = 0;
        for (int k = 1; k < 3; ++k) {
            if (t.v[k] < t.v[first]) first = k;
        }
        if (first != 0) t = Tri3f{{{t.v[first], t.v[(first + 1) % 3], t.v[(first + 2) % 3]}}};
    }
    oneapi::tbb::parallel_sort(kept.begin(), kept.end(), [](const Tri3f& x, const Tri3f& y) { return x.v < y.v; });

    // Rounding to float32 can collapse or flatten small faces; clean those up here. Any
    // intersections it introduced are found by the caller's audit.
    mesh = index_soup(kept, threads);
    const uint64_t cancelled = cancel_duplicate_faces(mesh, true);
    const uint64_t collinear = resolve_collinear_faces(mesh);
    if (collinear > 0) {
        cancel_duplicate_faces(mesh, true);
    }

    stats["distinct_faces"] = nf;
    stats["regions"] = regions;
    stats["winding_conflicts"] = conflicts;
    stats["unresolved_groups"] = unresolved_groups;
    stats["duplicate_faces_cancelled_after_rounding"] = cancelled;
    stats["collinear_faces_removed_after_rounding"] = collinear;
    stats["output_faces"] = mesh.faces.size();
    stats["seconds"] = seconds_since(t0);
    return stats;
}

} // namespace atlas_repair::repair
