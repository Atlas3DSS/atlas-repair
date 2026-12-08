# Atlas Repair

Atlas Repair fixes STL and OBJ 3D models that a slicer rejects or prints wrongly:
holes, flipped faces, non-manifold edges, overlapping parts, and pre-supported
models already fused with their supports. It runs offline on your computer as a
drag-and-drop desktop application and a command-line tool. Your original file is
never changed.

Atlas Repair is free software under the GNU General Public License, version 3 or
later.

## Download

All prebuilt binaries are published on the
[Latest Releases page](https://github.com/Atlas3DSS/atlas-repair/releases/latest)
with `SHA256SUMS.txt` verification hashes. No installer is needed.

| Platform | Download | What is inside | Notes |
| --- | --- | --- | --- |
| **Windows 64-bit** | **[`AtlasRepair.exe`](https://github.com/Atlas3DSS/atlas-repair/releases/latest)** (~3.0 MB / 2.85 MiB) or [`AtlasRepair-windows-x64.zip`](https://github.com/Atlas3DSS/atlas-repair/releases/latest) | Single-file desktop app (`AtlasRepair.exe`), or ZIP with desktop app + `atlas-repair.exe` CLI | No installer and no Visual C++ redistributable required; links only standard Windows DLLs. |
| **Linux x86_64** | [`AtlasRepair-linux-x86_64.tar.gz`](https://github.com/Atlas3DSS/atlas-repair/releases/latest) | `AtlasRepair` desktop app + `atlas-repair` CLI | Portable build (no GMP/MPFR dependency). Unpack and run `./AtlasRepair`. |
| **macOS Apple Silicon (arm64)** | [`AtlasRepair-macos-arm64.zip`](https://github.com/Atlas3DSS/atlas-repair/releases/latest) | `AtlasRepair.app` bundle + `atlas-repair` CLI | Newly added via GitHub Actions CI; not yet verified on user Apple Silicon hardware. |

**First-run security prompt (Windows SmartScreen and macOS Gatekeeper):**
Because Atlas Repair is free open-source software without a paid code-signing
certificate, your operating system will ask once before running it:

- **Windows:** When "Windows protected your PC" appears, click **More info**, then click **Run anyway**.
- **macOS (macOS 15 Sequoia and newer):** Double-click `AtlasRepair.app` once to trigger the warning, dismiss it, then open **System Settings > Privacy & Security**, scroll to **Security**, click **Open Anyway**, and confirm with your password or Touch ID. (On older macOS versions, Control-click `AtlasRepair.app` and click **Open**.)

New to 3D mesh repair? Read the
**[Full Illustrated Step-by-Step Guide (Windows, macOS & Linux)](docs/TUTORIAL.md)**
for screenshots of every screen, how to read the scorecard, and slicer tips.

## Quick start

1. Open `AtlasRepair` and drop an `.stl` or `.obj` file onto the window (or click **Choose File**).
2. Choose **Fix Broken Model** (default) or **Fix Pre-Supported STL**, then click **Repair**.
3. Check the green/red scorecard, click **Save Repaired File** (written next to your original as `NAME_repaired.stl`), and open it in Lychee Slicer, Chitubox, PrusaSlicer, Bambu Studio, or OrcaSlicer.

| Step 1: Drop an `.stl` or `.obj` file | Step 2: Review the exact scorecard and save |
| --- | --- |
| ![Atlas Repair drop screen](docs/images/screen_1_drop.png) | ![Atlas Repair result scorecard on pre-supported model](docs/images/screen_4_result_supported.png) |

If you are unsure which mode to choose, start with **Fix Broken Model**. It
automatically escalates to **Fix Pre-Supported STL** if self-intersections or
non-manifold edges remain after the first pass.

## Which mode should I pick

![Comparison of Fix Broken Model and Fix Pre-Supported STL modes](docs/images/modes_comparison.png)

- **Fix Broken Model** (`--mode auto`): removes duplicate and zero-area faces,
  makes face orientation consistent, closes every hole, and turns inside-out
  shells outward. A hole whose rim lies in a plane gets a flat cap; a hole with
  a curved rim gets a smooth patch. Existing vertices are not moved. If
  self-intersections or non-manifold edges remain, it continues automatically
  with the exact union.
- **Fix Pre-Supported STL** (`--mode union`): runs the cleanup above, then
  replaces the mesh with the exact outer surface of everything it encloses.
  Overlapping shells (model, supports, and raft) merge into one solid and
  trapped internal faces are deleted. Intended hollow cavities inside the model
  are kept unless you tick **Fill sealed hollow spaces inside the model** under
  **Advanced**.

## What slicers reject and what Atlas Repair fixes

![Cross-section before and after examples of open holes, flipped faces, overlapping pre-supported shells, and self-intersections](docs/images/before_after_defects.png)

## Limits

- **No 3D preview yet:** The desktop application shows an exact numeric
  scorecard before and after repair, not an interactive 3D viewport. Inspect the
  saved file in your slicer before printing.
- **Binary STL output:** Output is always binary STL. Colour, texture, and
  explicit unit tags from an OBJ file are not carried over; coordinates are
  treated as millimetres.
- **Zero-thickness sheets cannot be printed:** A single-layer surface with no
  thickness (such as a paper-thin cape or flag) encloses no volume. Neither mode
  can keep it: it is closed into an empty shape and removed during union. When
  this happens, the scorecard reports it and shows how far that surface was from
  the saved result.
- **Pinched contacts:** Where a solid touches itself along a single edge or at a
  single point, the touching parts are separated by at most `0.0005 mm`, because
  STL can only represent such a contact as non-manifold.
- **Cavities and tiny debris:** Sealed hollow spaces inside the solid are kept
  unless you tick **Fill sealed hollow spaces inside the model** under
  **Advanced** (or pass `--fill-cavities`). Detached shells smaller than
  `0.001 mm³` are always removed.
- **Hole patches are smooth, not sculpted:** A hole with a planar rim is closed
  flat by design, because a planar cut cannot be distinguished locally from a
  deliberate base, key, or magnet seat. A hole with a curved rim is closed with
  a smooth surface that continues the slope of the model around it where the
  model runs on into the hole. Missing detail is not recreated. A hole that
  wraps most of the way around a part is bridged smoothly rather than
  rebuilding the missing cylinder wall (up to `8.7 mm` inward sag on a
  270-degree synthetic cylinder cutout).
- **Planar cut over a protruding inner wall:** On a planar cut through a hollow
  shell whose intact inner wall extends past the cut plane, the flat cap crosses
  the inner wall and is refused; both modes return a clean open bowl and report
  the dropped inner surface on the scorecard.
- **Loose fragments inside holes:** A disconnected surface island floating
  inside an open hole is closed as its own watertight shell rather than bridged
  back to the outer body.
- **Scope:** Atlas Repair does not thicken thin walls, generate supports,
  decimate, or smooth meshes.
- **Memory and hardware tested:** The entire mesh is held in RAM during repair.
  All timing figures below come from multi-core desktops and servers, and the
  curved-hole benchmarks use synthetic test shapes; laptop timings and macOS GUI
  rendering on Apple Silicon hardware have not been measured yet.

## Measurements

Each row is a single run of `v0.2.0`. The generated sample meshes come from
`atlas-repair-samples`, so those runs can be reproduced on any machine. Output
binary STL files are byte-identical across thread counts (`1` to `80` threads)
for both hole fills and exact unions.

| Input | Machine | Result | Time (`v0.2.0`) | Peak memory |
| --- | --- | --- | ---: | ---: |
| Generated pre-supported sample, 819,572 triangles in 20 overlapping shells (`atlas-repair-samples . 7`) | Linux server, 80 threads, GMP | 1 shell, watertight and clean, 728,490 tris, max drift `0.000001 mm` (identical SHA-256 at 1, 7, 80 threads) | 6.1 s (`v0.1.0`: 6.5 s) | 0.63 GB |
| Generated broken sample, 309,028 triangles | Linux server, 80 threads, GMP | watertight and clean, 309,718 tris, `0 mm` drift | 1.1 s (`v0.1.0`: 1.3 s) | 0.13 GB |
| Real pre-supported resin miniature, 1,704,780 triangles in 1,284 shells, 387,762 intersecting face pairs | Linux server, 80 threads, GMP | 1 shell, watertight and clean, 1,802,678 tris, max drift `0.0005 mm` (identical SHA-256 at 24, 80 threads) | 47.3 s (`v0.1.0`: 52.2 s) | 1.73 GB |

### Curved-hole quality vs. runtime (`v0.1.0` vs. `v0.2.0`, synthetic shapes)

On curved non-planar holes (`dome`, `saddle`, `wavy`, `200` to `60,000` rim
edges, `8` threads, Linux server), `v0.2.0` reduces patch-to-surface error from
`1.19–1.78 mm` (`v0.1.0`, `100%` slivers under `5 deg`) down to **`0.01–0.10 mm`
(`0%` slivers, smallest angle ~`25 deg`)**, with `0` input triangles moved.
This is a quality upgrade, **not** a curved-hole speedup: `v0.1.0`'s simpler
fill took `0.38–0.53 s` at `10,000` rim edges (`2.8 s` at `60,000`), whereas
`v0.2.0`'s 2D-chart biharmonic plate takes `1.6–2.1 s` at `10,000` edges
(`13–18 s` at `60,000`). Planar rims stay flat at the same triangle count and
speed. Parallel scaling is byte-identical across `1..80` threads (`64` curved
holes fill in `34.4 s` at `1` thread vs. `7.5 s` at `32` threads; one
`60,000`-edge dome fills in `47.0 s` at `1` thread vs. `14.5 s` at `32` threads).

### Side-by-side comparison against open-source baselines (synthetic test meshes)

Measured on the same four synthetic benchmark meshes (`16` threads, Linux
x86_64, portable no-GMP `v0.2.0` binary) against PyMeshLab, Blender
(`Edit` / `Voxel 0.15 mm`), and PyMeshFix (`joincomp=True`):

![Atlas Repair v0.1.0 vs v0.2.0 curved-hole fairing comparison against PyMeshLab](docs/images/curved_hole_v020.gif)

| Benchmark mesh | PyMeshLab | Blender (`Edit` / `Voxel 0.15 mm`) | PyMeshFix | Atlas Repair `v0.1.0` | Atlas Repair `v0.2.0` |
| --- | --- | --- | --- | --- | --- |
| **M1** Broken solid (`160` open edges) | Clean, `0.08 s` (`1.32 mm` flat cap) | `Edit`: clean, `0.86 s` (`1.32 mm`); `Voxel`: `0.80 s` (`9.60 mm`) | Clean, `2.05 s` (`1.32 mm`) | Clean, `0.12 s` (`1.31 mm`) | Clean, `0.13 s`, **`0.24 mm`** (`-81.5%`) |
| **M2** Pre-supported (`20` overlapping shells) | Not clean, `0.23 s` (`217.1 mm²` trapped) | `Edit`: not clean, `1.25 s` (`217.1 mm²`); `Voxel`: `4.23 s` (`0.23 mm` drift) | `0.55 s`, `32.76 mm` part dropped | **Clean**, `0.45 s`, `0.0000 mm` drift | **Clean**, `0.47 s`, `0.0000 mm` drift |
| **M3** Curved cutout + overlapping collar | Not clean, `0.11 s` (`215.4 mm²` trapped, `1.06 mm` cap) | `Edit`: not clean, `0.97 s` (`4.35 mm`); `Voxel`: `1.85 s` (`7.89 mm`, `352` shells) | `4.17 s`, `17.51 mm` drift | Clean, `0.76 s` (`0.9338 mm` flat cap) | **Clean, `0.33 s`**, **`0.1874 mm`** (`-79.9%`) |
| **M4** Hollow shell + overlapping supports | Not clean, `0.27 s` (`217.1 mm²` trapped) | `Edit`: not clean, `1.37 s`; `Voxel`: `4.08 s`, erases cavity (`6.43 mm`) | `0.69 s`, `32.76 mm` dropped | **Clean, cavity exact**, `0.75 s`, `0.0000 mm` | **Clean, cavity exact**, **`0.53 s`**, `0.0000 mm` |

Across a `2,000`-mesh seeded procedural fuzzing suite (`10` geometric and
topological families, rim lengths `10..9,848`), `v0.2.0` achieved `2,000/2,000`
(`100%`) exact watertightness with `0` crashes, `200/200` (`0.0000 mm`) on flat
controls, and `250/250` (`100%`) `1`-thread vs. `4`-thread SHA-256 byte
identity (up from `200/250` in `v0.1.0`), reducing median curved patch error on
saddles (`1.36 -> 0.18 mm`, `-87%`), sharp corners (`3.76 -> 1.48 mm`, `-61%`),
and wavy rims (`2.09 -> 0.98 mm`, `-53%`), with `1.01x–1.22x` median runtime
overhead on curved families. By fill method across the `2,000` cases, the
slope-continuous `plate` fill drove the improvements (`811` improved vs. `98`
regressed on single-method files, median `1.63 -> 0.63 mm`), while the fallback
`membrane` fill was worse on balance and accounted for `153` of the `254`
paired regressions (`135` membrane-only + `18` mixed; `33` regressions crossed
the `0.50 mm` threshold: sharp `90 deg` edges rounded by `plate` on `F06`,
steep or wrap-around rims closed by `membrane`/`unrolled` on `F03`/`F05`, and
small shifts near `0.50 mm` on `F08`).

"Watertight and clean" means zero open edges, zero non-manifold edges or
vertices, zero flipped faces, zero zero-area or duplicate faces, and zero
self-intersections, checked with exact predicates on the coordinates stored in
the output file. Other tools check self-intersection with rounded floating-point
arithmetic and can occasionally flag a few faces on a file that Atlas Repair
counts as clean; on the 1.7M-triangle miniature above, the faces flagged by a
floating-point checker were verified with exact rational arithmetic and do not
intersect.

## Command line

```text
atlas-repair INPUT [-o OUTPUT.stl] [--mode auto|standard|union|audit]
             [--fill-cavities] [--report REPORT.json] [--threads N]
             [--json] [--quiet]
```

- `--mode auto` (default) matches **Fix Broken Model**; `union` matches
  **Fix Pre-Supported STL**; `standard` runs only standard healing without
  union; `audit` checks the file without writing an output mesh.
- Without `-o`, the repaired mesh is written next to `INPUT` as
  `NAME_repaired.stl` (never overwriting an existing file).
- `--report REPORT.json` writes exact before/after counts, steps taken, and
  SHA-256 hashes as JSON.
- Exit codes: `0` watertight and clean, `2` defects remain (best result still
  written), `1` error.

See the [CLI batch scripting section in the Tutorial](docs/TUTORIAL.md#batch-repairing-a-folder-from-the-command-line)
for ready-to-paste Windows PowerShell and macOS/Linux commands.

## Building from source

Requirements: CMake 3.24 or newer, a C++20 compiler, and Boost headers 1.74 or
newer. The codebase has been built and tested with GCC 13.3 on Linux and MSVC on
Windows; macOS Apple Silicon builds via GitHub Actions CI. GMP and MPFR are used
automatically if found (`-DATLAS_REPAIR_USE_GMP=OFF` builds portable binaries
using Boost.Multiprecision instead). CGAL 6.2.1, oneTBB 2021.13.0,
nlohmann/json 3.11.3, GLFW 3.4, and Dear ImGui 1.93.1 are downloaded by CMake at
pinned SHA-256 hashes. On Debian/Ubuntu Linux, install the X11 development
headers (`sudo apt-get install xorg-dev libboost-dev`).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Build options:

| Option | Default | Meaning |
| --- | --- | --- |
| `ATLAS_REPAIR_BUILD_APP` | `ON` | Build the `AtlasRepair` desktop application |
| `ATLAS_REPAIR_BUILD_TESTS` | `ON` | Build the CTest unit and end-to-end test suite |
| `ATLAS_REPAIR_USE_GMP` | `AUTO` | `ON`, `OFF`, or `AUTO` (use GMP/MPFR if found) |
| `ATLAS_REPAIR_FETCH_BOOST` | `OFF` | Download pinned Boost 1.86.0 headers automatically |
| `ATLAS_REPAIR_STATIC_RUNTIME` | `ON` | Windows: link the MSVC C++ runtime statically |
| `ATLAS_REPAIR_NATIVE` | `OFF` | Optimize for the local CPU (`-march=native`) |

On Windows, pass `-DBOOST_ROOT=C:/path/to/boost_1_86_0` or
`-DATLAS_REPAIR_FETCH_BOOST=ON` with `-DATLAS_REPAIR_USE_GMP=OFF`. With the
default static runtime enabled, `AtlasRepair.exe` (~3.0 MB / 2.85 MiB) and
`atlas-repair.exe` (~2.1 MB / 1.96 MiB) depend only on standard Windows system DLLs.

The desktop application includes a scripted self-test that runs a mesh through
every screen, saves the repaired file, and captures screenshots:

```bash
AtlasRepair --selftest sample_broken.stl --preset broken --shots out_dir
```

## How it works

Vertices are matched on bit-identical coordinates and every geometric predicate
is exact, so the counts in the scorecard do not depend on an arbitrary epsilon
tolerance.

The union step uses CGAL to split triangles wherever they cross, producing an
exact arrangement. Faces around every edge are ordered by exact orientation
tests, dividing 3D space into regions. One exact ray per connected component
determines the winding number of a seed region, and the rest propagate across
shared faces. Triangles separating winding number zero from winding number one
or greater form the clean outer surface.

Because binary STL stores 32-bit floats, rounding exact vertices back to float32
can cause a handful of sliver triangles to touch or cross again. Atlas Repair
audits the rounded mesh and repeats the union while removing slivers narrower
than an increasing limit (at most `0.002 mm`) around remaining crossings until
the audit is clean or eight passes complete. Any pass that shrinks the bounding
box by half or more, or changes volume by more than `0.1%` after the first pass,
is discarded.

Implementation details live in [src/repair](src/repair), [src/audit](src/audit),
and [src/pipeline](src/pipeline).

## Licence

GNU General Public License, version 3 or later (`GPL-3.0-or-later`). See
[LICENSE](LICENSE) and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).

---

*Open frontier questions & prior-art calls: [nulspec.com/questions](https://nulspec.com/questions/) · Minimal Viable Corpus v1.1 (`btih:6bb952396faccd6d30d9b3e5b76d51b30582cc0b`) — pointers to earlier work or concrete counterexamples are welcome.*
