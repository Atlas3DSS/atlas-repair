# Atlas Repair

Atlas Repair fixes STL and OBJ models that a slicer rejects or prints wrongly:
holes, flipped faces, non-manifold edges, overlapping parts, and models that are
already fused with their supports. It is a desktop application and a command-line
tool. Your original file is never changed.

It is free software under the GNU General Public License, version 3 or later.

## Download

Prebuilt programs for Windows, macOS and Linux are on the
[Releases page](https://github.com/Atlas3DSS/atlas-repair/releases). Nothing needs
to be installed: unpack the download and run `AtlasRepair`.

The programs are not code-signed. On first run Windows shows "Windows protected your
PC": choose **More info**, then **Run anyway**. On macOS, right-click the application
and choose **Open**.

## Using the application

1. Start `AtlasRepair`.
2. Drag an `.stl` or `.obj` file onto the window, or press **Choose File**.
3. Pick what needs fixing:
   - **Fix Broken Model** for holes, flipped faces, or a slicer that reports
     "not watertight" or "non-manifold".
   - **Fix Pre-Supported STL** for a model that is already fused with its supports,
     or made of parts that overlap. Everything is merged into one solid.
4. Press **Repair** and read the scorecard. It lists holes, non-manifold edges,
   self-intersections and whether the model is a watertight solid, before and after,
   and how far the repair moved the existing surface.
5. Press **Save Repaired File**. The result is written next to the original as
   `NAME_repaired.stl`. If that name is taken, a number is added; no file is
   overwritten.

If you are unsure which mode to use, start with **Fix Broken Model**. It runs the
second mode by itself when the first is not enough.

## What the two modes do

**Fix Broken Model** removes duplicate and zero-area faces, makes face orientation
consistent, closes every hole with a flat patch, and turns inside-out shells the right
way round. It does not move any existing vertex. If the result still has
self-intersections or non-manifold edges, it continues with the second mode.

**Fix Pre-Supported STL** first does the above, then replaces the mesh by the outer
surface of everything it encloses. Overlapping shells, such as a model, its supports
and a raft, become one solid; faces hidden inside are removed. An intended hollow
inside the model is kept.

## Limits

- Output is always binary STL. Colour, texture and units from an OBJ file are not
  carried over. Coordinates are treated as millimetres.
- A surface with no thickness, such as a single sheet used as a cape or a flag,
  encloses no volume and cannot be printed. Neither mode can keep it: it is closed
  into an empty shape, which the union then removes. The scorecard says when this
  happened and how far that surface was from the result.
- Where the solid touches itself along an edge or at a point, the touching parts are
  moved apart by at most 0.0005 mm, because an STL file can only express such a
  contact as non-manifold.
- Sealed hollows inside the solid are kept unless you tick the option under
  **Advanced** (or pass `--fill-cavities`). Shells smaller than 0.001 mm³ are always
  removed.
- Holes are closed with flat patches. A large missing area is closed, not sculpted.
- The tool does not thicken thin walls, add supports, simplify, or smooth.
- The whole mesh is held in memory. See the measurements below for scale.

## Measurements

Each figure is one run. The sample files are produced by `atlas-repair-samples`,
so the runs can be repeated.

| Input | Machine | Result | Time | Peak memory |
| --- | --- | --- | --- | --- |
| Generated pre-supported sample, 819,572 triangles in 20 overlapping shells (`atlas-repair-samples . 7`) | Linux server, 80 threads, GMP | 1 shell, watertight and clean | 6.2 s | 0.65 GB |
| Same file | Windows workstation, 31 threads, without GMP | 1 shell, watertight and clean | 4.9 s | not measured |
| Generated broken sample, 309,028 triangles | Linux server, 80 threads, GMP | watertight and clean | 1.1 s | 0.13 GB |
| A real pre-supported resin miniature, 1,704,780 triangles in 1,284 shells, 387,762 intersecting face pairs | Linux server, 80 threads, GMP | 1 shell, watertight and clean, existing surface moved by at most 0.0005 mm | 48 s | 1.8 GB |

"Watertight and clean" means: no open edges, no non-manifold edges or vertices, no
flipped faces, no zero-area or duplicate faces, and no self-intersections. These are
counted exactly, on the coordinates stored in the file. Other programs test
self-intersection with rounded arithmetic and can report a few faces on a file that
this tool counts as clean; on the miniature above, the faces one such program reported
were checked with exact rational arithmetic and do not intersect.

## Command line

```
atlas-repair INPUT [-o OUTPUT.stl] [--mode auto|standard|union|audit]
             [--fill-cavities] [--report REPORT.json] [--threads N]
             [--json] [--quiet]
```

- `auto` (default) is **Fix Broken Model**; `union` is **Fix Pre-Supported STL**;
  `standard` never runs the union; `audit` only reports and writes no mesh.
- Without `-o` the result is written next to the input as `NAME_repaired.stl`.
- `--report` writes every count, each step taken and the file hashes as JSON.
- Exit status: `0` the result is watertight and clean, `2` defects remain (the best
  result is still written), `1` error.

## Building from source

Requirements: CMake 3.24 or newer, a C++20 compiler, and Boost headers 1.74 or newer.
It has been built and tested with GCC 13.3 on Linux and Visual Studio 2019 16.11 on
Windows; macOS has not been tried yet. GMP and MPFR are used
if found. CGAL, oneTBB, nlohmann/json, GLFW and Dear ImGui are downloaded by CMake at
pinned versions. On Linux the desktop application also needs the X11 development
packages (`xorg-dev` on Debian and Ubuntu).

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Options:

| Option | Default | Meaning |
| --- | --- | --- |
| `ATLAS_REPAIR_BUILD_APP` | `ON` | build the desktop application |
| `ATLAS_REPAIR_BUILD_TESTS` | `ON` | build the tests |
| `ATLAS_REPAIR_USE_GMP` | `AUTO` | `ON`, `OFF`, or use GMP and MPFR if found |
| `ATLAS_REPAIR_FETCH_BOOST` | `OFF` | download Boost 1.86.0 instead of using an installed one |
| `ATLAS_REPAIR_STATIC_RUNTIME` | `ON` | Windows: link the C++ runtime into the executables |
| `ATLAS_REPAIR_NATIVE` | `OFF` | optimise for the build machine's CPU |

On Windows, pass `-DBOOST_ROOT=C:/path/to/boost_1_86_0` or
`-DATLAS_REPAIR_FETCH_BOOST=ON`. The executables then depend only on DLLs that are
part of Windows.

The desktop application has a scripted self-test that runs a file through every
screen, saves the result and writes a picture of each screen:

```
AtlasRepair --selftest sample_broken.stl --preset broken --shots out_dir
```

## How it works

Vertices are matched on bit-identical coordinates and every geometric decision is an
exact predicate, so the counts in the scorecard do not depend on a tolerance.

The union step uses CGAL to split all triangles where they cross, which gives an
exact arrangement. Around every edge the faces are sorted by exact orientation tests;
this divides space into regions. One exact ray per connected group fixes the winding
number of one region, and the rest follow by walking across faces. The faces between
winding number zero and winding number one or more are the outer surface.

An STL file stores 32-bit floats, and rounding the exact result to them can make a
few very thin triangles cross again. The tool audits the rounded result and repeats
the union on it, removing slivers narrower than a growing limit (at most 0.002 mm)
around the faces that still cross, until the audit is clean or eight passes are used.
A pass is discarded if it shrinks the model's bounding box by half or more, or, after
the first pass, changes the volume by more than 0.1 %.

Details are in the source: [src/repair](src/repair) for the repair steps,
[src/audit](src/audit) for the exact audit and [src/pipeline](src/pipeline) for the
order of operations.

## Licence

GPL-3.0-or-later. See [LICENSE](LICENSE) and
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
