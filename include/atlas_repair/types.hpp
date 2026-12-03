#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace atlas_repair {

// What the pipeline is allowed to do to the mesh.
//   Audit    : measure only, never write a mesh.
//   Standard : close holes, fix face orientation, drop degenerate and duplicate faces.
//              Does not resolve self-intersections or overlapping shells.
//   Union    : Standard, then replace the mesh by the outer surface of everything it
//              encloses (exact arrangement + winding numbers). Merges overlapping shells
//              such as a model and its supports into one solid.
//   Auto     : Standard; continue with Union only if defects remain.
enum class Mode { Audit, Standard, Union, Auto };
Mode parse_mode(const std::string& s); // "audit"|"standard"|"union"|"auto"; throws std::invalid_argument
const char* to_string(Mode mode);

struct Tri3f {
    std::array<std::array<float, 3>, 3> v; // [corner 0..2][x,y,z], exact float32 as stored in the file
};

struct LoadProvenance {
    std::string format; // "stl_binary" | "stl_ascii" | "stl_binary_recovered" | "obj"
    bool header_count_mismatch = false;
    uint64_t stale_tail_bytes = 0;
    uint64_t declared_triangles = 0;
};

struct Soup {
    std::vector<Tri3f> raw_triangles; // triangles in file order
    LoadProvenance provenance;
};

// Every count is exact: vertices are welded on bitwise-equal float32 coordinates and
// geometric tests use exact predicates.
struct DefectCounts {
    uint64_t triangles = 0;
    uint64_t vertices = 0;
    uint64_t open_edges = 0;              // edges used by exactly one face
    uint64_t non_manifold_edges = 0;      // edges used by three or more faces
    uint64_t degenerate_faces = 0;        // collapsed_index_faces + collinear_faces
    uint64_t collapsed_index_faces = 0;   // two or three corners at the same vertex
    uint64_t collinear_faces = 0;         // three distinct, exactly collinear vertices
    uint64_t duplicate_faces = 0;         // extra copies of a face with the same three vertices
    uint64_t misoriented_edges = 0;       // two-face edges traversed twice in the same direction
    uint64_t non_manifold_vertices = 0;   // vertices whose faces form more than one fan
    uint64_t self_intersecting_pairs = 0; // face pairs that intersect other than at a shared vertex or edge
    uint64_t self_intersecting_faces = 0; // distinct faces in at least one such pair
    uint64_t shells = 0;                  // vertex-connected components
    uint64_t manifold_shells = 0;         // components connected through two-face edges
    uint64_t inverted_shells = 0;         // shells with signed volume <= 0 (includes intended cavities)
    double area_mm2 = 0.0;
    double signed_volume_mm3 = 0.0;
    std::array<double, 3> bbox_min{0.0, 0.0, 0.0};
    std::array<double, 3> bbox_max{0.0, 0.0, 0.0};
    double bbox_diagonal_mm = 0.0;
    bool non_finite = false;
    bool empty = false;

    // Closed, manifold, consistently oriented, free of degenerate, duplicate and
    // self-intersecting faces. Shell orientation is not part of this test because an
    // inward-facing shell inside a solid is a legitimate cavity.
    bool is_watertight_and_clean() const {
        return !empty && !non_finite &&
               open_edges == 0 && non_manifold_edges == 0 &&
               degenerate_faces == 0 && duplicate_faces == 0 &&
               misoriented_edges == 0 && non_manifold_vertices == 0 &&
               self_intersecting_pairs == 0;
    }
};

struct AuditOutput {
    DefectCounts defects;
    double audit_seconds = 0.0;
};

struct Options {
    Mode mode = Mode::Auto;
    int threads = 0;          // 0 = all available hardware threads
    int max_union_passes = 8; // each pass re-runs the exact union on the float32-rounded result
    // Union only. Sealed voids inside the solid are real geometry and are kept unless
    // this is set; shells smaller than `dust_volume_mm3` either way are always removed.
    bool fill_cavities = false;
    double dust_volume_mm3 = 1e-3;
};

} // namespace atlas_repair
