#pragma once
#include "mesh.hpp"

#include <cstdint>
#include <vector>

namespace atlas_repair::repair {

struct FillStats {
    uint64_t loops = 0;
    uint64_t faces_added = 0;
    uint64_t vertices_added = 0;
    uint64_t largest_loop_edges = 0;
    double largest_loop_span_mm = 0.0;

    // How the loops were closed.
    uint64_t single_triangle = 0; // three edges
    uint64_t flat = 0;            // planar rim: triangulated in its plane, no new vertices
    uint64_t membrane = 0;        // curved rim: smooth surface through the rim positions
    uint64_t plate = 0;           // curved rim: smooth surface that also continues the slope around the rim
    uint64_t unrolled = 0;        // long rim that folds over in its mean plane: smooth surface over a disc chart
    uint64_t search = 0;          // triangulation of the rim vertices alone, found by search
    uint64_t fan = 0;             // fan around one added centre vertex

    uint64_t chart_patches_rejected = 0; // chart patches discarded because they would cross the surface
    uint64_t solver_iterations = 0;      // most iterations any one patch needed
};

// Closes every loop with a patch that runs along it in the loop's direction. `loops`
// hold vertex indices; each must be a simple cycle of three or more distinct vertices.
// Existing vertices and faces are not changed. Loops are filled independently, in
// parallel, and merged in the order given, so the result does not depend on the number
// of threads. The positions of the vertices added are appended to `added_vertices`.
FillStats fill_loops(IndexedMesh& mesh, const std::vector<std::vector<uint32_t>>& loops, int threads,
                     std::vector<Vec3f>* added_vertices = nullptr);

} // namespace atlas_repair::repair
