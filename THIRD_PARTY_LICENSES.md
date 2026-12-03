# Third-party software

Atlas Repair is licensed under the GNU General Public License, version 3 or later
(see [LICENSE](LICENSE)). It is built from the components below. Each is fetched at
build time at the pinned version; none is modified. Their licences are compatible
with GPL-3.0-or-later.

| Component | Version | Licence | Used for | In which binaries |
| --- | --- | --- | --- | --- |
| [CGAL](https://www.cgal.org) | 6.2.1 | GPL-3.0-or-later (Polygon Mesh Processing and other algorithm packages), LGPL-3.0-or-later (kernel and support library) | exact predicates, exact arrangement of triangles, hole triangulation, distance queries | all |
| [Boost](https://www.boost.org) (headers) | 1.74 or newer; release builds use 1.86.0 | BSL-1.0 | required by CGAL; exact arithmetic when GMP is not used | all |
| [oneTBB](https://github.com/uxlfoundation/oneTBB) | 2021.13.0 | Apache-2.0 | multithreading | all |
| [nlohmann/json](https://github.com/nlohmann/json) | 3.11.3 | MIT | the JSON report | all |
| [GMP](https://gmplib.org) | system version | LGPL-3.0-or-later or GPL-2.0-or-later | faster exact arithmetic (optional) | only builds configured with GMP |
| [MPFR](https://www.mpfr.org) | system version | LGPL-3.0-or-later | faster exact arithmetic (optional) | only builds configured with GMP |
| [GLFW](https://www.glfw.org) | 3.4 | zlib | window and input | desktop application |
| [Dear ImGui](https://github.com/ocornut/imgui) | 1.93.1 | MIT | user interface | desktop application |
| Roboto Medium (font, shipped with Dear ImGui) | | Apache-2.0 | interface text | desktop application |

Because CGAL's Polygon Mesh Processing package is GPL-3.0-or-later, any program that
links this engine must be distributed under GPL-compatible terms.

The full licence texts are in each project's source distribution, which the build
downloads into its dependency directory. The download locations and SHA-256 hashes
are in [CMakeLists.txt](CMakeLists.txt) and [app/CMakeLists.txt](app/CMakeLists.txt).
