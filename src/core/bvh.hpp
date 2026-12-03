#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace atlas_repair::core {

struct BvhSelfIntersectionResult {
    uint64_t self_intersecting_pairs = 0;
    uint64_t self_intersecting_faces = 0;
    std::vector<uint8_t> face_flags; // size == faces.size(), 1 if face participates in >=1 improper intersection
};

// Build an exact float32 AABB BVH over `non_degenerate_faces` and find all improper
// triangle-triangle self-intersections deterministically across any thread count.
BvhSelfIntersectionResult find_self_intersections(
    const std::vector<std::array<float, 3>>& vertices,
    const std::vector<std::array<uint32_t, 3>>& faces,
    const std::vector<uint32_t>& non_degenerate_faces,
    int threads = 1);

} // namespace atlas_repair::core
