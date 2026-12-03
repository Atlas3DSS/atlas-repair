#pragma once
#include "mesh.hpp"

#include <nlohmann/json.hpp>

namespace atlas_repair::repair {

// Standard repair. Cancels duplicate faces, removes collinear faces, makes face
// orientation consistent, caps every open boundary loop and turns shells that are
// inside-out the right way round. Existing vertices are never moved. A patch over a
// hole with a curved rim has vertices of its own; their positions are appended to
// `added_vertices`. Returns what was changed.
nlohmann::json heal(IndexedMesh& mesh, int threads, std::vector<Vec3f>* added_vertices = nullptr);

// One pass of the exact union. Builds the exact arrangement of all faces, computes the
// winding number of every region and keeps the faces separating winding <= 0 from
// winding >= 1. The result is rounded to float32, which can reintroduce a few
// intersections; the caller audits and runs another pass when needed.
// If the surface is not closed, inside and outside are undefined: the returned
// "classified" is false and the mesh is left for the caller to close first.
// `merge_radius_mm` > 0 first removes slivers narrower than that around faces that
// still intersect and around places where the surface touches itself, so that repeated
// passes converge.
nlohmann::json union_pass(IndexedMesh& mesh, int threads, double merge_radius_mm, const Progress& progress);

// Where the solid touches itself along an edge or at a vertex, gives each touching
// part its own vertex and moves the copies `move_mm` into the solid. A triangle file
// stores no connectivity, so this is the only way such a contact reads as manifold.
// Returns what was changed.
nlohmann::json separate_contacts(IndexedMesh& mesh, int threads, double move_mm);

// Removes whole closed shells: any shell whose volume is below `dust_volume_mm3` in
// magnitude, and, with `all_cavities`, every inward-facing shell (a sealed void inside
// the solid). Shells are vertex-connected, so removing one cannot open another.
nlohmann::json remove_shells(IndexedMesh& mesh, double dust_volume_mm3, bool all_cavities);

struct Deviation {
    double max_mm = 0.0;        // output surface (vertices and face centroids) to input surface
    double rms_mm = 0.0;
    double max_vertex_mm = 0.0; // output vertices other than those a hole patch added: how far
                                // existing surface was moved. A patch shows in max_mm only.
    uint64_t samples = 0;
    // Input sample points (vertices and face centroids) that ended up more than 0.01 mm
    // outside the output solid, and how far the farthest one is from the output surface. Geometry with no thickness
    // encloses nothing, so a union removes it; this is how much of it there was.
    uint64_t input_samples_outside = 0;
    double input_outside_max_mm = 0.0;
};

// `measure_input_outside` adds the two input-side fields; it only makes sense when the
// output is a closed surface.
// `patch_vertices` are the positions heal() reported as added.
Deviation measure_deviation(const std::vector<Tri3f>& input, const IndexedMesh& output, bool measure_input_outside,
                            const std::vector<Vec3f>* patch_vertices = nullptr);

} // namespace atlas_repair::repair
