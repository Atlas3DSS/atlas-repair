#pragma once
#include "atlas_repair/types.hpp"
#include <array>
#include <bit>
#include <cstdint>
#include <vector>

namespace atlas_repair::core {

struct WeldedMesh {
    std::vector<std::array<float, 3>> vertices;
    std::vector<std::array<uint32_t, 3>> faces;
};

// Canonicalize -0.0f (0x80000000u) to +0.0f (0x00000000u) so bitwise identity
// matches IEEE-754 float equality.
inline float canonicalize_neg_zero(float f) noexcept {
    uint32_t u = std::bit_cast<uint32_t>(f);
    if (u == 0x80000000u) {
        u = 0x00000000u;
    }
    return std::bit_cast<float>(u);
}

// Order-preserving bijection between canonicalized finite IEEE-754 float32 and uint32_t.
inline uint32_t float_to_sortable_u32(float f) noexcept {
    uint32_t u = std::bit_cast<uint32_t>(canonicalize_neg_zero(f));
    return (u & 0x80000000u) ? ~u : (u ^ 0x80000000u);
}

inline float sortable_u32_to_float(uint32_t k) noexcept {
    uint32_t u = (k & 0x80000000u) ? (k ^ 0x80000000u) : ~k;
    return std::bit_cast<float>(u);
}

// Deterministic exact float32 vertex welding with lexicographic (x, y, z) ordering.
// Bit-identical output regardless of thread count.
WeldedMesh weld_soup(const std::vector<Tri3f>& raw_triangles, int threads = 1);

} // namespace atlas_repair::core
