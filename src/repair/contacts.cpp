#include "repair.hpp"

#include "../core/bvh.hpp"
#include "../core/predicates.hpp"

#include <CGAL/Exact_predicates_inexact_constructions_kernel.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace atlas_repair::repair {

namespace {

using Epick = CGAL::Exact_predicates_inexact_constructions_kernel;

struct HalfEdge {
    uint64_t key;
    uint32_t face;
    uint8_t forward; // 1 if the face runs low vertex -> high vertex along this edge
    uint8_t corner;  // corner index where the half-edge starts

    bool operator<(const HalfEdge& o) const noexcept {
        if (key != o.key) return key < o.key;
        return face < o.face;
    }
};

inline Epick::Point_3 to_point(const Vec3f& p) {
    return Epick::Point_3(p[0], p[1], p[2]);
}

// The two faces share the edge; unite their corners at each end of it.
inline void unite_across_edge(Dsu& corners, const std::vector<Face>& faces, const HalfEdge& a, const HalfEdge& b) {
    const uint32_t a_tail = a.face * 3 + a.corner;
    const uint32_t a_head = a.face * 3 + (a.corner + 1) % 3;
    const uint32_t b_tail = b.face * 3 + b.corner;
    const uint32_t b_head = b.face * 3 + (b.corner + 1) % 3;
    if (faces[a.face][a.corner] == faces[b.face][b.corner]) {
        corners.unite(a_tail, b_tail);
        corners.unite(a_head, b_head);
    } else {
        corners.unite(a_tail, b_head);
        corners.unite(a_head, b_tail);
    }
}

// Per fan: summed face normals (area-weighted) and summed positions of its other vertices.
struct FanSum {
    double n[3] = {0, 0, 0};
    double ring[3] = {0, 0, 0};
    uint32_t count = 0;
};

struct PositionHash {
    size_t operator()(const Vec3f& p) const noexcept {
        uint32_t bits[3];
        for (int k = 0; k < 3; ++k) {
            float f = p[k] == 0.0f ? 0.0f : p[k]; // +0 and -0 are the same position
            std::memcpy(&bits[k], &f, sizeof(float));
        }
        uint64_t h = bits[0] * 0x9E3779B97F4A7C15ull;
        h ^= bits[1] * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2);
        h ^= bits[2] * 0x165667B19E3779F9ull + (h << 6) + (h >> 2);
        return static_cast<size_t>(h);
    }
};

} // namespace

nlohmann::json separate_contacts(IndexedMesh& mesh, int threads, double move_mm) {
    const size_t nf = mesh.faces.size();
    std::vector<HalfEdge> hes(nf * 3);
    for (size_t f = 0; f < nf; ++f) {
        for (int k = 0; k < 3; ++k) {
            const uint32_t a = mesh.faces[f][k];
            const uint32_t b = mesh.faces[f][(k + 1) % 3];
            hes[f * 3 + k] = HalfEdge{edge_key(a, b), static_cast<uint32_t>(f), static_cast<uint8_t>(a < b ? 1 : 0),
                                      static_cast<uint8_t>(k)};
        }
    }
    std::sort(hes.begin(), hes.end());

    // Corners of faces that continue into each other around a vertex end up in one set.
    // On an edge with more than two faces, the faces are paired across the solid: going
    // counterclockwise about the edge, a backward face is followed by the forward face
    // that closes the same wedge of material.
    Dsu corners(nf * 3);
    uint64_t contact_edges = 0;
    std::vector<HalfEdge> ring;
    for (size_t i = 0; i < hes.size();) {
        size_t j = i + 1;
        while (j < hes.size() && hes[j].key == hes[i].key) ++j;
        const size_t k = j - i;
        if (k == 2) {
            unite_across_edge(corners, mesh.faces, hes[i], hes[i + 1]);
        } else if (k > 2) {
            ++contact_edges;
            const Epick::Point_3 U = to_point(mesh.vertices[static_cast<uint32_t>(hes[i].key >> 32)]);
            const Epick::Point_3 V = to_point(mesh.vertices[static_cast<uint32_t>(hes[i].key & 0xFFFFFFFFu)]);
            auto opposite = [&](const HalfEdge& h) {
                return to_point(mesh.vertices[mesh.faces[h.face][(h.corner + 2) % 3]]);
            };
            const Epick::Point_3 ref = opposite(hes[i]);
            struct Item { HalfEdge he; int bucket; Epick::Point_3 p; };
            std::vector<Item> items;
            items.push_back(Item{hes[i], 0, ref});
            for (size_t n = i + 1; n < j; ++n) {
                const Epick::Point_3 c = opposite(hes[n]);
                int bucket;
                switch (CGAL::orientation(U, V, ref, c)) {
                    case CGAL::POSITIVE: bucket = 1; break;
                    case CGAL::NEGATIVE: bucket = 3; break;
                    default: bucket = (CGAL::coplanar_orientation(U, V, ref, c) == CGAL::POSITIVE) ? 0 : 2;
                }
                items.push_back(Item{hes[n], bucket, c});
            }
            std::sort(items.begin() + 1, items.end(), [&](const Item& a, const Item& b) {
                if (a.bucket != b.bucket) return a.bucket < b.bucket;
                if (a.bucket == 1 || a.bucket == 3) return CGAL::orientation(U, V, a.p, b.p) == CGAL::POSITIVE;
                return false;
            });
            for (size_t n = 0; n < k; ++n) {
                const Item& cur = items[n];
                const Item& next = items[(n + 1) % k];
                if (!cur.he.forward && next.he.forward) {
                    unite_across_edge(corners, mesh.faces, cur.he, next.he);
                }
            }
        }
        i = j;
    }

    // Fans per vertex. More than one fan means separate parts of the surface meet there.
    std::vector<uint32_t> fans_at(mesh.vertices.size(), 0);
    for (uint32_t c = 0; c < nf * 3; ++c) {
        if (corners.find(c) == c) ++fans_at[mesh.faces[c / 3][c % 3]];
    }
    uint64_t contact_vertices = 0;
    for (uint32_t n : fans_at) {
        if (n > 1) ++contact_vertices;
    }
    nlohmann::json stats{{"contact_edges", contact_edges}, {"contact_vertices", contact_vertices}};
    if (contact_vertices == 0) {
        return stats;
    }

    float max_abs = 0.0f;
    for (const Vec3f& p : mesh.vertices) {
        max_abs = std::max({max_abs, std::fabs(p[0]), std::fabs(p[1]), std::fabs(p[2])});
    }
    // At least 4 float32 steps at this model's size, so the copies stay distinct after rounding.
    const double ulp = static_cast<double>(std::nextafter(max_abs, 2.0f * max_abs + 1.0f)) - static_cast<double>(max_abs);
    const double step = std::max(move_mm, 4.0 * ulp);

    // Inward direction of each fan: against the area-weighted normal of its faces.
    std::unordered_map<uint32_t, FanSum> fan_sums;
    for (uint32_t f = 0; f < nf; ++f) {
        const Face& face = mesh.faces[f];
        bool touches = false;
        for (uint32_t v : face) touches = touches || fans_at[v] > 1;
        if (!touches) continue;
        double p[3][3];
        for (int k = 0; k < 3; ++k) {
            for (int a = 0; a < 3; ++a) p[k][a] = mesh.vertices[face[k]][a];
        }
        const double e1[3] = {p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2]};
        const double e2[3] = {p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2]};
        const double n[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
        for (int k = 0; k < 3; ++k) {
            if (fans_at[face[k]] <= 1) continue;
            FanSum& sum = fan_sums[corners.find(f * 3 + k)];
            for (int a = 0; a < 3; ++a) {
                sum.n[a] += n[a];
                sum.ring[a] += p[(k + 1) % 3][a] + p[(k + 2) % 3][a];
            }
            sum.count += 2;
        }
    }

    // Moving a vertex can make very fine neighbouring triangles cross. Each round applies
    // the moves to a copy and checks it; fans whose faces then intersect something are
    // blocked and stay where they are. A contact only remains where two fans are blocked.
    std::unordered_set<uint32_t> blocked;
    IndexedMesh result;
    uint64_t copies = 0;
    bool settled = false;
    for (int round = 0; round < 4 && !settled; ++round) {
        IndexedMesh trial = mesh;
        std::unordered_set<Vec3f, PositionHash> occupied(mesh.vertices.begin(), mesh.vertices.end());
        std::unordered_map<uint32_t, uint32_t> copy_of_fan;
        std::vector<uint32_t> fan_of_corner(nf * 3, 0xFFFFFFFFu);
        copies = 0;
        for (uint32_t f = 0; f < nf; ++f) {
            for (int k = 0; k < 3; ++k) {
                const uint32_t v = mesh.faces[f][k];
                if (fans_at[v] <= 1) continue;
                const uint32_t fan = corners.find(f * 3 + k);
                if (blocked.count(fan)) continue;
                auto it = copy_of_fan.find(fan);
                if (it == copy_of_fan.end()) {
                    const Vec3f base = mesh.vertices[v];
                    const FanSum& sum = fan_sums[fan];
                    double dir[3] = {-sum.n[0], -sum.n[1], -sum.n[2]};
                    double len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
                    if (len < 1e-12 && sum.count > 0) {
                        // Normals cancel (a sheet folded onto itself): head for the fan's own neighbours.
                        for (int a = 0; a < 3; ++a) dir[a] = sum.ring[a] / sum.count - base[a];
                        len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
                    }
                    Vec3f moved = base;
                    if (len >= 1e-12) {
                        for (int tries = 1; tries <= 8; ++tries) {
                            Vec3f candidate;
                            for (int a = 0; a < 3; ++a) {
                                candidate[a] = static_cast<float>(base[a] + tries * step * dir[a] / len);
                            }
                            if (!occupied.count(candidate)) {
                                moved = candidate;
                                break;
                            }
                        }
                    }
                    if (moved == base) {
                        blocked.insert(fan); // no free position found
                        continue;
                    }
                    occupied.insert(moved);
                    it = copy_of_fan.emplace(fan, static_cast<uint32_t>(trial.vertices.size())).first;
                    trial.vertices.push_back(moved);
                    ++copies;
                }
                trial.faces[f][k] = it->second;
                fan_of_corner[f * 3 + k] = fan;
            }
        }

        // Every position in `trial` is distinct, so its indices are a valid weld for the check.
        std::vector<uint32_t> checkable;
        std::vector<uint8_t> bad_face(nf, 0);
        checkable.reserve(nf);
        for (uint32_t f = 0; f < nf; ++f) {
            const Face& face = trial.faces[f];
            if (core::exact_collinear(trial.vertices[face[0]], trial.vertices[face[1]], trial.vertices[face[2]])) {
                bad_face[f] = 1;
            } else {
                checkable.push_back(f);
            }
        }
        const core::BvhSelfIntersectionResult si =
            core::find_self_intersections(trial.vertices, trial.faces, checkable, threads);
        size_t newly_blocked = 0;
        for (uint32_t f = 0; f < nf; ++f) {
            if (!bad_face[f] && !si.face_flags[f]) continue;
            for (int k = 0; k < 3; ++k) {
                const uint32_t fan = fan_of_corner[f * 3 + k];
                if (fan != 0xFFFFFFFFu && blocked.insert(fan).second) ++newly_blocked;
            }
        }
        if (newly_blocked == 0) {
            // Either nothing crosses, or what crosses does not involve a moved vertex.
            result = std::move(trial);
            settled = true;
        }
    }
    if (!settled) {
        stats["vertex_copies_moved"] = 0;
        stats["fans_left_in_place"] = blocked.size();
        return stats;
    }
    mesh = std::move(result);

    reindex(mesh, threads);
    cancel_duplicate_faces(mesh, true);
    resolve_collinear_faces(mesh);

    stats["vertex_copies_moved"] = copies;
    stats["fans_left_in_place"] = blocked.size();
    stats["move_mm"] = step;
    return stats;
}

} // namespace atlas_repair::repair
