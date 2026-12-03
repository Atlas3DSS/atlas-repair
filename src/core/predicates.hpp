#pragma once
#include <array>
#include <cstdint>
#include <vector>

namespace atlas_repair::core {

// Exact 3D collinearity test using CGAL EPICK (adaptive interval + exact fallback).
bool exact_collinear(const std::array<float, 3>& p0,
                     const std::array<float, 3>& p1,
                     const std::array<float, 3>& p2);

// Shared-simplex-aware exact 3D improper triangle-triangle intersection predicate
// on TWO NON-DEGENERATE (non-collinear, distinct-vertex) welded triangles:
//   - 0 shared vertices: CGAL::do_intersect(T1, T2)
//   - 1 shared vertex v: opposite edge of T1 intersects T2 OR opposite edge of T2 intersects T1
//                        (provably equivalent to (T1 \cap T2) \setminus {v} != \emptyset in R^3,
//                         covering both non-coplanar piercing and coplanar overlap!)
//   - 2 shared vertices (u, v): coplanar AND folded onto the SAME open half-plane of line(u, v)
//   - 3 shared vertices: false (exact duplicate faces are counted in duplicate_faces)
bool triangles_improperly_intersect(const std::array<uint32_t, 3>& f1,
                                    const std::array<uint32_t, 3>& f2,
                                    const std::vector<std::array<float, 3>>& vertices);

} // namespace atlas_repair::core
