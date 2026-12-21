@AGENTS.md

# Claude Code notes for GingerSlicer

## Read before touching these areas
- `docs/ginger/GLOSSARY.md` before pellet screw law, multiline infill, volume-based cooling,
  profiles/OTA or the calibration sweep.
- `docs/ginger/DFM.md` before `connect_infill`, `route_infill`, `seam_position = minimum_travels`,
  `connect_infill_single_path`, `single_path_splice_loops` or the wall ribs planner.
- Update the matching doc in the same change when those areas change.

## Pellet specifics
- Pellet screw law (replaced the pellet ERS): `GCode/PelletScrewLaw.cpp`, tags `;_ERS_LAW`,
  `;_ERS_RAMPUP`, `;_ERS_RAMPDOWN`, `;_ERS_EXIT`. Enabled per filament (`screw_law_*`) or with
  `GINGER_SCREW_LAW=<json>` for research.
- PressureEqualizer is Orca's, except re-emitted feedrates are quantized to 0.1 mm/s (not 1 mm/s):
  pellet beads are several mm², so 1 mm/s is a mm³/s-scale flow error. Also the last extruding line
  of a segment is smoothed (Orca's loop stops one line short).
- Calibration: only "Parameter tuning (per-layer sweep)" (`CalibMode::Calib_Param_Sweep`,
  `Param_Sweep_Dlg`). The stock filament calibrations are removed; do not bring them back. Load
  objects BEFORE setting a sweep (`load_files` resets the calib mode).

## Working with the user
- The user commits and opens PRs. Prepare the change, show the diff summary, wait for the go.
- Before any commit or PR, check the diff against the hard rules in AGENTS.md (private data, debug
  output behind `GINGER_*`, no stray edits in upstream files, docs updated).
