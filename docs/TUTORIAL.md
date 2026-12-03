# Atlas Repair — Illustrated Step-by-Step Guide

This guide walks you through downloading Atlas Repair, fixing broken or
pre-supported STL and OBJ files, reading the scorecard, and loading the repaired
model into your 3D printing slicer. No programming or command-line experience is
needed.

Your original file is never edited or overwritten. Atlas Repair always saves a
separate repaired copy next to it.

## Step 1: Download and Extract

Go to the [Latest Releases page](https://github.com/Atlas3DSS/atlas-repair/releases/latest)
and pick the download for your computer:

- **Windows (64-bit):** Download **`AtlasRepair.exe`** directly (~2.8 MB) if you
  only want the desktop app, or download **`AtlasRepair-windows-x64.zip`** if
  you also want the `atlas-repair.exe` command-line tool. If you picked the ZIP,
  right-click it and choose **Extract All...**. No installer or Visual C++
  redistributable is required.
- **macOS (Apple Silicon / arm64):** Download **`AtlasRepair-macos-arm64.zip`**
  and double-click to unzip it. Drag `AtlasRepair.app` into your `Applications`
  folder or run it directly from Downloads. (Note: the macOS bundle is built by
  GitHub Actions CI and has not yet been verified on user Apple Silicon
  hardware.)
- **Linux (x86_64):** Download **`AtlasRepair-linux-x86_64.tar.gz`**, extract it
  with `tar -xzf AtlasRepair-linux-x86_64.tar.gz`, and run `./AtlasRepair`.

## Step 2: First Run (Windows SmartScreen and macOS Gatekeeper)

Atlas Repair is free open-source software and is not signed with a paid
developer certificate. Your operating system will show a one-time warning the
first time you launch it:

- **Windows:** If a blue dialog says **"Windows protected your PC"**, click
  **More info**, then click **Run anyway**. You will not see this warning again
  for the same file.
- **macOS:** On macOS 15 Sequoia and newer, Apple removed the right-click **Open**
  shortcut for unnotarized apps. Double-click `AtlasRepair.app` once to see the
  blocked dialog and click **Done**, then open **Apple menu > System Settings >
  Privacy & Security**, scroll down to the **Security** section, click **Open
  Anyway**, and confirm with your login password or Touch ID. (On macOS 14 and
  earlier, Control-click `AtlasRepair.app` and choose **Open**.)

You can verify any downloaded file against the `SHA256SUMS.txt` file attached to
each GitHub Release before running it.

## Step 3: Open Your STL or OBJ File

Launch `AtlasRepair`. You will see the drop screen:

![Atlas Repair drop screen](images/screen_1_drop.png)

Drag an `.stl` or `.obj` file from your file manager directly onto the dashed
box, or click **Choose File** to browse for it. As the footer states:
`Your original file is never changed. The repaired copy is saved separately.`

## Step 4: Choose a Repair Mode

Once your file opens, Atlas Repair shows the file name and size and asks
**What needs fixing?**

![Choosing Fix Broken Model on sample_broken.stl](images/screen_2_choose_broken.png)

![Choosing Fix Pre-Supported STL on sample_supported.stl](images/screen_2_choose_supported.png)

Use the diagram below to pick the right card:

![Comparison of Fix Broken Model and Fix Pre-Supported STL](images/modes_comparison.png)

- **Fix Broken Model** (default): Pick this for unsupported models with missing
  triangles (holes), flipped faces, or slicer errors like "not watertight" or
  "non-manifold". It patches holes cleanly without moving existing vertices, and
  automatically runs the exact union if self-intersections remain.
- **Fix Pre-Supported STL**: Pick this when supports and a raft are already
  fused into the STL, or when multiple kitbashed parts overlap. It merges
  everything into one solid outer surface and deletes trapped internal walls
  while preserving intended hollow cavities inside the model.

### When to open `Advanced`

Click **> Advanced** under the two cards if you need either optional setting:

- **Fill sealed hollow spaces inside the model:** Leave this unchecked for
  hollowed resin prints with intentional interior voids. Tick it if your model
  has unwanted trapped resin pockets sealed completely inside the solid that
  cannot drain.
- **Processor threads:** Controls how many CPU threads Atlas Repair uses. The
  default uses your available cores for fastest repair; lower it if you want to
  keep other apps responsive while repairing a multi-million-triangle file.

Click **Repair** to start (or **Choose a different file** to switch models).

## Step 5: Watch Progress and Read the Scorecard

While working, Atlas Repair displays **Repairing...**, a progress bar, the
active stage, and the elapsed time:

![Atlas Repair running progress screen](images/screen_3_running.png)

Depending on the mode, the stages shown are: `Reading the file`,
`Checking the mesh`, `Closing holes and fixing orientation`,
`Resolving intersections`, `Classifying regions`, `Building the outer surface`,
`Checking the result`, `Separating touching parts`, `Measuring the change`, and
`Saving`. Small models finish in under a second; large pre-supported miniatures
with 1 to 2 million triangles can take under a minute on a multi-core desktop or
a few minutes on a laptop.

When finished, Atlas Repair displays a status banner and an exact **Before /
After** scorecard:

| Broken model result (`Fix Broken Model`) | Pre-supported result (`Fix Pre-Supported STL`) |
| --- | --- |
| ![Result scorecard for broken model](images/screen_4_result_broken.png) | ![Result scorecard for pre-supported model](images/screen_4_result_supported.png) |

### Understanding the status banner

- **Green — `Repaired. The model is watertight and ready to slice.`** Every
  checked defect is zero on the saved coordinates.
- **Green — `No problems found. This file is already watertight.`** Your input
  file already passed every exact check; no repair was needed.
- **Amber — `Improved, but some problems remain. See the table below.`** Atlas
  Repair fixed what it could across up to eight union passes and kept the best
  result, but at least one defect row still shows a red cross. Inspect the
  remaining counts before deciding whether to slice the saved file or repair the
  source sculpt in Blender/ZBrush.

### Understanding every row of the scorecard

![Cross-section illustration of holes, flipped faces, overlapping pre-supported shells, and self-intersections](images/before_after_defects.png)

| Scorecard row | What it means | Target after repair |
| --- | --- | --- |
| **Holes** (`N open edges`) | Boundary edges that belong to only one triangle, leaving gaps in the surface. | `0 open edges` (green tick) |
| **Non-manifold edges** | Edges shared by three or more triangles (such as stray fins or pinched joins) or broken edge connectivity. | `0` (green tick) |
| **Self-intersections** (`N faces`) | Triangles that cross through other triangles, such as support tips piercing a miniature or overlapping kitbash shells. | `0 faces` (green tick) |
| **Watertight solid** (`Yes` / `No`) | Whether every shell is closed, consistently outward-facing, manifold, and free of self-intersections. | `Yes` (green tick) |
| **Max shape change** (`mm`, After only) | Maximum distance the existing surface moved during repair. `0.0000 mm` means existing vertices did not move at all; pinched self-contacts move by at most `0.0005 mm`. | `0.0000 mm` (or `<= 0.0005 mm`) |

Under the table, Atlas Repair also lists triangle and shell counts before and
after, elapsed time, how many holes were closed (with the largest diameter), and
any note about removed zero-thickness surfaces or kept hollow spaces.

## Step 6: Save and Open in Your Slicer

Click **Save Repaired File**. Atlas Repair writes the repaired binary STL next
to your original file as `NAME_repaired.stl` (if that name already exists, it
appends a number so nothing is ever overwritten):

![Atlas Repair saved screen with Show in folder button](images/screen_5_saved.png)

Click **Show in folder** to highlight the new `_repaired.stl` file in Windows
Explorer, macOS Finder, or your Linux file manager, then drag it straight into:

- **Lychee Slicer**
- **Chitubox**
- **PrusaSlicer**
- **Bambu Studio**
- **OrcaSlicer**

Click **Repair another file** to return to the drop screen.

## Troubleshooting and FAQ

### Why did a paper-thin cape, cloak, or banner disappear

A single-sided surface with zero thickness encloses zero physical volume and
cannot be printed on any FDM or resin printer. Neither repair mode can invent
wall thickness for a zero-thickness sheet: during union, it collapses to an
empty volume and is removed. When that happens, the notes below the scorecard
tell you explicitly and report how far the omitted surface was from the saved
model. Give thin cloth or banners real thickness (typically at least `0.6–1.0 mm`
for resin or `0.8–1.2 mm` for FDM) in Blender or your sculpting app before
exporting.

### My model has 2 million+ triangles and takes a while or uses a lot of RAM

Atlas Repair holds the full mesh and exact arithmetic structures in memory. As a
reference point, a 1.7-million-triangle pre-supported resin miniature with 1,284
overlapping shells used 1.8 GB peak RAM and finished in 48 seconds on an 80-core
server. On a 6- to 8-core desktop or laptop, expect several minutes on very
dense pre-supported files. Close memory-heavy apps if you are repairing files
above 3 million triangles on a 16 GB machine, or lower **Processor threads**
under **Advanced**.

### Another tool or slicer still flags a few "self-intersections" after Atlas Repair showed 0

Atlas Repair counts self-intersections using exact geometric predicates on the
exact 32-bit float coordinates stored in the output STL. Some slicers and mesh
inspectors test intersections with approximate floating-point tolerances and can
flag closely spaced, non-crossing triangles as false positives. If Atlas Repair
reports `0 faces` and `Watertight solid: Yes`, slice the file and step through
the layer preview around the flagged area to confirm clean contours.

### Why is there no 3D preview inside Atlas Repair

Atlas Repair currently focuses on fast, exact repair with a text scorecard and a
tiny standalone executable (~2.8 MB on Windows). Always preview the saved
`_repaired.stl` in your slicer before sending it to your printer.

### Batch repairing a folder from the command line

If you downloaded the ZIP or tarball that includes the `atlas-repair` CLI tool,
you can repair an entire folder of STLs automatically.

**Windows (PowerShell):**

```powershell
Get-ChildItem -Filter *.stl | ForEach-Object {
    .\atlas-repair.exe $_.FullName --mode union
}
```

**macOS / Linux (bash):**

```bash
for f in *.stl; do
    ./atlas-repair "$f" --mode union
done
```

Use `--mode auto` instead of `--mode union` for standard unsupported models. Add
`--report "${f%.stl}_report.json"` to save a machine-readable JSON audit for
every file. Exit code `0` means watertight and clean; exit code `2` means the
best repaired mesh was written but some defects remain.
