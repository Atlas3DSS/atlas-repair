#include "repair.hpp"

#include "winding.hpp"

#include <CGAL/Exact_predicates_exact_constructions_kernel.h>
#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>
#include <CGAL/Polygon_mesh_processing/triangulate_hole.h>
#include <CGAL/utility.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <exception>
#include <unordered_map>
#include <vector>

namespace atlas_repair::repair {

namespace {

using Epick = CGAL::Exact_predicates_inexact_constructions_kernel;
using Epeck = CGAL::Exact_predicates_exact_constructions_kernel;

struct HalfEdge {
    uint64_t key;
    uint32_t face;
    uint8_t corner;
    uint8_t forward; // 1 if the face runs low vertex -> high vertex along this edge

    bool operator<(const HalfEdge& o) const noexcept {
        if (key != o.key) return key < o.key;
        return face < o.face;
    }
};

std::vector<HalfEdge> sorted_half_edges(const IndexedMesh& mesh) {
    std::vector<HalfEdge> hes(mesh.faces.size() * 3);
    for (size_t f = 0; f < mesh.faces.size(); ++f) {
        for (int k = 0; k < 3; ++k) {
            const uint32_t a = mesh.faces[f][k];
            const uint32_t b = mesh.faces[f][(k + 1) % 3];
            hes[f * 3 + k] = HalfEdge{edge_key(a, b), static_cast<uint32_t>(f), static_cast<uint8_t>(k),
                                      static_cast<uint8_t>(a < b ? 1 : 0)};
        }
    }
    std::sort(hes.begin(), hes.end());
    return hes;
}

constexpr uint32_t kNone = 0xFFFFFFFFu;

// The face across one edge, and whether both faces run along that edge the same way.
struct Link {
    uint32_t face = kNone;
    uint8_t same_direction = 0;
};

// A face to start a winding ray from, ranked by the area of its yz projection.
struct Candidate {
    double area = 0.0;
    uint32_t face = kNone;
};

// Makes orientation consistent across every edge shared by exactly two faces. Within
// each connected group the majority orientation is kept, on the assumption that most
// of the author's faces are right. Returns the number of faces flipped.
uint64_t orient_consistently(IndexedMesh& mesh) {
    const size_t nf = mesh.faces.size();
    const std::vector<HalfEdge> hes = sorted_half_edges(mesh);

    std::vector<std::array<Link, 3>> links(nf);
    for (size_t i = 0; i < hes.size();) {
        size_t j = i + 1;
        while (j < hes.size() && hes[j].key == hes[i].key) ++j;
        if (j - i == 2) {
            const uint8_t same = (hes[i].forward == hes[i + 1].forward) ? 1 : 0;
            links[hes[i].face][hes[i].corner] = Link{hes[i + 1].face, same};
            links[hes[i + 1].face][hes[i + 1].corner] = Link{hes[i].face, same};
        }
        i = j;
    }

    std::vector<int8_t> flip(nf, -1);
    std::vector<uint32_t> stack, members;
    uint64_t flipped_total = 0;
    for (size_t seed = 0; seed < nf; ++seed) {
        if (flip[seed] >= 0) continue;
        flip[seed] = 0;
        stack.assign(1, static_cast<uint32_t>(seed));
        members.clear();
        uint64_t flipped = 0;
        while (!stack.empty()) {
            const uint32_t f = stack.back();
            stack.pop_back();
            members.push_back(f);
            flipped += static_cast<uint64_t>(flip[f]);
            for (const Link& link : links[f]) {
                if (link.face == kNone || flip[link.face] >= 0) continue;
                flip[link.face] = static_cast<int8_t>(flip[f] ^ link.same_direction);
                stack.push_back(link.face);
            }
        }
        const bool invert = flipped * 2 > members.size();
        for (uint32_t f : members) {
            if ((flip[f] != 0) != invert) {
                std::swap(mesh.faces[f][1], mesh.faces[f][2]);
                ++flipped_total;
            }
        }
    }
    return flipped_total;
}

struct CapStats {
    uint64_t loops = 0;
    uint64_t faces_added = 0;
    uint64_t largest_loop_edges = 0;
    double largest_loop_span_mm = 0.0;
    uint64_t fan_vertices_added = 0;
};

double loop_span(const IndexedMesh& mesh, const std::vector<uint32_t>& loop) {
    double lo[3] = {1e300, 1e300, 1e300}, hi[3] = {-1e300, -1e300, -1e300};
    for (uint32_t v : loop) {
        for (int k = 0; k < 3; ++k) {
            lo[k] = std::min(lo[k], static_cast<double>(mesh.vertices[v][k]));
            hi[k] = std::max(hi[k], static_cast<double>(mesh.vertices[v][k]));
        }
    }
    return std::sqrt((hi[0] - lo[0]) * (hi[0] - lo[0]) + (hi[1] - lo[1]) * (hi[1] - lo[1]) +
                     (hi[2] - lo[2]) * (hi[2] - lo[2]));
}

void cap_loop(IndexedMesh& mesh, const std::vector<uint32_t>& loop, CapStats& stats) {
    const size_t k = loop.size();
    ++stats.loops;
    if (k > stats.largest_loop_edges) stats.largest_loop_edges = k;
    stats.largest_loop_span_mm = std::max(stats.largest_loop_span_mm, loop_span(mesh, loop));

    if (k == 3) {
        mesh.faces.push_back(Face{loop[0], loop[1], loop[2]});
        ++stats.faces_added;
        return;
    }

    // Triangulating the loop itself adds no vertices. Very long loops skip it because
    // the search is superlinear.
    constexpr size_t kMaxTriangulatedLoop = 50000;
    if (k <= kMaxTriangulatedLoop) {
        try {
            std::vector<Epick::Point_3> polyline;
            polyline.reserve(k);
            for (uint32_t v : loop) {
                polyline.emplace_back(mesh.vertices[v][0], mesh.vertices[v][1], mesh.vertices[v][2]);
            }
            std::vector<CGAL::Triple<int, int, int>> patch;
            CGAL::Polygon_mesh_processing::triangulate_hole_polyline(
                polyline, std::back_inserter(patch),
                CGAL::parameters::use_2d_constrained_delaunay_triangulation(true));
            if (patch.size() == k - 2) {
                for (const auto& t : patch) {
                    mesh.faces.push_back(Face{loop[t.first], loop[t.second], loop[t.third]});
                }
                stats.faces_added += patch.size();
                return;
            }
        } catch (const std::exception&) {
            // Fall through to the fan.
        }
    }

    double c[3] = {0.0, 0.0, 0.0};
    for (uint32_t v : loop) {
        for (int a = 0; a < 3; ++a) c[a] += static_cast<double>(mesh.vertices[v][a]);
    }
    const uint32_t centre = static_cast<uint32_t>(mesh.vertices.size());
    mesh.vertices.push_back(Vec3f{static_cast<float>(c[0] / k), static_cast<float>(c[1] / k),
                                  static_cast<float>(c[2] / k)});
    ++stats.fan_vertices_added;
    for (size_t i = 0; i < k; ++i) {
        mesh.faces.push_back(Face{loop[i], loop[(i + 1) % k], centre});
    }
    stats.faces_added += k;
}

// A surface encloses a well-defined region only if every edge is traversed equally
// often in both directions. The edges where that fails form closed directed loops
// (each face contributes a closed cycle, so the leftover has no end points). Each
// loop is capped with a patch that traverses it the missing way.
CapStats cap_boundary_loops(IndexedMesh& mesh) {
    CapStats stats;
    const std::vector<HalfEdge> hes = sorted_half_edges(mesh);

    std::unordered_map<uint32_t, std::vector<uint32_t>> out; // missing half-edges: from -> to
    for (size_t i = 0; i < hes.size();) {
        size_t j = i;
        int forward = 0, backward = 0;
        while (j < hes.size() && hes[j].key == hes[i].key) {
            if (hes[j].forward) ++forward; else ++backward;
            ++j;
        }
        const uint32_t lo = static_cast<uint32_t>(hes[i].key >> 32);
        const uint32_t hi = static_cast<uint32_t>(hes[i].key & 0xFFFFFFFFu);
        for (int n = forward; n > backward; --n) out[hi].push_back(lo);
        for (int n = backward; n > forward; --n) out[lo].push_back(hi);
        i = j;
    }
    if (out.empty()) {
        return stats;
    }

    std::vector<uint32_t> starts;
    starts.reserve(out.size());
    for (const auto& [v, targets] : out) starts.push_back(v);
    std::sort(starts.begin(), starts.end()); // deterministic order

    std::vector<uint32_t> path;
    std::unordered_map<uint32_t, size_t> position;
    std::vector<std::vector<uint32_t>> loops;
    for (uint32_t s : starts) {
        while (!out[s].empty()) {
            path.assign(1, s);
            position.clear();
            position[s] = 0;
            uint32_t cur = s;
            while (true) {
                std::vector<uint32_t>& targets = out[cur];
                if (targets.empty()) break; // cannot happen for a balanced leftover; drop the path
                const uint32_t next = targets.back();
                targets.pop_back();
                auto it = position.find(next);
                if (it == position.end()) {
                    position[next] = path.size();
                    path.push_back(next);
                    cur = next;
                    continue;
                }
                // Closed a simple loop; cut it off the path and carry on from its base.
                const size_t base = it->second;
                loops.emplace_back(path.begin() + static_cast<std::ptrdiff_t>(base), path.end());
                for (size_t p = base + 1; p < path.size(); ++p) position.erase(path[p]);
                path.resize(base + 1);
                cur = next;
                if (base == 0 && out[s].empty()) break;
            }
        }
    }

    for (const auto& loop : loops) {
        if (loop.size() >= 3) {
            cap_loop(mesh, loop, stats);
        }
    }
    return stats;
}

// Turns inside-out shells the right way round. For one face of each shell the winding
// number on its front side is computed against the whole mesh: a negative value means
// the shell's normals point into space that nothing encloses. Outward shells give 0 or
// more there, and so does an inward-facing cavity inside a solid, which is left alone.
uint64_t fix_inverted_shells(IndexedMesh& mesh) {
    const size_t nf = mesh.faces.size();
    if (nf == 0) return 0;

    Dsu vertex_groups(mesh.vertices.size());
    for (const Face& f : mesh.faces) {
        vertex_groups.unite(f[0], f[1]);
        vertex_groups.unite(f[1], f[2]);
    }
    std::unordered_map<uint32_t, uint32_t> shell_of_root;
    std::vector<uint32_t> face_shell(nf);
    for (size_t f = 0; f < nf; ++f) {
        const uint32_t root = vertex_groups.find(mesh.faces[f][0]);
        auto [it, inserted] = shell_of_root.emplace(root, static_cast<uint32_t>(shell_of_root.size()));
        face_shell[f] = it->second;
    }
    const size_t shells = shell_of_root.size();

    // Up to four candidate faces per shell, largest yz projection first: a face seen
    // broadside from +x gives the ray the most room.
    constexpr int kCandidates = 4;
    std::vector<std::array<Candidate, kCandidates>> candidates(shells);
    for (size_t f = 0; f < nf; ++f) {
        const Vec3f& a = mesh.vertices[mesh.faces[f][0]];
        const Vec3f& b = mesh.vertices[mesh.faces[f][1]];
        const Vec3f& c = mesh.vertices[mesh.faces[f][2]];
        const double area = std::fabs((static_cast<double>(b[1]) - a[1]) * (static_cast<double>(c[2]) - a[2]) -
                                      (static_cast<double>(b[2]) - a[2]) * (static_cast<double>(c[1]) - a[1]));
        Candidate cand{area, static_cast<uint32_t>(f)};
        for (Candidate& slot : candidates[face_shell[f]]) {
            if (cand.area > slot.area) std::swap(cand, slot);
        }
    }

    std::vector<Epeck::Point_3> points;
    points.reserve(mesh.vertices.size());
    for (const Vec3f& v : mesh.vertices) points.emplace_back(v[0], v[1], v[2]);

    std::vector<int8_t> decided(shells, 0); // 0 = unknown, 1 = keep, 2 = flip
    for (int attempt = 0; attempt < kCandidates; ++attempt) {
        std::vector<uint32_t> source, query_shell;
        std::vector<Epeck::Point_3> start;
        std::vector<int8_t> front_is_plus_x;
        for (size_t s = 0; s < shells; ++s) {
            if (decided[s] != 0) continue;
            const Candidate& cand = candidates[s][attempt];
            if (cand.face == kNone) continue;
            const Face& f = mesh.faces[cand.face];
            const Epeck::Point_2 a2(points[f[0]].y(), points[f[0]].z());
            const Epeck::Point_2 b2(points[f[1]].y(), points[f[1]].z());
            const Epeck::Point_2 c2(points[f[2]].y(), points[f[2]].z());
            const CGAL::Orientation o = CGAL::orientation(a2, b2, c2);
            if (o == CGAL::ZERO) continue;
            source.push_back(cand.face);
            query_shell.push_back(static_cast<uint32_t>(s));
            start.push_back(CGAL::centroid(points[f[0]], points[f[1]], points[f[2]]));
            front_is_plus_x.push_back(o == CGAL::POSITIVE ? 1 : 0);
        }
        if (source.empty()) continue;

        std::vector<int32_t> winding;
        std::vector<uint8_t> ok;
        stab_winding<Epeck>(points, mesh.faces, {}, source, start, winding, ok);
        for (size_t i = 0; i < source.size(); ++i) {
            if (!ok[i]) continue;
            // Crossing a face from front to back adds its weight (1 here).
            const int32_t front = front_is_plus_x[i] ? winding[i] : winding[i] - 1;
            decided[query_shell[i]] = (front < 0) ? 2 : 1;
        }
    }

    uint64_t flipped_shells = 0;
    std::vector<uint8_t> counted(shells, 0);
    for (size_t f = 0; f < nf; ++f) {
        const uint32_t s = face_shell[f];
        if (decided[s] != 2) continue;
        std::swap(mesh.faces[f][1], mesh.faces[f][2]);
        if (!counted[s]) {
            counted[s] = 1;
            ++flipped_shells;
        }
    }
    return flipped_shells;
}

} // namespace

nlohmann::json heal(IndexedMesh& mesh, int threads) {
    uint64_t duplicates = cancel_duplicate_faces(mesh);
    uint64_t collinear = resolve_collinear_faces(mesh);
    const uint64_t flipped = orient_consistently(mesh);
    const CapStats caps = cap_boundary_loops(mesh);
    if (caps.loops > 0) {
        // A cap can fold back onto an existing face or contain collinear triangles. Copies
        // facing the same way are kept here: a cap may be exactly the second copy that
        // two shells sharing a face need, and dropping it would reopen the surface.
        if (caps.fan_vertices_added > 0) {
            reindex(mesh, threads);
        }
        duplicates += cancel_duplicate_faces(mesh, true);
        collinear += resolve_collinear_faces(mesh);
    }
    const uint64_t shells_flipped = fix_inverted_shells(mesh);

    return nlohmann::json{
        {"duplicate_faces_removed", duplicates},
        {"collinear_faces_removed", collinear},
        {"faces_flipped", flipped},
        {"holes_capped", caps.loops},
        {"cap_faces_added", caps.faces_added},
        {"largest_hole_edges", caps.largest_loop_edges},
        {"largest_hole_span_mm", caps.largest_loop_span_mm},
        {"inside_out_shells_flipped", shells_flipped},
    };
}

} // namespace atlas_repair::repair
