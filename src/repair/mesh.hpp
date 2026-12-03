#pragma once
#include "atlas_repair/types.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <numeric>
#include <string_view>
#include <utility>
#include <vector>

namespace atlas_repair::repair {

using Vec3f = std::array<float, 3>;
using Face = std::array<uint32_t, 3>;

// Triangle mesh with vertices welded on bitwise-equal float32 coordinates.
struct IndexedMesh {
    std::vector<Vec3f> vertices;
    std::vector<Face> faces;
};

// Stage name and completed fraction in [0, 1] of that stage.
using Progress = std::function<void(std::string_view stage, double fraction)>;

struct Dsu {
    std::vector<uint32_t> parent;

    explicit Dsu(size_t n = 0) : parent(n) { std::iota(parent.begin(), parent.end(), uint32_t{0}); }

    uint32_t find(uint32_t x) noexcept {
        while (parent[x] != x) {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    }

    void unite(uint32_t a, uint32_t b) noexcept {
        a = find(a);
        b = find(b);
        if (a != b) {
            parent[std::max(a, b)] = std::min(a, b);
        }
    }
};

inline uint64_t edge_key(uint32_t a, uint32_t b) noexcept {
    if (a > b) std::swap(a, b);
    return (static_cast<uint64_t>(a) << 32) | static_cast<uint64_t>(b);
}

// Welds the soup and drops faces with a repeated vertex.
IndexedMesh index_soup(const std::vector<Tri3f>& triangles, int threads);

std::vector<Tri3f> to_triangles(const IndexedMesh& mesh);

// Re-welds after vertex coordinates were edited, drops faces with a repeated vertex
// and removes vertices no face uses.
void reindex(IndexedMesh& mesh, int threads);

// Faces with the same three vertices are summed with their orientation as sign, so
// opposite copies cancel. With `keep_multiplicity` the remaining copies all stay, which
// keeps a closed surface closed; without it a single face is kept for any non-zero sum.
// Returns the number of faces removed.
uint64_t cancel_duplicate_faces(IndexedMesh& mesh, bool keep_multiplicity = false);

// Removes exactly collinear faces. The middle vertex of such a face lies on the edge
// joining the other two, so every other face on that edge is split there, which keeps
// the surface closed.
//
// With `height_mm` > 0 the same is done for faces that are nearly collinear: a face
// whose apex is closer than `height_mm` to its longest edge, and not that close to
// either end of it, is removed and the edge is rerouted through the apex. If
// `vertex_mask` is given, only faces touching a marked vertex are considered.
// Returns the number of faces removed.
uint64_t resolve_collinear_faces(IndexedMesh& mesh, double height_mm = 0.0,
                                 const std::vector<uint8_t>* vertex_mask = nullptr);

// Marks vertices where the surface is not a single fan: end points of edges that do
// not have exactly two faces, and vertices whose faces form more than one fan.
std::vector<uint8_t> non_manifold_vertex_mask(const IndexedMesh& mesh);

} // namespace atlas_repair::repair
