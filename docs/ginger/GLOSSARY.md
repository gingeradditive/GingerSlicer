# Ginger Pellet — Domain Glossary

Concise reference for terminology used across pellet-specific code paths in
GingerSlicer. Each entry points to the primary source file when applicable.

> Scope: pellet extrusion, Ginger profiles, custom slicer behavior. Generic
> FDM terms (perimeter, infill, bridge…) are not redefined here.

---

## Extrusion & material flow

- **Pellet extruder** — Screw-based extruder fed by plastic pellets/regrind
  instead of filament. Slower volumetric response, larger nozzles
  (1.0–8.0 mm), no native retraction in the FDM sense.
  Toggle: `pellet_modded_printer` in `PrintConfig.hpp`.

- **Volumetric extrusion rate** — Flow expressed as mm³/s (filament: also
  derivable from `feedrate × cross_section`). On pellet machines this is the
  fundamental quantity, not feedrate, because the screw responds to volume
  demand. See `m_max_volumetric_extrusion_rate` in `PressureEqualizer.cpp`.

- **Extruder rotation volume** (`extruder_rotation_volume`) — mm³ extruded
  per full revolution of the screw. Pellet equivalent of "E-steps per mm" for
  filament printers. Per-extruder array.

- **Mixing stepper rotation volume** (`mixing_stepper_rotation_volume`) —
  Analogous quantity for an auxiliary mixing stepper, when present in
  active-feeding setups.

- **Active pellet feeding** (`use_active_pellet_feeding`) — Setups where an
  upstream feeder motor pre-charges the screw. Affects start-of-print purge
  and recovery after pauses. See `active_feeder_motor_name`.

- **Virtual retract** — Pellet printers cannot retract filament mechanically.
  "Retraction" is emulated via screw decompression (brief reverse rotation)
  and/or by reducing target volumetric flow before travels. Superseded by
  the pellet screw law (coast + pause + exit, see below).

---

## Extrusion Rate Smoothing (ERS)

- **ERS — Extrusion Rate Smoothing** — Orca's post-processing pass
  (`PressureEqualizer`) that clamps `dV/dt` so volumetric flow changes do not
  exceed `max_volumetric_extrusion_rate_slope`, within continuous extrusion.
  File: `src/libslic3r/GCode/PressureEqualizer.cpp`. With the pellet screw law
  on, Orca's slope is forced to 0 and the pass runs only with the law's **Flow
  change slope** (see Pellet screw law), inside the law's runs.

- **Slope** (`max_volumetric_extrusion_rate_slope`) — Maximum allowed
  change in mm³/(s·s) during transitions between adjacent extrusion paths.
  Lower slope = smoother ramps, slower transitions.

- **Slope segment length**
  (`max_volumetric_extrusion_rate_slope_segment_length`) — Maximum geometric
  length over which a ramp is allowed to be distributed before the slicer
  forces shorter sub-segments.

- **Feedrate quantization** — `push_line_to_output` rounds every re-emitted
  feedrate to **0.1 mm/s** (was 1 mm/s upstream). With pellet bead
  cross-sections (~3.8 mm² at 3.2×1.3) 1 mm/s of speed is ~1.9 mm³/s of
  flow — enough to overshoot `filament_max_volumetric_speed`. Historical bug:
  walls printed at alternating 150/151.89 mm³/s because 39.5 mm/s was rounded
  up to 40.

- **Active-role mask** (2026-09-08) — `adjust_volumetric_rate` walks only the
  extrusion roles with a rate already seen (64-bit mask) instead of all 42:
  same visiting order, byte-identical G-code, export 11.6 → 4.9 s on a 2.7 M-line
  plate.

- **Pellet ERS (removed 2026-10-20)** — The pellet extension of the
  PressureEqualizer (`pellet_ers_mode`, `pellet_ers_travel_threshold_mm`,
  `pellet_ers_deceleration_slope`, `pellet_ers_min_rate`,
  `pellet_ers_rampup_flow` / `pellet_ers_rampdown_flow`,
  `pellet_ers_pressure_tau`: ramps across gaps, τ reservoir charge, `RampLaw`,
  `;POLYLINE_START/END` markers from `GCode::_extrude`) was replaced by the
  pellet screw law, which models the screw with two stores measured on the
  machine instead of a first-order τ. The PressureEqualizer went back to
  Orca's (commit 5e4519bb4) plus the quantization and the role mask above.
  Old 3MF/presets carrying the keys load fine (ignored in `handle_legacy`).
  Theory of the old ramps: `docs/ginger/EXTRUSION_DYNAMICS.md` (historical).

---

## Pellet screw law

- **Pellet screw law** — G-code post-processing stage
  (`src/libslic3r/GCode/PelletScrewLaw.cpp/.hpp`), run after the
  CoolingBuffer, that rewrites every extrusion **run** (consecutive extrusions
  between two **stops**) with a physical restart and end designed on a model of
  the screw (fast store V = nozzle pressure, slow store V2 = barrel; deficits
  G1 / D2 at the restart). Enabled per filament: **Filament › Screw law**
  (`screw_law_enable`); `GINGER_SCREW_LAW=<json>` overrides the
  characterization for research/debug. Research, tests and the Python
  reference are outside the repository (study `ginger-screw-dynamics`).

- **Run / stop** — A run is a sequence of extrusion moves; a **stop** is an XY
  travel ≥ `stop_travel_mm` (10 mm), a Z move without extrusion, a G4 or a
  retraction. Comments (`;TYPE:`, `;WIDTH:`), F changes, fan lines and shorter
  gaps stay inside the run, so Arachne / feature changes never split a run.
  With `machine.stop_travel_counts_z: true` in the law JSON (optional, default
  false) a Z move is not a stop by itself: its |ΔZ| is added to the travel and
  the gap is a stop only from `stop_travel_mm` on, so a layer change with a
  stacked seam stays inside the run. `GCode::needs_retraction` adds the layer
  change Z (`m_last_height`) to the first travel of the layer in the same way.
  The layers reach the law as separate chunks and the layer change is at the
  start of the next one, so `PelletScrewLaw::process_layer` holds each layer
  from its first extrusion on and processes it with the next layer up to that
  layer's first extrusion: `find_runs` sees the whole gap and leaves the run
  open across the boundary (as in a spiral vase) when it has no stop. The
  pipelines add one NOP layer at the end (as for the PressureEqualizer) to
  release the last layer held.

- **Restart** — Anchor (extrude-only injection, capped by
  `anchor_cap_A`·A and the Klipper extrude-only limit), creep, step-down,
  acceleration pieces with their own ACCEL, slow tail (cut at the first input
  move with a different speed). Laid along the original path, split at its
  vertices; the run's middle stays verbatim.

- **End** — Taper then **coast** (head moving with E 0 while the nozzle still
  delivers), knob `k_e` (`ke_wall` on layers ≥ 2), then a 0.3 s pause
  (`;_ERS_PAUSE`) and the **stop exit**: lift `exit_hop_mm` and move
  `exit_mm` forward along the last bead direction (`;_ERS_EXIT`), so the strand
  that does not cut pulls the bead lengthwise (2026-10-18: without it the
  slicer travel carried beads away).

- **Characterization** (`screw_law_parameters`, JSON: `machine`, `model`,
  `coef`, `knobs`, `stop`, `short_runs`) — measured per nozzle × material;
  default = 3 mm nozzle, dry PETG (`law_general` 2026-10-18: κ 0.65, k_e 0.76,
  ke_wall 0.93 − 0.08·ln(Q/200)).

- **Restart / Coasting scales** (`screw_law_restart_scale`,
  `screw_law_coast_scale`, ×, default 1) — material-state correction applied
  after the knob clamp: κ × restart, k_e and ke_wall × coasting. Slightly moist
  PETG measured ~1.5 / ~1.2 (stampa C, 2026-10-19). Sweepable.

- **Anchor** (`screw_law_anchor`, mm³ delivered, default 0 = the
  characterization's formula) — the standing injection at every restart (head
  still, screw at `q_max`, `;_ERS_RAMPUP anchor`) that brings the nozzle back to
  pressure before the bead starts. Set, it replaces the formula and its
  `anchor_cap_A` cap; it stays within the restart volume f·G1 (it is taken from
  it, never added) and the extrude-only limit. The formula (fitted on the 3 mm
  nozzle, ∝ A·(100/v)^x_e) gives < 2 mm³ on the 1.5 mm nozzle at 160–200 mm/s
  (< 0.5 mm³ is not laid at all): the first ~3 mm after every restart stayed
  empty and the delayed injection made the bead fat ~1 cm later (seamT8n,
  2026-11-10); ~30 mm³ ≈ 0.06 s at `q_max`. Sweepable (`;_ERS_SWEEP
  screw_law_anchor=v`); the law stats count the anchors by formula/knob/cap_A/fG1/eonly.

- **Short runs minimum speed** (`screw_law_short_run_min_speed`, mm/s, default
  0 = off) — Short-run policy B keeps the slicer speed and cuts the plan: a run
  shorter than restart + END gets the fast restart and only the start of the
  END (`fast_end_trunc`), or a cut restart and no END (`fast_trunc`). Restart
  and END last about a fixed time, so their length scales with the speed: with
  this set, a run that is not full at the slicer speeds gets a speed cap: the
  highest whole mm/s whose plan is full (same deficits, restart and END design
  as the emission), never below the minimum; at the minimum the plan is cut as
  before. The cap only lowers: the moves faster than the cap are rewritten at it
  (`;_ERS_SLOW`), the ones the slicer already prints slower (bridges, overhangs,
  layer-time slowdown) keep their speed, so no move goes below the minimum
  unless the slicer asked for less (`PelletScrewLaw::short_run_cap`, EMIT
  only). The stats count the runs slowed and those at the minimum.

- **Flow change slope** (`screw_law_flow_slope`, Filament › Screw law, mm³/s²,
  default 0 = off) — The law redesigns the restart and the end of a run; the
  speed changes inside it (overhang slowdown, a change of feature) reach the
  screw as steps, and the nozzle answers with `tau_f` (~0.18 s): a step down
  leaves a fat bead at the start of the slower stretch (where an overhang
  starts), a step up a thin one. With this set, `GCode` creates the
  PressureEqualizer with this slope (`PressureEqualizer::set_screw_law`;
  Orca's `max_volumetric_extrusion_rate_slope` stays forced to 0, so old
  profiles carrying it keep their output), `max_volumetric_extrusion_rate_slope_segment_length`
  and `extrusion_rate_smoothing_external_perimeter_only`: the slowdown comes
  before the slower stretch, the speed-up after it, at a constant dQ/dt. Its
  continuous segments end at the law's stops instead of Orca's 3 mm travel
  (`advance_segment_beyond_small_gap`: `stop_travel_mm` of travel, the Z length
  added with `stop_travel_counts_z`, otherwise any Z move, a retraction, a
  G4; set from the law's parameters where the law is created), so no ramp
  crosses a stop. The pass runs before the CoolingBuffer and the law, so the
  law sees the ramps as input speeds: the restart is designed as before on the
  first mm, which changes only when a slowed stretch is closer to the run start
  than the ramp (the run then starts at the ramp's speed); the restart tail is
  cut at the first ramp step (`tail speed cuts`), and the model integrates the
  emitted moves, ramps included. No lead for the screw lag: the ramp ends where
  the slower stretch starts. The last extruding line of a segment is smoothed
  too (Orca's loop stopped one line short: after an overhang at 20 mm/s the
  last line kept 119 mm/s); this applies to Orca's ERS as well.

- **END speed** — The END covers the last `L_end` mm of the run (~0.3 s of
  taper and coast). It is designed at the speed of the last mm unless the input
  is slower somewhere in that stretch (an overhang slowdown, an ERS ramp): then
  at the highest speed v whose stretch `L_end(v)` is nowhere slower than v
  (bisection; `END speed cuts` in the law stats). The END is never laid faster
  than the input, and it stays as long, and starts as close to the input
  speed, as that allows: an overhang a few mm before a full-speed last line
  gives a shorter END on the last line, not an END at the overhang speed.

- **What the law takes over** (takeover, 2026-10-30) — With the law on,
  `PelletScrewLaw::takeover()` forces in `Print::apply`, before any diff (so
  objects and regions too), the settings the law replaces: retraction length
  and `retract_restart_extra` 0, `wipe` / `wipe_on_loops` /
  `wipe_before_external_loop` off, lift above/below 0, `z_hop_types` Normal and
  `z_hop` raised to the exit hop, firmware retraction off, scarf seam
  (`seam_slope_type`) none, ironing off, pressure advance enabled at 0 (Orca writes
  `SET_PRESSURE_ADVANCE ADVANCE=0`, lab rule), Orca ERS 0 —
  `filament_*` overrides included. Every change is listed in the G-code header
  (`; screw_law_takeover: key old -> new`); the UI greys the same keys and the
  scarf / wipe-on-loops code also checks the law (object / part overrides).
  `Print::validate` keeps only the structural errors: more than one filament,
  prime tower, arc fitting, absolute E.
  `GCode::needs_retraction` lifts (Normal lift) at every travel ≥
  `stop_travel_mm` (layer change Z included with `stop_travel_counts_z`) and
  `retract()` ignores `retract_lift_enforce`. Print pauses
  / filament changes (`;PAUSE_PRINT`, M600, PAUSE…) are timed as
  `machine.pause_assumed_s` (300 s). Design: the stage still rebuilds runs and
  stops from the G-code text; next step (planned) is the hybrid split — the
  generator declares runs / stops with tags and emits the stop sequence, the
  CoolingBuffer includes the law's stop cost in the layer time, the stage only
  reshapes E / F after the cooling.

- **Law with spiral vase and By object** — The stage works on the CoolingBuffer
  chunks (one per layer) and closes every run at the chunk end. A spiral vase
  goes on from one layer to the next without a stop, so `GCode::process_layers`
  tells the stage which chunks go on in the next one
  (`process_layer(gcode, run_continues)`: a spiral layer that is not the last of
  its object). The last run of such a chunk is left open (`Run::open_end`: no
  END, pause or exit) and the first run of the next chunk continues it
  (`Run::open_start`: no restart); the layers inside are copied as they are. The
  spiral is then one run: restart on the first spiral layer, END on the last one
  (cut to that layer if longer), `chunk_joins` in the law stats. A stop after an
  open run (its END already lost) is an export error. The solid bottom layers keep
  their runs and stops. A Z move below 5 µm (the spiral layer change rewrites Z to
  the height the head is already at) is not a stop. The restart and the END are
  designed on the first mm / the END stretch of the run, i.e. on the spiral flow ramps
  (`spiral_starting_flow_ratio`, `spiral_finishing_flow_ratio`).
  By object: one stage for the whole export (`GCode::m_screw_law_seq`), so the
  screw state carries over from one object to the next. The moves between two
  objects (lift to the highest layer, travel, `printing_by_object_gcode`) go
  through it too: they are the stop between the END of one object and the restart
  of the next. `begin_object()` restarts the layer count (first-layer END knob,
  screw reverse from layer 2).

- **Stop exit stays lifted** (2026-10-30) — After `;_ERS_EXIT hop/forward` the
  head stays at the exit height over the input moves of the gap until the slicer
  moves Z itself (its lift / landing) or the next run starts (then
  `;_ERS_EXIT down` on the restart point). Landing at once let a short flat
  input travel after the run end (Orca `wipe_on_loops`, ~0.2 × nozzle inwards)
  bring the head back across the part at the layer Z (stool slab audit).

- **Strappo stop exit** (2026-11-12, `stop.strappo_deg` > 0; 0 keeps the exit
  above) — PETG hairs are spun, not snapped: lifted at the orifice the hair is
  fed by the cone and never breaks. Instead, after the pause the face is pressed
  `strappo_press_mm` into the bead (`;_ERS_EXIT press`). Then the head wipes
  forward over the start of the same closed loop (`wipe`) and leaves it towards
  the material side with offset y = s·tan θ, following the loop (`strappo`): the
  hair, rooted at the face edge, is choked by the film under the face and
  breaks. Then comes an eased lift (Hann Z velocity, `ease_t_s`, pieces ≤
  `ease_piece_s`) while still following the loop (`lift` / `runout`). Then a
  travel at the hop height to above the next run start, which replaces the
  slicer's gap moves, and the same eased descent straight down onto it (`land`).
  - **Material side:** the loop and its side come from the slicer tag
    `;_ERS_PATH loop=1 side=L|R` (GCode::extrude_loop).
  - **Fallback to the old exit:** open paths, radius < `strappo_min_radius_mm`,
    short loops, other beads under the low face, outside the bed.
  - **Last stop of a layer:** the head stays lifted and the slicer lands.
  - **Per object:** `stop.object_overrides` (by object name) gives several
    variants in one test print.
  - **Study:** ginger-screw-dynamics `studies/2026-11-11_stacco`.
  - **After the separation** (2026-11-14, study `studies/2026-11-14_dopo_stacco`):
    the face stayed < 0.2 mm above the layer for ~200 ms / ~21 mm after the
    separation while the slow store kept oozing, and the drop hooked onto the
    walls. Both options are off by default.
    - `strappo_lift_at_sep` 1 starts the Z ramp at the separation (+
      `strappo_flat_mm`) instead of after the braking. `strappo_lift_t_s` /
      `strappo_lift_vz_mm_s` shape the lift only; the landing keeps `ease_*`.
    - `strappo_reverse_mm3` reverses the screw on the pieces after the
      separation (`;_ERS_EXIT <piece> reverse`). The E per mm ramps by ≤ 0.5 ×
      `machine.icv` / v per junction, so Klipper's extruder corner limit never
      brakes the head (the G2 #2 extruder ICV was raised to 150 for this). The
      volume comes back at the next restart through the reverse compensation.
    - **Result (legs prints, PETG, 1.5 mm nozzle):** neither option helped; the
      reference was best (reversing the screw pushed material out). What removed
      the stringing was **`coef.T_cmax` 6 s** (every END coast was cut at 3 s with
      the head still at ~6 mm/s, so a ~2 mm³ drop stayed) together with
      **`exit_hop_mm` 2** (the drop hangs ~1–1.5 mm and touched the layer's walls
      on the 1 mm travel). Cost: +3 s per stop (legs: ~+1 h on ~3 h).
    - `strappo_lift_vertical` 1 (off by default): after the separation the head
      brakes to rest along the loop at the layer, then one straight `G1 Z` up at
      `machine.z_max_v` (Kalico's own trapezoid), the travel and the eased
      landing; no helix. The vertices up to the old lift start keep the helix
      grid: the room rule sits at its limit right after the separation on
      concentric walls (2.83 vs 2.8 mm), and a grid spread over the longer
      braking rejected almost every stop. `machine.z_max_v` must match the
      printer's `max_z_velocity`.

- **Law segments on curves** (2026-10-31) — Klipper limits the junction speed at
  a path vertex with the centripetal bound `v² ≤ 0.5·d·a·tan(θ/2)` (d = the
  shorter adjoining move), so law boundaries a few 0.1 mm from a curve vertex
  made the head brake to ~20 mm/s at every vertex of closed curved runs, and the
  boost kept the soft ramp `ACCEL` (a2 ≈ 210) after the head was already at v.
  The head then crawled through the first ~20 mm (bead +30–40 %) and the screw
  lagged when it finally reached v (sharp dip ~0.5 at 20–28 mm; stool slab,
  rings of `geomG1`; straight walls never showed it). Now the boost segments
  at v use the print `ACCEL` again, and a boundary between two smooth segments
  (acc at v, tail, coast) within 1 mm / half a chord of a turning vertex is
  moved onto it, E and time re-cut from the nominal cumulatives (`vertex
  snaps=` in the law stats). Creep / down keep their ICV-sized steps (taper:
  snapped too since 2026-11-08, see below).
  Since 2026-11-08 the law **never changes the acceleration**: every law move
  runs at the input `ACCEL` of the move it replaces and the restart ramp (a2) is
  a feedrate profile only (`machine.print_acc` now just caps a2). The lowered
  `ACCEL` (a2 ≈ 210 in the ramp, `print_acc` 500 elsewhere) also lowered the
  vertex bound above: with the 1.5 mm nozzle at ~200 mm/s on a D150 loop the
  ramp ran ~5× its design time (planner_sim `ERS_RAMPUP acc` 0.18). The acc
  ramp is now snapped to vertices like the other smooth segments.
  With the print `ACCEL` the constant-F taper / coast segments made Klipper take
  every speed step (up to ~12 mm/s at the coast start) in a few ms: the head
  knocked at 150–200 mm/s (seamT8a). Each taper / coast segment is now split
  into pieces with a linear speed ramp between its neighbours (steps ≤ 1 mm/s,
  segment time and E/mm unchanged), and the snap distance is only what the
  vertex bound needs, `1.5·2·v²·tan(turn/2)/a` (≤ 1 mm, ≤ half a chord), so the
  fine pieces between the vertices of a curve are kept. Taper and acc are
  snapped too; a boundary passed by a snapped one collapses onto the same
  vertex; the restart block end may move onto a vertex, and so may the cut
  between the input E/mm part and the END (forward: the END drops the stretch;
  backward: the stretch joins the first END segment with the input E/mm). On
  seamT8j (1.5 mm nozzle, 197 mm/s) planner_sim gives acc / taper / coast
  1.00 and no dip below 0.8 of F on layers 2–40; the 3 mm mannequin is
  unchanged (all phases 0.99–1.00, law volume −0.002 %).

- **Law G-code tags** — `;_ERS_LAW restart|end …` (plan inputs),
  `;_ERS_RAMPUP anchor|creep|down|acc|tail`, `;_ERS_RAMPDOWN taper|coast`
  (both with `e0=` bead E; since 2026-11-08 the END `i=` counts the laid pieces
  after the speed-step split and vertex collapse, not the design segments),
  `;_ERS_SPLIT`, `;_ERS_ACC`, `;_ERS_F`,
  `;_ERS_PAUSE`, `;_ERS_REV`, `;_ERS_EXIT`. `GCodeProcessor::process_G1` keeps
  any XY move with `_ERS_RAMP… e0=` as an extrusion (width/flow from `e0`);
  the **Screw flow** preview view (`EViewType::ScrewRate`) colors the bead by
  the flow commanded to the screw.

---

## Calibration (parameter sweep)

- **Parameter sweep** (`CalibMode::Calib_Param_Sweep`) — The only calibration
  exposed in the Ginger UI (menu **Calibration → Parameter tuning (per-layer
  sweep)**). Varies ONE parameter layer by layer (no test model is loaded):
  `value(layer) = start + step × layer`, clamped at `end`, direction inferred
  from start/end. `step <= 0` (the default, empty field in the dialog) means
  **automatic**: the step is derived from the target's layer count
  (`calib_sweep_effective_step`) so the value reaches `end` exactly at the
  last layer — i.e. the value is linear in Z over the whole object, and
  objects of different heights each span the full range. The layer count is
  resolved at G-code time (`PrintObject::layer_count()` per object,
  `m_layer_count` for the global sweep). The dialog's **Apply to** combo targets either
  **All objects** (one global sweep for the whole plate) or a single object,
  so several per-object sweeps (one per object, different parameters/ranges)
  can run in the same print. Dialog: `Param_Sweep_Dlg` in
  `src/slic3r/GUI/calib_dlg.cpp` (Apply = set & stay open, OK = set & close;
  reads the print via `get_partplate_list().get_current_fff_print()`, NOT
  `Plater::fff_print()` which is the legacy unused print); plumbing:
  `Calib_Params` (`sweep_param`, `object_id`; -1 = global) in
  `src/libslic3r/calib.hpp`; storage: `Print::m_calib_params` is a list —
  one global entry OR per-object entries, never mixed
  (`Print::set_calib_params` enforces it, `Calib_None` removes the target's
  entry).

- **Sweepable parameters** — Three application paths (`calib.hpp`):
  - screw-law knobs (`calib_is_law_param`: `screw_law_restart_scale`,
    `screw_law_coast_scale`): GCode emits `;_ERS_SWEEP <key>=<value>` at each
    layer change (global sweep) or `;_ERS_SWEEP obj=<id> <key>=<value>` at each
    object change (per-object; `;_ERS_SWEEP default` restores the filament
    values), and the PelletScrewLaw stage applies the value to the runs that
    follow. Requires the screw law enabled in the filament.
  - retraction group (`calib_is_writer_param`: `retraction_length`,
    `retraction_speed`, `deretraction_speed`, `retract_restart_extra`):
    applied to the G-code writer config — global sweep at each layer change,
    per-object sweeps at each object change (`GCode::apply_per_object_sweep`,
    which also restores profile values on non-swept objects).
  - wipe group (`calib_is_gcode_param`: `wipe_distance`, `wipe_speed`):
    applied to GCode's own config with the same cadence.
  Every swept layer / object gets `; Calib_Param_Sweep: layer: N[, object:
  name], key: value`. Before 2026-10-20 the ERS parameters were swept inside
  the PressureEqualizer (removed with the pellet ERS).

- **CLI sweep** — `--sweep "parameter:start:end"` (automatic step) or
  `--sweep "parameter:start:end:step"` (explicit, step > 0), global or
  per-object with `@Object name` (entries separated by `;`, matched by
  ModelObject name) together with `--slice N`:
  `Ginger-Slicer.exe --slice 2 --sweep "screw_law_restart_scale:1:1.8@Cube" --outputdir out project.3mf`.
  Parsed in `GingerSlicer.cpp` (slice branch) → `Print::set_calib_params`.
  With duplicate object names the first match wins. Fully headless: grep
  `Calib_Param_Sweep` / `;_ERS_SWEEP` in the output.

- **Sweep lifecycle** — `Print::set_calib_params` invalidates `psGCodeExport`
  so the next slice regenerates G-code. Loading new files resets the calib
  mode to `Calib_None` (SoftFever legacy in `Plater::priv::load_files`):
  load objects FIRST, then set the sweep. Sweeps are NOT saved in the 3MF.
  Per-object sweeps reference `ModelObject::id()` (session-scoped ObjectID),
  so they don't survive a project reload either; the dialog's "Active
  sweeps" box shows what is currently set.

---

## Profiles & distribution

- **Vendor profile** — Bundle of system presets shipped with the slicer.
  Ginger's lives in `resources/profiles/Ginger Additive/` plus its index
  `Ginger Additive.json`.

- **System preset vs user preset** — System presets are read-only and bundled;
  user presets live in `<datadir>/user/<id>/{print,filament,machine}/` and
  inherit from system ones via the `inherits` key. See
  `PresetCollection::get_preset_parent` in `Preset.cpp`.

- **Preset bundle version** — The `version` field present in every
  versioned profile JSON. CI (`scripts/check_profile_version_bump.py`)
  requires it to be strictly greater than the version on `origin/main` for
  **every** versioned file under `resources/profiles/Ginger Additive/`. A
  single profile change forces a bump of **all 41 versioned files**
  (the 2 machine `_common.json` files are unversioned by design).

- **OTA bundle** — ZIP packaged by `scripts/pack_profiles.sh` and uploaded
  to the `nightly-builds` GitHub release. Consumed by `PresetUpdater` in
  `src/slic3r/Utils/`.

- **Filament ID** (`filament_id`) — String key used to cross-reference
  filaments across vendor library and user presets. Collisions are silent —
  treat as a globally unique tag.

---

## Slicing pipeline (pellet-relevant subset)

- **PerimeterGenerator** — Generates wall extrusion paths (Classic or
  Arachne). Arachne is preferred on pellet (variable-width walls absorb
  wide nozzles better). File: `src/libslic3r/PerimeterGenerator.cpp`.

- **CoolingBuffer** — Computes per-layer time estimates and applies
  speed/fan slowdowns to meet `min_layer_time`. Owns the **volume-based
  cooling** branch (see dedicated section below). File:
  `src/libslic3r/GCode/CoolingBuffer.cpp`.

- **PressureEqualizer** — Final post-process pass over the G-code line
  buffer. Owns Orca's ERS (with the pellet screw law on, only through the law's
  Flow change slope). File: `src/libslic3r/GCode/PressureEqualizer.cpp`.

- **`PrintObjectSlice.cpp`** — Where 3D mesh becomes per-layer 2D
  `ExPolygon`s. Entry point for any future feature-size pre-check based on
  Minkowski erosion.

- **Host options vs invalidation** — The Ginger sidebar "Connection"
  selector writes `print_host` into the **printer preset** (stock Orca keeps
  it in the separate physical-printer config). `Print::apply` has TWO
  invalidation paths: `print_diff` (routed through
  `invalidate_state_by_config_options`, per-option granularity) and
  `full_config_diff` (`PrintApply.cpp`, ANY changed key invalidates
  `psGCodeExport`). The 9 `print_host`/`printhost_*` keys are excluded from
  both, otherwise changing the printer IP would silently discard the sliced
  G-code and its print statistics — breaking the output filename template
  (`{filament_type[initial_tool]}` → "Non-integer index" error) right before
  an upload.

---

## Single path & wall ribs (Ginger)

Full rationale and implementation map in `docs/ginger/DFM.md`.

- **Continuous path mode** (`continuous_path_mode`, REMOVED 2026-09-27; until 2026-09-08
  `single_path_mode`, before that `connect_infill_polygons`) — The old single switch "walls and
  infill of each island as one continuous walk". It mixed geometry (what is generated) with
  routing (in which order it is printed), so it was split into options that each do one thing:

  | what the mode did | now | GUI |
  |---|---|---|
  | connect the infill into one path | `connect_infill` | Strength › Infill › Connect infill |
  | internal solid printed like the top | `solid_infill_as_top` | Strength › Infill › Internal solid as top surface |
  | infill printed as one tour with suspensions | `route_infill` | Strength › Infill › Route infill as one chain |
  | wall seam/order/walk, island look-ahead, support inside the tour | `seam_position = minimum_travels` | Quality › Seam › Seam position = Minimum travels |
  | rib connectors, seam inside the rib, drop of < 4-bead wall loops | `wall_ribs`, `wall_rib_seam` | Strength › Walls |

  Migration (`handle_legacy_composite`): a file with the mode on loads with the four keys on and
  `seam_position = minimum_travels` (the mode greyed Seam position out and ignored its value, so
  the written value is overwritten), then the key is erased. The definition survives only for
  that; it belongs to no config class and is `nocli` — the CLI answers "Invalid option" instead of
  silently ignoring it (its meaning changed over time, so it cannot be translated there).

- **Connect infill** (`connect_infill`, Strength › Infill) — Geometry: the infill of an island
  becomes one path. Sparse only on line-based patterns (`infill_pattern_can_connect()`, one list
  shared by `Fill.cpp` and the GUI, which greys the field out elsewhere; since 2026-09-28 it takes
  `fill_multiline` too: lightning only at 2 lines — at 1 a tree cannot be walked without retracing
  its branches, the connector did it offset, 9-16 % of the sparse printed twice, DFM 7.6); concentric
  top / bottom / internal solid come out as closed fused rings. Also switches on the layer-to-layer hysteresis
  (`prev_cover`), which is why the fill stage then runs layers in sequence.

- **Connect top surface / Connect bottom surface** (`connect_top_surface`, `connect_bottom_surface`,
  Strength › Top/bottom shells, 2026-10-02) — Split out of Connect infill, which until then also drove
  top, bottom and internal solid (while the GUI greyed it out on the sparse pattern alone, so with a
  non-connectable sparse it kept acting on the surfaces with no way to turn it off). Per surface:
  concentric rings kept closed and fused, line patterns enterable from either end, patches under 2.5
  widths dropped, closed paths emitted as loops. The internal solid follows Connect top surface
  (with Internal solid as top surface it is a top anyway). Migration: files with the old
  `single_path_mode` / `continuous_path_mode` get both from it. `connect_infill` alone does not switch them on:
  a user preset stores only what differs from its parent, so there a missing key means "as the parent".
  Connect infill now means the SPARSE only.

- **Even rings only** (`concentric_even_beads`, Strength › Top/bottom shells, 2026-10-09, default off; the only
  GUI knob since 2026-10-23: `concentric_max_bead_width` 170 %, `concentric_min_hairpin_width` 55 %,
  `concentric_band_beads` 6 are fixed - not in the GUI, the preset nor the object menu, kept only as CLI overrides
  for tests and clamped in FillConcentric to [2 × min bead, 300 %], [30 %, 55 %], [2, 20]) — Concentric pattern on a connected surface: Arachne (EvenBeadingStrategy) always lays an EVEN
  number of beads, so the patch is closed rings fused into one path, without the open odd bead in the middle
  (orphans/blobs) nor the narrow split pairs. The leftover goes to a central band of rings within
  [0.85 nozzle, maximum]; narrow strips become a hairpin down to the hairpin width. Replaces the split candidate
  where on. The concentric fill's Arachne parameters are otherwise hard-coded: the process' Arachne settings
  (min bead width, distribution count, transitions) drive only the walls. See DFM "Even rings only".
- **Start surfaces at the wall** (`surface_start_at_wall`, Strength › Top/bottom shells, off by
  default) — Concentric and Archimedean chords on top, bottom and internal solid
  surfaces. Without it these patterns usually start at the centre of the island: Orca's chainer links
  the fill and its gap fill into one greedy chain and starts at whichever chain END is nearer the
  nozzle, and one end is always the centre (measured on a 450 mm saucer bottom: 223 mm wall → centre
  travel, then the smallest rings laid first). With it the fill collection gets a fixed outside-in order
  (`order_surface_outside_in`, FillBase.cpp, after the gap fill so the gap fill takes part):
  - concentric: rings stay closed (loops, entered at the point nearest the nozzle), ordered one ring
    pitch band at a time from the outline inwards, nearest piece first inside a band;
  - spiral: the greedy chain is kept and run from its end nearer the outline. That end is fixed by the
    geometry, so at G-code export, once the wall has ended, the whole surface (spiral and gap fill) is
    turned about the centre of the island's walls until its entry lies on the wall end (`SpiralTurn`,
    GCode.cpp). The seam stays where the seam placer put it. A turned fill is valid only where the area
    is invariant under the turn (disc, ring): sample points of the fill, turned, must each land within
    3/4 of a line width of an original path or wall. Samples within two line widths of the centre are
    not checked: the spiral starts from a hole about one line wide there (filled only by gap fill), and
    the hole turns with the spiral; with gap fill off that hole alone made every disc fail the check
    (450 mm saucer: one sample of ~2000, 4 mm from the centre, at exactly 3/4 width). An island with
    no sample outside the hole is not turned. The walls are in the reference because with gap
    fill off the last spiral turn leaves a crescent up to one line wide against them, and they give the
    centre, which the extent of the spiral alone misses by up to half a line. Where they do not
    (square, L, ...) the seam of the last wall is moved onto the entry instead
    (`spiral_surface_entry`), unless the infill router has already planned the seam; there the seam
    leaves its aligned position on the spiral layers.
  - spiral + Connect top / bottom surface: after the ordering, consecutive pieces (rim crescent of gap
    fill, spiral pieces cut off at the rim, the spiral, the centre gap fill) closer than 1.5 line widths
    are joined by an extruded link with the surface flow, when the link midpoint is inside the island
    grown by half a width (`link_spiral_pieces`, FillBase.cpp). The surface becomes one
    `ExtrusionMultiPath` from the rim to the centre instead of a stop (retraction, lift, restart) per
    piece. It needs Start surfaces at the wall: without the fixed order the pieces have no sequence to
    link, and existing projects with Connect surface on a spiral keep their output. A link is a U-turn
    like those of a connected rectilinear fill, so it adds material where the spiral is cut into short
    pieces (small or narrow tops). There the unlinked pieces under-fill: on a figure with many small tops
    the top surface volume is 78.4 cm³ unlinked, 96.8 cm³ linked, and 131.6 cm³ with monotonic on the
    same surfaces. On the 450 mm saucer the links add 0.02 %.
  - with the infill router (`route_infill`): the surface is one atomic unit that is entered only at its
    first entity and never reversed (`Unit::fixed`, `is_surface_from_wall`, GCode.cpp); the router
    otherwise enters an atomic collection from its nearer end, which for these surfaces is the centre.
    The seam planning's look-ahead to the layer above likewise takes only the first point of such a
    surface as a place where that layer can start.
    The router plans the seam of the last wall onto the entry, so the spiral is not turned.
  The flag is set only on the final pattern (Fill.cpp), so it never splits surface groups it does not
  act on, and never reaches `ipConcentricInternal`. Octagram spiral is not included: clipped by a round
  outline it falls into many petals (about 160 pieces per layer on the saucer) rather than one chain
  from the rim to the centre, the chainer already starts it next to the wall, and a fixed order there
  only adds travel (saucer bottom: 16.7 → 18.5 m). The rim ↔ centre crossing does not disappear: the
  surface now ends at the centre, so the next layer starts one radius away (same saucer: 234 mm at the
  layer change instead of 223 mm before the bottom). Its wall seam, equidistant from the centre, can
  fall anywhere on a round wall, while the next layer's connected rectilinear solid always starts at
  the same point: on that saucer the second layer's travel grows from 1207 to 1641 mm (layer change
  included). What goes is the start at the centre: the wall → surface hop drops to 1-2 mm and the
  smallest rings are laid last.
  In spiral vase mode the last bottom layer therefore ends at the centre, and the spiral post-processor
  drops the travel moves of spiral layers so each layer blends into the one below. On the first spiral
  layer that would turn the centre → wall travel into an extrusion across the bottom (101 mm on a
  200 mm saucer), so `SpiralVase::process_layer` keeps the moves before the first extrusion of that
  layer (retract, lift, travel, deretract) at any distance from the start of the wall, also below the
  spiral XY smoothing distance; later spiral layers still drop their travel.

- **Connect brim / Brim minimum length** (`brim_connect`, `brim_min_length`, Others › Brim, both off
  by default) — The brim is a set of closed rings, one per offset of the brim area (`makeBrimInfill`,
  Brim.cpp), printed as separate loops: one stop, z-hop and restart per ring on the first layer, where
  the lift pulls the bead off the bed. Connect brim fuses the rings of each brim island into one closed
  path with the splice of the concentric top / bottom (`single_path_splice_loops`, links inside the brim
  area grown by half a line). Brim minimum length then drops the paths still shorter than the threshold
  (tiny brim pieces around small features: a stop each, too short to stick). Support brim follows the
  same options.

- **Unfillable solid returns to sparse** (`return_unfillable_solid_to_sparse`, PrintObject.cpp, 2026-10-02/03)
  — The PART of an internal-solid region that its pattern cannot print is given back to the sparse at
  classification time, so the sparse is computed with it and reaches the wall, instead of leaving a hole
  between sparse and wall. Only the narrow fill (`FillConcentricInternal`, on the un-shrunk region) prints
  narrow solid reliably, and it is reached only with `detect_narrow_internal_solid_infill` and an EFFECTIVE
  rectilinear-family pattern (with Internal solid as top surface the effective pattern is the top's): then
  nothing is returned. Otherwise "unprintable" = narrower than the pattern can hold, found with a
  morphological opening per part (also a strip attached to a bigger solid): rectilinear family < 2 spacings
  (lines at a fixed pitch on a region shrunk by half a spacing per side: a strip parallel to the lines may
  hold none, and gap fill only runs when the pattern produced something), other patterns < 1.5 spacings
  (the shrunk core breaks into short pieces that the connected-fill sliver drop discards). Crumbs below
  half a spacing squared stay as they were. Runs twice: before `bridge_over_infill` (so the lightning trees
  grow in the returned areas) and after it (the one-spacing anchoring strip `bridge_over_infill` creates
  under the edge of an internal bridge). The first version (2026-10-02) only returned regions that vanished
  entirely under a half-spacing shrink: the one-bead vertical-shell strip along a sloped wall (2.8-3.1 mm,
  spacing 2.92) survived by a thread and stayed empty. Bar Stool, band 2 mm inside the walls left uncovered
  versus detect-narrow ON: plate 1 detect-narrow OFF +4343 -> +417 mm2, Internal solid as top -> better than
  ON; plate 2 +1729 -> +247 mm2. CAVEAT with lightning: the returned zone is sparse, and lightning prints
  only where a tree is - an island with no tree gets nothing unless "Always ring with infill"
  (`continuous_path_infill_ring_always`) lays the ring; the Bar Stool numbers above are with it on. Under a
  0% sparse modifier the returned zone is (correctly) void. Top and bottom are untouched (visible skin).
  Debug `GINGER_SOLID2SPARSE_DEBUG=1` -> `[SOLID2SPARSE]`.
  2026-10-10 (sedile, "sacche vuote dove c'era il solido"): the returned pieces did not merge with the sparse
  next to them (`union_ex` without tolerance, 1358 of 1392 pieces left as their own sparse island, 77 % within
  0.01 mm of it) and an island narrower than 1.5 spacings is shrunk to nothing by the filler. Now: (1) the merge is
  a 0.02 mm closing, minus the solid kept; (2) a piece touching no sparse is not returned (it stays solid);
  (3) with Internal solid as top the opening is computed on solid ∪ top of the layer (they print together: a strip
  glued to a top is printable). Sedile returned zone left empty 3253 -> 677 mm2·layer (return off: 789), empty
  clusters >= 10 mm2·layer 74 -> 6; Bar Stool wall gap unchanged.

- **Internal solid as top surface** (`solid_infill_as_top`, Strength › Infill) — The internal solid
  inherits the top's pattern, flow and (through the role) speed and acceleration, so a solid patch
  touching the top of the same layer is filled together with it. Code: `Fill.cpp`, the
  `erSolidInfill` promotion (`inherit_from_top`); the GUI disables the internal-solid fields.

- **Route infill as one chain** (`route_infill`, Strength › Infill; router in
  `GCode::extrude_infill_routed`) — Order, not geometry: all infill pieces of an island (sparse,
  internal solid, top, bottom) are stops of one tour, and the sparse loop is
  suspended where it passes next to a patch. Per region (applied right before routing). Without it
  Orca's chaining prints each feature whole. Knee with the rest off: 111 m → 42 m.

- **Minimum travels** (`seam_position = minimum_travels`, Quality › Seam) — The layer is planned
  for travel and the cosmetic seam is given up: each loop opens where the head is, walls are
  walked (closed loops first, nearby rings and spurs absorbed as contacts), the last wall ends
  where the routed infill begins (needs `route_infill` as well), islands are toured looking ahead
  to the next layer's start, each support entity is a stop of the island tour (printed whole between
  two islands, never inside an infill), the SeamPlacer model is not built,
  and the scarf is not used. Per object, as `seam_position` always was — which also removed the old
  scope bug of the mode (a region key read as a layer decision from whatever region printed last).

- **Wall bridge** (`s_sp_infill_walked` / `s_sp_infill_done`, `GCode.cpp`) — Stops of the planned
  infill tour that the WALL walk prints as it passes (it goes by them, the router would jump). The
  two lists live for ONE island: cleared at `extrude_perimeters` entry, `walked` also per region.
  Until 2026-09-27 they were cleared only when a new plan started, so the next island reaching a
  walk without a plan re-printed the previous island's stops — even the layer below's — at the
  current height: 292 m of sparse printed twice on the stool at 3 walls (1.4 kg). Measure with
  `GINGER_SINGLE_PATH_DEBUG=1`: `[SPBRIDGE] N fermate al muro` (plan) vs `walk sospeso ... per il
  riempimento` (print) — prints beyond N are re-prints.

- **Variable-width path** (`ExtrusionPath::widths`, 2026-10-01) — An Arachne bead (wall, concentric
  top/bottom ring, gap fill) is ONE `ExtrusionPath` with a width per segment, like a classic bead,
  instead of N constant-width pieces cut every 0.05 mm of width change. Downstream it is one object:
  one ERS polyline (knee: 81 689 -> 5 793 `;POLYLINE_START`), one router unit that the router can enter
  from its ends, tour as a major and suspend (stool, 6 shells, concentric top: 101 resumes of the same
  bead -> 13, the 88 "far" ones -> 0, travel 15.1 -> 5.4 m). `width`/`mm3_per_mm` stay the NOMINAL values
  (length-weighted), so every scalar reader keeps working; `_extrude` scales E per segment and emits
  `;WIDTH` at each change for the preview; the speed is one per bead, capped on the widest segment.
  A bead whose width never changes stays a classic path (no `widths`): matrix 31/44 rows byte-identical,
  the 13 that differ are the ones where the width really varies (volume within 0.001 % on walls).
  INVARIANT `widths.size() + 1 == polyline.points.size()`: code that edits the polyline must use
  `sub_path`, `clip_end`/`clip_start`, `reverse`, `assign_widths_by_length` (or keep it by hand, as the
  rib and fusion rebuilds do); when broken, `has_variable_width()` is false and the bead prints at its
  nominal width. Simplify is width-aware (runs within 0.05 mm, length-weighted merge); no arc fitting on
  a variable bead. `GINGER_ARACHNE_SPLIT=1` restores the old pieces (byte-identical to the build before).

- **Euler connector** — `connect_infill_single_path()` in
  `src/libslic3r/Fill/FillBase.cpp`: chords (scanlines) + boundary gap arcs
  form a ring graph; an alternating gap *phase* makes every vertex even;
  odd vertices (**defects**) are the open ends of the walk.

- **Exact min-pieces solve** — For single-contour islands (m ≤ 160): a
  selection with 0/2 defects is fully determined by the defect pair + one
  phase bit, so all `2 + 2·C(m,2)` candidates are enumerated exactly.
  Cost: pieces → blocked → defects → mouth; under lightning wall lining
  (final emission) ties break toward max wall coverage — the lining. Runs
  under lining too (the greedy's landing spot was rotation-sensitive and
  flipped identical layers between wall-hug and floating blobs).
  Debug line `[SPEXACT]` (incl. coverage).

- **Physical link rule** — Any artificial connection (bridge over a
  virtual edge, join of near-touching open ends, weld of a residual loop)
  is an extruded bead allowed at ANY length provided it stays inside the
  island and does not retrace an extruded line (parallel < 25° within
  0.8 bead for > 1.5 bead accumulated). Links ≤ 1.5 bead skip the tests.
  Canonical retrace rule ("stesso interasse"): same-layer centerlines
  parallel closer than one width = doubled material; flank contact at
  exactly one width = fusion, legal and often the goal.

- **Wall lining** (`FillParams::sparse_wall_lining`) — Under lightning +
  single path, the wall-hugging boundary stretch the connector keeps when
  it costs no extra trail: the "second wall" bead fused to the perimeter,
  the rail that carries the walk to the wall seam. It is the connector's
  optimum choice, not an unconditional extra loop — layers whose tree is
  empty print no sparse at all (lightning is demand-driven).

- **Wall fusion** (`continuous_path_infill_as_wall`) — The outer wall loop takes
  over the Lightning branches: instead of a branch being anchored against the
  wall (a T junction — the "anchor" that shows through transparent material),
  the loop detours inward around each branch, goes around it and comes back.
  One closed bead per layer, free seam, and the branches inherit everything a
  wall gets (rib planner, seam, wall speed/flow, role-preserving re-emission).
  Construction is a boolean, not a router:
  `loop = ∂( P \ (branches ⊕ spacing/2) )` with `P` the region inside the wall
  centerline — so the bead keeps its usual position and the skin stays closed
  (the two flanks are one spacing apart and one width each, so they cover the
  mouth they opened). Files: `src/libslic3r/WallFusion.{hpp,cpp}`,
  `PrintObject::fuse_lightning_into_walls()`. Runs inside `prepare_infill`
  between `combine_infill()` and `generate_wall_ribs()` — the one window where
  the trees already exist, the fill surfaces are final and the rib planner has
  not run yet. Requires Lightning and `wall_loops = 1`, any `fill_multiline` (since 2026-09-28 NOT
  `connect_infill`: the fusion removes the infill, it does not connect it — and lightning connects
  only at ml 2, which would have locked the fusion out at one line, where it holds)
  (the gorge is one spacing wide: a second concentric loop has nowhere to go);
  outside those conditions it falls back to the normal infill rings.
  Two consequences of editing a *perimeter* from inside `prepare_infill`, both
  paid for once in blood (2026-07-26, stool): the option must invalidate
  **`posPerimeters`**, or switching it off re-runs only the fill and leaves the
  fused loops in place — the tree then prints twice, once as wall and once as
  infill (+5.6% material, 83% of the sparse within 0.3 mm of a wall bead); and
  an island whose whole tree the wall absorbed is recorded in
  `Layer::wall_fused_islands` and loses its sparse surface altogether — no
  [[Wall lining]], no connector walk, nothing: the wall IS the infill. That is
  all 527 layers of the stool at **zero** sparse, for 3868 g against the 4120 g
  of the same part with the fusion off. It takes the boolean running on the
  island's whole ExPolygon (a hole's loop is wall too, and can host a gorge)
  and accepting the ring a wall-less branch punches in the region — otherwise
  the holed base (26 layers) and the lone stubs under a top shell (10 more)
  keep their fill. Price of those rings: they are small, the rib planner does
  not always weld them, and 68 travels come back (layer 7: 22 → 81) — which is
  why nothing is allowed to float: see [[Gorge]].
  Cost: the layer loop is `tbb::parallel_for` (one layer never reads another),
  and the rings are simplified to the print `resolution` clamped to
  `spacing/500` — 1290 ms → 224 ms of fusion, 9.9 s → 7.8 s of slice against
  6.3 s with it off. The clamp is not cosmetic: simplifying all the way to
  0.05 mm buys 21% fewer moves and costs **14 minutes of print**, the gorge tip
  turning from a curve into a corner the motion planner brakes for.
  Debug: `GINGER_FUSION_DEBUG=1` → `[FUSION]`, `complete=` counts them;
  `GINGER_FUSION_PROFILE=1` → `[FUSION-PROF]`, per-stage CPU vs wall clock.
  Beware when diffing two slices: **no slice is reproducible run to run**,
  fusion or not. One cause is fixed — `Lightning::Node::convertToPolylines`
  used to pick which child continues the current polyline with `rand()`, and on
  Windows each thread owns its rand() sequence, so the layer→thread assignment
  decided the draw (±0.4 g, 6.6 k differing lines fusion off, 18 k on). It is
  now a hash of the node's own position: same tree, same decomposition, on any
  thread — and the several `convertToLines` calls per layer (the fusion's carve
  mask, then the fill per sparse surface) finally agree with each other.
  It is **not** enough on its own: the root cause is upstream of all of it, in
  the **slicing step**. `GINGER_DETERMINISM_PROBE=1` hashes what every step of
  the pipeline produces (`[DET]`, two hashes per collection: order-sensitive and
  commutative, because a permutation and a real geometric change need telling
  apart), and it says: `region->slices` already differs at `A after slice`. On
  the small object the commutative hash is stable while the ordered one is not —
  the same polygons in a different order or starting at another vertex — and
  `make_perimeters` turns that permutation into genuinely different walls
  (`per` splits in two at `B after perimeters`). Everything after is clean: the
  fusion, the rib plan and the fills are all reproducible *given* the slices,
  they only carry the variation faithfully. Chasing it further means entering
  `TriangleMeshSlicer` (loop chaining / open-polyline ordering), the most shared
  code in the tree — a much bigger call than anything downstream.
  Ruled out along the way, all measured: `rand()` elsewhere (only a `#ifdef` and
  two unused joint templates left), the G-code pipeline (every filter is
  `serial_in_order`), the single-path connector (it happens with the connector
  off — then `continuous_path_mode = 0`), and the bridge candidate gather (fixed anyway: it
  used a `tbb::concurrent_vector`, whose interleaving order reached an unstable
  presort that ties on the bbox corner and decides which bridge wins the
  anchoring lines — a real coin flip, just not this one). Note
  `GINGER_THREADS=1` cannot be used to check any of this on a part this size:
  it does not finish one slice in 10 minutes. The practical test is N repeated
  parallel slices, ~7.5 s each.

- **Gorge** — The inward detour the fused wall makes around one branch: two
  flanks one spacing apart (flank contact = fusion, never a doubled
  centerline) plus a round cap at the tip. Costs **2 mm of bead per mm of
  branch**, measured. A flank is ordinary wall, not `erOverhangPerimeter`:
  trees stack, so the gorge of layer N lands on the gorge of layer N-1 (99.7%
  of the flank length has material below it within half a bead, the same as
  the outer wall). Its rules: roots are extended out to the wall centerline
  or the gorge never opens; the cleanup opening is applied to the interior
  only, with the collar along the perimeter put back (run over the whole
  region it eats stretches of wall); two roots closer than two widths would
  merge their mouths into one 2-spacing opening, the exact coverage limit, so
  the shorter one is **demoted** — kept as an inner ring for the rib planner,
  never dropped. Nothing is pruned either (`prune_length = 0`): a fused island
  prints no sparse infill, so a branch the fusion refuses is a branch nobody
  prints, and a dent in the wall beats a missing support. Non-pinching then
  comes from the caller taking every curve the boolean returns.
  Last rule, and the one that pays for the demotion above: **nothing may
  float**. A tube the boolean leaves unattached to any wall returns as a closed
  ring in mid-island, too small for the rib planner to weld, so it prints alone
  between two travels (stool layer 7: 45 dots, 81 travels against 22). A tip
  stopping just outside `root_reach` does it — the tree ends where the fill
  boundary is, not where the wall is, median 8 mm short — and so does a demoted
  root. Both get linked, to the nearest wall-anchored branch when that is nearer
  than the wall itself, to the wall otherwise. Components are found by mutual
  tube proximity tested in **both** directions: a child ends *on* its parent
  and the parent has no vertex there, so a one-way test sets whole sub-trees
  adrift. Result on the whole stool: 4103 → 4016 travels, below the 4035 of a
  slice with no fusion at all. The gorge tip's tessellation is capped at
  `spacing/500` — see [[Wall fusion]] for why coarser costs print time.

- **Always ring** (`continuous_path_infill_ring_always`) — Closes the sparse
  infill ring on every layer with a sparse area instead of leaving the choice
  to the connector (which keeps it only where it costs no extra trail).
  Answers the banding the demand-driven tree causes on low-demand layers. The
  ring stays infill; ignored under wall fusion, where the ring IS the wall.

- **Weld / splice** — `single_path_splice_loops()`: staggered double-link
  merge of loops into the walk (ladder, never crossing); with the `island`
  parameter it enforces the physical link rule. Since 2026-08-26 a link
  longer than 3 stagger is never a straight chord: it is routed as two
  rails on the cordolo (island contour out, `offset(−stagger)` back —
  fused flanks, the rib-link pattern), no-retrace validated; no valid
  route, no weld. Since 2026-08-31 the same ceiling also applies to the
  ring-to-ring MERGE, which had none: there it simply drops the candidate
  (no routing). `link_valid` is not a length policy - on Lightning the
  island is the whole empty interior, so a 221 mm chord across the void
  passed it (figure_knee: 7.84 m of bead in mid-air -> 0.15 m).
  `[SPLINK]`, `[SPPIECE]`.

- **Mouth / mouth closure** — When neither alternating gap phase connects
  the Euler graph (a cycle has exactly two perfect matchings), the sparse
  trail cannot close and keeps a fixed pair of far ends: the mouth. Its
  position flips between modes as the section evolves, and each flip is a
  ~250 mm arrival travel (retract+wipe+hop = stringing). The trail can
  therefore be closed into a loop by a mixed rail — island contour where
  bare, inner (−1 stagger) contour ARCS where the boundary already
  carries a bead — making the entry free on every layer.
  **Default OFF since 2026-08-27, opt-IN with `GINGER_SP_CLOSE=1`**
  (lightning protection: on grid the bare arc never occurs because the
  alternation takes every other gap, and on lightning it attempted
  unwanted closures). The "travels 122 → 4 for +473 g" figure was measured
  with it enabled and is NOT what a default build produces — the default
  path is the 4-flip + Z-bridge above (122 → 26). `[SPCLOSEM]`. The
  scarf seam slope is suppressed on the wall hooked to the infill (that
  seam is the junction, not a scar): wall→infill gap 5.05 → 2.50 mm.

- **Deviation** — Boundary-grazing interior stretch of a scanline is
  re-routed one bead off the contour so the arc under it stays legal
  (`[SPDEVIATE]`). Scanline patterns only — under lightning wall lining a
  wall-hugging row is the product, not an accident.

- **Wall rib** (`wall_ribs`, Strength › Walls; until 2026-09-26 `continuous_path_wall_ribs`, before
  that `single_path_wall_ribs` — both load through `handle_legacy`) — Two staggered link segments
  welding two wall loops into one walk (the automated CAD "micro cut").
  Planned per layer by Prim (`loops − 1` ribs) in
  `PrintObject::generate_wall_ribs()` / `src/libslic3r/WallRibs.hpp`.
  EVERY closed loop of the island is a candidate — no role/width/flow
  partition (exact-equality grouping left Arachne's variable-width loops
  each in its own group: zero ribs). Rib scalars and emission link flow
  come from the DOMINANT (longest) source path. Independent of routing since
  2026-09-26 (knee with Minimum travels off: −16.3 m of travel, −123 retractions).
  Owns two rules: wall loops shorter than 4 beads are dropped (`PerimeterGenerator`,
  the planner's `too_short` threshold, so every printed hole wall can host a rib),
  and `wall_rib_seam` (Hide seam in wall rib, default on) puts the merged loop's
  seam inside a rib — competing with the travel-optimal seam under Minimum travels,
  nearest rib anchor otherwise.

- **Rib obstacle field** (`rib_segment_conflicts`, `WallRibs.hpp`) — A
  link/stub axis may not cross a foreign bead anywhere (own curves exempt
  within one stagger of their attach) nor ride one (parallel < 0.9 width
  for > one stagger = the interasse violation, sampled — intersection
  tests are blind to it). Rebuilt live at every splice: growing walk +
  unspliced loops + open thin walls (`extra_obstacles`).

- **Rib column** — A rib re-anchored on the previous layer's attach pair;
  columns are the self-standing vertical structure of ribs. Per-layer
  drift budget: half a bead capped at one layer height (~45° lean).
  Column memory is per island, superseded zone by zone (accepted plans
  claim their zone; corpses elsewhere survive for near-dead re-founding).

- **Free re-founding** — When a column dies, candidates near the dead column
  are preferred ONLY because they may stand on yesterday's rib corridor
  (self-support). A candidate standing on REAL material (solid/wall beads)
  is position-free: the shortest wins outright, so a whole feature dying at
  once (engraved text) cannot capture the new rib into a long chord.

- **Foundation buttress** — Lightning-style stub chain grown downward
  through the walls under a rib that starts over void; each stub 0.5 bead
  shorter per layer, ends on real material or the bed. Sparse infill is
  never treated as support.

- **Rib corridor** — The rib footprint carved out of the layer's fill
  surfaces so nothing else extrudes across the rib beads.

- **`[RIBSTAT]`** (`GINGER_RIBS_DEBUG=1`) — Per-layer census of the rib
  planner (loops, spliced, anchor_reused, founded, drop reasons).

---

## Multiline infill (Clipper2)

Aligned to OrcaSlicer PR **#11435** (Clipper2 multiline), **#11765**
(short-connection skip) and **#10967** (density adjustment + crash fix).

- **Multiline infill** (`fill_multiline`, max `10`) — Prints each infill
  line as N parallel passes instead of one. On pellet (1.0–8.0 mm nozzles)
  a single bead is often too wide → over-extrusion/blobbing; splitting into
  N lines distributes flow and improves adhesion. `1` = disabled.
  Definition: `src/libslic3r/PrintConfig.cpp`.

- **`multiline_fill()`** — Core routine in `src/libslic3r/Fill/FillBase.cpp`
  (decl in `FillBase.hpp`). Offsets each base polyline by
  `Clipper2Lib::ClipperOffset(JoinType::Round, EndType::Round)` to produce
  the N parallel lines. **Output is closed rings** — every caller MUST run
  `intersection_pl(...)` against the surface before
  `chain_or_connect_infill`, otherwise the unclipped rings crash the
  boundary-graph builder (`create_boundary_infill_graph`).
  **Ginger exception (2026-08-29)**: under `connect_polygons && multiline > 1`
  BOTH are skipped, and only together. The splice already returns one closed
  ring per island, so the connector is not called at all — which is what makes
  dropping the crop safe (no graph is built from the unclipped rings), and the
  crop must go because the ring's wall-adjacent flank deliberately rides
  outside the contracted surface. Re-enabling the connector there without
  restoring the crop crashes the graph builder; see DFM §2.4b.
  **Doubled beads at ml ≥ 2 come from the widening, not from the splice**
  (2026-10-30, stage dumps on 40 layers): two centerline stretches closer
  than `ml` beads overlap once widened. Hence, in the intermediate pass
  (`FillParams::multiline_intermediate`), the boundary-grazing deviation
  shifts by `ml` beads and stays inside the inset region (DFM §2.4), and
  pocket holes under 1.5 beads are dropped after widening
  (`drop_tiny_widening_holes`, FillRectilinear.cpp; DFM §2.4b).

- **Clipper2** — Vendored polygon-clipping lib v1.5.2 in
  `deps_src/clipper2/` (mirror of OrcaSlicer, incl. `clipper2_z`). Linked as
  target `Clipper2`. Slic3r↔Clipper2 conversion helpers live in
  `src/libslic3r/Clipper2Utils.{hpp,cpp}`. Distinct from Clipper1
  (`ClipperUtils.hpp`), still used elsewhere.

- **`fill_surface_trapezoidal()`** — Non-crossing pattern in
  `src/libslic3r/Fill/FillRectilinear.cpp` used for **Grid** (`Pattern_type
  0`, 45°) and **Triangles** (`Pattern_type 1`, 90°) when `multiline > 1`.
  Replaces the crossing grid/triangle lines (which would double-extrude at
  every intersection) with offset trapezoids. Selected by the branch in
  `FillGrid::fill_surface` / `FillTriangles::fill_surface`.

- **Density adjustment (`n_multiline`)** — For Adaptive Cubic / Support
  Cubic (`FillAdaptive.cpp`, `adaptive_fill_line_spacing`) and Lightning
  (`Fill/Lightning/Generator.cpp`, `m_supporting_radius`), the base line
  spacing / supporting radius is multiplied by `fill_multiline`. Without
  this, adding N parallel lines without widening the base grid makes the
  infill N× too dense → over-extrusion. Applied **only** to the infill
  `Generator(const PrintObject&...)` ctor, not the BBS support ctor (which
  divides by an explicit `density`).

- **Short-connection skip (#11765)** — In `connect_infill()`
  (`FillBase.cpp`), when `multiline > 1` the connector skips links shorter
  than the line spacing, preventing the N adjacent lines from being stitched
  into a zig-zag blob.

- **`[multiline_fill]` debug logs** — `BOOST_LOG_TRIVIAL(debug/trace)`
  tags inside `multiline_fill()` reporting pattern / multiline count /
  spacing / density / input+output polyline counts. Enable via
  **Preferences → Debug → Log Level** (`debug` or `trace`; non-public
  builds only, `#if !BBL_RELEASE_TO_PUBLIC`). Output:
  `%APPDATA%\GingerSlicer\log\debug_*.log`.

---

## Geometry & quality concepts (Ginger usage)

- **Feature size vs nozzle** — On pellet (≥1 mm nozzles) geometric features
  smaller than ~`nozzle/2` will be silently dropped by the slicer. Future
  geometry-analyzer checks should warn before slicing.

- **What the overhang slowdown measures walls on** (`overhang_measured_on`, Speed › Overhang speed ›
  Overhang measured on; default `outline`, "Layer outline") — Orca measures how far a wall hangs
  over the slice outline (`lslices`) of the layer below, so a wall leaning *into* the part lies over
  the outline's interior and is never slowed, whatever is printed there. With one wall and sparse
  infill that interior is mostly air: Lightning grows no tree where no top surface needs one, so on
  a part whose walls lean inwards the wall stands on the wall below only, at full speed, and sags
  where the same slope leaning outwards (slowed by the same curve) prints fine. `all_lines` measures
  the walls against the beads actually printed on the layer below (walls, solid and sparse infill,
  the Lightning wall lining, rib corridors); `walls_solid` leaves sparse infill out. Same
  `overhang_1_4…4_4` curve, no new speeds; bridges keep the outline. The wall is sampled every half
  width: Orca reads the overhang only at the path points and where the bead crosses a support edge,
  and a straight wall leaning into the part runs inside the bead below, parallel to it, with both
  ends resting on the walls it meets (a slot widening upwards: 160 mm at full speed between two
  corners). Samples that change no speed are dropped again, so the G-code is split only where the
  speed changes. Along each wall a short stretch follows its neighbours
  (`ExtrusionQualityEstimator::follow_short_speed_runs`): a slowed gap under 1.5 widths between
  full-speed stretches is bridged (dense infill crossing under the wall; one unsupported sample
  slows two samples' worth of wall, since a segment takes the lower speed of its ends), unless the
  outline overhangs there; a full-speed patch under 3 widths between slowed stretches (a branch
  meeting the wall below) is slowed, so the screw does not see a flow step per branch. Each
  region (modifier, height range) uses its own value: regions with different values print separate
  walls (`Layer::is_perimeter_compatible`), so a modifier cutting through a part adds walls along the
  cut, as with a different wall speed. The support area is built once per layer and value, when the
  first wall asks for it (`ExtrusionQualityEstimator::wall_support`: the beads of the layer below
  offset by half their width, one union). The
  sparse-surface boundary is not the support edge: it lies on the lining axis, half a spacing inside
  the wall, so `lslices − sparse surfaces` would still call a 45° inward wall supported.

- **Layer-time warping** — On large pellet parts, layers with very long
  per-perimeter time allow material to crystallize/cool between passes,
  producing visible bands. Counter-measure: enforce `min_layer_time` and
  consider Z-hop strategy.

- **Decompression / oozing** — Without retraction, pellet machines ooze
  during travels. Mitigated by: (a) brief screw reverse, (b) higher travel
  speeds, (c) wiping with `coast_at_end_speed`.

- **Adhesion-bridging stringing (cord stringing)** — Distinct from oozing.
  The molten cord inside a >1 mm nozzle stays physically welded to the
  just-printed bead even after full screw decompression: retraction relieves
  pressure but cannot *cut* a several-mm-wide cord. On travel the melt
  separates — and polymer melt is strain-rate dependent, so a *slow* pull
  strings while a *fast* pull snaps. Observed symptom: a ~2 mm vertical
  "spike" (spina) at the path end during the in-place Z-hop, which then bends
  into the travel direction; on stringy materials (PP, PETG) it thins into a
  hair, on fibre-filled materials only the spike remains. Because the Z axis
  is capped low (~8 mm/s), the fast separation must happen in XY. Levers:
  Slope/Spiral lift (separate at XY travel speed instead of a slow vertical
  hop), faster wipe (`role_based_wipe_speed=0` + high `wipe_speed`), and the
  parked "string snap" idea (retrace the bead at travel speed before the hop).
  Not the same failure ERS solves — ERS manages the flow reservoir, not the
  melt-to-bead adhesion.

- **Spiral lift** (`z_hop_types = Spiral Lift`) — Rises Z along a helix over
  the just-printed area instead of a vertical hop, so separation happens at
  XY travel speed (bypassing the ~8 mm/s Z cap) and any severed material lands
  over existing material. Radius `= z_hop / (2π·tan(travel_slope))`, so a
  smaller `travel_slope` widens the circle (1° → ~9 mm, 3° → ~3 mm). Ginger
  emits the helix as **two half arcs with explicit X/Y end points**, not a
  single full circle with the end point omitted: a full circle makes Klipper /
  Marlin compute an angular travel of exactly 0, and a ~1e-14 float residue in
  the radius round-trip then decides — by its sign — between "no arc" and "full
  turn", so ~50 % of lifts silently degenerated into a plain vertical hop
  (`GCodeWriter::_spiral_travel_to_z`). Half arcs sit at angle π, where the
  angle normalization is continuous, so they are robust. Needs `[gcode_arcs]`
  in the Klipper config; `resolution: 0.1–0.2` gives a smoother, faster arc
  than the default.

  Two guards sit in front of the helix, both falling back to a plain vertical
  lift (which never moves in XY, so it is always safe):

  - **Degenerate radius** (`SPIRAL_LIFT_MIN_RADIUS = 0.005 mm`) — below it the
    quantized end points collapse onto the start point and the full-circle
    degeneracy above comes back. `travel_slope = 90°` lands exactly here, which
    is how the documented *"90° results in Normal Lift"* behaviour is
    implemented. This only works because the radius uses `tan(travel_slope)`:
    upstream wrote `atan()` on an angle that `Extruder::travel_slope()` already
    returns in radians, which at 90° gave a 0.16 mm circle instead of a normal
    lift (0.2 % error at the default 3°, −33 % at 45°).
  - **Bed containment** (`GCodeWriter::spiral_lift_fits`) — the circle is
    centred one radius away from the start point, so the nozzle reaches up to
    *two* radii from it: ~6 mm across at 3° with a 1 mm hop. The whole circle
    must stay inside `printable_area` and clear of `bed_exclude_area`
    (`GCode::apply_print_config` hands both to the writer in plate
    coordinates). This is the upstream `todo: check the arc move all in bed
    area`, which only started to matter once the arcs stopped degenerating
    into silent vertical hops.

  **Gotcha: `filament_z_hop_types` wins.** The filament preset carries its own
  copy of the setting and it overrides the printer one, so setting
  `z_hop_types = Spiral Lift` alone changes *nothing* — the G-code footer will
  even report `z_hop_types = Spiral Lift` while the slicer keeps lifting
  vertically, because the footer prints the printer config and the lift reads
  the filament override. Set **both** keys. Same trap for `z_hop` (capped at
  5 mm) and `retract_lift_enforce`.

  **Verification (no automated tests in this fork)** — slice with
  `z_hop_types = Spiral Lift` **and** `filament_z_hop_types = Spiral Lift`,
  then check the G-code: every lift must emit
  `G17` followed by **two** `G3` moves, each carrying explicit `X`/`Y` **and**
  `I`/`J`, and **no** `P` word (Marlin reads `P` as "extra full circles", which
  would turn each half arc into a turn and a half):

  ```
  build/src/Release/Ginger-Slicer.exe --slice 0 --outputdir out project.3mf
  grep -c "^G3 .*X.*Y.*I.*J" out/plate_1.gcode   # must be even, 2 per lift
  grep -n "^G3.* P" out/plate_1.gcode            # must be empty
  ```

  A lift that emits a lone `G1 Z` where a spiral was expected is one of the two
  guards firing, not the old bug — check the radius and the distance to the bed
  edge before suspecting a regression.

  **Open experiment: non-linear Z distribution.** Z is currently split evenly
  between the two half arcs (`z_mid = (z_start + z) / 2`), so the climb is
  linear in the sweep angle: after a quarter turn the nozzle is only `z_hop/4`
  up while already `~r` away laterally, i.e. still below the top of the layer
  it is sweeping over. Front-loading the climb — exponential or otherwise —
  would clear the bead earlier while keeping the same XY separation speed that
  makes the helix useful against **adhesion-bridging stringing** (above). To be tested
  on a real print before fixing any profile; it also reduces the exposure the
  bed-containment guard is protecting against.

---

## Volume-based cooling (h² × k model)

- **Volume-based cooling** (`volume_based_cooling`) — Optional cooling
  model that replaces the legacy fixed `slow_down_layer_time` threshold
  with a physics-derived per-layer minimum time. When enabled, the
  CoolingBuffer computes `min_time = h² × k` for every layer using the
  thickest bead observed (`max_layer_height`) and the per-material
  coefficient `cooling_time_per_cross_section`. Width-independent: the
  dominant heat-conduction path is vertical, so `line_width`/nozzle
  changes do not shift the cooling time. Adaptive/variable layer heights
  are supported automatically because each `;HEIGHT:` tag in the G-code
  is parsed individually.
  File: `src/libslic3r/GCode/CoolingBuffer.cpp` (`calculate_layer_slowdown`).

- **Cooling time per cross-section** (`cooling_time_per_cross_section`)
  — Material coefficient `k`, in s/mm². Despite the legacy name, the new
  formula multiplies it by `h²` (mm²), not by bead cross-section.
  Derivation:
  `k = -ln((T_target - T_amb) / (T_extrusion - T_amb)) × 0.405 / α_eff`
  where `0.405 ≈ 4/π²` is the leading Fourier coefficient for a 1D slab
  cooling and `α_eff` is the **effective** thermal diffusivity —
  empirically ~3× lower than the textbook α because of natural
  convection limits and ongoing contact with the hot underlying layer.

- **Empirical calibration points** — The default `k` values were
  recalibrated against direct measurements on a Ginger printer:
  - PLA: `h = 1.5 mm` reaches 50 °C in ~60 s → `k_PLA = 60/1.5² ≈ 26.7`
  - PETG: `h = 1.5 mm` reaches 80 °C in ~30 s → `k_PETG = 30/1.5² ≈ 13.3`
  Other amorphous polymers (ABS, ASA, HIPS) are scaled from PETG using
  `f = α_eff/α_nom ≈ 0.366`. Semi-crystalline PP uses crystallization
  temperature (~110 °C) as `T_target`, not Tg. See
  `src/libslic3r/PrintConfig.cpp` tooltip for the full derivation.

- **`max_layer_height`** — Member of `PerExtruderAdjustments` in
  `CoolingBuffer.cpp`. Tracks the **maximum** `h` observed in the layer's
  G-code (not the average) because the thickest bead dominates the
  cooling time required before the next layer can be safely supported.
  Reset to `0.f` per layer per extruder.

- **`;HEIGHT:` tag** — Inline comment emitted by the G-code writer for
  every extrusion segment carrying its layer height in mm. Parsed by
  `CoolingBuffer::parse_layer_gcode` to feed `max_layer_height`. Required
  for adaptive layer height support. If no tag is found in a layer (e.g.
  custom G-code only), the cooling formula falls back to the user-defined
  `slow_down_layer_time` as a conservative floor.

- **Future width correction** — The current model assumes `width ≥ height`
  so the slab approximation holds. For very wide beads a correction
  `min_time = h² × k × max(1, w/(2h))` is documented in the tooltip but
  intentionally not enabled. The config name was kept generic
  (`cooling_time_per_cross_section`) precisely to allow this evolution
  without a breaking schema change.

---

## File-naming conventions inside `resources/profiles/Ginger Additive/`

- `machine/Ginger G1 <D> nozzle.json` — Machine preset per nozzle diameter.
- `process/<D>mm Standard.json` — Process preset matched to nozzle.
- `process/<D>mm Vasemode.json` — Spiralize variant.
- `filament/*.json` — Material database (PLA, PETG, PP, ASA, glass-filled
  blends...). Includes both Ginger-branded and generic OEM profiles.
- `*_common.json` (`fdm_machine_common`, `fdm_process_common`,
  `fdm_filament_common`) — Inheritance roots. Most other presets `inherits`
  from these.

