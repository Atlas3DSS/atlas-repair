// Writes two small generated models for trying the tool:
//   sample_broken.stl     a figure with a hole, flipped faces and doubled faces
//   sample_supported.stl  the same figure fused with a raft and support columns
// Usage: atlas-repair-samples [OUTPUT_DIR] [DETAIL]
// DETAIL is the sphere subdivision level, 1 to 8 (default 3). Each step multiplies the
// triangle count by four; 7 gives a pre-supported sample of about 800,000 triangles,
// which is a realistic size for timing.

#include "atlas_repair/io.hpp"
#include "atlas_repair/types.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <utility>
#include <vector>

using atlas_repair::Tri3f;
using P = std::array<float, 3>;
using Tris = std::vector<Tri3f>;

namespace {

Tri3f tri(P a, P b, P c) { return Tri3f{{{a, b, c}}}; }

void append(Tris& dst, const Tris& src) { dst.insert(dst.end(), src.begin(), src.end()); }

Tris icosphere(P centre, float rx, float ry, float rz, int subdivisions) {
    const double t = (1.0 + std::sqrt(5.0)) / 2.0;
    std::vector<std::array<double, 3>> verts = {
        {-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
        {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1},
    };
    std::vector<std::array<int, 3>> faces = {
        {0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4},
        {11, 10, 2}, {10, 7, 6}, {7, 1, 8}, {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8},
        {3, 8, 9}, {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1},
    };
    auto normalise = [](std::array<double, 3>& p) {
        const double len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        for (double& x : p) x /= len;
    };
    for (auto& p : verts) normalise(p);
    for (int s = 0; s < subdivisions; ++s) {
        std::map<std::pair<int, int>, int> midpoint;
        auto mid = [&](int a, int b) {
            const auto key = std::minmax(a, b);
            auto it = midpoint.find(key);
            if (it != midpoint.end()) return it->second;
            std::array<double, 3> p = {(verts[a][0] + verts[b][0]) / 2, (verts[a][1] + verts[b][1]) / 2,
                                       (verts[a][2] + verts[b][2]) / 2};
            normalise(p);
            verts.push_back(p);
            return midpoint[key] = static_cast<int>(verts.size()) - 1;
        };
        std::vector<std::array<int, 3>> next;
        for (const auto& f : faces) {
            const int ab = mid(f[0], f[1]), bc = mid(f[1], f[2]), ca = mid(f[2], f[0]);
            next.push_back({f[0], ab, ca});
            next.push_back({f[1], bc, ab});
            next.push_back({f[2], ca, bc});
            next.push_back({ab, bc, ca});
        }
        faces.swap(next);
    }
    auto place = [&](int i) {
        return P{static_cast<float>(centre[0] + rx * verts[i][0]), static_cast<float>(centre[1] + ry * verts[i][1]),
                 static_cast<float>(centre[2] + rz * verts[i][2])};
    };
    Tris out;
    for (const auto& f : faces) out.push_back(tri(place(f[0]), place(f[1]), place(f[2])));
    return out;
}

Tris box(float x0, float y0, float z0, float x1, float y1, float z1) {
    const P v[8] = {
        {x0, y0, z0}, {x1, y0, z0}, {x1, y1, z0}, {x0, y1, z0},
        {x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1},
    };
    const int idx[12][3] = {
        {0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7}, {0, 1, 5}, {0, 5, 4},
        {2, 3, 7}, {2, 7, 6}, {1, 2, 6}, {1, 6, 5}, {3, 0, 4}, {3, 4, 7},
    };
    Tris out;
    for (const auto& f : idx) out.push_back(tri(v[f[0]], v[f[1]], v[f[2]]));
    return out;
}

// A tapered six-sided column from z0 up to z1.
Tris column(float cx, float cy, float z0, float z1, float r0, float r1) {
    Tris out;
    const int n = 6;
    std::vector<P> low, high;
    for (int i = 0; i < n; ++i) {
        const double a = 2.0 * 3.14159265358979323846 * i / n;
        low.push_back({cx + r0 * static_cast<float>(std::cos(a)), cy + r0 * static_cast<float>(std::sin(a)), z0});
        high.push_back({cx + r1 * static_cast<float>(std::cos(a)), cy + r1 * static_cast<float>(std::sin(a)), z1});
    }
    const P bottom{cx, cy, z0}, top{cx, cy, z1};
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        out.push_back(tri(low[i], low[j], high[j]));
        out.push_back(tri(low[i], high[j], high[i]));
        out.push_back(tri(bottom, low[j], low[i]));
        out.push_back(tri(top, high[i], high[j]));
    }
    return out;
}

// Body, head and two arms as separate overlapping shells, the way sculpted parts are often exported.
Tris figure(int detail) {
    Tris out = icosphere({0, 0, 18}, 9, 7, 11, detail);
    append(out, icosphere({0, 0, 33}, 5.5f, 5.5f, 5.5f, detail));
    append(out, icosphere({-10.5f, 0, 21}, 6, 2.6f, 2.6f, std::max(1, detail - 1)));
    append(out, icosphere({10.5f, 0, 21}, 6, 2.6f, 2.6f, std::max(1, detail - 1)));
    return out;
}

} // namespace

int main(int argc, char** argv) {
    const std::filesystem::path dir = argc > 1 ? std::filesystem::path(argv[1]) : std::filesystem::path(".");
    const int detail = argc > 2 ? std::clamp(std::atoi(argv[2]), 1, 8) : 3;
    try {
        // One clean shell, then damaged: a patch of faces removed, some flipped, some doubled.
        Tris broken = icosphere({0, 0, 18}, 9, 7, 11, detail);
        Tris damaged;
        for (size_t i = 0; i < broken.size(); ++i) {
            const bool near_top = broken[i].v[0][2] > 27.5f && broken[i].v[1][2] > 27.5f && broken[i].v[2][2] > 27.5f;
            if (near_top) continue; // the hole
            Tri3f t = broken[i];
            if (i % 37 == 5) std::swap(t.v[1], t.v[2]); // flipped
            damaged.push_back(t);
            if (i % 101 == 7) damaged.push_back(t);     // doubled
        }
        atlas_repair::write_binary_stl(dir / "sample_broken.stl", damaged);

        Tris supported = figure(detail);
        append(supported, box(-16, -11, 0, 16, 11, 1.2f));
        for (int ix = -2; ix <= 2; ++ix) {
            for (int iy = -1; iy <= 1; ++iy) {
                const float x = 5.5f * ix, y = 4.5f * iy;
                append(supported, column(x, y, 0.6f, 12.5f - 0.35f * std::fabs(x), 0.9f, 0.35f));
            }
        }
        atlas_repair::write_binary_stl(dir / "sample_supported.stl", supported);
        std::cout << "wrote " << (dir / "sample_broken.stl").string() << " (" << damaged.size() << " triangles)\n"
                  << "wrote " << (dir / "sample_supported.stl").string() << " (" << supported.size() << " triangles)\n";
    } catch (const std::exception& e) {
        std::cerr << "atlas-repair-samples: " << e.what() << "\n";
        return 1;
    }
    return 0;
}
