#include "repair.hpp"

#include "../core/predicates.hpp"
#include "../core/weld.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>
#include <unordered_map>

namespace atlas_repair::repair {

namespace {

inline bool collapsed(const Face& f) noexcept {
    return f[0] == f[1] || f[1] == f[2] || f[0] == f[2];
}

struct SignedTriple {
    uint32_t a, b, c;   // sorted
    int32_t sign;       // +1 if the face is an even permutation of (a, b, c)
    uint32_t face;

    bool same_triple(const SignedTriple& o) const noexcept { return a == o.a && b == o.b && c == o.c; }
    bool operator<(const SignedTriple& o) const noexcept {
        if (a != o.a) return a < o.a;
        if (b != o.b) return b < o.b;
        if (c != o.c) return c < o.c;
        return face < o.face;
    }
};

inline SignedTriple make_signed_triple(const Face& f, uint32_t face) noexcept {
    uint32_t a = f[0], b = f[1], c = f[2];
    int32_t sign = 1;
    if (a > b) { std::swap(a, b); sign = -sign; }
    if (b > c) { std::swap(b, c); sign = -sign; }
    if (a > b) { std::swap(a, b); sign = -sign; }
    return SignedTriple{a, b, c, sign, face};
}

// The same face with its smallest vertex index first.
inline Face smallest_first(const Face& f) noexcept {
    if (f[0] <= f[1] && f[0] <= f[2]) return f;
    if (f[1] <= f[0] && f[1] <= f[2]) return Face{f[1], f[2], f[0]};
    return Face{f[2], f[0], f[1]};
}

// For three distinct collinear points, the middle one is the median in lexicographic order.
inline int middle_corner(const IndexedMesh& mesh, const Face& f) noexcept {
    std::array<int, 3> order{0, 1, 2};
    std::sort(order.begin(), order.end(), [&](int i, int j) {
        return mesh.vertices[f[i]] < mesh.vertices[f[j]];
    });
    return order[1];
}

// Returns the corner of the apex if the face is a cap flatter than `height_mm`: the
// apex is closer than that to the longest edge but further than that from both of its
// ends. A face with an edge shorter than `height_mm` is a needle, which merging its
// two close vertices removes instead. Returns -1 otherwise.
inline int near_collinear_apex(const IndexedMesh& mesh, const Face& f, double height_mm) noexcept {
    double len_sq[3]; // len_sq[k]: edge opposite corner k
    double p[3][3];
    for (int k = 0; k < 3; ++k) {
        for (int a = 0; a < 3; ++a) p[k][a] = mesh.vertices[f[k]][a];
    }
    for (int k = 0; k < 3; ++k) {
        const double* u = p[(k + 1) % 3];
        const double* v = p[(k + 2) % 3];
        len_sq[k] = (u[0] - v[0]) * (u[0] - v[0]) + (u[1] - v[1]) * (u[1] - v[1]) + (u[2] - v[2]) * (u[2] - v[2]);
    }
    int apex = 0;
    if (len_sq[1] > len_sq[apex]) apex = 1;
    if (len_sq[2] > len_sq[apex]) apex = 2;
    const double tol_sq = height_mm * height_mm;
    if (len_sq[(apex + 1) % 3] <= tol_sq || len_sq[(apex + 2) % 3] <= tol_sq) return -1;
    const double* a = p[(apex + 1) % 3];
    const double* b = p[(apex + 2) % 3];
    const double* c = p[apex];
    const double ab[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
    const double ac[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
    const double cr[3] = {ab[1] * ac[2] - ab[2] * ac[1], ab[2] * ac[0] - ab[0] * ac[2], ab[0] * ac[1] - ab[1] * ac[0]};
    const double height_sq = (cr[0] * cr[0] + cr[1] * cr[1] + cr[2] * cr[2]) / len_sq[apex];
    return height_sq < tol_sq ? apex : -1;
}

} // namespace

IndexedMesh index_soup(const std::vector<Tri3f>& triangles, int threads) {
    core::WeldedMesh welded = core::weld_soup(triangles, threads);
    IndexedMesh mesh;
    mesh.vertices = std::move(welded.vertices);
    mesh.faces.reserve(welded.faces.size());
    for (const Face& f : welded.faces) {
        if (!collapsed(f)) {
            mesh.faces.push_back(f);
        }
    }
    return mesh;
}

std::vector<Tri3f> to_triangles(const IndexedMesh& mesh) {
    std::vector<Tri3f> out(mesh.faces.size());
    for (size_t i = 0; i < mesh.faces.size(); ++i) {
        const Face& f = mesh.faces[i];
        out[i].v = {mesh.vertices[f[0]], mesh.vertices[f[1]], mesh.vertices[f[2]]};
    }
    return out;
}

void reindex(IndexedMesh& mesh, int threads) {
    mesh = index_soup(to_triangles(mesh), threads);
}

uint64_t cancel_duplicate_faces(IndexedMesh& mesh, bool keep_multiplicity) {
    const size_t n = mesh.faces.size();
    std::vector<SignedTriple> triples(n);
    for (size_t i = 0; i < n; ++i) {
        triples[i] = make_signed_triple(mesh.faces[i], static_cast<uint32_t>(i));
    }
    std::sort(triples.begin(), triples.end());

    std::vector<uint8_t> keep(n, 0);
    bool any_removed = false;
    for (size_t i = 0; i < n;) {
        size_t j = i;
        int32_t net = 0;
        while (j < n && triples[j].same_triple(triples[i])) {
            net += triples[j].sign;
            ++j;
        }
        if (j - i == 1) {
            keep[triples[i].face] = 1;
        } else {
            int32_t wanted = keep_multiplicity ? std::abs(net) : (net != 0 ? 1 : 0);
            if (static_cast<size_t>(wanted) != j - i) any_removed = true;
            for (size_t k = i; k < j && wanted > 0; ++k) {
                if ((triples[k].sign > 0) == (net > 0)) {
                    keep[triples[k].face] = 1;
                    --wanted;
                }
            }
        }
        i = j;
    }
    if (!any_removed) {
        return 0;
    }
    std::vector<Face> kept;
    kept.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        if (keep[i]) kept.push_back(mesh.faces[i]);
    }
    const uint64_t removed = n - kept.size();
    mesh.faces.swap(kept);
    return removed;
}

uint64_t resolve_collinear_faces(IndexedMesh& mesh, double height_mm, const std::vector<uint8_t>* vertex_mask) {
    uint64_t removed_total = 0;
    // "Nearly on the edge" is not transitive. In a cluster of nearly collinear faces the
    // splits they ask for can contradict each other, and splitting a neighbour then
    // leads back to the same face without end. The nearly collinear faces at the
    // vertices of such a cluster are left in place, which changes nothing there.
    std::vector<uint8_t> left_in_place;
    bool keep_unsplit = false;
    // A split can produce a new collinear face, so repeat until none is left.
    // The bound only guards against pathological input.
    for (int round = 0; round < 64; ++round) {
        // Face index and the corner of its apex (the vertex that sits on the opposite edge).
        std::vector<std::pair<uint32_t, int>> flat;
        size_t nearly_flat = 0;
        for (size_t i = 0; i < mesh.faces.size(); ++i) {
            const Face& f = mesh.faces[i];
            if (core::exact_collinear(mesh.vertices[f[0]], mesh.vertices[f[1]], mesh.vertices[f[2]])) {
                flat.emplace_back(static_cast<uint32_t>(i), middle_corner(mesh, f));
                continue;
            }
            if (height_mm <= 0.0) continue;
            if (vertex_mask && !((*vertex_mask)[f[0]] || (*vertex_mask)[f[1]] || (*vertex_mask)[f[2]])) continue;
            if (!left_in_place.empty() && (left_in_place[f[0]] || left_in_place[f[1]] || left_in_place[f[2]])) continue;
            const int apex = near_collinear_apex(mesh, f, height_mm);
            if (apex >= 0) {
                flat.emplace_back(static_cast<uint32_t>(i), apex);
                ++nearly_flat;
            }
        }
        if (flat.empty()) {
            break;
        }

        // Edge to split -> vertices to insert on it. Several flat faces can share a long edge.
        std::unordered_map<uint64_t, std::vector<uint32_t>> splits;
        std::vector<uint8_t> dead(mesh.faces.size(), 0);
        for (const auto& [fi, mid] : flat) {
            const Face& f = mesh.faces[fi];
            const uint32_t m = f[mid];
            const uint32_t e0 = f[(mid + 1) % 3];
            const uint32_t e1 = f[(mid + 2) % 3];
            splits[edge_key(e0, e1)].push_back(m);
            dead[fi] = 1;
        }

        // When several flat faces share a long edge, their apexes all lie on it, and each
        // flat face's own short edges run over the other apexes. Every edge between two
        // points of such a chain has to be split at the points in between, or the
        // neighbours across the short edges are left with a T-junction.
        {
            std::unordered_map<uint64_t, std::vector<uint32_t>> extra;
            for (auto& [key, chain] : splits) {
                std::sort(chain.begin(), chain.end());
                chain.erase(std::unique(chain.begin(), chain.end()), chain.end());
                if (chain.size() < 2) continue;
                const uint32_t a = static_cast<uint32_t>(key >> 32);
                const uint32_t b = static_cast<uint32_t>(key & 0xFFFFFFFFu);
                auto along = [&](uint32_t x) {
                    double t = 0.0;
                    for (int axis = 0; axis < 3; ++axis) {
                        t += (static_cast<double>(mesh.vertices[x][axis]) - mesh.vertices[a][axis]) *
                             (static_cast<double>(mesh.vertices[b][axis]) - mesh.vertices[a][axis]);
                    }
                    return t;
                };
                std::vector<uint32_t> full;
                full.push_back(a);
                full.insert(full.end(), chain.begin(), chain.end());
                full.push_back(b);
                std::sort(full.begin() + 1, full.end() - 1, [&](uint32_t x, uint32_t y) {
                    const double tx = along(x), ty = along(y);
                    if (tx != ty) return tx < ty;
                    return (mesh.vertices[a] < mesh.vertices[b]) ? mesh.vertices[x] < mesh.vertices[y]
                                                                 : mesh.vertices[y] < mesh.vertices[x];
                });
                for (size_t i = 0; i + 2 < full.size(); ++i) {
                    for (size_t j = i + 2; j < full.size(); ++j) {
                        if (i == 0 && j + 1 == full.size()) continue; // the long edge itself
                        std::vector<uint32_t>& dst = extra[edge_key(full[i], full[j])];
                        dst.insert(dst.end(), full.begin() + static_cast<std::ptrdiff_t>(i) + 1,
                                   full.begin() + static_cast<std::ptrdiff_t>(j));
                    }
                }
            }
            for (auto& [key, chain] : extra) {
                std::vector<uint32_t>& dst = splits[key];
                dst.insert(dst.end(), chain.begin(), chain.end());
                std::sort(dst.begin(), dst.end());
                dst.erase(std::unique(dst.begin(), dst.end()), dst.end());
            }
        }

        std::vector<Face> next;
        next.reserve(mesh.faces.size());
        std::vector<Face> work, pieces;
        std::set<Face> split_before;
        bool contradiction = false;
        for (size_t i = 0; i < mesh.faces.size(); ++i) {
            if (dead[i]) continue;
            // A face can need splitting on more than one edge; the pieces go back on the
            // stack until none of their edges is in `splits`.
            work.assign(1, mesh.faces[i]);
            pieces.clear();
            split_before.clear();
            bool repeats = false;
            while (!work.empty() && !repeats) {
                const Face f = work.back();
                work.pop_back();
                bool split_done = false;
                for (int k = 0; k < 3 && !split_done; ++k) {
                    const uint32_t a = f[k];
                    const uint32_t b = f[(k + 1) % 3];
                    const uint32_t d = f[(k + 2) % 3];
                    auto it = splits.find(edge_key(a, b));
                    if (it == splits.end()) continue;
                    // Order the inserted vertices along a -> b, then fan them from d.
                    std::vector<uint32_t> chain = it->second;
                    chain.erase(std::remove(chain.begin(), chain.end(), d), chain.end());
                    if (chain.empty()) continue;
                    // Along a -> b. For exactly collinear points the projection order is the
                    // true order; lexicographic order settles ties.
                    const bool ascending = mesh.vertices[a] < mesh.vertices[b];
                    auto along = [&](uint32_t x) {
                        double t = 0.0;
                        for (int axis = 0; axis < 3; ++axis) {
                            t += (static_cast<double>(mesh.vertices[x][axis]) - mesh.vertices[a][axis]) *
                                 (static_cast<double>(mesh.vertices[b][axis]) - mesh.vertices[a][axis]);
                        }
                        return t;
                    };
                    std::sort(chain.begin(), chain.end(), [&](uint32_t x, uint32_t y) {
                        const double tx = along(x), ty = along(y);
                        if (tx != ty) return tx < ty;
                        return ascending ? mesh.vertices[x] < mesh.vertices[y]
                                         : mesh.vertices[y] < mesh.vertices[x];
                    });
                    // The pieces of a face are all different, so a face that comes up for
                    // splitting a second time means the splits contradict each other.
                    if (!split_before.insert(smallest_first(f)).second) {
                        repeats = true;
                        break;
                    }
                    uint32_t prev = a;
                    for (uint32_t m : chain) {
                        work.push_back(Face{prev, m, d});
                        prev = m;
                    }
                    work.push_back(Face{prev, b, d});
                    split_done = true;
                }
                if (!split_done && !repeats) {
                    pieces.push_back(f);
                }
            }
            if (!repeats) {
                next.insert(next.end(), pieces.begin(), pieces.end());
            } else if (keep_unsplit) {
                next.push_back(mesh.faces[i]);
            } else {
                contradiction = true;
                if (left_in_place.empty()) left_in_place.assign(mesh.vertices.size(), 0);
                for (const Face& g : split_before) {
                    for (uint32_t v : g) left_in_place[v] = 1;
                }
            }
        }
        if (contradiction) {
            // Start the round again without the faces marked above. If none of the faces
            // that asked for a split is nearly collinear there is nothing to leave out;
            // the faces caught in the contradiction are then kept as they are.
            size_t still = 0;
            for (const auto& [fi, mid] : flat) {
                const Face& f = mesh.faces[fi];
                if (core::exact_collinear(mesh.vertices[f[0]], mesh.vertices[f[1]], mesh.vertices[f[2]])) continue;
                if (!(left_in_place[f[0]] || left_in_place[f[1]] || left_in_place[f[2]])) ++still;
            }
            if (still == nearly_flat) keep_unsplit = true;
            continue;
        }
        removed_total += flat.size();
        keep_unsplit = false;
        mesh.faces.swap(next);
        mesh.faces.erase(std::remove_if(mesh.faces.begin(), mesh.faces.end(), collapsed), mesh.faces.end());
    }
    return removed_total;
}

std::vector<uint8_t> non_manifold_vertex_mask(const IndexedMesh& mesh) {
    const size_t nf = mesh.faces.size();
    struct Rec { uint64_t key; uint32_t corner; };
    std::vector<Rec> recs(nf * 3);
    for (size_t f = 0; f < nf; ++f) {
        for (int k = 0; k < 3; ++k) {
            recs[f * 3 + k] = Rec{edge_key(mesh.faces[f][k], mesh.faces[f][(k + 1) % 3]), static_cast<uint32_t>(f * 3 + k)};
        }
    }
    std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
        return a.key != b.key ? a.key < b.key : a.corner < b.corner;
    });
    auto vertex_at = [&](uint32_t corner) { return mesh.faces[corner / 3][corner % 3]; };
    auto next_corner = [](uint32_t corner) { return (corner / 3) * 3 + (corner % 3 + 1) % 3; };

    std::vector<uint8_t> mask(mesh.vertices.size(), 0);
    Dsu corners(nf * 3);
    for (size_t i = 0; i < recs.size();) {
        size_t j = i + 1;
        while (j < recs.size() && recs[j].key == recs[i].key) ++j;
        if (j - i == 2) {
            // Unite the corners of the two faces at each end of the shared edge.
            const uint32_t a0 = recs[i].corner, a1 = next_corner(a0);
            const uint32_t b0 = recs[i + 1].corner, b1 = next_corner(b0);
            if (vertex_at(a0) == vertex_at(b0)) {
                corners.unite(a0, b0);
                corners.unite(a1, b1);
            } else {
                corners.unite(a0, b1);
                corners.unite(a1, b0);
            }
        } else {
            mask[static_cast<uint32_t>(recs[i].key >> 32)] = 1;
            mask[static_cast<uint32_t>(recs[i].key & 0xFFFFFFFFu)] = 1;
        }
        i = j;
    }
    std::vector<uint8_t> fans(mesh.vertices.size(), 0);
    for (uint32_t c = 0; c < nf * 3; ++c) {
        if (corners.find(c) != c) continue;
        uint8_t& n = fans[vertex_at(c)];
        if (n < 2) ++n;
    }
    for (size_t v = 0; v < fans.size(); ++v) {
        if (fans[v] > 1) mask[v] = 1;
    }
    return mask;
}

nlohmann::json remove_shells(IndexedMesh& mesh, double dust_volume_mm3, bool all_cavities) {
    Dsu groups(mesh.vertices.size());
    for (const Face& f : mesh.faces) {
        groups.unite(f[0], f[1]);
        groups.unite(f[1], f[2]);
    }
    std::unordered_map<uint32_t, long double> volume6; // six times the signed volume, per shell
    for (const Face& f : mesh.faces) {
        const Vec3f& a = mesh.vertices[f[0]];
        const Vec3f& b = mesh.vertices[f[1]];
        const Vec3f& c = mesh.vertices[f[2]];
        const long double ax = a[0], ay = a[1], az = a[2];
        const long double bx = b[0], by = b[1], bz = b[2];
        const long double cx = c[0], cy = c[1], cz = c[2];
        volume6[groups.find(f[0])] += ax * (by * cz - bz * cy) + ay * (bz * cx - bx * cz) + az * (bx * cy - by * cx);
    }
    uint64_t dust = 0, cavities = 0;
    long double cavity_volume = 0.0L;
    std::unordered_map<uint32_t, bool> drop;
    for (const auto& [root, v6] : volume6) {
        const long double volume = v6 / 6.0L;
        bool remove = false;
        if (std::fabs(static_cast<double>(volume)) < dust_volume_mm3) {
            remove = true;
            ++dust;
        } else if (all_cavities && volume < 0.0L) {
            remove = true;
            ++cavities;
            cavity_volume += -volume;
        }
        drop[root] = remove;
    }
    if (dust + cavities > 0 && dust + cavities < volume6.size()) {
        std::vector<Face> kept;
        kept.reserve(mesh.faces.size());
        for (const Face& f : mesh.faces) {
            if (!drop[groups.find(f[0])]) kept.push_back(f);
        }
        mesh.faces.swap(kept);
    } else {
        dust = 0;
        cavities = 0;
        cavity_volume = 0.0L;
    }
    return nlohmann::json{{"dust_shells_removed", dust},
                          {"cavities_filled", cavities},
                          {"cavity_volume_filled_mm3", static_cast<double>(cavity_volume)}};
}

} // namespace atlas_repair::repair
