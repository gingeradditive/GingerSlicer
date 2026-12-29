# Design for Manufacturing — Pellet FGF in GingerSlicer

Internal engineering reference: the DFM principles that pellet printing imposes, and how
GingerSlicer implements or automates each of them. Written for people working on the slicer;
for terminology see `GLOSSARY.md`, for the flow-dynamics model see `EXTRUSION_DYNAMICS.md`.

> Scope: large-format screw extruders (beads 1–8 mm, Ginger profiles). Everything here follows
> from six physical facts and the four directives they force.

---

## 1. Prime directives

Pellet FGF differs from desktop FDM in six physical facts:

1. **Beads are huge** (typ. 3.2 mm wide × 1.2–1.5 mm high). One bead is a structural member;
   one flow error is a visible defect. Sparse infill at 5 % puts beads ~70 mm apart, so
   "the layer below" is *usually void*, not support.
2. **Pressure response is slow** (melt time constant τ ≈ 0.15–0.5 s, flow-dependent — see
   `EXTRUSION_DYNAMICS.md`). Flow steps cannot be followed; every discontinuity smears
   material somewhere it should not be.
3. **There is no true retraction.** "Retract" is screw decompression: slow, partial, and it
   degrades the melt sitting in the barrel. Every travel move risks stringing and an
   oozing restart.
4. **Melt degrades while idle.** Long travels are not just wasted time: the material that
   waits in the nozzle prints worse.
5. **A travel over the part is a collision hazard, not a cosmetic one.** Beads stand 1–1.5 mm
   proud, and a seam, a loop start or an overlap stands proud of *that*. A nozzle crossing
   deposited material can strike the ridge: at best the part or an axis shifts, at worst the
   print is over. Note the asymmetry with desktop FDM — a long hop through open air is
   harmless here, a short hop that grazes a bead is not. What must be minimized is therefore
   the **count of travels that cross deposited material**, not the millimetres travelled.
6. **A run of travels stalls the screw and clogs it.** A travel does not extrude, and the
   screw does not idle gracefully: pellet standing in the feed zone keeps taking heat, softens
   and bridges into a plug that stops the machine. Feature-grouped output — all the solid
   infill, then all the top, then back across the island — is exactly the pattern that
   produces long runs of consecutive hops with no extrusion between them.

These force four directives that the rest of this document instantiates:

- **D1 — Minimize travels.** The ideal layer is ONE continuous extrusion path. Count before
  length (facts 5 and 6): a thousand short hops grazing deposited beads is a worse layer than
  a hundred long ones through air, and a *run* of consecutive hops is worse than either.
  Corollary for feature partitioning: every extra surface class the slicer invents on the same
  geometry is an extra set of separate areas to reach, hence extra travels — so a distinction
  that changes nothing at bead scale (identical width, pattern, angle, speed and flow) must
  not become a separate fill.
- **D2 — Prefer extrusion over travel.** A bead is cheaper than a hop: material use is
  explicitly not a concern ("preferiamo estrudere"). Corollary: never extrude *twice over
  the same line* (retrace), and never extrude *outside the part*. Canonical form of the
  retrace rule ("stesso interasse"): two same-layer beads whose centerlines run parallel
  closer than one width are doubled material — the violation. Flank contact at exactly one
  width is *fusion* and is the goal (rib link pairs, sparse anchors along walls); transversal
  point crossings are a separate, softer class (geometric integrity of holes/walls); and
  vertical stacking across layers is just FDM — columns are built on it.
- **D3 — Keep flow continuous.** Paths should chain with matched flow; ERS handles what
  geometry cannot (feedrates re-quantized at 0.1 mm/s — 1 mm/s is mm³/s-scale error here).
- **D4 — Every bead must be sustainable.** Support below (wall, rib column, solid) or a
  foundation grown on purpose; sparse infill is *not* support.

---

## 2. Travel minimization — the single path

Goal: per island and per layer, walls + sparse infill print as one continuous walk.

Until 2026-09-27 this was one switch, `continuous_path_mode`. It is now split by what each part
does (see 7.6 and the GLOSSARY entry): **geometry** — `connect_infill` (the infill is one path,
2.1–2.4b), `solid_infill_as_top`, `wall_ribs` (section 3); **order** — `route_infill` (the infill
router, 2.5) and `seam_position = minimum_travels` (wall seam/order/walk, island tour with
look-ahead, deferred support, 2.5).

### 2.1 The Euler connector
Sparse scanlines (chords) + the island boundary form a graph: chord endpoints are vertices on
the contour ring, boundary stretches between consecutive endpoints are *gap arcs*. A selection
of gaps where every vertex keeps exactly one of its two gaps is an *alternating phase*; odd
vertices ("defects") are the open ends of the walk. Pieces emitted = connected components;
2k defects in a component = k open trails.
File: `src/libslic3r/Fill/FillBase.cpp`, `connect_infill_single_path()`.

### 2.2 Exact min-pieces solve (single-contour islands)
Key theorem used: a selection with 0 or 2 defects is **fully determined** by the defect pair
plus one phase bit, so the whole space is `2 + 2·C(m,2)` candidates — enumerable exactly
(m ≤ 160 gate). Cost order: pieces → blocked gaps → defects → mouth span; on the final
lightning-lining emission, ties break toward the selection covering MORE wall (the "second
wall" lining bead — D2). The greedy passes cannot reach many optima (cost rises before it
falls between k closed loops and one open trail; measured 9 pieces greedy vs 1 exact on the
H-section part) and, worse, their landing spot depends on the contour's point-0 rotation on
degenerate inputs: identical three-fragment lightning layers of the D02 flipped between the
1-trail wall-hugging loop and two closed blobs reached by 130–360 mm travels — which is why
the solver also runs under wall lining now. When the wall-hug phase would take a *blocked*
arc (riding it would retrace a fragment), the solver correctly settles for the best clean
1-trail selection: anchored arcs plus one mouth travel, never a doubled bead.
Openness is often *forced*: on an H section the two trail ends provably sit at the far leg
tips (exhaustive: 9 valid selections of 2862, mouth ≥ 350 mm) — an open trail costs ~nothing
when consecutive layers alternate direction and the wall seam lands on the entry.

### 2.3 Physical link rules (bridges, joins, welds)
Every artificial connection is an extruded bead governed by D2, not by a length policy:

- **allowed at any length**, provided it (a) lies entirely **inside the island**
  (`intersection_ln` against the boundary polygons) and (b) does **not retrace** an extruded
  line: parallel (<25°) closer than 0.8 bead accumulated over more than 1.5 bead — the same
  coincidence metric as `gap_blocked`;
- links up to **1.5 bead skip the tests** (they cannot exceed what a legal gap arc may
  overlap anyway);
- **virtual edges** (trail split points) are extruded as micro-bridges when they pass the
  rules; **open pieces with almost-touching ends** are joined; **residual closed loops** are
  welded into the walk by `single_path_splice_loops()` (double link on aligned cut gaps,
  links at least 0.6 stagger apart and crossing no existing line, candidate validation
  budgeted per distinct region - see "Aligned cut gaps" below).

**Connections ride the wall (2026-08-26, stool).** Rules (a)+(b) alone still admitted straight
chords through the open interior, and on a curved leg they are exactly what came out: the splice
attach paid a 61 mm out-and-return "spine" down the middle (its two converging links retrace
EACH OTHER — a case the per-link test never sees), and the same-contour micro-bridges ran up to
60 mm from either wall while the travel they were meant to replace survived anyway. Two
tightenings, both in `FillBase.cpp`:
- a splice link longer than **3 stagger** is never a straight chord: it is ROUTED as a pair of
  rails along the cordolo — outbound on the island contour between the nearest projections,
  return on the `offset(island, −stagger)` contour (fused staggered flanks, the rib-link
  pattern) — and validated with the usual no-retrace sampler; no valid route, no weld;
- a virtual-edge bridge between defects on the **same contour** must hug the boundary (every
  sample within 2 beads of it); different contours (hole↔outer) keep the plain rules, since
  the interior between them is real material.

**The same ceiling on the ring-to-ring merge (2026-08-31, figure_knee).** The 3-stagger rule
above lived in the ATTACH loop only; the MERGE loop of `single_path_splice_loops()` had no
length policy at all, and `link_valid` alone is not one: it asks "inside the island?" and on
Lightning the island is the whole interior of the part - which is empty. The result on
`figure_knee` (Lightning 70 %, multiline 2, 1.9 mm bead) was 116 beads extruded across the void,
7.84 m of them, the longest 221 mm straight through the middle of the leg on 33 of 184 layers.
The merge now carries the attach ceiling: longer than 3 stagger and the candidate is dropped
(no cordolo routing here - riding the perimeter for 220 mm would cost more extruded bead than
the travel it saves). Measured: air 7.84 m -> 0.15 m, longest 221 -> 30 mm, sparse 668 -> 656 m,
travels 116.42 -> 116.66 m (+0.2 %), and the whole sp_lab suite (37 cases) byte-identical.

**Aligned cut gaps in the ring-to-ring merge (2026-10-03/04, Bar Stool top concentric).** Merging two
closed rings cuts a gap of one stagger in each and adds two links. The links used to be
`b_exit -> cproj` and `a_exit -> cpb`: each tied the END of one gap to the START of the other, so they
were diagonal by construction (0.71 stagger apart in the best case) and, when the candidate was
inclined along the ring, two long links in opposite directions almost on top of each other (Bar
Stool plate 2, last layer: 6.7 + 6.6 mm links 0.5-1.8 mm apart with a 3.2 mm bead). The centerlines
never cross, so the orientation test (`segments_cross`, strict) let them through - in the preview
they read as an "X" of beads, 6-9 mm2 of double material per junction. Now `build_merge` walks
ring A BACKWARDS (from `a_exit` to `cproj`): the two links are the two sides of the same aligned gap,
`b_exit -> a_exit` and, on closing, `cproj -> cpb` - radial and parallel at one stagger on concentric
rings, the PolygonConnector of Cura. The side of A facing `b_exit` is tried first, then the other
(on a 10 mm ring one stagger is a third of the turn and the nearest side can be the crossing one).
Guards, on both this and the old construction (kept as fallback): the links at least **0.6 stagger**
apart (sampled; the X cases measured 0.2-0.45, while aligned links between variable-width Arachne
rings 3.5-4.3 mm apart sit at 0.63-0.82 - a 0.85 threshold, the gorge one, split the Bar Stool tops
from 4 to 10 pieces per layer), and no link crossing an existing line (the `link_valid` index: a
17 mm Lightning link cut a 29 mm sparse line 14 mm from the junction, beyond the 4-bead local
self-crossing test). **No guards on small rings** (radius below 1.5 stagger, the central ringlet of
a concentric top, 9-35 mm around): two links one stagger apart do not physically fit, the ringlet
overlaps itself anyway, and with the guards it was left isolated at the centre of the tops. No
guards either with `island == nullptr` (trapezoidal multiline), as before. Measured A/B on the same
Bar Stool 3MF (top concentric, Internal solid as top): top pieces 73 -> 69, 62 -> 59, 64 -> 16 on the
three plates (plate 2 last layers one piece per stool), double area 705 -> 461, 591 -> 394,
288 -> 269 mm2, travel equal. sp_lab matrix: stool top concentric 2114 -> 1492 mm2, knee
2276 -> 2088, sparse grid 5 % ml=2 1496 -> 91, triangles 953 -> 84, ml=3 8887 -> 7818, Lightning
ml=2 241 -> 229 with 0 crossings; travel neutral (knee 14.59 -> 14.66 m, dens 60 % 2.41 -> 1.91)
except the stool top concentric, 5.07 -> 5.50 m (the router enters the reshaped loops elsewhere on
two layers).

**Odd middle bead -> closed hairpin (2026-10-07, Bar Stool, Cura's trick).** Where a patch is about an even
multiple of the spacing wide (~40% of widths) Arachne lays an ODD number of beads; the middle one runs on the medial
axis, a tree, so it is an OPEN line (or an open "dot"). The ring fusion only joins closed rings (Cura's
PolygonConnector too: "open paths will be left unconnected"), so the top came out open with both ends in the centre
and the router travelled there. Closed loops always lay an even number of beads across any section: the fix has to
act on the bead count. Cura (verified on CuraEngine 5.10 and headless runs) has the same problem and one usable
lever: a low split-middle threshold (`min_even_wall_line_width`), which prints the odd middle bead as two narrower
beads forming a closed hairpin. In `FillConcentric`, only with connect, only for patches whose normal Arachne run
left an open piece, never on the first layer and never on slivers (fill < 2.5 widths, which the sliver drop would
discard), Arachne is re-run with `split_middle_threshold` from Cura's formula with a 0.55 x nozzle minimum
(`WallToolPathsParams::split_middle_threshold`, default -1 = computed as before). The re-run is only a CANDIDATE:
both candidates go through centre detection + ring fusion + centre hairpin, and the re-run is kept only if
(a) open pieces + pieces strictly decrease, (b) beads under 0.45 x nozzle total at most max(1 spacing, 0.2% of the
patch length), (c) uncovered area does not grow by more than 0.5 spacing^2 - measured on the FUSED result (links
and centre hairpin included), in a window around the beads that differ between the two runs, on the region grown
by half a bead toward the wall (a hole between top and wall sits outside the Arachne outline). The winner's fusion
is reused. Debug `GINGER_SPLIT_DEBUG=1` -> `[SPLITDBG] L.. aperti a->b pezzi c->d minw .. stretti .. scoperto x->y
=> TENUTA|scartata`. Rejected on the way, all verified by independent agents: forcing even counts with all
thresholds (beads down to 1.77 mm, detached inner rings); "pair beading" (Arachne at double width, each bead split
in two closed halves: closes everything but children overlap at transitions, 126 crossings on the Bar Stool hub);
the low threshold everywhere (round centres that already closed got tiny unmerged rings, sliver pieces appeared);
acceptance on raw beads or on a window around the open pieces only (missed real holes). Bar Stool vs before: plate 2
wall->top travel 206.5 -> 126.9 mm, max 26.5 -> 6.4, retractions 11 -> 5; plate 1 top chains 69 -> 50, open 38 -> 24,
centre ends 31 -> 7; top-zone uncovered -70 / -46 mm2; logged hole deltas match the G-code within a few mm2.
figure_knee: travel -3.9 m, open chains 200 -> 78, crossings 33 -> 13, double cover -30%. Stool: all candidates
rejected (more holes), G-code identical. Remaining: one X at plate 2 z=222.5 on a kept hairpin closure (+16 mm3),
router reorder travels on some layers (p1 z=26.2 +39.6 mm), round centres and one-bead arms that stay as before.

*Cost of the evaluation (2026-10-08).* The first version took the stool top concentric from 8 to 19 s and the knee
from 13 to 21 s. Three things, measured with a per-candidate stopwatch (arachne / fusion / window / hole measure):
(1) **the arc tolerance** - for `jtRound`, the 4th argument of `offset()` is Clipper's ArcTolerance in SCALED units,
not a miter limit: the `3.` copied from the usual miter call meant 3 nm, ~1100 vertices per circle on every round
cap and joint of the coverage. The hole measure was 15 s of the knee's 19 s of overhead and the centre detection
(which also runs on every concentric patch in the normal path) was most of the fusion time. Now
`concentric_arc_tolerance()` = 5 um (~27 vertices per circle): areas shift by ~+0.1 mm2, decisions unchanged.
(2) `concentric_uncovered_pair` measures both candidates together: the coverage of the segments COMMON to both
(same endpoints in either direction, same 0.25 mm width step) is built once, each candidate only adds its own
differing segments. (3) a pre-reject on the RAW beads: if the holes already grow by more than 2 spacing^2 the
fusion will not close them, and the second fusion is skipped (stool: 10 of 11 candidates, each fusion ~0.4 s on
the 33 m patch; knee: 3 of 492, but the raw measure now costs 0.4 s in all). Rejected: narrowing the measure window
further to the area around the differing segments only - it biased the knee decisions (354 vs 370 kept) because
the holes outside it do not cancel exactly once the fusion has moved links. Result (agent, sequential, 3 runs):
stool top concentric 14.7 -> 9.5 s (8.3 before the feature), top ml=1 18.3 -> 12.5 s, knee 27.5 -> 15.2 s (12.3),
Bar Stool plate 1 14.6 -> 7.6 s; G-code identical on stool and Bar Stool plate 1, two knee decisions on the
threshold flipped to kept (both better: travel in the top 32 -> 23 and 58 -> 39 mm).

**Even rings only (`concentric_even_beads`, 2026-10-09, poppot, default off).** The split candidate cannot touch an
odd bead of 0.80-1.03 widths (its halves would be under 0.55 nozzle): on the poppot vase those "orphans" (3-7 mm,
shorter than the ~20 mm flow transient, i.e. blobs) and the narrow split pairs (1.65-2.4 mm, flow -25 %) were the
artifacts. Why Arachne makes them: its count rule (`DistributedBeadingStrategy::getOptimalBeadCount`) adds a bead as
soon as the leftover exceeds `add_middle_threshold` (min_bead / w = 0.797) - it aims at the nominal width, parity
never enters - and with `wall_distribution_count = 1` the whole leftover lands on the middle bead(s): middle pair up
to 4.47 mm, odd bead 2.55-5.1 mm. The concentric fill's Arachne parameters are hard-coded (FillConcentric, Bambu
2022): the process' Arachne settings only drive the walls. A closed path crosses every section an even number of
times, so the fix is the count: `EvenBeadingStrategy` (Arachne/BeadingStrategy) always picks an EVEN count, the one
whose variable beads are nearest to the nominal width inside [0.85 nozzle, `concentric_max_bead_width`] (165 %,
~5 mm on a 3 mm nozzle; 170 % since 2026-10-23, see "One knob"; with a 5 mm ceiling an even count fits every patch wider than ~5 mm); n = 2 down to
`concentric_min_hairpin_width` (55 %), one bead only on a true sliver. The leftover goes to a central band of
`concentric_band_beads` (6) rings, the outer rings stay at the nominal spacing (exact offsets). All widths are
converted to SPACINGS (Arachne's unit here). Arachne steps one bead at a time in its transitions: n -> n+1 is anchored
to end at the mid and n+1 -> n+2 to start there, so the odd count only lives inside the transition (the U tip).
A patch that is a single closed hairpin is judged as the base would: Arachne is re-run on it with the default
parameters and the patch is dropped iff that run is under 2.5 widths (the hairpin is longer than the line it
replaces, so it passed the sliver filter and added top layers; no fixed loop-length ratio matches, because this
hairpin and the split candidate's are built differently). The base judges the whole surface, this the patch: one 12 mm
sliver in three pieces on poppot p4 L190 is no longer printed. The split candidate is skipped. Three iterations, each verified: v1 (uniform widths over every
bead, no unit conversion) folded every ring out and back at every transition, opened 1-bead lines on narrow strips and
went up to 5.86 mm; v2 (band, spacing, hairpin) still jogged the band rings (coincident transition ends) and printed
hairpin slivers base dropped; v3 = the above. v3 vs base: poppot vase tops 4-9 runs / 3-8 orphans -> 1 closed run, 0
travel, excess about equal; poppot p3 top runs 24 -> 3; sedile crossings 7 -> 0, top retractions 170 -> 141; knee
travel in/out of tops 9.45 -> 7.22 m; stool excess -18 %; slicing 5-10 % faster. Left: small pinches of the centre
pair where the thickness oscillates around a boundary (Arachne dissolves one transition step at a time; the real fix
is a 2-step transition in SkeletalTrapezoidation), isolated hairpin loops on very small tops.

**Coincident steps are filtered as a pair (2026-10-23, poppot p1).** The open pieces left with even rings on (stubs
printed alone after 87-225 mm travels, merged loops opened by a 54-133 mm tail) were whole stretches on the ODD count:
`SkeletalTrapezoidation::filterTransitionMids` smooths a thickness bump or dip shorter than `transition_filter_dist`
(100 mm) and within `allowed_filter_deviation` (2.25 mm for even rings, FillConcentric), but `dissolveNearbyTransitions`
matches transitions by `lower_bead_count`, so of the two coincident steps n -> n+1 -> n+2 it dissolved ONE: a bump
went n+2 -> n+1, a dip n -> n+1, and Arachne laid the odd middle bead as an open line; `single_path_splice_loops`
then hung the merged loop on it. Now, when `getTransitionThickness(n) == getTransitionThickness(n+1)` and both sit
at the same position on the edge (and on the matched edges), the pair is dissolved whole: bump n+2 -> n, dip
n -> n+2, central end -> n or n+2. Strategies whose steps never coincide (walls, default concentric) keep the old
path, byte-identical. Verified old vs new: poppot even ON open top pieces p1 5 -> 0, p3 1 -> 0, p4 2 -> 0, p5 6 -> 1,
sedile 11 -> 1, knee 16 -> 1 (the leftovers are spliced beads with a 0.38 mm gap, pre-existing); travel and top
retractions down, empty area down, deterministic, same slicing time; even OFF byte-identical. Side effects: a bump
back to n can exceed `concentric_max_bead_width` by ~1 % (knee L177, 11 mm), and a few patch tips shorten by
1.5-2 mm (new spots of 1-3 mm2; each project's empty area still goes down).

**One knob (2026-10-23).** The night test broke the three width settings silently: maximum 0 switched the strategy off
while FillConcentric still believed it on (worse than off), maximum below 2 x min bead (170 % with the fixed 0.85
nozzle minimum) left the 2 -> 4 step with no feasible width (4 beads under the minimum), hairpin >= 65 % brought back
the open single bead, tiny values aborted with a negative Flow spacing. They are tuning of the algorithm, not of the
print, so only `concentric_even_beads` stays in the GUI; maximum 170 %, hairpin 55 %, band 6 are fixed (removed from
Tab, ConfigManipulation, the preset list and, with an empty category, the per-object menu). The keys stay defined for
CLI overrides in tests (`--concentric-band-beads=2` was the decisive control above) and FillConcentric clamps them to
[2 x min bead, 300 %], [30 %, 55 %] (60 % already reopens single beads: sedile 57 open pieces), [2, 20]; WallToolPaths converts widths to spacings with a floor of half the layer
height, so no value can abort the slice. Projects saved with 165 % now slice at 170 %. Verified: identical G-code to 165 % on every project, because the maximum binds only when 2 x max spacing < 4 x min spacing, i.e. layer height under ~0.23 nozzle (pellet profiles are at 0.37-0.5); 250-400 % are identical too. Headless still reads these keys from a 3MF (clamped), the GUI drops them on load.

**The centre of a concentric top (2026-10-04/05, Bar Stool).** Arachne lays rings as long as they fit;
inside the last one a blob stays empty (Bar Stool plate 2, last two layers: 13-23 mm2 per stool, a
4-5 mm hole with a 3.2 mm bead). No centre line is born there: the zone is round, its medial axis
too short for `removeSmallLines` and not a narrow wedge. Raising `wall_transition_angle` (10 deg in
`FillConcentric`) closed one centre out of four and multiplied the pieces (59 -> 121); gap fill does
not act on the concentric pattern. The fix works in two steps (FillConcentric.cpp, solid surfaces only).
`find_concentric_centers`, BEFORE the ring fusion: real coverage of the rings (mean width of each), the
residual, and only the blob enclosed by the INNERMOST ring (no other ring inside it - the centre, not a
slit between two rings; blobs touching the patch boundary are corners). `insert_center_hairpins`, AFTER
the fusion: the path passing nearest to the blob opens a one-stagger gap there and replaces it with a
HAIRPIN that dives into the blob and comes back - two arms one stagger apart, like two neighbouring
rings, deep enough for the bead to reach the far edge of the blob. A closed loop stays closed, which is
the whole point with connect: the concentric top is a loop the router enters and leaves at the same
point. The hairpin is rejected if it crosses any segment passing within 4 beads of the centre (the
SEGMENT, not its ends: on the stool the rings have long straight sides crossing the zone with both ends
far away, and an endpoint test let 46 crossings through); then the gap is tried on the other side, then
skipped. sp_lab matrix: stool top/bottom concentric crossings and double area identical to before. Three attempts failed on the way (2026-10-05): a spiral ending in the centre OPENED
the top (closed top loops on plate 2 30 -> 25), the link into the centre ran 1.9 mm from the ring start
and the beads crossed; a hairpin in the innermost ring or an extra closed ringlet BEFORE the fusion
changed the geometry the fusion works on and the rings stopped merging (top pieces 59 -> 61 / 72).
Bar Stool, same 3MF: holes on the last top layers 71.2 -> 1.8 and 65.0 -> 3.8 mm2; closed top loops
(30/31, 18/43, 16/16), top pieces (69 / 59 / 16) and travel unchanged; double area 394 -> 405 mm2.
*Arachne's single beads (with connect).* Where the centre has an ODD bead count and no centre line (a local maximum
of the thickness), Arachne prints its own plug: `generateLocalMaximaSingleBeads`, a 6-point circle of radius w/8,
open, 1.6-1.7 mm long. Nothing downstream handles it: the stitcher never closes a polyline shorter than 3 stitch
distances, `removeSmallLines` keeps it (5/8 w long against a w/2 threshold), and the splice joins rings to open paths
but never two open paths. The first plug of a patch took all the rings (the top came out open, starting at the plug),
any other printed alone after a travel (D1 test part, layers 189-191: a 5 mm3 piece after an 8-13 mm travel). The
ring search above does not see every such centre: a 3-bead centre sits inside the outermost ring, which encloses the
other rings and is never "innermost" (switching the plugs off alone: isolated pieces gone, but +5 mm2 of hole at each
3-bead centre). With connect, `WallToolPathsParams::local_maxima_as_points` makes Arachne return the plugs as points
(`getLocalMaxima`); they join the centres of the ring search (`add_dot_centers`) with a one-bead disc as the blob,
and get the hairpin. A plug inside the blob of a ring-search centre, or within one bead of it, is the same hole: that
centre takes it over (`ConcentricCenter::beads`). This case is common, because without the plug as a piece the ring
around it encloses nothing and the ring search now finds that blob. Where no hairpin fits, the plugs of that centre
are put back (`concentric_single_bead`), so no centre is left worse than before. Without connect nothing changes. D1, plate 1:
top pieces 83 -> 76, none under 5 mm (6 before); uncovered area within 3 mm of the four centres of layer 190
1.4-2.5 -> 0-1.3 mm2; the hairpins put 6-8 mm3 more than the plug within 4 mm of a 3-bead centre (fill ratio 1.24 ->
1.35); print time +1 s, +0.2 g.

**4-flip + Z-bridge (2026-08-28, the current mechanism).** With one gap per vertex (forced:
a vertex has 1 chord + 2 gaps and even degree needs exactly one) the selection family is
alternation with phase flips; two flips leave >= 2 components on real sections (a local wish -
trail ends at the leg tip - inverts the phase over half the ring: measured comps 5-6). With
FOUR flips one-component selections exist (375 on the stool ring, uniformly across layers):
the exact solver enumerates quadruples (gated m <= 36 and never under wall lining - lightning
is untouched by explicit choice), scoring by the EMISSION cost: the small defect-pair mouth is
the one the router pays (the greedy virtual pairing takes the closest pair), the large one is
absorbed by layer alternation. A post-filter walks the best ~256 quads and picks the first
whose small pair is actually EXTRUDABLE as a Z-bridge: chord inside the island, not riding any
fragment, within the bridge gate (22 line widths). At emission the virtual edge becomes a real
diagonal bead - a sketched zigzag, endpoints on the boundary, transverse to the chords -
fusing the two trails into ONE open path whose far mouth the arrival alternation absorbs.
Results (stool, grid 5%): travels 122/17.0m -> 26/3.27m, air 47m -> 0, doubled beads 212 -> 0,
wall-to-infill 5.05 -> 2.50mm, and sparse SHRINKS 736 -> 688m (the weld/attach machinery is
simply not needed on 267/277 layers). The gorge/weld attach remains as fallback for genuinely
orphaned cells ([SPQ4] counts layers with no bridgeable quad: 10 on the stool, short stable
travels). Debug: [SPVIRT] (virtual verdicts), [SPQPICK] (chosen quad), [SPBRIDGE], [SPQ4].

Measured on the H-section production part (grid ml=1): 543 intra-island travels → 0 real ones
(43 cosmetic hops ≤ 0.3 mm remain), sparse length −0.2 %. On the stool (grid 5 %, two lobes +
narrow curved leg): air-extrusions 47.1 m → 0.01 m, doubled beads 212 → 0, travels 122 → 26,
wall→infill gap 5.05 → 2.50 mm (the scarf is suppressed on the hooked wall: that seam is the
wall→infill junction, not a scar to hide).

**Short retracing runs are moved, never out of the island** (`offset_retracing_shorts`, emission).
A run shorter than two beads that rides another run of the same walk within 0.9 width is pushed
one bead away from it. The push must keep every moved point INSIDE the island (point-in-polygon):
the earlier boundary-crossing test used strict inequalities and missed a run starting ON the
contour, so the lining along a wall was pushed 0.9 mm onto the wall bead (figure plate 3,
2026-09-06: 2.2 m of sparse over the wall axis and 104 sparse runs crossing a wall, both zero
after the guard, stool grid ml=2 unchanged). Probes: `GINGER_SP_NO_ORS=1` skips the pass,
`GINGER_SP_ORSDBG=1` prints every decision (`[SPORS]`, from/to and distance to the contour).

**Sliver wall loops are dropped** (`PerimeterGenerator`, single path only): a wall loop or open
bead shorter than 2.5 widths (a hole closing up, 1-2 mm of perimeter) is not a printable bead, but
it was an OBSTACLE for the rib planner (35 of the 55 layers with obstacle drops on figure plate 3
had one) and one more unit to reach: the layer started at the sliver, 250 mm from where the
previous layer ended. Dropping them let the ribs merge the small holes (obstacle drops 55 -> 1
layers) and cut the layer-change travel from 8.3 m to 2.4 m (270 of 301 changes under 10 mm).

**Stray sparse fragments are dropped, on every exit** (`Fill::drop_stray_fragments`): a connected
sparse piece whose bounding box is under 1.5 line widths on both axes is a lightning crumb reached by
its own travel. The rule (2026-06) lived inline in `chain_or_connect_infill`; the
`continuous_path_infill_ring_always` branch of FillLightning (pocket with no tree -> its contour as a
ring) returns before the connector and skipped it, so tiny pockets printed as isolated 2-10 mm rings
(sedile racing 2026-10-08: 7, each covered 98-100 % from above by beads bridging at most ~4 mm). Now
one helper, called by both; a new exit of a connected fill must call it too. The lightning POCKET branch
(ml=2) was the third exit without it (knee 2026-10-09: 11 pocket rings of 1-3 mm the splice could not
merge); it now filters after the splice, so a ring the splice can merge is kept.

**The router never prints a crumb of a loop between two travels** (`emit_suspended`, route_infill): a
contact sitting next to the loop start, the loop end or the previous contact left an arc of 0.2-2.5 mm
printed alone (knee 13, Bar Stool plate 2 with ring_always 3, sedile routed 6). A contact whose arc from
the previous suspension point is "small" snaps onto that point (or onto the start: the unit prints first
and the loop then runs whole); a small tail after the last suspension moves those contacts to the last
vertex, whose arc carries the seam gap. (See also the merge veto below.) "Small" = the same metric as the stray filter, bounding box under
1.5 widths (by arc length, V-shaped arcs survived). Same segments, different order; loops whose tail
used to be shorter than two seam gaps now get their gap (they were printed closed).

**Support trees are stops of the island tour, the wall is never suspended** (GCode.cpp, sedile:
"il wall deve essere stampato tutto insieme"). With Minimum travels the support is deferred; without a routed infill
it used to be printed by the wall walk, suspended mid-loop at the vertex nearest the trees, then every tree and the
return (sedile with supports: 648/649 layers, 143 m of returns, the two halves of the outer wall ~1 min apart). Now
each support entity is a stop of `order_islands_tour`, and on layers with such stops the remaining tour is re-planned
from the real head position after every stop (an island is a point to the tour, but a big island is left from the
far side). Support always RETRACTS like every other feature (pellet oozes):
the upstream rule in `needs_retraction` that skipped the retraction for travels inside a support island /
inner-tree base area is removed (it fired on the plain support path; on the deferred one it never did). Sedile
with supports: travel 811 -> 540 m, outer walls split by support 624 -> 0, print 25h06 -> 24h31 (the retractions
inside trees cost ~0.47 h over a version that skipped them). Cost: figure_production plate 3 with route_infill OFF
472 -> 509 m (one tree beside a big island whose wall seam is pinned in a rib: the wall no longer passes the tree
mid-loop) - accepted.

**Router on too (2026-10-24, night test).** With route_infill on, every tree of the layer was still handed to the router
of the nearest island with routed infill: it visited them all and came back to finish its infill (sedile with
supports: router on 829 m of travel vs 655 m off). Now the trees are tour stops whatever the router; the router and
the wall walk no longer take support (the island choice and their support branches are removed). Sedile p1 router on: travel 829 -> 619 m (now
below router off), infill -> support -> infill excursions 394 -> 0, layer change 29.4 -> 6.3 m, print 24h17 -> 23h49;
figure_production p3 router on 95.2 -> 93.1 m; support and infill E identical, router off byte-identical. Cost: on a
big island with trees by opposite ends the router used to pick them up in passing, now each is a stop before or
after the whole island (sedile seat z 217-225: +8.9 m over 93 layers, against -219 m elsewhere).

**Every fill group is welded** (`group_fills`, Fill.cpp, 2026-10-10, sedile). Only the FIRST SurfaceFill went
through `union_safety_offset_ex`; the later ones only had the previous fills subtracted, so touching surfaces of
one fill stayed separate ExPolygons depending on the pattern ORDER (lightning sorts before concentric: the top was
never welded, and a top and a solid-as-top sharing a 10 mm edge were filled and fused apart). Now every fill is
welded before the difference. Sedile: islands split this way 9 -> 0, top runs 728 -> 717; grid/sparse/wall configs
byte-identical. Cost seen: a welded knee region (even rings off) became a ring plus odd-bead stubs in its necks.

**The merge veto only vetoes a bad region** (`single_path_splice_loops`, 2026-10-10, sedile). A failed ring-ring
candidate used to veto every later candidate within 3 stagger, whatever the reason; on a small ring (4-37 mm) that
disc is the whole ring, so after the first failure (often the hysteresis candidate) the pair stayed unmerged: 34
broken tops on the sedile, with a buildable candidate in 45 of 46 pairs. With an island, only a `link_valid` failure
(link outside the island / riding a bead: the region is bad) vetoes now; a `build_merge` failure (crossing rungs,
self-crossing, rung outside) depends on the exact position and just counts against `max_validations`. Removing the
veto exposed checks that were off: `rung_hits_lines` was disabled on small rings (a link crossed a 54 mm ring, z 381.6)
and without an island there is no line index at all (grid: a crossing on 51 layers, an out-and-back). Now
`rung_hits_lines` runs on small rings too, and splices without an island keep the old veto. Sedile B 34 -> 3, top X
on changed layers 5 -> 0; knee sparse travel -0.36 m, top -0.41 m; grid configs and Bar Stool hubs unchanged.

### 2.4 Deviation of boundary-grazing scanlines (scanline patterns only)
A chord running nearly tangent to the contour blocks the arc under it (double bead), which can
veto the only arcs that weld a region together. The grazing interior stretch is re-routed to
sit exactly one bead off the boundary (endpoints untouched, graph unchanged), with a
riding-only collision guard against the other fill lines. **Gated off under lightning wall
lining**: there a wall-hugging stretch is the product (the "second wall"), not an accident.

**In the connect-before-multiply intermediate pass (2.4b) the distances scale with `ml`
(2026-10-30).** There the line is a centerline that `multiline_fill()` widens to `ml` beads, so a
stretch one bead off the boundary walk becomes, once widened, a rail on top of the walk's inner
rail (stool cubic ml2 layer 186: 66 mm at 0.36 mm). Two parallel centerlines widen without
overlapping only when `ml` beads apart: the trigger is `(ml − 0.2)` beads, the target `ml`
beads, and the collision guard uses the same trigger. Because a shift of `ml` beads is large
(5.7 mm at ml 3), a deviated point must also stay inside the region (the boundary there is
already the surface inset by half the band); if it does not, the stretch keeps its geometry
(figure cubic ml3 layer 37: without this check the band ended 2.3 mm past the outer wall,
because connect-before-multiply has no final crop). Do NOT also require distance from other
boundary stretches: it rejected good deviations and the connect switched to a different tour
(stool cubic ml3 layer 80: +45% sparse). At `ml == 1` and in the final emission nothing changes.
Stool, connect on: cubic ml2 doubled beads 1.52 → 1.13 m, cubic ml3 travel 8.62 → 6.99 m,
rectilinear ml3 doubled 1.90 → 1.55 m; every ml1 config and grid/triangles/rectilinear ml2
byte-identical.

### 2.4b Multiline single path (`fill_multiline` ≥ 2, connect-before-multiply)
With `connect_infill` the connected pattern is built in Cura order: the row centerlines are
joined into ONE path first, then `multiline_fill()` widens it into a closed ring and
`single_path_splice_loops()` merges the ring with the walls of the pockets it encloses. The
result is already a single closed loop per island, so three things must be done differently
from `ml == 1` — all gated on `params.connect_polygons && params.multiline > 1`:

- **No boundary connector afterwards.** `chain_or_connect_infill()` would emit gap arcs that
  walk the *island contour* — and at `ml ≥ 2` that contour lies a fraction of a bead from the
  ring's own outer flank, so the arc retraces an already-printed line. Measured on the stool:
  126 mm of the 198 mm right flank walked twice, both passes at x = 727.49. At `ml == 1` that
  same arc is the legal fused rail against the wall; at `ml ≥ 2` there is already a bead there.
  Diagnostic signature: a run of ~1 mm segments (a dense contour walk) collinear with an
  existing bead.
- **Centerline inset `0.5·ml·spacing`.** Half the widened ring's own width, so its outer flank
  lands exactly on the surface boundary — where the `ml == 1` anchor rides (≈ 2.5 mm from the
  wall centerline at 3.2 mm beads). The previous value carried an extra `0.15·spacing` of margin;
  removing it moves the flank by only 0.44 mm. It is the crop below, not this margin, that
  produced the full bead of air.
- **No final `intersection_pl` crop.** The ring is contained by construction, and its
  wall-adjacent flank deliberately rides *outside* the contracted surface — cropping cuts it off.
- **Pocket holes smaller than 1.5 beads are dropped after widening** (`drop_tiny_widening_holes`,
  2026-10-30). Where three rows converge the widened union can enclose a hole smaller than a
  bead (stool cubic ml2 layer 125: a 2.4 mm triangle); its rail is a ring on its own that the
  splice does not merge, i.e. an extra piece and an extra travel for a hole the surrounding beads
  close anyway. Only HOLES are dropped (clockwise, as Clipper returns them): the outer ring of a
  tiny island is that island's whole fill and stays. The generic `drop_stray_fragments` was tried
  here first and rejected: it also emptied tiny islands (figure: 79 finger tips at ml1, 128 at ml2).

Verification is by cross-section, not by eye: sample the x of every bead at a fixed y and read
the spacings. A healthy `ml == 2` limb reads `S 727.77  S 730.66  W 733.17` — pattern pair at
2.89 mm, outer flank 2.52 mm from the wall. A retrace reads two `S` at the same x.

**The intermediate centerline is priced DOUBLE (2026-08-31, stool leg).** In the intermediate
pass every millimetre of centerline becomes two beads, so the 4-flip ranking cannot keep pricing
by mouth there. With the mouth first, a different quad won on each layer, and a 32 mm leg — which
at 5 % density carries no lattice line at all, only the walk along its own contour — got the
second lining every OTHER layer: 98 layers of 276, and the inner rail of that pair hangs 2.2 mm
off the wall below (its axis 5.4 mm = 1.7 beads from the axis underneath). Now the wall walked
(`cov`) is ranked BEFORE the mouth in the intermediate pass only: the mouth is reabsorbed by the
widening and the splice anyway. Measured on the stool (grid 5 %, ml = 2): sparse 1179.93 →
1028.63 m (−12.8 %), travels IDENTICAL at 553 / 1.37 m, bead with nothing underneath 75.32 →
17.71 m (−76 %), alternating layers 98 → 1; the wall-hugging share of the sparse is untouched
(34.7 % → 33.1 %), so what goes away is the every-other-layer duplicate, not the lining. The rule
is scoped to `! final_emission`: switching it on for the final emission too costs travels on
`ml == 1` (G1_probe 15/1.58 m → 17/2.37 m). Lightning is doubly excluded (it never enters the
4-flip, and its emission is final). `GINGER_SP_TIE=max` reverses the preference, `=off` restores
the mouth-first ranking; whole sp_lab suite (37 cases) unchanged except GM2_stool_full, which
improves.

### 2.5 Seams and chaining
- A closed sparse path is emitted as an `ExtrusionLoop`: the G-code generator enters it at the
  point nearest the toolhead ("free seam") — closed loop = zero fixed ends.
- Wall-only islands orient their last wall's seam to the closest point of the previous
  island's exit (closest-point chain, `GCode.cpp`).
- The single-path router (`GCode.cpp`, `route_infill`, `extrude_infill_routed`) orders an
  island's infill as one spatial walk; suspension lets a unit be entered, left for a touching
  feature, and resumed at the same vertex. Since the figure plate 3 case ("un travel
  di 317 mm ai primi layer e' la prima causa di layer shift"):
  - suspension applies to closed loops AND open paths (the monotonic sweep of a bottom/top is one
    polyline of metres: its side patches are printed as it passes, layer 2 max hop 317 -> 48 mm);
  - a contact is printed whole (no nested suspension - measured: nesting returns from the far end
    of the absorbed unit, 35.6 -> 47 m). Which units may be absorbed: loops <= 40 touch, open
    paths / atomic collections whose two ends are <= 24 w apart (extent = the return cost) and
    shorter than 400 touch. Everything else is a "major";
  - majors, plus the shorts no suspendable major can reach, are ordered by a TOUR (greedy start,
    then orientation flips, or-opt, 2-opt; cost = sum of hops + max hop) instead of greedy
    nearest-entry (the greedy started from the band next to the seam and left the 22 m body of
    the bottom for last). Shorts within reach of a pending major wait for its suspension;
  - the wall seam is placed by the same tour: right before the last wall the router is run in
    plan mode (every end of every stop as a start, or the rib anchors of the layer when there
    are ribs: the rib wins unless the free start costs less, as before); cost = arrival hop
    (0 on the first layer: it comes from the skirt) + tour + distance from the tour end to the
    upper layer's infill (the next layer change) + max hop. The planned tour is reused verbatim
    by the emission when the head starts within 5 mm of the planned start.
  - the WALL walk suspends too (2026-09-07, layers 127/183 of the figure): a single-bead spur
    attached to the wall loop (an open piece with one end within 4 w of a loop vertex) is printed
    when the walk reaches the attachment vertex - travel to its tip, extrude back onto the loop,
    resume - instead of after the walk (94 and 257 mm of travel). `[SPWALL]` under
    `GINGER_SINGLE_PATH_DEBUG`. Closed wall loops within 4 w of the walk (a 22 mm hole ring at
    layer 33, 4.6 mm from the loop) are contacts too, claimed in advance by the first loop that
    touches them, so `is_last` knows nothing is left after the walk (before, the main loop was not
    "last", got no hook/plan and its seam was forced into a rib 226 mm away). Separate wall islands
    farther than that still print after the walk.
  - island order with lookahead (`order_islands_tour`): the tour of an island layer also pays the
    hop from the last island to the nearest point of the upper layer's perimeters, weighted
    `GINGER_SP_CHANGE_W` (default 1.5) like the arrival/departure hops of the seam plan. An island
    that disappears on the next layer costs one extra hop whichever way (parity); the weight makes
    it a travel inside the layer rather than a layer change (figure layer 214/215: 178 mm in-layer
    instead of 175 + 176 at the layer change).
  - SUPPORT: in single path the layer's support is not a block printed before the islands (that
    cost the trip layer-end -> support and support -> wall seam on every layer). Each support
    entity (`m_sp_support_ents`, a tree branch is one entity; empty collections left by tree
    support are dropped, `sp_append_entities_with_ends`) is a stop of the island tour, printed
    whole between two islands (§2.3, "Support trees are stops of the island tour"). On the first
    layer the support prints at the end of the layer: the object brim is printed on arrival at the
    first island, and a stop before it would put support on the bed before the brim. Any entity
    left over also prints at the end of the layer (`[SPSUP]` under `GINGER_SINGLE_PATH_DEBUG`).
    Support roles/speeds are kept (the role drives `_extrude`). A no_sort support collection (a
    double-wall tree branch: inner wall starting with its anchor, then the outer ring) prints in its
    stored order, and a support path that is a loop opened only by the clip (ends within half a
    bead) is re-opened at the vertex nearest the head with the same gap (`extrude_support_entities`):
    Orca opens the outer ring at the contour's first vertex, anywhere on the circle, so the hop from
    the end of the inner wall was about one branch diameter instead of one bead.
    Measured on an 824-layer tree-support statue (wall_loops 1, route_infill), seam nearest / before
    / support as tour stops / plus re-opened outer ring: travels >= 3 mm 9663 / 10665 / 9210 / 8414,
    screw law restarts 9800 / 11068 / 9799 / 8682, estimated time 26h08 / 27h59 / 26h05 / 25h11;
    infill -> support -> infill sequences 0 / 1358 / 0 / 0; extruded volume per role unchanged.
    Those runs had double-wall branches above 100 mm. With `tree_support_wall_count` = 1 the branches
    now stay single-wall above 100 mm (support volume -32 % on the same statue), which removes most of
    the inner -> outer hops: seam nearest / minimum travels, travels >= 3 mm 6267 / 6100, travel
    599 / 413 m, screw law restarts 6406 / 6382, estimated time 22h46 / 22h44.
  - ADAPTIVE, no thresholds ("le N cordoni non hanno senso su 1 m^2; una feature
    fuori N cordoni puo' costare 60 cm"): a short unit outside the 12 w reach is no longer sent to the
    tour by default. Its two options are priced in mm on this layer: as a CONTACT of the nearest
    suspendable major (deviation from its nearest vertex and return, 2 d) or as a tour STOP (cheapest
    insertion into the tour of the majors, both orientations); the cheaper wins (`assigned` ->
    contact beyond reach). The cluster after a contact is adaptive too: the next unit chains only if
    taking it now (approach + return to the resume vertex, minus the return already due) costs no
    more than its own deviation cost from its nearest major. The 12 w / 4 w values survive only as
    fast paths. A first version that compared the chain with returning to the CURRENT vertex chained
    everything (35 -> 180 m): the reference must be the unit's own best alternative.
    Open majors (monotonic tops with far-apart ends) go through the same pricing against the
    suspendable loops (contact cost d(v,a) + d(v,b) vs their stop in the tour): a top glued to the
    lining but far from the seam used to be the last stop at 419 mm (layer 130 of the figure).
    The seam plan also runs when a next island follows in the same layer (its entry is the
    departure target) instead of falling back to the nearest-entry anchor.
    Measured: figure plate 3 34.2 m (baseline 35.6), figure with supports 111.9 -> 87.8 m, layer
    change 21.2 -> 2.4 m, knee 45.4 -> 41.7 m, no travel to a support above 60 mm (were 400-540 mm).
  - COST of the tour (2026-09-08, measured by the parallel session on the knee: build_tour was
    1139 s of a 1145 s export, and the figure forced to concentric tops took 5 hours): the local
    search now keeps every stop's entry/exit fixed within a pass (rings: the entry found by the
    current tour, refreshed only after an accepted move; paths: their two ends, swapped by the
    orientation) so a candidate costs O(n) with no allocation, passes are capped at 20, the tour
    geometry samples rings at <= 128 points and the seam plan tries only the K nearest starts
    (`GINGER_SP_PLAN_K`, default 8, 16 on the first layer; the start itself is still the exact
    nearest fine sample - at 24 samples the planned start fell up to 40 mm from the head and the
    stool layer changes went from 1 to 115). Knee export 1145 -> 13 s, plate 3 seam plan
    2.9 -> 0.26 s, the 5-hour case 173 s; travel unchanged (plate 3 34.3 -> 34.0 m, stool identical;
    the knee 41.7 -> 38.0 m measured on the same build also contains the parallel session's Fill/
    change - closed concentric rings for narrow tops - which is where that gain belongs).
  - INTERNAL SOLID INHERITS FROM THE TOP ("un accoppiamento che il cliente
    finale non trovera' mai"): the role promotion internal solid -> top (Fill.cpp, ~line 983) used
    to fire only when the profile happened to have identical pattern, flow, speed and
    acceleration for the two; with Orca's defaults it never fired and the two contiguous features
    were filled separately, with a hop between them. Under continuous path (since 2026-09-19 its own
    option, `solid_infill_as_top`) the internal solid now
    takes the top's pattern, density and flow and is promoted always (speed and acceleration follow
    the role); the internal-solid fields are disabled in the GUI. Knee (top concentric, internal
    solid was monotonic): 38.0 -> 25.1 m of travel >= 5 mm, all internal solid now printed as top
    (concentric rings, fused); plate 3 and stool unchanged (no internal solid there). Export of the
    knee 13 -> 25 s (more and longer rings in the tour). Consequence: with a concentric top,
    `split_solid_surface` (Fill.cpp ~606) returns for any non-rectilinear pattern, so
    `detect_narrow_internal_solid_infill` never routes anything to `ipConcentricInternal` -
    FillConcentricInternal is reachable only with a rectilinear/monotonic top, where its patches are
    1-3 rings and a ring fusion would be a no-op; it keeps closed rings and free entry but no fusion
    (decided 2026-09-08 with the parallel session, same choice as Cura's infill.cpp:117). Knee, the
    parallel session's metric for continuity: 47.2 m before any of this, 44.0 with closed rings,
    43.4 with the fusion, 28.1 with the inheritance (-40%).
  - SLICING TIME ("analisi prima del refactor"): plate 3 was 53 s
    (load 2, slice 4, shells 7, ribs 4, FILL 22 on one thread, export 11). Inside the fill the
    lightning band `offset(..., jtRound, 3., etOpenRound)` passed 3 as the fourth argument, which
    ClipperUtils uses as the ArcTolerance for round joins - in scaled units, i.e. 3 nm - so every
    branch cap and elbow got ~1250 vertices per turn and the pockets, the diff, the ring trees and
    the splice inherited them. With 0.05 mm (~30 vertices per turn): band 10 -> 0.2 s, pockets
    13 -> 0.4 s, splice 10 -> 6 s, fill stage 22 -> 7 s, whole slice 53 -> 37 s; travel and stool
    metrics unchanged. Export: a sortable collection whose paths chain end to end (Arachne beads
    split by width) is one unit of the router, not hundreds of tour stops (knee export 25 -> 10 s);
    local search capped above 60/150 stops. Still open, in order: lazy "crowded" test and banded
    candidate gathering in the ring scan, seam placer skipped in continuous path (0.8 s; done - now
    skipped whenever Seam position = Minimum travels), rib
    planner 4 s, then the decision/execution split for a parallel fill (the pure parallel fill,
    `GINGER_SP_PARALLEL_FILL=1`, is 6-8x faster but breaks the link column on the stool: 100 -> 53%
    in column, so the layer-below hysteresis is necessary).
  What remains structural: a solid layer is cut by the connected rectilinear fill into diagonal
  BANDS whose two ends are far apart (they stop at every notch of the boundary); the chain of
  bands cannot be closed without a hop of the band's extent, so a bottom layer keeps one or two
  hops of 70-180 mm however it is ordered. Zero would need the fill itself to yield one polyline.

Debug: `GINGER_SINGLE_PATH_DEBUG=1` → `[SPEXACT] [SPWELD] [SPBRIDGE] [SPDEVIATE] [SPOPEN]
[SPCUT] [SPCLOSE] [SPDEFECT]` on stderr.

### 2.6 The wall takes over the infill (`continuous_path_infill_as_wall`)
On transparent material the *anchor* — where a Lightning branch meets the wall — is the visible
defect. Doubling the branch is what removes it: a single branch touching the wall is a degree-3
vertex (a T, which no non-retracing walk can cross), while a branch with two flanks is entered from
one and left by the other, degree 2 throughout. So the wall loop itself detours around every branch:

    loop = ∂( P \ (branches ⊕ spacing/2) )      P = region inside the wall centerline

A boolean, not a router. The bead keeps its usual position (half a width from the surface) and the
skin stays closed: the two flanks sit one spacing apart and are one width each, so together they
cover the mouth they opened (verified — mouths measure one width median, never above two, which is
the exact coverage limit). Files: `src/libslic3r/WallFusion.{hpp,cpp}`,
`PrintObject::fuse_lightning_into_walls()`, called inside `prepare_infill()` between
`combine_infill()` and `generate_wall_ribs()` — the one window where the trees exist (built in
`bridge_over_infill`), the fill surfaces are final, and the rib planner has not run. The fused loop
is not a new entity: the existing outer loop is reshaped, so role, flow, seam and the
overhang/bridge segmentation of the untouched stretches survive by construction; the new flanks
take the dominant path's role — they are wall, not overhang (trees stack: 99.7% of the flank
length has material directly below, same as the outer wall), and a flank that really hangs is
caught by `detect_overhang_wall` like any other.

Editing a perimeter from inside `prepare_infill` has two consequences, both learned the hard way
(2026-07-26, stool). The option invalidates **`posPerimeters`**: with `posPrepareInfill` only,
switching it off re-ran the fill against walls that were still fused and printed the tree twice,
once as wall and once as infill (+5.6% material). And every fused island is recorded in
`Layer::wall_fused_islands`, so `FillLightning::Filler` drops the wall lining there: the fused loop
IS the ring, while a lining would trace the outline of each carved gorge, one more bead beside
every flank.

Gated on Lightning + `wall_loops = 1` (the gorge is one spacing wide — a second concentric loop has
nowhere to go, and a scanline pattern would cut the island into one cell per chord); outside that it
falls back to the normal infill rings, which `continuous_path_infill_ring_always` can force on every
layer. Rules, all in the geometry: extend roots to the wall centerline (or the gorge never opens);
clean up the interior only and put the perimeter collar back (the opening run over the whole region
eats stretches of wall); keep two mouths at least two widths apart.

**All or nothing, per island.** An island whose whole tree the wall absorbs gets NO sparse infill:
the surface is dropped, not carved. Leaving it there made the single-path connector walk the outline
of every gorge — 93% of the leftover fill ran 2.3 mm from a flank and supported nothing. That is
also why the fusion refuses nothing any more: what it will not take, nobody prints. Branches are
never pruned (`prune_length = 0`; `GINGER_FUSION_PRUNE_W` is an experiment knob, and any value above
zero puts the island's fill back), and a root that lands too close to one already taken is demoted,
not dropped — it keeps its material as an inner ring for the rib planner. Asking the generator for a
tidier tree is not an option either: its own prune length is the 45° overhang budget (one layer
height per layer), so a twig it kept is a twig something above stands on. Non-pinching comes for
free: the caller takes every curve the boolean returns instead of assuming there is one.

Which means the boolean has to run on the island's whole **ExPolygon**, not on its outer loop: every
ring is wall, so a branch rooted on a hole opens its gorge there (the stool's base is an annulus
with spokes — with the outer loop alone, 26 layers of 527 still printed sparse), and the rings that
come back REPLACE the island's whole loop set, two of them having possibly merged into one (a branch
bridging a hole to the outer wall) or one having split. A branch that reaches no ring at all — the
lone stub under a top shell, whose root is on the solid/sparse interface in the middle of the island
— punches a hole instead: the island comes back with one more ring, for the rib planner to weld.
That is the last 10 layers, and the reason the stool now prints **zero** sparse on all 527.

**Nothing may float.** Whatever the tubes leave unconnected to a wall comes back as a closed ring in
the middle of the island, and a 13 mm ring (a 3×5 mm dot) is below what the rib planner can weld, so
it prints on its own between two travels — 45 of them on the stool's layer 7. Two ways in: a tip
that stops just outside `root_reach` (the tree ends where the fill boundary is, not where the wall
is: median 8 mm short) and a root R9 has just demoted. Both are linked — to the neighbouring branch
when one is nearer than the wall (no second mouth, R9 still honoured), to the wall otherwise. The
components are found by mutual tube proximity, tested in **both** directions: a child branch ends
*on* its parent, and the parent has no vertex there, so a one-way test leaves whole sub-trees adrift.

**Slivers out of the boolean (2026-11-14, exhaust flange).** The rings the fusion returns never went
through the sliver rule of `PerimeterGenerator` (loops shorter than 4 beads dropped under `wall_ribs`),
and where a mouth meets the perimeter collar the boolean can leave a ring of a millimetre or so. It
became its own loop in the walk: the head stopped, printed 0.35 mm of it and came back (`;_ERS_PATH`
loop of 3 segments) — 73 travels over 36 layers of the flange at 1 wall, none with the fusion off. The
returned rings now go through the same rule (same threshold, same gate) before they are matched to the
source loops. Flange, 1 wall + fusion, no shells: 189 → 100 travels, layers printed as one path
234 → 277 of 306, volume and time unchanged.

**Point budget.** The gorges are wall, and wall is walked by the rib planner, the seam, the cooling
and the G-code writer, so their tessellation is not free. Clipper's default arc tolerance is
*relative* — 1/500 of the radius, i.e. 0.0035 mm on a pellet bead — and the boolean adds its own
points along the straight stretches, so the rings used to carry fourteen times the detail the user
asked for: +96 k moves and +5.2 MB of G-code on the stool. The tube offsets now take an explicit arc
tolerance and the rings come back Douglas-Peucker'd (never `simplify_polygons`: that re-runs Clipper
and would change the topology the caller is about to match). The tolerance is the print `resolution`
**clamped to spacing/500**, and the clamp is the whole point: simplifying all the way to 0.05 mm
buys 21% fewer moves and costs 14 min of print, because the gorge tip stops being a turn and becomes
a corner the motion planner brakes for. At the clamp: −10% moves, −2.7 MB, estimate unchanged.
`GINGER_FUSION_RES_W=<n>` scales it.

The layer loop is `tbb::parallel_for` — one layer never reads another (undo record, fused-island
census and fill surfaces all belong to the layer, the Lightning generator is only read). Together
with the point budget: fusion 1290 ms → 224 ms, whole slice 9.9 s → 7.8 s against 6.3 s with the
fusion off. Note that slicing is **not** reproducible run to run, fusion or no fusion — not caused
by the parallel loop, and worth knowing before diffing two G-codes. One cause is fixed (the `rand()`
that decided the Lightning polyline decomposition, now a hash of the node position); a second one is
still unlocated, in the surface classification inside `prepare_infill`. See [[Wall fusion]] in the
glossary for what has been ruled out.

Price: **2 mm of bead per mm of branch** — and, measured end to end on the stool, that is a wash:
4118 g against 4120 g with the fusion off, +25 min (wall speed instead of infill speed).
Debug: `GINGER_FUSION_DEBUG=1` → `[FUSION]`, `complete=` counts the islands left with no fill;
`GINGER_FUSION_PROFILE=1` → `[FUSION-PROF]`, per-stage CPU against wall clock.

---

## 3. Wall connectivity — ribs (`wall_ribs`)

Key renamed 2026-09-26 (from `continuous_path_wall_ribs`, before that `single_path_wall_ribs`; both
load through `handle_legacy`) and no longer gated on the routing: the ribs are the wall-side
analogue of `connect_infill` and work with Minimum travels off too (knee: −16.3 m, −123
retractions). The seam inside the rib is its own option, `wall_rib_seam` (default on), and the
drop of wall loops shorter than 4 beads (`PerimeterGenerator`, the planner's `too_short`
threshold) follows `wall_ribs` as well.

Multiple wall loops of one island (outer + holes) are merged into ONE closed walk by inserting
*ribs*: two link segments staggered by one bead (fused flanks, never a doubled centerline),
each spliced loop cut open for one stagger — the automated version of the "micro cut" a user
would model in CAD. Files: `src/libslic3r/WallRibs.hpp/.cpp` (planner spec lives in the
header comments), `PrintObject.cpp::generate_wall_ribs()`, consumed in
`GCode.cpp::extrude_perimeters()`.

Principles (all downstream of D1/D4):

- **Every closed loop of the island is a candidate.** Single path is a *chain of features*,
  not a uniform path: loops are never partitioned by role/width/flow (the old exact-equality
  grouping put every Arachne variable-width loop in its own group — no ribs at all on the
  fantome). The rib's own scalars (stagger, corridor, buttress width) and the link flow at
  emission come from the DOMINANT (longest) source path — never from whatever short special
  stretch a loop happens to start with.
- **Per-layer Prim.** The walk is planned per layer: `loops − 1` ribs (minimum spanning
  tree). The rib count changes only when the geometry's topology changes.
- **Obstacle field, live** (`rib_segment_conflicts`, exported in `WallRibs.hpp`). A link
  axis must not CROSS any foreign bead anywhere (own curves are exempt only within one
  stagger of their attach), and must not RIDE any bead: centerlines parallel closer than
  0.9 width for more than one stagger is the D2 interasse violation — invisible to segment
  intersection, caught by sampling. The field is rebuilt at every splice: the growing walk
  (cuts and inserted links included), the not-yet-spliced loops, and the island's OPEN
  printed beads (Arachne thin-wall multipaths, `extra_obstacles`). The buttress descent
  applies the same test (ride walk = own, everything else foreign).
- **Columns.** Each rib re-anchors on the previous layer's attach pair while the geometry
  still allows it (bead-overlap reprojection test) → ribs stack into self-standing columns.
  Drift budget per layer = half a bead capped at ONE layer height (~45° lean). Column
  memory is per island and superseded zone by zone: an island whose plan was accepted claims
  its zone; corpses elsewhere carry over (across rib-less layers and founded-failure drops)
  so the near-dead re-founding always sees them.
- **Foundation buttress.** A rib that must start with nothing below grows a lightning-style
  stub chain downward through the *walls*: each layer's stub is 0.5 bead shorter (the
  self-support step), the chain ends on real material (solid shells, the bed) or melts back
  into the wall. Works over true void — sparse is never assumed to support anything.
- **Corridors.** Rib footprints are carved out of the fill surfaces so nothing else extrudes
  across a rib bead.
- **Mixed-role loops merge like any other.** The emission re-attributes every merged segment
  to its source path (role, flow, width, height — the complete `ExtrusionPath` attribute
  set), so a bridge stretch inside the walk still prints as a bridge. Whether a rib may stand
  somewhere is decided by the support/foundation tests alone — never by the role under the
  attach (a loop-level role veto used to kill healthy columns 200 mm away from the offending
  bridge segment).
- **Placement cascade** (in order): yesterday's column → near the dead column → supported
  positions (on yesterday's rib/wall/solid) → foundable positions (buttress dry-run) → drop
  with a counted reason. **Free re-founding exception**: the near-dead preference exists to
  buy self-support (standing on yesterday's rib corridor); when the column died and a
  candidate stands on REAL material (solid/walls), the shortest such candidate wins outright —
  a whole feature dying at once (engraved text) must not capture the re-founded rib into a
  long chord across the part.

**Flaring walls: drift along the rib, the dead column's axis, stub clearance (2026-10-10, poppot, "se ne
creano due").** The planner placed one rib per layer; the extra "ribs" were buttress chains. (1) The reuse test
budgeted the whole endpoint motion against max_drift (1.30 mm): on a wall flaring at 45° the motion is almost all
ALONG the rib (it gets longer, it does not lean) and the column died on a coin flip (1.31 mm), was re-founded 17-38
mm away and its buttress grew ~19 layers next to the column still printing. Now the motion is split on yesterday's
link axis: perpendicular <= max_drift (the lean), along-axis <= 2 max_drift. (2) The re-founding scan (q on the
loop, nearest p on the walk) never produced the dead link's own axis on a wavy wall: yesterday's link reprojected
onto today's walls is now tried first, and wins without foundation when supported. (3) The buttress conflict test
treated the whole merged walk as "own" (it contains the opposite hole loop through the column) and exempted own
curves near the tip: the stub tip re-extruded the opposite wall (42 mm). Now the tip keeps one stagger from every
bead except the wall under the foot; otherwise that layer's stub is shortened. Poppot plate 2: one rib on every
layer (was 3 bead pairs on L3-L21), column A L1-L307, hole-wall double centerline 42 -> 0, stubs in the air 25 -> 0;
plates 3/4 unchanged; matrix and knee unchanged but for knee_ribs (-0.2 m travel).

Debug: `GINGER_RIBS_DEBUG=1` → `[RIBSTAT]` per layer (loops / candidates / spliced /
anchor_reused / founded / drop reasons) — the tool for "why is this hole not connected".

---

## 4. Overhang management

- **Layer height is the overhang knob.** Bead width is fixed by the nozzle; the printable
  overhang angle scales with `atan(width_step / layer_height)`. Lowering layer height (also
  locally, via adaptive layer height) is the primary way to attenuate overhangs on pellet.
- **Bridges live inside walks.** Bridge/overhang stretches keep their role, speed, fan and
  flow through any rib merge (see §3) — the classifier's segmentation survives single-path.
- **Buttresses are engineered overhangs**: the 0.5 bead/layer regression *is* the printable
  overhang ratio applied to a growing stub.
- **Design-time check**: the "Print check" gizmo (dado/DfM_UI branch) analyses the mesh for
  thin walls (1×/2× bead) and paints overhang gradients before slicing.

---

## 5. Flow continuity — pellet screw law (ex pellet ERS)

See `EXTRUSION_DYNAMICS.md` (model, saturation, identification protocol) and the ERS section
of `GLOSSARY.md`. DFM consequences used throughout this codebase:

- (removed 2026-10-20, replaced by the pellet screw law — GLOSSARY › Pellet screw law)
  `pellet_ers_mode` extended rate smoothing **across gaps** (travels/retracts), tagged
  `;_ERS_RAMPUP/RAMPDOWN/STEADY` in `PressureEqualizer.cpp`.
- Re-emitted feedrates are quantized at **0.1 mm/s** (upstream Orca uses 1 mm/s — mm³/s-scale
  flow error at pellet cross-sections).
- With the screw law on, the seam belongs to the law (restart + coasting + exit): scarf seam,
  wipe on loops and wipe before external loops are taken over (off), see GLOSSARY › What the law
  takes over. Seam placement still matters: a restart in a sharp concave corner concentrates the
  start material there (lettering "G", 2026-10-30).
- Fewer path pieces (D1) means fewer ramps: single-path is also a flow-quality feature. Every
  travel eliminated removes one decompression/recompression cycle and one ERS transition.
- Calibration: the per-layer Parameter Sweep (`Calib_Param_Sweep`, also headless via
  `--sweep "key:start:end:step"`) sweeps a calibration key along Z. Supported keys are the
  `calib.hpp` sets: screw-law knobs (`screw_law_restart_scale`, `screw_law_coast_scale`), retraction
  (`retraction_length/speed`, `deretraction_speed`, `retract_restart_extra`) and wipe
  (`wipe_distance`, `wipe_speed`); anything else is rejected at parse.

---

## 6. Cooling constraints

Volume-based cooling (h² × k model, see `GLOSSARY.md`) sets layer times from section volume:
small cross-sections need long layer times. DFM guidance: section area, not height, is the
schedule driver — massive short parts cool layer-bound, thin tall parts print speed-bound.
`cooling_time_per_cross_section` is the profile knob.

---

## 7. Debug tooling index

| Env / tool | Output | Use for |
|---|---|---|
| `GINGER_SINGLE_PATH_DEBUG=1` | `[SPEXACT] [SPWELD] [SPBRIDGE] [SPDEVIATE] [SPOPEN] [SPCUT] [SPDEFECT] [SPVIRT] [SPQPICK] [SPQ4] [SPGORGE] [SPHOOK]` | sparse single-path decisions per island. `[SPOPEN]` also reports `dentro_isola=%`: 0 % on a mouth that lies on the contour means the collinear-degenerate case, not a bridge over air |
| `GINGER_SP_CLOSE=1` | `[SPCLOSEM]` | opt-IN, default OFF: mouth closure by boundary rails (see GLOSSARY) |
| `GINGER_SP_DUMP=1` | `[SPDUMP]` | per-position dump of the exact solver's chosen selection |
| `GINGER_SP_INJECT=1` | — | opt-IN: inject a crossing chord when the weave finds no crossing |
| `GINGER_SP_TIE=max|off[:mm]` | — | flips (or disables) the intermediate-pass arbiter: which of two equal-cost 4-flip quads wins, by wall walked. Default prefers the LEAST wall (see 2.4b) |
| `GINGER_SP_TIEDBG=1` | `[SPTIE]` | re-enumerates the candidates matching the winner's (pieces, blocked, defects) and prints the three shortest mouths with their wall walked: tells a real tie from a race won by a few mm |
| `GINGER_ML_DUMP=<layer_id>` | `[MLDUMP]` | the four stages of connect-before-multiply for one layer (rows in, centerline, opened, widened, spliced) as raw polylines: says WHICH stage introduced a difference |
| `GINGER_SP_LONG=1` | `[SPLONG]` | every emitted segment longer than 30 bead widths, with the edge that produced it (frammento / arco / virtual): tells a pattern chord from one of our connections when beads show up in mid-air |
| `GINGER_SP_PROFILE=1` | per-phase timings + Clipper call counts | where the connector spends its time |
| `GINGER_RIBS_DEBUG=1` | `[RIBSTAT]` per layer + emission drops | wall rib planning census |
| `GINGER_FUSION_DEBUG=1` | `[FUSION]` per island and per object | wall/lightning fusion census (roots, gorges, pruned branches, dropped roots, extra loops) |
| `GINGER_FUSION_PROFILE=1` | `[FUSION-PROF]` per object | fusion cost per stage (CPU, summed over threads) against the wall clock |
| `GINGER_FUSION_PRUNE_W=<n>` / `GINGER_FUSION_NOCARVE=1` / `GINGER_FUSION_NOREPLACE=1` | — | fusion bisection: R3 threshold in wall spacings (default 0), skip the gorge carve, skip the loop replacement |
| `GINGER_FUSION_RES_W=<n>` | — | scales the fused rings' simplification tolerance (default 1 = `resolution` clamped to spacing/500; 0 = no simplification) |
| `GINGER_DETERMINISM_PROBE=1` | `[DET]` per step, per object | why two identical slices differ: hashes slices/perimeters/fill surfaces/rib plan/fills after every pipeline step, ordered **and** commutative, so a permutation is told apart from a geometric change. Slice twice, diff the streams, first differing line names the step |
| `GINGER_SPCUT_Z=<z>` | per-hole detail near one z | racetrack cut inspection |
| `GINGER_LN_POCKETS=0` | — | opt-OUT (default ON): Lightning `ml = 2` single path built Cura-style from AREAS. Band = trees offset by ±spacing/2; pockets = sparse area minus band; the pocket boundaries are the printed rings (tree rails + wall lining, closed by construction), then `single_path_splice_loops` merges adjacent rings. Replaces multiline_fill + crop + connector for those islands. The sparse-area boundary is used as is: it already IS the lining axis (pulled in half a spacing less the overlap), unlike Cura's inner_contour (wall flank), so no further inset — an inset detached the lining from the wall and erased every arm narrower than a spacing (knee −14 % sparse) |
| `GINGER_LN_OPEN=1` | — | with pockets: morphological opening of the area by half a bead (`offset2_ex`) so arms narrower than one bead get no pair of overlapping rails (knee: doubled sparse 9.3 % → 1.9 %, but −13 % sparse and travel 2.5 → 7.3 m). Not default |
| `GINGER_LN_DEBUG=1` | `[LNISLE] [LNISLEC] [LNISLEH]` every expolygon entering the Lightning filler (bbox, tree count, contour); `[LNPOCK] [LNTREE] [LNBAND] [LNINNER] [LNAREA] [LNRING]` per pockets island | pockets bisection. Coordinates are in the OBJECT frame (G-code is in the bed frame); parallel threads interleave stderr — split lines on the `[LN` tags |
| `GINGER_SP_SEAM_LOOKAHEAD=<w>` / `GINGER_SP_TOUCH_W=<beads>` | `[SPHOOK] seam ...` | wall seam choice with ribs (2026-09-06): candidates = this layer's rib anchors, the upper layer's rib anchors, the infill entry nearest the head; cost = arrival travel + infill hook + w x distance to the nearest upper-layer rib anchor (default w = 0.01: travel first, the rib as tie-break; w = 1 was 14.9 m of layer-change travel on figure plate 3, 0.01 gives 8.5 m). TOUCH_W = suspension contact reach in beads (default 12; cluster hops stay at 4) |
| `GINGER_SP_PROFILE=1` | `[SPPROF]` `[SPFILL]` `[SPLN]` `[SPTIME]` | wall-clock per phase, dumped at exit: connector phases (FillBase.cpp) and, since 2026-09-08, the G-code export: do_export, perimeters (incl. the seam plan), routed emission, build_tour, support. The ring scan also breaks down into `splice_gather` / `splice_order` / `splice_corners` / `splice_merge_build`, plus the counters `cand` (candidates ranked), `banda` (in the band, where the corner criterion applies) and `affollamento_valutato` (crowding actually evaluated). Figure plate 3: 55 s total, export 13 s of which seam plan 2.9 s; fill stage 5.5 s of which `splice_ring_scan` 3.1 s (thread time) |
| `GINGER_SP_ROUTEDBG=1` | `[ROUTE]` | routed infill emission: per suspended unit (loop or open path) vertices, contacts, units left; `tour di N maggiori`, `piano seam` (planned start, cost), `tour pianificato riusato`; for z < 3 mm also the distance of every remaining unit from the current sweep |
| `GINGER_SP_TOUR=0` / `GINGER_SP_TOUR_SEAM=0` / `GINGER_SP_EXTENT_W=<beads>` / `GINGER_SP_DEPTH=<n>` / `GINGER_SP_CHANGE_W=<w>` / `GINGER_SP_PLAN_K=<n>` | - | routed infill (2026-09-07): back to greedy order of the majors / seam not planned by the tour / extent (end-to-end distance) above which an open path or monotonic collection is a major instead of an absorbable contact (default 24) / nested suspension depth (default 1 = none; 4 measured worse) (all read once through `SinglePathEnv` in GCode.cpp; the atomic-collection suspension was removed after measuring solid->solid 5.9 -> 47 m on the knee) |
| `GINGER_LN_NOSPLICE=1` / `GINGER_LN_ISLAND=n` | — | pockets bisection: skip the ring merge / island given to the splice: 0 none (110 links across internal walls on figure plate 3), 1 verbatim, **2 default** = grown by 0.1 w as a pure BARRIER (`barrier_only`: containment of every link, no 3-stagger cap, no gorge attach, no retrace scan), 3 grown with every splice rule (1092 units vs 884, +2.4 m travel) |
| `GINGER_SP_NO_ORS=1` / `GINGER_SP_ORSDBG=1` | `[SPORS]` | skip / trace the short retracing-run offset pass (see 2.3) |
| Headless slice | `Ginger-Slicer.exe --slice <plate> --outputdir <dir> project.3mf` | verify slicing changes without GUI (3MF must embed settings) |
| `GINGER_SP_PROFILE=1` | `[SPSTAGE]` `[RIBPROF]` `[PEPROF]` | the rest of the pipeline: per-stage times taken on the determinism-probe checkpoints (they already sit between the steps of `prepare_infill`), the rib planner broken down (gather, plan, `link_allowed`, `can_found`, buttress, carve, plus how many containment tests the per-island memo served) and the pressure equalizer (parse, sweep events, pellet segment scan, adjust, output) |
| `GINGER_SP_HYST=1` | `[SPRING]` | ring scan, one block per merge: rings, candidates, band, corners per ring, links of the layer below, then the first six candidates ACTUALLY tried (class, value, distance, midpoint) and the `SCELTO` line. `sp_lab/link_drift.py` reads it to check that the links stay in a column between layers (stool: 828/828 = 100 %) |
| `GINGER_DEMOTE_DEBUG=1` | `GINGER_DEMOTE` per layer (stdout) | internal solid demotion: internal solid ExPolygons, how many are wider than the threshold, how many touch the top, how many are demoted, and a width histogram in beads (<= 0.5, 1, 1.5, 2, 3, more) |
| `GINGER_TOPMERGE_DEBUG=1` | `GINGER_TOPMERGE` per layer | top / solid grouping: fills with the top role and their ExPolygon count before -> after the union. One fill = top and solid are grouped; an unchanged count = the regions do not touch |
| `GINGER_TOPSPLICE_DEBUG=1` / `GINGER_TOPSPLICE_ENDS=1` | `[TOPSPLICE]` / `[TOPENDS]` | concentric top splice: rings in -> out, closed and open / the ends of the open input beads (pairs that coincide are one bead broken at a branch point) |
| `GINGER_TOPSPLICE_LINK=<pitches>` | — | concentric top splice: link ceiling in ring pitches (default 1.5; above 3 changes nothing, the splice caps a ring-ring link at 3 staggers) |
| `GINGER_LN_GENDBG=<layer_id>` | `[LNGEN]` | Lightning generator, one layer: per tree, the branches longer than 20 mm after propagation from the layer above, after the new trees and after the root reconnection |
| `GINGER_GRID_TRANSPOSE=1` | — | A/B, grid only: turns the odd-layer transpose back on (off by default: it left the inner rail of a pair without support every other layer) |
| `GINGER_GRID_INTERLOCK=1` | — | A/B, grid only: interlocks the nodes on odd layers (`grid_interlock_nodes`) |
| `GINGER_SP_FRAG=1` | `[SPFRAG]` | chords entering the connector: count, the six shortest and the longest |
| `GINGER_SP_TRAIL=<z>` | `[SPTRAIL]` | every side walked by the connector on the layer at that z (intermediate pass included) with the points it added |
| `GINGER_SP_RANK=<mode>` | — | order of the connector selection criteria: 0 (default) pieces, blocked, defects, hysteresis, mouth; 1 pieces, defects, hysteresis, blocked, mouth; 2 hysteresis first; 3 pieces, hysteresis, blocked, defects, mouth; 4-6 also weigh the new bead over air |
| `GINGER_SP_PREVFIRST=1` | — | A/B: in the 4-flip quad choice, continuity with the layer below comes before blocked gaps (accepts a doubled bead to keep the chord in place) |
| `GINGER_SP_NO_SPLIT=1` / `GINGER_SP_SPLIT_STICKY=1` | — | rule D (split a row whose inner vertex lies within half a bead of the reduced contour): off / with hysteresis (a corner split on the layer below stays split while within 2 eps) |
| `GINGER_SP_GRAZE_ENDS=1` | — | A/B: old behaviour, a grazing run that reaches the guard of a row end is moved too |
| `GINGER_VW_DEBUG=1` | `[VWBROKEN]` | every variable-width path whose widths do not match its points (it is printed at the nominal width) |
| `--sweep "opt:from:to:step"` | per-layer swept G-code | parameter calibration prints |

### 7.1 Ring-scan cost (2026-09-08)

`single_path_splice_loops` ranks a lot of candidates to pick one link: 7.4 M on figure plate 3
for 1279 merges, 3.2 M on the stool for 831. Four changes cut that in half **without moving a
single link** (knee, stool and LN80 byte-identical G-code, plate 3 within its run-to-run noise
— lightning is not deterministic run to run, so its output cannot be diffed):

- **the candidate gather runs in parallel**: the fill is sequential per layer (the link
  hysteresis chains each layer to the one below), so the other cores sit idle. The candidates of
  one ring pair do not depend on any other pair, so the pairs missing from the cache are computed
  with a `parallel_for` and inserted afterwards in enumeration order — same `rcands`, same
  decisions. Under 8 missing pairs it stays sequential. On the 60 % density case: gather 43.7 →
  26.3 s, slice 92 → 79 s.
- **per-ring caches keyed by the stable ring id** (samples, bounding box, corners). They used to
  be rebuilt per PAIR and per radius window; the id changes only for the ring that a merge
  rewrites, so everything else survives the pass.
- **bounding-box prefilter**: two rings farther apart than the current radius cannot contribute
  to the window, so the pair is skipped before sampling.
- **only the band is sorted**. In the band lands 3 % of the candidates (216 k of 7.0 M on plate
  3) and the trial loop almost always consumes the first one, so the two cascaded `stable_sort`
  over everything are gone: the band keys are sorted, the rest stay indices and are materialised
  in blocks with `nth_element` if the loop ever asks for them. The order is
  (class, value, distance, enumeration) — a total order, identical to what the two sorts gave.
- **crowding is lazy and the corner distance is pruned**. Crowding (a third ring within 1.5 beads
  of the link) only pushes a candidate to the tail of its class, so it is evaluated on the
  candidates actually tried: 20 k instead of 225 k on plate 3. Corners are kept sorted by x and
  the nearest one is found by walking outwards until the x gap alone beats the best — the same
  minimum, a fraction of the distances. Note the original criterion silently ignored crowding
  when a candidate had NO corner at all (`(crowded ? 1e12 : 0) - DBL_MAX` is `-DBL_MAX` either
  way, the smooth lightning pockets); the flag in the key keeps that behaviour.

Fill stage: plate 3 7.3 → 5.5 s, knee 4.9 → 4.0 s, stool 3.9 → 2.3 s. Inside the scan, ordering
fell from 2.8 s to 0.4 s (plate 3) and gathering is now the dominant half — each sample still
pays a heap allocation inside `all_lines_in_radius`, which is the next target.

**Race in bridge_over_infill's lightning section (2026-10-14, night test; upstream code).** The parallel loop over
layers read the lower layer's stInternal surfaces while the lower layer's own thread moved them into the backup,
copied them back, removed and re-added them: G-code differing run to run on figure_production (plate 1: 9 distinct in
30), an abort "vector too long" under load and a 0xC0000005 crash (~1 in 25) - the historical "figure headless
segfault". Now a read-only pass first collects, per layer, the lower layer's lightning sparse from the ORIGINAL state,
then the modifying pass touches only its own layer (and reads `surfaces_by_layer` with `at()`). figure p1/p2/p3: 102
runs, 5 at a time, one G-code per plate, no crash; all other projects and the matrix byte-identical.

**Link hysteresis vs the parallel surface fill (2026-10-08, sedile racing).** Since the surfaces of one layer are
filled in parallel (2026-09-10) the "links of the layer below" set (`s_links_prev`, FillBase.cpp) was swapped by
`single_path_splice_begin_layer` from inside the rectilinear and lightning fillers, i.e. INSIDE the parallel
region; the concentric top/bottom never called it and read the set before or after the swap depending on thread
timing (links of the layer below or of two layers below), without the lock while another thread cleared it — a
data race, ~1 slice in 7 different on the sedile (top surface at L531-533). Now: one swap per layer at the start
of `Layer::make_fills`, before the parallel fill, and none in the fillers; `single_path_splice_start_object`
(PrintObject::infill) clears the sets per object and switches the hysteresis on only when the layers are filled
in sequence (with parallel layers there is no "layer below" yet: the rule without one applies, far from corners).
The hysteresis is switched off again when `PrintObject::infill` leaves the fill, also when the fill throws
(slicing cancelled): the next slice's bridge-over-infill anchoring pass runs the same fillers on many layers at
once before that point, and must splice without the links of the last layer filled.
The split candidates of the concentric top fuse twice: their links are captured apart
(`single_path_splice_capture_links`, thread-local) and only the kept candidate's are recorded.

### 7.2 Where the rest of the slice goes (figure plate 3, 2026-09-08/09)

Same plate, measured with the profilers above: **37 s → 26 s**. What moved and what is left,
in order of size:

| stage | before | after | what happened |
|---|---|---|---|
| G-code export | 11.6 s | 4.8 s | the pressure equalizer was 10.7 s of it. The TBB pipeline is `serial_in_order`, so its slowest filter is the ceiling. Its two passes walked ALL 42 extrusion roles for every pair of lines inside a 128-line sliding window, but the roles with a rate already seen are at most one: a pass lights one at the start and the body only ever assigns roles that are already lit. Iterating the mask of live roles keeps the visit order and drops 41 comparisons out of 42 |
| fill (`make_fills`) | 7.3 s | 5.5 s | ring scan, see 7.1 |
| wall ribs | 3.9 s | 3.1 s | `link_allowed` (is the link inside the part's section?) is a Clipper difference against the whole section, 146 µs a call. It is a pure function of the two ends and the layer's `lslices`, and Prim re-offers the same candidates every round: a per-island memo serves 30 % of the calls, and a bounding-box prefilter skips sections that cannot contain the link |
| bridge_over_infill | 2.7 s | 2.7 s | upstream, untouched |
| perimeters (incl. slicing) | 2.0 s | 2.0 s | untouched |
| curling estimation | 1.2 s | 0.0 s | `estimate_curled_extrusions` fills `layer->curled_lines`, and the only reader is the curled-edge slowdown inside `estimate_extrusion_quality`, all of it under `if (slowdown_for_curled_edges)`. It ran even with that slowdown off, which is this plate's setting |

On lightning-heavy parts the export is dominated by the router instead: on the knee (22 s total)
`process_layer` is 9.4 s, of which the seam plan 4.0 s (K starts, one tour each) and the routed
emission 4.7 s. That is the next place to look, together with the ring-scan gathering.

**The output is not reproducible on lightning parts, full stop.** Measured: plate 3 gives a
different G-code on two runs of the SAME binary (97 k motion lines), and so does the knee (2772
lines) — even though the knee had come out identical on five consecutive builds before that.
Lightning is the known source, and the path depends on thread scheduling. So:

- **Byte-for-byte A/B only on the grid parts** (stool, LN80). They are stable and they are the
  reference used by every timing commit here.
- On lightning parts compare aggregates — travel, line counts — against the run-to-run spread of
  the same build, and never conclude from a single differing run. Two rounds were lost here to a
  "regression" that was only the knee rolling a different set of trees.

### 7.3b Build traps on this machine (2026-09-19)

Three of them, all paid for at least once.

**Stale objects after an interrupted build** (found by the peer session, then narrowed down by
it). The first shape of this was wrong and is worth keeping as a lesson. Adding a member to
`PrintRegionConfig` compiled clean and then segfaulted at 71 % of the slice, inside
`Detect overhangs for auto-lift` — untouched code, two files modified — and deleting the objects
older than the header fixed it. The obvious rule followed: *a change to the size of a config
struct needs a forced rebuild*. That rule is too strong.

Measured afterwards, from a healthy build state, taking the two keys out of the struct and putting
them back: **292 files rebuilt in each direction, both slices fine**. And the dependency is
recorded — decoding `CL.read.*.tlog` (UTF-16, which is why grep finds nothing in it) lists **98
units that read `PrintConfig.hpp`, `ToolOrdering.cpp` among them**. So MSBuild knows; that morning
it did not use what it knew.

The likely mechanism, **not reproduced**: an interrupted build leaves the `.tlog` incoherent, and
without that information MSBuild falls back to comparing `.cpp` against `.obj`, which a header-only
change never trips. Interruptions had happened — a killed task on one side, `C1060` with surviving
MSBuild nodes on the other. Objects from 25 August that had survived dozens of header changes fit
that story.

So the rule to follow:

- **Normally, trust the incremental build**, including when a config struct changes size.
- **After a build that was interrupted or died halfway** (killed task, `C1060`, `LNK1104`,
  MSBuild nodes left alive), force the next one: that state can be poisoned silently.
- **The symptom**: a crash far from what you touched, in code you did not modify, after a clean
  compile.

The blunt fix deletes everything older than the header, which overshoots: most objects do not
include it. Today there are 110 objects older than `PrintConfig.hpp` and only **one of the 98 that
actually read it** (`SVG.cpp.obj`). The precise check intersects the two — decode the tlogs, keep
the units that read the header, compare their object timestamps — and the blunt one stays as the
repair:

```bash
H=$(stat -c %Y src/libslic3r/PrintConfig.hpp); find build/src -name "*.obj" ! -newermt "@$H" -delete
```

Adding values to an enum stays safe — the size does not move. And this is still why the router's
plan lives in file statics instead of members of `GCode`: touching `GCode.hpp` rebuilds half the
project.

**The GUI holds both the DLL and the EXE.** With GingerSlicer open, the link fails with `LNK1104`.
Renaming `GingerSlicer.dll` out of the way is not enough on its own — `Ginger-Slicer.exe` is
locked too. Rename both, and after the build check that both files exist and are new, not just
the DLL.

**Filter the build output for every shape of error.** `cmake --build … | grep` hides the build's
exit code behind grep's, so the filter is the only thing standing between a failed link and a
wrong measurement. `grep -iE " error |LNK[0-9]{4} "` catches `LINK : fatal error LNK1104`, a
pattern like `LNK[0-9]{4} error` does not.

### 7.4 What the continuous path actually covers (2026-09-10)

A matrix over one part (`sp_lab/matrix.sh`, CLI overrides on the stool project, 277 layers;
`sp_lab/matrix_diff.py` compares two runs). Total air travel per configuration:

| holds (1.4–3.1 m) | breaks (60–526 m) |
|---|---|
| grid 1.42, triangles 1.42, cubic 1.47, rectilinear 2.92, alignedrectilinear 3.11, multiline 1 2.35, lightning ml 2 2.66 | concentric 61, zigzag 78, line 115, adaptivecubic 133, archimedeanchords 264, crosshatch 346, honeycomb 347, tpmsd 356, gyroid 366, 3dhoneycomb 373, hilbertcurve 526 |

With the continuous path switched OFF the same part travels 606 m, so on the second column the
feature is barely doing anything. Two more gaps, both measured:

- **multiline**: 1 and 2 hold (2.35 / 1.42 m), **3 does not** (24.9 m). On lightning only ml 2
  holds (2.66 m); ml 1 is 104 m and ml 3 is 70 m, because the pockets path is gated on
  `params.multiline == 2` and the others still go through crop + connector — which also costs
  6× the time.
- **walls**: 1 wall 1.42 m, 2 walls + ribs 18.5 m, 3 walls + ribs 52 m (89.7 m without ribs).
  The ribs are doing their job — wall→wall is only 2.2 m of those 52 — what breaks is the
  INFILL: 46.7 m of sparse→sparse. At 25 % density: 1 wall 5.2 m, 3 walls 31 m. See 7.5.

### 7.4b The three axes, measured apart (2026-09-19)

The peer session split the feature into two NEW keys — `connect_infill` (the infill is connected)
and `solid_infill_as_top` (the internal solid inherits the top's pattern, flow, speed and role) —
while `continuous_path_mode`, the key that already existed, now governs only the routing (order,
planned seam, wall bridge). On an existing project the two new keys are switched on by the
migration, so nothing changes for a file made yesterday.

That claim is now measured, not assumed: the whole matrix run on the build with the separation is
**byte-identical to the run on the build before it, on all 35 shared configurations** — including
`cp_off`, where "the old single switch off" and "both new switches off" produce the same G-code.

Each axis alone, on the stool (277 layers). **Metric: `sp_lab/all_travels.py`, column `aria`** —
the straight line from the last extruded point to the next one. Say which metric, because the three
available numbers differ and the gap is not noise: on `cp_off` the same file gives 605.90 m as the
sum of the moves that carry no E, 608.14 m as `aria`, and 638.96 m as `percorso`, the whole
non-printing path. The 33 m between the last two are the wipes, which walk back over what was just
printed and carry a negative E; `aria` is the metric used everywhere else in this document.

| configuration | travel (`aria`) |
|---|---|
| all three on (any normal row) | 1.44 m |
| connection only (`conn_only`) | 1.95 m |
| routing only (`route_only`) | 467.89 m |
| all off (`cp_off`) | 608.14 m |

The axes overlap, they do not add up: routing alone recovers 140 m of the 608, the connection alone
recovers 606, and together they land at 1.44.

On this part the connection does nearly all the work and the routing adds half a metre, because it
is one island with one wall: there is nothing to order. Routing is what pays on parts with many
islands and support, which is where it was measured in 7.2.

**The third axis is invisible on the stool** — `top_shell_layers = 0`, so there is no internal
solid for the inheritance to act on, and a row isolating it would be one more blind row. It is
measured where it acts, on the pair of shells rows, and there it is not free:

| 6 shells, concentric top | travel (`aria`) | fused patches | rings |
|---|---|---|---|
| inheritance on (`top_concentric`) | 14.48 m | 11 | 513 (432 closed) → 81 |
| inheritance off (`top_conc_nosolid`) | 7.84 m | 1 | 51 (43 closed) → 8 |

With the inheritance the internal solid becomes concentric and joins the top — 12 `Top surface`
sections instead of 1 top plus 12 `Internal solid infill` — and the fusion takes 513 rings down to
81, not down to 11. Those 81 paths are what the 6.6 m of extra travel pays for. So the cost is not
the inheritance itself but the rings the fusion cannot close: the same open-ring residue tracked in
the GLOSSARY. Turn the inheritance off and the concentric surface quality goes with it, so this is
a trade to make with eyes open, not a regression to fix blindly.

### 7.5 The multi-wall gap (2026-09-10)

Anatomy, measured on the stool at 3 walls. It is not fragmentation into many pieces and it is not
the rib planner: **every single layer has exactly one jump of ~163 mm**, alternating direction,
between two sparse-infill areas (277 layers, 279 jumps, median 167 mm, at most 3 in a layer). With
1 wall there is not a single sparse→sparse jump.

One layer, in print order: inner wall (320 extrusions), outer wall (316), inner wall (887), then
ONE sparse-infill section that contains the jump. The transitions around it are tight — 3 mm from
the last wall into the infill, 3 mm from the infill into the next layer — so the seam plan is
doing its part. What happens is that the walls eat the neck of the section: the infill splits into
two areas ~163 mm apart, and the router visits them one after the other with a straight travel.

The wall loop passes right next to both of them (the infill starts 3 mm from the wall). So the
travel is avoidable in principle: the wall walk would have to be **split** — walk the wall to the
first area, print it, resume the wall to the second area, print that, close the wall — which is
the suspension machinery already used for hole loops and single-bead spurs, extended to infill
units and to any distance. Today the wall is emitted whole, and only then the infill is routed:
by that time the head has no wall left to travel along.

**Closed (2026-09-11)**: the wall walk now suspends for infill units too, the same way it already
does for hole loops and single-bead spurs. Which units: among the planned tour's stops,
the closed loops within 12 beads of the wall whose incoming jump is long (over 8 beads) and worth
more than the detour. Then — and this is the part that matters — **the tour is re-planned without
those stops and the two costs are compared**: the move happens only if the plan improves by more
than the detour costs. With the estimate alone, stops with 8-22 mm jumps were being moved and the
re-planned tour came out worse (lightning ml 3: +1.18 m of travel). The cheap filter runs first
because re-planning an island with many units costs as much as a plan.

| | before | after |
|---|---|---|
| 3 walls + ribs | 52.08 m | 5.93 m |
| 2 walls + ribs | 18.54 m | 2.54 m |
| multiline 3 | 24.91 m | 4.11 m |
| rectilinear | 2.92 m | 1.96 m |
| alignedrectilinear | 3.11 m | 1.85 m |
| figure plate 3 | 39.4 m | 38.67 m |
| knee | 32.20 m | 31.88 m |

One wall stays byte-identical. Of the 33-configuration matrix, 27 are identical and 6 improved,
none got worse. (Before this, neither `continuous_path_infill_as_wall` nor
`continuous_path_infill_ring_always` changed anything: 52.08 m with either.)

Cost also scales badly with density: on the stool 5 % is 5 s, 25 % 13 s, 60 % 91 s (637 s before
the 2026-09-08/10 work). 100 % is out of the matrix, too slow to be worth the wall clock.

**Trap in the matrix itself (found by the peer session, 2026-09-16).** The stool project has
`top_shell_layers = bottom_shell_layers = 0`: the part is walls and sparse, nothing else. So any
row that varies a top or bottom pattern without forcing shells comes out **byte-identical to the
grid row** and measures nothing — three rows were doing exactly that — and the matrix never
reaches `FillConcentric`, so never the closed-ring fusion of a patch
(`splice_concentric_rings`) nor the top-pattern inheritance. The sparse concentric pattern is not
a way out: `pat_concentric` produces zero `[TOPSPLICE]` lines, the fusion does not run there.

The fix needs no new project: the CLI forces real shells on the same file, and the configuration
stays byte-reproducible (0 differing lines between two runs of one build).

| row | overrides | what it exercises |
|---|---|---|
| `top_monotonic` / `top_rectilinear` / `bottom_concentric` | `--top-shell-layers=4 --bottom-shell-layers=4` plus the pattern | real top and bottom surfaces |
| `top_concentric` | 6 shells + `--top-surface-pattern=concentric` | the closed-ring fusion: 11 patches, the largest `anelli=51 (chiusi=43) -> 8` |
| `top_conc_ml1` | the same plus `--fill-multiline=1` | the fusion on a different input geometry |

With those rows the whole 2026-09-08/16 work was re-checked against a build of the sources at
`d3befd050` (before the ring-scan rewrite): **0 differing lines on all five**, so the rewrite is
decision-invariant on the concentric branch too — verified, not inferred from aggregate counters.

### 7.6 Continuous path removed (2026-09-27)

`continuous_path_mode` no longer exists. After the 2026-09-19 split (7.4b) what was left inside it
was only order, and it was also at the wrong level: a *region* key read by two *layer* decisions
(support deferral, island tour) from whatever region had been applied last. Each part went where it
belongs (full map in the GLOSSARY entry "Continuous path mode"):

| part | now | level |
|---|---|---|
| infill router (one tour, suspensions) | `route_infill` (Strength › Infill) | region |
| wall seam, wall order and walk, island tour with look-ahead, deferred support, SeamPlacer model skipped | `seam_position = minimum_travels` | object |
| last wall hooked onto the infill, infill stops printed by the wall walk | both of the above (the plan asks the router where the infill starts; without the router the stops would print twice) | |

Migration: a file with the mode on loads with `route_infill = 1` and `seam_position =
minimum_travels` (the mode ignored the written seam position anyway: with it on, a loop without a
forced point fell into the SeamPlacer's safety net, which opens it where the head is — exactly
`minimum_travels`). The key is then erased. It stays defined only for that, is `nocli`, and the CLI
answers "Invalid option". One visible change: with Minimum travels the scarf is off on every loop;
under the mode it was off only on the pinned last wall and, on the other loops, applied without
the overhang check (the model it needs was never built).

**Verification — the whole matrix** (`MAT_NOCP` against `MAT_SPLIT`, 37 shared configurations):
30 byte-identical, including `cp_off` and `conn_only` rewritten with the new keys
(`--route-infill=0 --seam-position=nearest` is exactly the old `--continuous-path-mode=0` on the
stool, whose seam position is Nearest). The 7 differences are the 4 lightning rows (not
reproducible run to run, travel within noise: ln80_ml2 2.66 / 2.70 m) and `walls_3`, below.

The order axes measured apart, with the connection OFF (stool, `aria`):

| configuration | travel |
|---|---|
| all order off (`cp_off`) | 605.90 m |
| Minimum travels only (`mintravel_only`) | 602.98 m |
| router only (`router_only`) | 502.43 m |
| both (`route_only`) | 464.21 m |

They are not additive: most of the gain of the pair comes from the wall hooked onto the routed
infill, which needs both. On the knee, with everything else on, the router alone takes the travel
from 111 m to 42 m.

**The wall bridge printed the infill twice.** The two lists of the wall bridge (7.5, "closed
2026-09-11") were cleared only when a new plan started, so the next island reaching a walk without
a plan — the layer's first loop, an island without infill — re-printed the previous island's
stops, even the layer below's, at the current height. On the stool at 3 walls without ribs: 172
re-prints in 172 layers, **292 m of sparse printed twice** (sparse per layer 5000 instead of 3150
mm), 15.18 → 13.81 kg, 19h00 → 17h05; matrix `walls_3` 80.72 → 46.88 m. With ribs the merged loop
is one per island and the plan always precedes its walk, so the 7.5 table stays valid: `walls_3_ribs`
5.93 m and `walls_2_ribs` 2.54 m reproduce it exactly after the fix (both rows are in the matrix
now; on the stool the ribs are blind only at 1 wall — with 2-3 walls they merge the concentric
loops). Fix: both lists cleared at `extrude_perimeters` entry, `walked` also per region, and the
plan no longer clears `done` (every region's router needs it). See the GLOSSARY entry "Wall bridge".

**Lightning at ml = 1 does not hold, at any density** (LN80 project, 1 wall, no shells; one run
each, lightning is not reproducible, so read magnitudes):

| density | config | travel | units / layer | free ends in void | sparse | sparse doubled | filament | time |
|---|---|---|---|---|---|---|---|---|
| 40 % | ml 1, connect on | 86.5 m | 28.4 | 2261 | 390 m | 8.7 % | 5.07 kg | 7h59 |
| 40 % | ml 1, connect off | 147.3 m | 51.0 | 4413 | 156 m | 0.1 % | 3.98 kg | 7h22 |
| 40 % | ml 2, connect on | 2.7 m | 1.0 | 0 | 377 m | 0.0 % | 5.01 kg | 6h44 |
| 60 % | ml 1, connect on | 93.2 m | 33.7 | 3051 | 475 m | 13.2 % | 5.47 kg | 9h09 |
| 60 % | ml 1, connect off | 171.7 m | 75.7 | 6112 | 202 m | 0.4 % | 4.20 kg | 8h49 |
| 60 % | ml 2, connect on | 2.7 m | 1.0 | 0 | 405 m | 0.1 % | 5.14 kg | 7h16 |
| 80 % | ml 1, connect on | 104.3 m | 39.2 | 3626 | 542 m | 15.8 % | 5.78 kg | 10h06 |
| 80 % | ml 1, connect off | 209.4 m | 100.8 | 7156 | 240 m | 1.4 % | 4.37 kg | 10h09 |
| 80 % | ml 2, connect on | 2.7 m | 1.0 | 0 | 480 m | 0.1 % | 5.49 kg | 8h02 |

(`ln_units.py`, `doppi_ln.py` criterion: a parallel sparse stretch closer than 0.9 w.) At ml 1 the
connector halves the travel but stays at 28-39 pieces per layer, more than doubles the sparse
(the lining plus the retraced branches), and the doubled share grows with density to 16 %. Two
thirds of the doubled length is more than 3 w from the wall: it is not the lining, it is the
branches walked back. That is topology, not a tuning problem: a single-line tree cannot be walked
end to end without going back over its branches or travelling, and the connector chooses an
offset retrace. At ml 2 every branch is two rails, the pockets path (`GINGER_LN_POCKETS`, gated on
`multiline == 2`) closes each tree into a ring, and it holds at every density: one piece per
layer, no free end, 2.7 m, nothing doubled, less filament than ml 1 connected from 60 % up, and
3-4 s of slicing against 5-28 s. Cura reaches the same ring by construction (its pocket
boundaries are the rails around each tree), and at ml 1 it does not try at all: the trees come out
as lines (the same `convertToPolylines` as ours, branch ends pulled back w/2 at the junction), no
connector runs on them, Zig Zaggify is not offered for lightning and Connect Infill Polygons is
enabled only for an even multiplier. Measured with CuraEngine 5.10.2 on obj9 of the figure (80 %,
same trees at ml 1 and 2 — Cura's line distance does not include the multiplier;
`sp_lab/cura_test/run_ml1.sh`): ml 1 36.5 pieces per layer, 911 free ends, 193 m of travel, 0.4 %
doubled; forcing Zig Zaggify only stitches ends within w (27.2 pieces, same travel), forcing
Connect Infill Polygons changes nothing; ml 2 4.9 pieces all closed, 0 free ends, 154 m. So at ml 1
Cura pays travel and Ginger pays re-extrusion; neither makes a single path, because neither can.

**Decided and done (2026-09-28): like Cura.** `infill_pattern_can_connect(pattern, multiline)` —
the one list shared by `Fill.cpp` and the GUI — answers yes for lightning only at `multiline == 2`
(ml 3 went through crop + connector too and broke at 70 m). At ml 1 and 3 the trees stay open, as in
Cura: no doubled sparse, about a quarter less material, more travel. `prev_cover`, `ring_always` and
the sequential fill follow the connection actually in effect (`connect_polygons`), not the bare
switch. The single path at one line is still there: Merge infill with wall no longer requires
Connect infill (it does not connect the infill, it removes it and walks the trees with the wall),
and at ml 1 it holds — LN80 40 %: 139/139 islands complete, sparse 0, travel 2.4 m.

### 7.7 One Arachne bead, one path (2026-10-01)

Arachne gives every bead a width per vertex; Orca's `ExtrusionPath` had one width, so `variable_width`
and the Arachne wall conversion cut each bead into constant-width pieces (a new piece every 0.05 mm of
width change). Downstream every piece was an object of its own: an ERS polyline (`;POLYLINE_START` per
path, which forced the 0.05 mm floor on `pellet_ers_travel_threshold`), and - for OPEN beads, emitted as
loose paths in the surface collection - a router unit each. The router's "chained" check only kept a
collection together when ALL of it was one chain, so a top patch with several beads was flattened into
hundreds of pieces: on the stool with 6 shells and a concentric top the 81 fused paths printed as 368
runs, and 88 times the head left a half-printed bead, went 200-500 mm away and came back later.

Now the bead is one path with a width per segment (GLOSSARY "Variable-width path"). Measured:

| | before | after |
|---|---|---|
| stool 6 shells, concentric top: top runs / resumes of the same bead / far resumes | 368 / 101 / 88 | 95 / 13 / 0 |
| same: travel (`tm.py` total) / retractions | 15.09 m / 144 | 5.37 m / 40 |
| matrix `top_concentric` / `top_conc_ml1` / `bottom_concentric` (`aria`) | 14.56 / 15.90 / 10.37 m | 5.09 / 5.54 / 5.13 m |
| knee: ERS polylines / travel `aria` | 81 689 / 32.2 m | 5 793 / 30.7 m |

Byte-identical: classic walls, `GINGER_ARACHNE_SPLIT=1` against the previous build, and 31 of the 44
matrix rows (every bead of constant width stays a classic path). The 13 rows that differ are the ones
where widths really vary; on the multi-wall rows the volume is within 0.001 % (E is redistributed per
segment), on the knee and the shells stool the top loses 0.1-0.2 % - the old fill average used the start
width of the last piece, the new one the mean of both ends. On the knee the length that moved is
Top->Top 7.2 -> 3.6 m (patches now finish in one go) against Top->Sparse 12.7 -> 16.8 m; net -1.5 m.

### 7.3 The router in the export (knee, 2026-09-09)

On a lightning-heavy part the export is the router, not the equalizer: on the knee (20 s total)
`process_layer` is 8.3 s, of which the seam plan 3.2 s and the routed emission 4.3 s. Two of its
loops compared two units by walking 512 samples against 512, a quarter of a million distances per
pair. They now sort each unit's samples by x once and search from the query point's x outwards,
stopping when the x gap alone beats the record — the same minimum and the same sample (ties go to
the lowest original index, which is what the linear `<` kept), with the samples' bounding boxes as
a prefilter. Absorbability 0.97 → 0.08 s; the contact costs keep the rest.

Filament diameter on Ginger pellet profiles is 1.12838 mm → 1 mm² cross-section: ΔE in mm
equals mm³ extruded (convenient for G-code analysis).

---

## Appendix A — Single-path development history

> Moved here from AGENTS.md on 2026-12-05. These are the historical notes on how the single path was
> built. Option names and test files cited below (`single_path_mode`, `continuous_path_mode`,
> `tests/…`) no longer exist. The current design is in §2–3 and in the GLOSSARY.

### Single-path infill (`single_path_mode`) — Cura "Connect Infill Lines" port, taken further
**Current state (2026-09-27) — the notes below are HISTORY.** The single switch (`single_path_mode`,
later `continuous_path_mode`) no longer exists. It was split by what each part does: `connect_infill`
(geometry: the infill is one path; the `FillParams::connect_polygons` gate), `solid_infill_as_top`,
`route_infill` (order: the infill router `GCode::extrude_infill_routed`), `seam_position =
minimum_travels` (order: wall seam/order/walk, island tour with look-ahead, deferred support) and
`wall_ribs` / `wall_rib_seam` (walls). Old files migrate in `handle_legacy_composite`; the CLI rejects
the old key. The `tests/` suites cited below were removed (see CLAUDE.md). Map and rationale:
`docs/ginger/GLOSSARY.md` ("Continuous path mode" and the entries after it) and `docs/ginger/DFM.md`.
Goal: make the inner wall + infill a single continuous extrusion path (no travel moves) for line-based patterns. Use with `fill_multiline=2` + `wall_loops=0`. Param key: `single_path_mode` (bool, default false; renamed 2026-06-13 from `connect_infill_polygons`, kept as a legacy alias in `PrintConfigDef::handle_legacy`). The internal `FillParams::connect_polygons` field keeps its name (not user-facing).
- **Cura cardinal points** (`CuraEngine/src/infill.cpp`): (1) **connect BEFORE multiply** — `connectLines()` joins single scanlines into one continuous path tracing the boundary, then `multiplyInfill()` offsets that path; (2) **vertex-by-vertex boundary walk, NO trimming** — guarantees full inner-wall coverage; (3) **UnionFind** prevents premature loop closure only.
- **GingerSlicer 3 blockers** (all in `FillBase.cpp` `connect_infill()`): (a) `mark_boundary_segments_touching_infill()` trims boundary segments near infill → gaps; (b) multiline-skip `if (params.multiline > 1 && arc.arc_length < spacing*multiline) continue;` → gaps; (c) `polyline_idx1 != polyline_idx2` blocks self-loop closure.
- **PIPELINE for multiline > 1 (final, 2026-06-11 — connect BEFORE multiply, Cura order):** in `fill_surface_by_multilines` and `fill_surface_trapezoidal` (FillRectilinear.cpp), when `connect_polygons && multiline > 1`: (1) clip the single-width centerlines to each island contracted by `(0.5*multiline + 0.15) * spacing` (the 0.15 margin keeps the widened band strictly inside the later `-0.5*spacing` clip — without it the band touches the clip boundary and gets nicked into fragments); (2) `connect_infill()` joins them into trail(s); (3) any closed trail is OPENED at its seam **only for EVEN multiline** (a closed centerline would widen into two concentric loops); for ODD multiline the centerline itself is extruded (`multiline_fill()` inserts it at offset 0) and must stay CLOSED so the splice merges it with the offset rings — fixed 2026-06-12 after a user report that seam realignment did not work with odd multiline; (4) `multiline_fill()` dilates the trails — the union outline comes back as ONE outer wall + the hole walls of the pockets the serpentine encloses (an open path that encloses cells produces holes!); (5) **`single_path_splice_loops()`** (FillBase.cpp, declared in FillBase.hpp) splices the walls into ONE closed loop: link the two nearest rings with two short segments at their closest approach, with the cuts STAGGERED by one extrusion width so the links land in the cut gaps instead of over extruded material; repeat until one ring; leftover rings are then ATTACHED to the closest open polyline as a detour (out-link and return-link share the junction point, ring cut staggered). **Splice gotcha (fixed 2026-06-12):** Clipper outlines have vertices only at corners/caps, so ALL closest-approach searches must project onto SEGMENTS, not compare vertices — a vertex-based link can come out tens of mm long running nearly parallel to an extruded wall (= overlap), and vertex-quantized stagger cuts can remove a long wall stretch. `walk_ring()` enters/exits at exact points; link-crossing is avoided by direction choice. Result: **1 closed loop per island for ml=2 in every case incl. the narrow-strip soup** (bands of multiple trails fuse in the union) → zero travels AND free seam (ExtrusionLoop split_at the wall end). ml odd: 1 closed loop when the centerline closes (grid trapezoidal), 1 OPEN path when it can't (rectilinear with an odd row count — parity makes a closed serpentine impossible; the ring is spliced into the open centerline as a detour). Covered by REQUIRE(size()==1 && is_closed && no retraced segments) tests.
- **Implementation (surgical, keeps multiply→connect order):** `create_boundary_infill_graph(..., bool skip_trimming)` skips the trimming when `params.connect_polygons`; the multiline-skip is gated with `! params.connect_polygons`. `FillParams::connect_polygons` (FillBase.hpp) ← `SurfaceFillParams::connect_polygons` (Fill.cpp, set from `region_config.single_path_mode`, sparse only) → propagated to both `FillParams` construction sites in Fill.cpp. NOTE: with multiply-first, `multiline_fill()` makes racetrack rings, `intersection_pl` clips them to open polylines with endpoints on the boundary, THEN `connect_infill()` joins them — that's why the bypass works without a full reorder.
- **Connect algorithm (current, 2026-06-10, `FillBase.cpp` `connect_infill_single_path()`):** when `params.connect_polygons`, `connect_infill()` runs a **seam-stitch pre-pass** (fragments sharing an exact endpoint are re-joined: `multiline_fill()` ring seams can fall INSIDE the surface — trapezoidal rows do, rectilinear lines don't — and `intersection_pl` splits the ring there into two fragments meeting at an interior, unprojectable point), builds the untrimmed `BoundaryInfillGraph`, then branches into the dedicated **Eulerian-trail connector** and returns (the greedy anchor machinery below stays untouched for `connect_polygons=false`). The connector: vertices = fragment endpoints projected on the contours; **mandatory edges** = fragments; **optional edges** = boundary "gaps" between consecutive vertices along a contour, each usable ≤1× (extrusion along the inner wall — never twice, never a travel). Pass 1: greedy in-order matching per contour (Cura connectLines rule: never join two ends of the same chain; union-find). Pass 2 (repair): merge residual components with unused gaps, priority by odd-degree impact: loose-loose single gap (−2 odd) > loose-loose run over loose interiors (−2) > loose-matched (±0) > matched-matched (+2); a matched-matched gap **always exists between two components sharing a contour** (the component id must change at some boundary gap, and that gap can't be selected), so everything sharing a boundary merges — travels remain only between truly disconnected regions. Selection engine (final, 2026-06-11): with every gap available each contour is a RING (never a tree) and fragments are chords; a selection where each vertex keeps exactly one of its two gaps = an **alternating phase**; each phase boundary ("defect") = one odd vertex; **trails = Σ per component max(1, odd/2)** (travels = trails − 1) — this exact objective is `count_trails()`. Algorithm: start from the alternating phase per contour (greedy phase swap by trails), then **greedy sector flips** (toggle all gap states in a range; candidate boundaries = gaps adjacent to defects + deleted frontier gaps, capped at 48/contour) accepting flips that strictly reduce (trails, odds, length) lexicographically. KEY LESSON: do NOT use (components, odds) as the objective — splitting a component can REDUCE total trails when it splits the odd vertices too (a lexicographic comps-first greedy stalls at 5 trails on the narrow-strip case where trails-first reaches 3). **Pass 3b — Euler augmentation (CRITICAL correctness step, bug found 2026-06-10 on a real print):** the stack Hierholzer is only valid on Eulerian components; with >2 odd-degree vertices the vertex/edge association corrupts and materializes **retraced segments = double extrusion** (palindromic G-code moves). Fix: pair ALL remaining odd vertices per component with **virtual edges** (never extruded; the trail is split there = one travel each, the topological lower bound), paired greedily by EUCLIDEAN distance so each surviving travel is as short as possible; the circuit pieces split at virtual edges are re-joined across the arbitrary start vertex. Tests assert `require_no_retraced_segments` on every case — never weaken that. Pass 4: Hierholzer + materialization. Standalone fragments (closed rings inside the surface, unprojected endpoints) emitted verbatim. **Results (probed):** crossing Grid `multiline=1` → 1 CLOSED loop (zero wall→infill travel via ExtrusionLoop split_at); rectilinear/trapezoidal `multiline=2` square/L-shape → 1 OPEN path (connected all-even selection topologically impossible for racetrack rings); narrow-strip trapezoidal → 3 trails (2 short travels; best known for this topology). Failed approaches, do not retry naively: constructive in-order matching + repairs (tree-like selections, every release splits); max-independent-set "parity sculpting" from full selection (optimal released-sets are NOT independent sets); single-step odd walking (blocked when every taken gap is a bridge); comps-first lexicographic flips (see KEY LESSON above).
- **Seam / wall→infill travel:** `fill_surface_extrusion()` emits closed polylines as `ExtrusionLoop` when `params.connect_polygons` (`extrusion_entities_append_loops_and_paths`); `GCode::extrude_loop()` does `split_at(last_pos)` for non-perimeter loops, so a closed infill loop starts at the point nearest to where the wall ended → no wall→infill travel. Open trails keep one approach travel to the nearest of their two ends (nearest-endpoint chaining).
- **Wall↔infill seam coordination + island ordering (GCode.cpp, 2026-06-12/13):** travel minimization has TWO coupled decisions — the ORDER features are visited, and each feature's ENTRY/EXIT (seam). The old code was greedy-backward only (`seam_position=nearest` → `SeamPlacer::pick_nearest_seam_point_index(last_pos)` looks at the *previous* position only) AND islands printed in fixed construction order (`//FIXME order islands?`), so every layer ended on one island and jumped back to island 0 — the SAME long diagonal repeated each layer (measured: 500 layer changes, ~119mm avg entry travel, top values 227.3→227.2→227.1… shrinking 0.08mm/layer as the part tapers = the fixed-order signature).
  - **Island ordering** (`process_layer`): replaced the fixed loop with `order_islands_tour(island_cand, last_pos(), island_entry)` — nearest-neighbour seed + 2-opt (capped at n≤256), seeded at the current nozzle position so it continues across the layer change. Each island is a DOWNSAMPLED point cloud (≤32 of its extrusion points via `collect_points`+stride), so the tour cost uses the real NEAREST APPROACH, not a centroid — a first attempt with centroids mis-ordered interlocking islands (two islands ~25mm apart printed non-consecutively; a gcode audit showed ~20% / 17.6m of inter-island travel was avoidable from that). `island_entry[i]` (the chosen entry point) feeds the look-ahead. GTSP/TSP-with-neighborhoods order heuristic; kills the repeated layer diagonal. Safe within one object instance (sequential PRINTING is handled at the instances loop, untouched).
  - **Seam selection per island (GCode.cpp `extrude_perimeters`, 2026-06-15):** `extrude_perimeters(..., next_island_target)` receives the NEXT island's entry point in the tour. The LAST perimeter's seam (`region.perimeters.back()`) is forced via `start_point` (→ `extrude_loop` `split_at`, bypasses SeamPlacer — cosmetic seam sacrificed for travel, pellet priority). TWO cases:
    - **Island WITH connectable infill:** `infill_connection_anchor(infills, from=last_pos(), to=next_island_target, out)` picks the infill connection point minimizing `dist(from,entry) + dist(exit,to)` — so the wall ends where the infill begins (0 wall→infill) AND the infill exit orients toward the next island. Connectable roles = `erInternalInfill`/`erSolidInfill`/`erTopSolidInfill`/`erBottomSurface` (NOT bridges/ironing). Open path: entry∈{end0,end1}, exit=other (also picks print DIRECTION); closed loop: entry==exit==seam. **A `no_sort` collection (monotonic solid/top/bottom) is treated as ONE ordered unit** — entry=`first_point()`, exit=`last_point()` — NOT recursed into (its emission order is fixed and `can_reverse()==false`, so the only valid entry is the sequence start; recursing would grab a mid-sequence line end and reintroduce a wall→infill travel).
    - **Wall-only island (no connectable infill — lightning's empty prongs, the bulk of its long inter-island travels):** **closest-point CHAIN** — the seam = the perimeter point with the smallest `dist(last_pos, p)`, i.e. CLOSEST to where the PREVIOUS island ended. "Position the next start by the previous end" → each island enters at its minimal curve-to-curve approach to the one before it. This alone took the real lightning part from 477 to 19 inter-island wall travels >100mm (matching grid). KEY: do NOT add a `+dist(p,next)` term here — that compromise pins/clusters the seam and barely helps (~3%); and do NOT apply the wall-only closest-point seam to infill islands (their departure is from the infill EXIT not the wall seam — it regressed grid 23.6→62.5m).
    - `wall_loops==0` needs nothing (`extrude_infill` already `split_at(last_pos)`).
  - **`can_reverse` gotcha (root cause of huge wall→infill jumps, fixed 2026-06-13):** `Fill.cpp` set `params.can_reverse=false` for `ipGrid` (the two crossing sweeps need a fixed line direction), which made `FillBase::fill_surface_extrusion` call `set_reverse()` on the entities. For `single_path_mode` the region is ONE connected OPEN path, and a non-reversible path can NOT be flipped by `chain_and_reorder_extrusion_entities` toward `m_last_pos` — so the path always started at its fixed `first_point`, NOT at the wall seam. The seam look-ahead then placed the wall seam at one end while the infill began at the other → 200-310mm travel straight across the island, then printing back. Fix: `pattern==ipGrid && !params.connect_polygons` keeps the connected path reversible so the chainer starts it at the wall seam (closed-loop infill is unaffected — `extrude_loop` `split_at` ignores `can_reverse`). Without this the whole seam-coordination silently inverts on open grid paths.
  - A FULL multi-step seam DP (optimal entry/exit for the whole layer at once) would need refactoring the streaming feature-by-feature emission into a two-pass (collect candidates → backward DP → emit); the one-step look-ahead captures most of the gain. General (non-connect) seam modes still go through the SeamPlacer unchanged — adding look-ahead there means touching `pick_nearest_seam_point_index`.
  - Validate per layer: `build\analyze_travels.ps1` (internal infill travels, want 0), `build\analyze_feature_travels.ps1` (wall→infill ~0; Sparse-infill→Outer-wall is the inter-island/layer hop, now much shorter), `build\find_spikes.ps1` (no doubled extrusion). History: wall→infill 80969mm→28507mm after seam coordination; layer-change entry travel 59446mm before island ordering.
- **History of root causes fixed on the way (do not reintroduce):** (a) premature loop closure inside the length-sorted greedy loop made every multiline racetrack ring close onto itself → N isolated loops; closure is only valid as the very last step. (b) Length-sorted greedy matching is order-dependent: adjacent rings merging on opposite edges strand each other. (c) Boundary-only matching without repair strands tip groups with crossing patterns (Grid multiline=1) and narrow regions with trapezoidal rows (fragment soup) — the Eulerian formulation with gap repair subsumes all of these (crossings are irrelevant in the graph view). Reproducers in `tests/fff_print/test_fill.cpp` "Fill: single_path_mode single path" (rectilinear ml2 square+L-shape, grid crossing ml1, grid trapezoidal ml2 square + narrow slanted strip — all REQUIRE exactly 1 path).
- **UI (2026-06-16): `single_path_mode` lives in `Others > Special mode`** (`Tab.cpp`, next to `spiral_mode`), NOT under Strength>Infill — it is now a print-wide travel/seam mode (it also drives the inner-wall + inter-island seam), so it must stay available even at 0% infill and for any pattern. It is therefore NO LONGER gated in `ConfigManipulation.cpp` (removed from the `have_infill` `toggle_line` list and the `toggle_field` pattern gate) — always visible + enabled. The PATTERN restriction moved to `Fill.cpp`: the SPARSE infill is only connected (`connect_polygons`) when `sparse_infill_pattern` is line-based (`connectable_pattern` lambda = Rectilinear/AlignedRectilinear/Grid/Triangles/Stars/Cubic/QuarterCubic/ZigZag/CrossZag/LockedZag/Lightning); curved/3D patterns (Gyroid, Honeycomb, Concentric, TPMS, CrossHatch, Hilbert, …) get `connect_polygons=false` so the toggle's wall/inter-island seam still applies but the infill is left untouched. Tooltip in `PrintConfig.cpp` updated to describe all three behaviours (infill-connect / wall→infill seam / inter-island closest-point seam) and that (1) needs a line pattern while (2,3) apply to any pattern incl. 0% infill.
- **Fase B in-island fragment cleanup (2026-06-26 `03cdd7cfd`, gate fixed 2026-07-05) — `Fill::chain_or_connect_infill` (FillBase.cpp), connect branch:** two opposite treatments for "detached loop" fragments (multiline>=2 turns lightning sub-trees into closed racetracks that `connect_infill` drops as standalone). (a) AFTER connect: erase output polylines whose bbox max-side < 1.5×line_w (`params.flow.scaled_width()`, fallback `scale_(spacing)`) = tiny interior strays, open or closed — filtering the OUTPUT never touches the short scanlines of line patterns. (b) BEFORE connect: OPEN closed loops whose nearest vertex is < 1.5×line_w from the boundary (pop closing vertex + rotate) so the boundary graph stitches them into the single path along the wall. **CRITICAL GATE: (b) only runs when `infill_ordered.size() > 1`.** A lone closed loop — the spliced trapezoidal ml>1 loop ALWAYS runs within 1.5 line_w of the wall — is already a perfect travel-free single path with a free seam; opening it drops one loop segment and returns an OPEN path (`connect_infill` never re-closes a self-loop: `polyline_idx1 != polyline_idx2`), strictly worse. Regression caught by `test_fill.cpp` "grid trapezoidal" sections (`is_closed()` asserts) — run `fff_print_tests "Fill: single_path_mode single path"` after ANY change in this area.
- **Lightning single-path (2026-06-15):** `ipLightning` added to the gate. `FillLightning::_fill_surface_single` already routes through `chain_or_connect_infill`→`connect_infill`, and lightning is `erInternalInfill`, so `single_path_mode` propagates `connect_polygons` and the connector handles the widened TREE. Validated headless on the real part with `fill_multiline=2`: wall→infill 0, internal travels few (inter-island), **0 retraced segments (no doubled extrusion)** even though the tree has many odd-degree leaves. ml=1 lightning is safe (no doubling) but more fragmented → **ml=2 is the recommended config for lightning**.
- **Top/bottom/solid (2026-06-15):** the seam anchor now connects the inner wall to top/bottom/solid surfaces too (0 wall→solid travel, validated). Making the solid INFILL itself a 0-travel single path is NOT done via the connector: routing dense solid through the sparse-tuned `connect_infill` FRAGMENTS it (57 vs 24 travels — worse than monotonic), so `fill_surface_by_lines` EXCLUDES `full_infill()` from the connect branch and solid/top/bottom fall through to **monotonic**. `connect_polygons` is already set for those roles in `Fill.cpp`.
- **Solid/bottom wrong-end entry fix (2026-07-05, R1b):** instrumentation proved the monotonic emitter (`polylines_from_paths`) already produces ONE continuous polyline per surface on real parts (0 breaks on the guard fixture; only 4 surfaces with breaks on the whole test part) — the long-suspected "BCD ordering rewrite" of `chain_monotonic_regions` is a NON-target (state-chain design documented in memory, do NOT build it without first instrumenting a part that shows emission breaks). The REAL cause of long solid travels was packaging: monotonic surfaces are wrapped in `no_sort` collections → `can_reverse()==false` → the G-code chainer enters each patch at its fixed first end even when the other end is 2mm away, and each wrong entry strands the head for the next patch (cascade). FIX: `Fill::reversible_when_connected()` virtual (FillBase.hpp, true for FillMonotonic/FillMonotonicLine/FillMonotonicLines only — FillConcentric must keep its outer-to-inner ring order) consumed in `fill_surface_extrusion`: `eec->no_sort = this->no_sort() && !(params.connect_polygons && reversible_when_connected())`. Reversing a monotonic serpentine is still monotonic; a sortable collection is reversible by default (`is_reverse{true}`). Measured: guard solid internal travel 2921→1638mm (−44%), Outer wall max 288→87mm (cascade bonus); test-part solid 8616→7357mm. Remaining solid travels are genuine inter-patch hops (disjoint solid surfaces, both ends far — an ordering/R5 floor). Gotchas: gap fill lands in the SAME eec (role `erGapFill`, excluded from the wall anchor); `is_flow_calib` re-forces no_sort after this line (kept); `link_max_length = 3×spacing` for density>80% (Fill.cpp ~1245) degrades long contour links to `LinkQuality::TooLong` which the emitter refuses — only relevant if emission breaks ever show up.
- **Wall rib connectors (2026-07-05, R1a + R2/R3 same day): `single_path_wall_ribs`** (bool, PrintRegionConfig, UI under Others > Special mode, enabled only with `single_path_mode`). Merges the closed wall loops of an island's region into ONE `ExtrusionLoop` by splicing rib connectors at the closest approach — the automated version of a manual 0.05mm CAD slit welding a hole wall to the outer wall. Core = `src/libslic3r/WallRibs.{hpp,cpp}` `plan_wall_ribs()` (Prim/MST: repeatedly splice the loop closest to the growing walk; hole-to-hole ribs emerge naturally; `splice_wall_loops()` is the geometry-only wrapper for tests). **ARCHITECTURE (R2+R3, after the GUI review findings — infill/bottom extruded over the ribs, ribs printed on air): the plan is computed in `PrintObject::generate_wall_ribs()` (called at the END of `prepare_infill`, sequential bottom-up), NOT at G-code time**, because (a) the rib CORRIDORS (rib quad offset by 0.7×width) must be subtracted from the final `fill_surfaces` so sparse/solid/top/bottom never cross the rib beads (measured: zero sparse fragmentation side effect — one radial corridor cuts an annulus into a C, still connected), and (b) each rib must be ANCHORED to the previous layer's position (prev-anchor bias inside the Prim selection, validity = reprojected link ≤ optimal + 2×stagger) so the columns stack and are self-standing over sparse infill. Plan stored per layer in `Layer::wall_ribs` (`WallRibMerge{loop_keys, merged, corridors, anchors}`); `GCode::extrude_perimeters` only CONSUMES it, matching source loops by `first_point()` (the island regions reference the very same `ExtrusionLoop` objects; simplification/DP preserves endpoints) and requiring ALL keys of a merge to match (else warn + print loops separately). **Placement constraints (from the first real reslice — 83/218mm ribs across the part in the void, giant corridors gutting the bottom fill, staircasing columns on the helical rim):** `WallRibParams` carries (1) `max_link_length` from the user param `single_path_wall_rib_max_length` (default 20mm) — Prim stops when the best remaining candidate exceeds it (best_dist only grows), distant holes stay unmerged and the seam chain covers them; (2) `obstacles` = ALL the island's loop polygons (multi-path ones included) — a link crossing any of them (interior hits only; endpoint contacts within one stagger excluded) rejects the merge; (3) `max_drift` = min(0.5×width, layer_height) per layer — an anchor whose reprojection moved farther ends the column instead of staircasing sideways; (4) corridor offset = exactly 0.5×width (flush: the fill fuses against the rib flanks, no gap strips on bottom/top). **(5) REAL SUPPORT CHECK (added after a second reslice still showed air ribs):** `WallRibSupport{first_layer, prev_corridors, prev_walls, prev_solid}` — every candidate link is SAMPLED (every 0.5×stagger; ≤1 consecutive unsupported sample tolerated) against the previous layer's rib corridors ∪ wall loop centerlines (reach 0.55×width) ∪ SOLID fill surfaces; sparse infill is NOT support. Position selection per merge: (a) previous-layer anchor (drift-capped; over budget = the column ENDS, no relocation), else (b) optimal closest approach, else (c) SCAN ~48 positions around the loop projected onto the walk, nearest-first — actively finds a supported spot (e.g. over a new hole's bottom shells) instead of dropping. Verified on the no-cuts test part: its pre-fix gcode had 37 wall segments ≥8mm in the air, the fixed build has ZERO. The air check (grid-hash of prev-layer extrusions, wall segments ≥8mm, unsupported run >~5mm) is asserted in the `[SinglePathRibs]` probe — never weaken it. TRADE: support-valid ribs are fewer (wall→wall travel goes up vs printing in air); the honest baseline. Design rules (binding): rib = TWO beads staggered by one line width so the flanks TOUCH (a gap would be a breaking point) but never share a centerline (extruding on itself clogs the nozzle); v1 merges only single-path loops with identical role/width/flow (overhang-split multi-path loops print separately); merged loop emitted at the position of its last member (preserves wall order + the last-wall→infill anchor). **Splice gotchas (bugs found by the unit tests, do not reintroduce):** (1) when the attach point is a CORNER, walking the stagger along the polygon turns onto an edge parallel to the link and the second link starts ON the first link's axis (beads overlap ~half the link) — the cut can sit BEFORE or AFTER the attach point on each side, so evaluate the 4 combinations and keep the one with the largest link-to-link separation; (2) same-direction loops need B reversed (anti-parallel tangents at closest approach) or the links cross; reversal remaps segment j → (2m−2−j) mod m. **Measured (D02 v02, plate with holes — 676 two-loop + 25 five/six-loop islands):** wall→wall travel 836/28.6m → 111/2.7m (−91%), wall extrusion +1.8% (the rib material), 0 retraced segments. **On single-loop-island parts the merge is a geometric no-op** — but check WHY the islands are single-loop: on the test part it is because the 3mf models already contain MANUAL CAD micro-cuts welding the holes to the outer wall (the feature's job, done by hand upstream); with the toggle those manual cuts become unnecessary. The residual 6.4m wall→wall there is INTER-island hops ~12mm — closing those needs a rib across VOID between islands = a new vertical web wall that changes the part; open design decision. Unit tests `tests/fff_print/test_wall_ribs.cpp` (annulus, 3 holes, side-by-side, tiny-loop unmerged, coincident-segment checker).
- **Tests:** `tests/fff_print/test_printgcode.cpp` — `[.][SinglePath]` (the real-3mf guard, now `;TYPE:`-based: asserts wall→sparse and wall→top/bottom/solid are not gross jumps), `[.][SinglePathLightning]` (overrides the fixture to lightning ml=2 headless — no GUI build needed — and asserts no out-and-back doubled extrusion, mirrors `find_spikes.ps1`) and `[.][SinglePathRibs]` (single_path + wall ribs on the fixture or on any 3mf via env `GINGER_RIBS_3MF`; `GINGER_RIBS_OFF=1` gives the A/B baseline; asserts no wall retrace and dumps the g-code to `%TEMP%\singlepath_ribs.gcode` — NB env vars only propagate from PowerShell, not git-bash). All self-skip if `tests/data/single_path_guard.3mf` (gitignored, never committed) is absent.
