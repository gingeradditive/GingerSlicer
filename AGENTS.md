# GingerSlicer — guidelines for coding agents

GingerSlicer is Ginger Additive's pellet-focused fork of OrcaSlicer (Bambu Studio lineage): C++17,
wxWidgets GUI, CMake. The repository `gingeradditive/GingerSlicer` is **public**.

## Hard rules
- **Nothing private in the repo, commits or PR text**: no IP addresses or hostnames, no local paths
  (user home folders, mapped drive letters, shared-drive links), no emails, credentials, customer
  names or customer geometry, no people's names. Cite a research study by its folder name only.
- **No automated tests.** Do not re-add `tests/`, Catch2, `ctest` or any test scaffolding. Verify with a
  build and headless slicing (below) or manual GUI checks.
- **Research tools stay outside the repo**: simulators, analysis scripts, prototypes, generated G-code.
- **Do not change the Ginger profiles** unless the task is a profile change (see Profiles).
- **Never commit, push, open a PR or post on GitHub** without the user reviewing it first.

## Changing code
- Change only the code that needs it. In upstream (Orca) files keep the diff minimal: no reformatting,
  no stray blank lines or whitespace, no unrelated edits.
- Ginger behaviour is gated by options and off by default. With the options off, the output must not
  change.
- Old `.3mf` projects and profiles must keep loading. Never change what an existing setting means: add
  a new key and convert old values in `PrintConfigDef::handle_legacy` / `handle_legacy_composite`.
- Every change must build on Windows, macOS and Linux (CI builds all three).
- User-visible strings are marked for translation (`_L(...)`, `L(...)`); catalogs are regenerated with
  `scripts/run_gettext.sh` / `.bat`.
- Debug output: every stderr print or dump sits behind a `GINGER_*` environment variable. Document each
  new variable in `docs/ginger/DFM.md` §7 (Debug tooling index) in the same change; delete a variable
  together with its code when it is no longer used.
- No `TODO` / `FIXME` left in committed code: do it, or open an issue.
- Comments explain the technical reason as the code stands. No chronicle (dates, who asked, what
  happened yesterday): that belongs in the commit message. English preferred; existing Italian
  comments in Ginger code are fine.
- `docs/ginger/` describes the current design. When a change makes a doc wrong, fix the doc in the same
  change.
- Style: C++17, `PascalCase` classes, `snake_case` functions and variables, `#pragma once`, RAII and
  smart pointers, TBB for parallel work (watch shared state). `.clang-format` applies to new files; in
  existing files match the surrounding code.
- Adding a parameter: `PrintConfig.hpp` (declaration) → `PrintConfig.cpp` (def: label, tooltip, range,
  mode) → `Preset.cpp` (`s_*_options`) → `Tab.cpp` (`append_single_option_line`) →
  `ConfigManipulation.cpp` (toggles) → optional profile defaults.
- An option that must not invalidate the sliced G-code (e.g. `print_host`) must be excluded from BOTH
  invalidation paths: `Print::invalidate_state_by_config_options` (Print.cpp) and the
  `full_config_diff` → `psGCodeExport` check (PrintApply.cpp).

## Profiles
- Any change under `resources/profiles/Ginger Additive/` requires bumping `version` in **all 41
  versioned JSON files** to the same value (`scripts/check_profile_version_bump.py`, CI
  `check_profiles.yml`). The `_common` machine files carry no version.
- In the PR description, list real value changes separately from the version bump.

## Commits and pull requests
- Build before committing. Commit messages in English, imperative, saying what changes. No "WIP".
- One topic per PR. Split unrelated changes and large features into separate PRs.
- Title: a short English sentence of what the PR changes (e.g. `fix: keep project settings when opening
  a .3mf`), never the branch name.
- Description: start from `.github/pull_request_template.md` (`gh pr create --body` replaces it) and
  write it from the actual diff:
  - what changes and why, covering every group of files touched (profile bumps included);
  - how it was verified (build, headless slice of which project/plate, printer test);
  - what could not be tested.
  Short, true, in English. Never paste raw assistant output (editor links, local paths, unfilled
  placeholders such as an issue number left as a template).
- PRs are squash-merged by the maintainer. After review comments, add commits; do not force-push.

## Build and verify
- Windows: `cmake --build build --target GingerSlicer --config Release --parallel <N>` builds
  `build/src/Release/GingerSlicer.dll`; `--target libslic3r` is a quick check for `src/libslic3r/`
  changes. Close Ginger-Slicer first (else `LNK1104`). When piping the build into `tail`, the exit
  code is tail's: check the output for `LNK`/`error` lines.
- Windows needs CMake 3.13–3.31 (4.x stops at configure). Full setup: `build_release_vs2022.bat`.
- macOS / Linux: `build_release_macos.sh`, `build_linux.sh -h` (dependencies in `deps/build/`).
- Headless slicing with the console exe, which waits and returns the exit code (the project 3MF must
  embed its settings; the log goes to stdout):
  ```
  build/src/Release/Ginger-Slicer-console.exe --slice <plate|0> --outputdir <dir> project.3mf
  build/src/Release/Ginger-Slicer-console.exe --slice 2 --sweep "screw_law_restart_scale:1:1.8" --outputdir out project.3mf
  ```
  Output: `<dir>/plate_N.gcode`. Ginger pellet profiles use `filament_diameter = 1.12838` (1 mm²), so
  ΔE in mm equals extruded volume in mm³.

## Module map
- App startup: `src/GingerSlicer.cpp`.
- Settings: `src/libslic3r/PrintConfig.{hpp,cpp}` (all options), `Preset.cpp`, `PresetBundle.cpp`.
  Options are macro-generated: find them by grepping the literal name (clangd cannot).
- Settings UI: `src/slic3r/GUI/Tab.cpp`, `ConfigManipulation.cpp` (`toggle_print_fff_options`).
- Pipeline: `Print.cpp` → `PrintObject.cpp` → `LayerRegion.cpp` → `PerimeterGenerator.cpp` →
  `GCode.cpp` → post-processing in `GCode/` (CoolingBuffer, PressureEqualizer, PelletScrewLaw).
- Pellet screw law: `GCode/PelletScrewLaw.{hpp,cpp}` (post-processing after the CoolingBuffer).
- Continuous path / infill: `Fill/FillBase.cpp` (`connect_infill`, `multiline_fill`),
  `GCode::extrude_infill_routed`, `WallFusion.cpp`, `WallRibs.cpp`, `VariableWidth.cpp`.
- Volume-based cooling: `GCode/CoolingBuffer.cpp`.
- Profiles and OTA: `resources/profiles/Ginger Additive/`, `scripts/pack_profiles.sh`,
  `src/slic3r/Utils/PresetUpdater.cpp`.
- Never read the huge files end to end (`GCode.cpp`, `Tab.cpp`, `Plater.cpp`): search, then read the
  part you need. `Fill/Lightning/Generator.cpp` has two near-identical constructors: anchor edits on a
  unique line.
- Domain docs: `docs/ginger/GLOSSARY.md` (terms, options), `docs/ginger/DFM.md` (design rules, debug
  variables).
