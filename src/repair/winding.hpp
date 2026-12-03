#pragma once
#include "mesh.hpp"

#include <CGAL/Bbox_3.h>
#include <CGAL/enum.h>

#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace atlas_repair::repair {

// Winding numbers by exact ray stabbing along +x.
//
// Query i starts at `start[i]`, a point strictly inside face `source[i]`, and asks for
// the winding number of the region immediately on the +x side of that face. The source
// face must not be parallel to the x axis. A face's weight is how many coincident
// copies it stands for; an empty `weights` means 1 for every face.
//
// Every geometric decision is an exact predicate of kernel K. The ray is axis-aligned,
// so a hit reduces to a point-in-triangle test in the yz plane. A ray that touches an
// edge or vertex, or starts on another face, has no well-defined crossing count: that
// query is reported with ok[i] == 0 and the caller retries from a different point.
template <class K>
void stab_winding(const std::vector<typename K::Point_3>& points,
                  const std::vector<Face>& faces,
                  const std::vector<int32_t>& weights,
                  const std::vector<uint32_t>& source,
                  const std::vector<typename K::Point_3>& start,
                  std::vector<int32_t>& winding,
                  std::vector<uint8_t>& ok) {
    using Point_2 = typename K::Point_2;
    const auto orientation_2 = K().orientation_2_object();
    const auto orientation_3 = K().orientation_3_object();

    const size_t nq = source.size();
    winding.assign(nq, 0);
    ok.assign(nq, 1);
    if (nq == 0) {
        return;
    }

    // Conservative boxes: exact for double coordinates, enclosing intervals for lazy exact ones.
    std::vector<CGAL::Bbox_3> qbox(nq);
    double ymin = std::numeric_limits<double>::infinity(), ymax = -ymin;
    double zmin = ymin, zmax = -ymin;
    for (size_t i = 0; i < nq; ++i) {
        qbox[i] = start[i].bbox();
        ymin = std::min(ymin, qbox[i].ymin());
        ymax = std::max(ymax, qbox[i].ymax());
        zmin = std::min(zmin, qbox[i].zmin());
        zmax = std::max(zmax, qbox[i].zmax());
    }

    // Uniform yz grid over the queries. A (face, query) pair that overlaps several
    // cells is tested only in the cell at the maximum of both ranges' lower corners.
    const int grid = std::clamp(static_cast<int>(2.0 * std::sqrt(static_cast<double>(nq))), 1, 1024);
    const double inv_y = (ymax > ymin) ? grid / (ymax - ymin) : 0.0;
    const double inv_z = (zmax > zmin) ? grid / (zmax - zmin) : 0.0;
    auto cell_y = [&](double y) { return std::clamp(static_cast<int>(std::floor((y - ymin) * inv_y)), 0, grid - 1); };
    auto cell_z = [&](double z) { return std::clamp(static_cast<int>(std::floor((z - zmin) * inv_z)), 0, grid - 1); };

    struct CellRange { int y0, y1, z0, z1; };
    std::vector<CellRange> qcells(nq);
    std::vector<std::vector<uint32_t>> cells(static_cast<size_t>(grid) * grid);
    for (size_t i = 0; i < nq; ++i) {
        qcells[i] = {cell_y(qbox[i].ymin()), cell_y(qbox[i].ymax()), cell_z(qbox[i].zmin()), cell_z(qbox[i].zmax())};
        for (int cy = qcells[i].y0; cy <= qcells[i].y1; ++cy) {
            for (int cz = qcells[i].z0; cz <= qcells[i].z1; ++cz) {
                cells[static_cast<size_t>(cy) * grid + cz].push_back(static_cast<uint32_t>(i));
            }
        }
    }

    const std::unique_ptr<std::atomic<int32_t>[]> acc(new std::atomic<int32_t>[nq]);
    const std::unique_ptr<std::atomic<uint8_t>[]> bad(new std::atomic<uint8_t>[nq]);
    for (size_t i = 0; i < nq; ++i) {
        acc[i].store(0, std::memory_order_relaxed);
        bad[i].store(0, std::memory_order_relaxed);
    }

    oneapi::tbb::parallel_for(
        oneapi::tbb::blocked_range<size_t>(0, faces.size(), 2048),
        [&](const oneapi::tbb::blocked_range<size_t>& range) {
            for (size_t f = range.begin(); f != range.end(); ++f) {
                const auto& A = points[faces[f][0]];
                const auto& B = points[faces[f][1]];
                const auto& C = points[faces[f][2]];
                const CGAL::Bbox_3 fb = A.bbox() + B.bbox() + C.bbox();
                if (fb.ymax() < ymin || fb.ymin() > ymax || fb.zmax() < zmin || fb.zmin() > zmax) {
                    continue;
                }
                const int fy0 = cell_y(fb.ymin()), fy1 = cell_y(fb.ymax());
                const int fz0 = cell_z(fb.zmin()), fz1 = cell_z(fb.zmax());

                bool projected = false;
                Point_2 a2, b2, c2;
                CGAL::Orientation face_sign = CGAL::ZERO; // sign of the x component of the face normal

                for (int cy = fy0; cy <= fy1; ++cy) {
                    for (int cz = fz0; cz <= fz1; ++cz) {
                        for (uint32_t qi : cells[static_cast<size_t>(cy) * grid + cz]) {
                            if (source[qi] == f) continue;
                            if (cy != std::max(fy0, qcells[qi].y0) || cz != std::max(fz0, qcells[qi].z0)) continue;
                            const CGAL::Bbox_3& qb = qbox[qi];
                            if (qb.ymax() < fb.ymin() || qb.ymin() > fb.ymax() ||
                                qb.zmax() < fb.zmin() || qb.zmin() > fb.zmax() ||
                                qb.xmin() > fb.xmax()) {
                                continue;
                            }
                            if (!projected) {
                                a2 = Point_2(A.y(), A.z());
                                b2 = Point_2(B.y(), B.z());
                                c2 = Point_2(C.y(), C.z());
                                face_sign = orientation_2(a2, b2, c2);
                                projected = true;
                            }
                            const auto& q = start[qi];
                            const Point_2 q2(q.y(), q.z());
                            const CGAL::Orientation o1 = orientation_2(a2, b2, q2);
                            const CGAL::Orientation o2 = orientation_2(b2, c2, q2);
                            const CGAL::Orientation o3 = orientation_2(c2, a2, q2);
                            if (face_sign == CGAL::ZERO) {
                                // Face parallel to the ray. The ray can only meet it by running
                                // along it, which requires q2 on the line the face projects to.
                                if (o1 == CGAL::ZERO && o2 == CGAL::ZERO && o3 == CGAL::ZERO) {
                                    bad[qi].store(1, std::memory_order_relaxed);
                                }
                                continue;
                            }
                            const CGAL::Orientation away = CGAL::opposite(face_sign);
                            if (o1 == away || o2 == away || o3 == away) {
                                continue; // strictly outside the projected triangle
                            }
                            const CGAL::Orientation side = orientation_3(A, B, C, q);
                            if (o1 == CGAL::ZERO || o2 == CGAL::ZERO || o3 == CGAL::ZERO) {
                                // The ray's line passes through an edge or vertex of the face.
                                // It only matters if that point is not behind the start.
                                if (side == CGAL::ZERO || side != face_sign) {
                                    bad[qi].store(1, std::memory_order_relaxed);
                                }
                                continue;
                            }
                            if (side == CGAL::ZERO) {
                                bad[qi].store(1, std::memory_order_relaxed); // start lies on this face
                                continue;
                            }
                            if (side == face_sign) {
                                continue; // the face's plane is crossed behind the start
                            }
                            // side > 0: the start is in front of the face, so the ray goes front to back.
                            const int32_t w = weights.empty() ? 1 : weights[f];
                            acc[qi].fetch_add(side == CGAL::POSITIVE ? -w : w, std::memory_order_relaxed);
                        }
                    }
                }
            }
        });

    for (size_t i = 0; i < nq; ++i) {
        winding[i] = acc[i].load(std::memory_order_relaxed);
        ok[i] = bad[i].load(std::memory_order_relaxed) ? 0 : 1;
    }
}

} // namespace atlas_repair::repair
