#include <mutex>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/task_arena.h>
#include <array>
#include <stdio.h>
#include <cstdlib>
#include <unordered_map>
#include <atomic>
#include <chrono>
#include <numeric>
#include <optional>

#include <cmath>
#include <boost/log/trivial.hpp>
#include "../AABBTreeLines.hpp"
#include "../ClipperUtils.hpp"
#include "../Clipper2Utils.hpp"
#include "../EdgeGrid.hpp"
#include "../Geometry.hpp"
#include "../Geometry/Circle.hpp"
#include "../Point.hpp"
#include "../PrintConfig.hpp"
#include "../Surface.hpp"
#include "../libslic3r.h"
#include "../VariableWidth.hpp"

#include "FillBase.hpp"
#include "FillConcentric.hpp"
#include "FillHoneycomb.hpp"
#include "Fill3DHoneycomb.hpp"
#include "FillGyroid.hpp"
#include "FillTpmsD.hpp"
#include "FillTpmsFK.hpp"
#include "FillPlanePath.hpp"
#include "FillLine.hpp"
#include "FillRectilinear.hpp"
#include "FillAdaptive.hpp"
#include "FillLightning.hpp"
// BBS: new infill pattern header
#include "FillConcentricInternal.hpp"
#include "FillCrossHatch.hpp"
// #define INFILL_DEBUG_OUTPUT

namespace Slic3r {

//BBS: 0% of sparse_infill_line_width, no anchor at the start of sparse infill
float Fill::infill_anchor = 400;
//BBS: 20mm
float Fill::infill_anchor_max = 20;

Fill* Fill::new_from_type(const InfillPattern type)
{
    switch (type) {
    case ipConcentric:          return new FillConcentric();
    case ipHoneycomb:           return new FillHoneycomb();
    case ipLateralHoneycomb:         return new FillLateralHoneycomb();
    case ip3DHoneycomb:         return new Fill3DHoneycomb();
    case ipGyroid:              return new FillGyroid();
    case ipTpmsD:               return new FillTpmsD();//from creality print
    case ipTpmsFK:              return new FillTpmsFK();
    case ipRectilinear:         return new FillRectilinear();
    case ipAlignedRectilinear:  return new FillAlignedRectilinear();
    case ipCrossHatch:          return new FillCrossHatch();
    case ipMonotonic:           return new FillMonotonic();
    case ipLine:                return new FillLine();
    case ipGrid:                return new FillGrid();
    case ipLateralLattice:           return new FillLateralLattice();
    case ipTriangles:           return new FillTriangles();
    case ipStars:               return new FillStars();
    case ipCubic:               return new FillCubic();
    case ipQuarterCubic:        return new FillQuarterCubic();
    case ipArchimedeanChords:   return new FillArchimedeanChords();
    case ipHilbertCurve:        return new FillHilbertCurve();
    case ipOctagramSpiral:      return new FillOctagramSpiral();
    case ipAdaptiveCubic:       return new FillAdaptive::Filler();
    case ipSupportCubic:        return new FillAdaptive::Filler();
    case ipSupportBase:         return new FillSupportBase();  // simply line fill
    case ipLightning:           return new FillLightning::Filler();
    // BBS: for internal solid infill only
    case ipConcentricInternal:  return new FillConcentricInternal();
    // BBS: for bottom and top surface only
    // Orca: Replace BBS implementation with Prusa implementation
    case ipMonotonicLine:       return new FillMonotonicLines();
    case ipZigZag:              return new FillZigZag();
    case ipCrossZag:            return new FillCrossZag();
    case ipLockedZag:           return new FillLockedZag();
    default: throw Slic3r::InvalidArgument("unknown type");
    }
}

Fill* Fill::new_from_type(const std::string &type)
{
    const t_config_enum_values &enum_keys_map = ConfigOptionEnum<InfillPattern>::get_enum_values();
    t_config_enum_values::const_iterator it = enum_keys_map.find(type);
    return (it == enum_keys_map.end()) ? nullptr : new_from_type(InfillPattern(it->second));
}

// Force initialization of the Fill::use_bridge_flow() internal static map in a thread safe fashion even on compilers
// not supporting thread safe non-static data member initializers.
static bool use_bridge_flow_initializer = Fill::use_bridge_flow(ipGrid);

bool Fill::use_bridge_flow(const InfillPattern type)
{
	static std::vector<unsigned char> cached;
	if (cached.empty()) {
		cached.assign(size_t(ipCount), 0);
		for (size_t i = 0; i < cached.size(); ++ i) {
			auto *fill = Fill::new_from_type((InfillPattern)i);
			cached[i] = fill->use_bridge_flow();
			delete fill;
		}
	}
	return cached[type] != 0;
}

Polylines Fill::fill_surface(const Surface *surface, const FillParams &params)
{
    // Perform offset.
    Slic3r::ExPolygons expp = offset_ex(surface->expolygon, float(scale_(this->overlap - 0.5 * this->spacing)));
    // Create the infills for each of the regions.
    Polylines polylines_out;
    for (size_t i = 0; i < expp.size(); ++ i)
        _fill_surface_single(
            params,
            surface->thickness_layers,
            _infill_direction(surface),
            std::move(expp[i]),
            polylines_out);
    return polylines_out;
}

ThickPolylines Fill::fill_surface_arachne(const Surface* surface, const FillParams& params)
{
    // Perform offset.
    Slic3r::ExPolygons expp = offset_ex(surface->expolygon, float(scale_(this->overlap - 0.5 * this->spacing)));
    // Create the infills for each of the regions.
    ThickPolylines thick_polylines_out;
    for (ExPolygon& expoly : expp)
        _fill_surface_single(params, surface->thickness_layers, _infill_direction(surface), std::move(expoly), thick_polylines_out);
    return thick_polylines_out;
}

// Ginger surface_start_at_wall: order a concentric / spiral surface outside-in, its gap fill included,
// so the surface starts next to the wall and ends at its centre. Depth is the distance from the island
// outline: the outermost ring and the rim end of a spiral are shallow, the centre is deep.
// Ginger surface_start_at_wall + connect top / bottom surface: the spiral, the pieces the outline cut off
// at the rim and the gap fill come out of the ordering one or two widths apart, and every hop is a stop:
// retraction, lift and restart. Consecutive pieces closer than 1.5 line widths are joined by an extruded
// link (with the surface's own flow) when the link stays inside the island, so the surface becomes one
// path from the rim to the centre, like the fused concentric rings.
static void link_spiral_pieces(ExtrusionEntitiesPtr &entities, const ExPolygon &island)
{
    // A copy of the surface flow: the paths themselves are moved into the runs below.
    std::optional<ExtrusionPath> surface;
    for (const ExtrusionEntity *ee : entities)
        if (const auto *p = dynamic_cast<const ExtrusionPath *>(ee); p != nullptr && p->role() != erGapFill) {
            surface.emplace(p->role(), p->mm3_per_mm, p->width, p->height);
            break;
        }
    if (! surface || entities.size() < 2)
        return;
    const double     max_link = 1.5 * scale_(double(surface->width));
    const ExPolygons inside   = offset_ex(island, float(0.5 * scale_(double(surface->width))));
    auto link_ok = [&](const Point &a, const Point &b) {
        if ((b - a).cast<double>().norm() > max_link)
            return false;
        const Point mid((a + b) / 2);
        return std::any_of(inside.begin(), inside.end(), [&mid](const ExPolygon &ex) { return ex.contains(mid); });
    };
    ExtrusionEntitiesPtr out;
    ExtrusionMultiPath  *run = nullptr;
    for (ExtrusionEntity *ee : entities) {
        auto *path = dynamic_cast<ExtrusionPath *>(ee);
        auto *mp   = dynamic_cast<ExtrusionMultiPath *>(ee);
        if (path == nullptr && mp == nullptr) {
            out.emplace_back(ee); // not expected in a spiral surface: kept as it is
            run = nullptr;
            continue;
        }
        if (run != nullptr && link_ok(run->last_point(), ee->first_point())) {
            ExtrusionPath link(surface->role(), surface->mm3_per_mm, surface->width, surface->height);
            link.polyline.points = { run->last_point(), ee->first_point() };
            run->paths.emplace_back(std::move(link));
        } else {
            out.emplace_back(run = new ExtrusionMultiPath());
        }
        if (path != nullptr)
            run->paths.emplace_back(std::move(*path));
        else
            append(run->paths, std::move(mp->paths));
        delete ee;
    }
    entities = std::move(out);
}

static void order_surface_outside_in(ExtrusionEntitiesPtr &entities, const ExPolygon &island, double spacing, bool connect)
{
    if (entities.empty())
        return;
    const AABBTreeLines::LinesDistancer<Line> outline(to_lines(island));
    auto depth = [&outline](const Point &p) { return outline.distance_from_lines<false>(p); };
    const bool has_loops = std::any_of(entities.begin(), entities.end(),
        [](const ExtrusionEntity *ee) { return dynamic_cast<const ExtrusionLoop*>(ee) != nullptr; });
    if (! has_loops) {
        // Spiral: one long path from the centre out, the pieces the outline cut off at the rim and the
        // gap fill at both ends. The greedy chain links them into one sequence whose ends are the centre
        // and the rim; it is run from the rim end.
        chain_and_reorder_extrusion_entities(entities, nullptr);
        if (depth(entities.front()->first_point()) > depth(entities.back()->last_point())) {
            std::reverse(entities.begin(), entities.end());
            for (ExtrusionEntity *ee : entities)
                ee->reverse();
        }
        if (connect)
            link_spiral_pieces(entities, island);
        return;
    }
    // Concentric: one band per ring pitch, outermost band first, nearest piece first within a band. The
    // gap fill between two rings falls in their band, so nothing is left for a trip back outwards.
    struct Item { ExtrusionEntity *ee; long band; Points pts; bool loop; };
    std::vector<Item> items;
    items.reserve(entities.size());
    const double pitch = std::max(scale_(spacing), double(SCALED_EPSILON));
    for (ExtrusionEntity *ee : entities) {
        Item it { ee, 0, {}, dynamic_cast<const ExtrusionLoop*>(ee) != nullptr };
        ee->collect_points(it.pts);
        double d = std::numeric_limits<double>::max();
        const size_t stride = std::max<size_t>(1, it.pts.size() / 64);
        for (size_t k = 0; k < it.pts.size(); k += stride)
            d = std::min(d, depth(it.pts[k]));
        it.band = it.pts.empty() ? 0 : long(d / pitch);
        items.emplace_back(std::move(it));
    }
    ExtrusionEntitiesPtr ordered;
    ordered.reserve(items.size());
    std::vector<char> done(items.size(), 0);
    std::optional<Point> cur;
    for (size_t n = 0; n < items.size(); ++ n) {
        long band = std::numeric_limits<long>::max();
        for (size_t i = 0; i < items.size(); ++ i)
            if (! done[i])
                band = std::min(band, items[i].band);
        size_t best = size_t(-1);
        double best_d = std::numeric_limits<double>::max();
        bool   flip = false;
        for (size_t i = 0; i < items.size(); ++ i) {
            if (done[i] || items[i].band != band)
                continue;
            if (! cur) { best = i; break; }
            const Item &it = items[i];
            if (it.loop) {
                // A loop is entered at its point nearest to the nozzle (GCode::extrude_loop).
                for (const Point &p : it.pts)
                    if (const double d = (p - *cur).cast<double>().squaredNorm(); d < best_d) { best_d = d; best = i; flip = false; }
            } else {
                const double d0 = (it.ee->first_point() - *cur).cast<double>().squaredNorm();
                const double d1 = (it.ee->last_point()  - *cur).cast<double>().squaredNorm();
                const bool   rev = d1 < d0 && it.ee->can_reverse();
                if (const double d = rev ? d1 : d0; d < best_d) { best_d = d; best = i; flip = rev; }
            }
        }
        if (best == size_t(-1))
            break;
        done[best] = 1;
        if (flip)
            items[best].ee->reverse();
        ordered.emplace_back(items[best].ee);
        if (! items[best].loop) {
            cur = items[best].ee->last_point();
        } else if (cur) {
            // A loop ends where it is entered: at its point nearest to the nozzle.
            Point  entry  = items[best].pts.front();
            double near_d = std::numeric_limits<double>::max();
            for (const Point &p : items[best].pts)
                if (const double d = (p - *cur).cast<double>().squaredNorm(); d < near_d) { near_d = d; entry = p; }
            cur = entry;
        } else {
            cur = items[best].ee->first_point();
        }
    }
    entities = std::move(ordered);
}

// BBS: this method is used to fill the ExtrusionEntityCollection. It call fill_surface by default
void Fill::fill_surface_extrusion(const Surface* surface, const FillParams& params, ExtrusionEntitiesPtr& out)
{
    Polylines polylines;
    ThickPolylines thick_polylines;
    try {
        if (params.use_arachne)
            thick_polylines = this->fill_surface_arachne(surface, params);
        else
            polylines = this->fill_surface(surface, params);
    }
    catch (InfillFailedException&) {}

    // Ginger single-path (pellet): drop a surface whose whole fill is shorter than 2.5 line widths.
    // Sliver surfaces (0.3-6mm crescents where a sloped face meets the wall) each cost a dedicated
    // 25-150mm travel and a start/stop blob, and a sub-bead-length extrusion never forms anyway
    // ("non verranno mai") - skipping them entirely beats printing them badly. 2.5 widths of fill
    // is roughly a 26mm^2 patch: cosmetically invisible, structurally nothing.
    if (params.connect_polygons && params.flow.scaled_width() > 0) {
        double total = 0.;
        for (const Polyline &pl : polylines)
            total += pl.length();
        for (const ThickPolyline &pl : thick_polylines)
            total += pl.length();
        if (total > 0. && total < 2.5 * double(params.flow.scaled_width())) {
            polylines.clear();
            thick_polylines.clear();
        }
    }

    if (!polylines.empty() || !thick_polylines.empty()) {
        // calculate actual flow from spacing (which might have been adjusted by the infill
        // pattern generator)
        double flow_mm3_per_mm = params.flow.mm3_per_mm();
        double flow_width = params.flow.width();
        if (params.using_internal_flow) {
            // if we used the internal flow we're not doing a solid infill
            // so we can safely ignore the slight variation that might have
            // been applied to f->spacing
        }
        else {
            Flow new_flow = params.flow.with_spacing(this->spacing);
            flow_mm3_per_mm = new_flow.mm3_per_mm();
            flow_width = new_flow.width();
        }
        // Save into layer.
        ExtrusionEntityCollection* eec = nullptr;
        out.push_back(eec = new ExtrusionEntityCollection());
        // Only concentric fills are not sorted.
        // Ginger single-path: a connected fill (connect_polygons, connect_infill) is one continuous
        // path per surface, so for the monotonic fillers there is no line order left to protect and
        // no_sort would only make the collection non-reversible: the chainer would be forced to enter
        // solid/top/bottom at its fixed first end, paying up to a full region-length approach travel
        // (measured 320mm on the real part), and every following surface would start from the wrong
        // side in cascade. Concentric keeps no_sort (ring order must stay outer-to-inner).
        eec->no_sort = this->no_sort() && ! (params.connect_polygons && this->reversible_when_connected());
        size_t idx   = eec->entities.size();
        if (params.use_arachne) {
            Flow new_flow = params.flow.with_spacing(float(this->spacing));
            variable_width(thick_polylines, params.extrusion_role, new_flow, eec->entities);
            thick_polylines.clear();
        }
        else if (params.connect_polygons) {
            // Cura-style single-path infill: a fully connected path closed by connect_infill() is emitted as
            // an ExtrusionLoop. GCode::extrude_loop() splits a non-perimeter loop at the point nearest to the
            // current position (the end of the last wall), so the infill starts right at the wall seam with
            // no wall->infill travel move.
            extrusion_entities_append_loops_and_paths(
                eec->entities, std::move(polylines),
                params.extrusion_role,
                flow_mm3_per_mm, float(flow_width), params.flow.height());
        }
        else {
            extrusion_entities_append_paths(
                eec->entities, std::move(polylines),
                params.extrusion_role,
                flow_mm3_per_mm, float(flow_width), params.flow.height());
        }
        if (!params.can_reverse) {
            for (size_t i = idx; i < eec->entities.size(); i++)
                eec->entities[i]->set_reverse();
        }

        // Orca: run gap fill
        this->_create_gap_fill(surface, params, eec);

        // Ginger surface_start_at_wall: a fixed order, or the chainer at G-code export (end of the greedy
        // chain nearer the nozzle) would again start at the centre, one island radius from the wall.
        if (params.start_at_wall) {
            order_surface_outside_in(eec->entities, surface->expolygon, this->spacing, params.connect_polygons);
            eec->no_sort = true;
        }
    }
}

// Orca: Dedicated function to calculate gap fill lines for the provided surface, according to the print object parameters
// and append them to the out ExtrusionEntityCollection.
void Fill::_create_gap_fill(const Surface* surface, const FillParams& params, ExtrusionEntityCollection* out){

    //Orca: just to be safe, check against null pointer for the print object config and if NULL return.
    if (this->print_object_config == nullptr) return;

    // Orca: Enable gap fill as per the user preference. Return early if gap fill is to not be applied.
    if ((this->print_object_config->gap_fill_target.value == gftNowhere) ||
        (surface->surface_type == stInternalSolid && this->print_object_config->gap_fill_target.value != gftEverywhere))
        return;

    Flow new_flow = params.flow;
    ExPolygons unextruded_areas;
    unextruded_areas = diff_ex(this->no_overlap_expolygons, union_ex(out->polygons_covered_by_spacing(10)));
    ExPolygons gapfill_areas = union_ex(unextruded_areas);
    if (!this->no_overlap_expolygons.empty())
        gapfill_areas = intersection_ex(gapfill_areas, this->no_overlap_expolygons);

    if (gapfill_areas.size() > 0 && params.density >= 1) {
        double min = 0.2 * new_flow.scaled_spacing() * (1 - INSET_OVERLAP_TOLERANCE);
        double max = 2. * new_flow.scaled_spacing();
        ExPolygons gaps_ex = diff_ex(
                                     opening_ex(gapfill_areas, float(min / 2.)),
                                     offset2_ex(gapfill_areas, -float(max / 2.), float(max / 2. + ClipperSafetyOffset)));
        //BBS: sort the gap_ex to avoid mess travel
        Points ordering_points;
        ordering_points.reserve(gaps_ex.size());
        ExPolygons gaps_ex_sorted;
        gaps_ex_sorted.reserve(gaps_ex.size());
        for (const ExPolygon &ex : gaps_ex)
            ordering_points.push_back(ex.contour.first_point());
        std::vector<Points::size_type> order2 = chain_points(ordering_points);
        for (size_t i : order2)
            gaps_ex_sorted.emplace_back(std::move(gaps_ex[i]));

        ThickPolylines polylines;
        for (ExPolygon& ex : gaps_ex_sorted) {
            //BBS: Use DP simplify to avoid duplicated points and accelerate medial-axis calculation as well.
            ex.douglas_peucker(SCALED_RESOLUTION * 0.1);
            ex.medial_axis(min, max, &polylines);
        }

        if (!polylines.empty() && !is_bridge(params.extrusion_role)) {
            polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                                           [&](const ThickPolyline& p) {
                return p.length() < scale_(params.config->filter_out_gap_fill.value);
            }), polylines.end());

            ExtrusionEntityCollection gap_fill;
            variable_width(polylines, erGapFill, params.flow, gap_fill.entities);
            auto gap = std::move(gap_fill.entities);
            out->append(gap);
        }
    }
}

// Calculate a new spacing to fill width with possibly integer number of lines,
// the first and last line being centered at the interval ends.
// This function possibly increases the spacing, never decreases,
// and for a narrow width the increase in spacing may become severe,
// therefore the adjustment is limited to 20% increase.
coord_t Fill::_adjust_solid_spacing(const coord_t width, const coord_t distance)
{
    assert(width >= 0);
    assert(distance > 0);
    // floor(width / distance)
    const auto  number_of_intervals = coord_t((width - EPSILON) / distance);
    coord_t     distance_new        = (number_of_intervals == 0) ?
        distance :
        coord_t((width - EPSILON) / number_of_intervals);
    const coordf_t factor = coordf_t(distance_new) / coordf_t(distance);
    assert(factor > 1. - 1e-5);
    // How much could the extrusion width be increased? By 20%.
    const coordf_t factor_max = 1.2;
    if (factor > factor_max)
        distance_new = coord_t(floor((coordf_t(distance) * factor_max + 0.5)));
    return distance_new;
}

// Returns orientation of the infill and the reference point of the infill pattern.
// For a normal print, the reference point is the center of a bounding box of the STL.
std::pair<float, Point> Fill::_infill_direction(const Surface *surface) const
{
    // set infill angle
    float out_angle = this->angle;

	if (out_angle == FLT_MAX) {
		//FIXME Vojtech: Add a warning?
        printf("Using undefined infill angle\n");
        out_angle = 0.f;
    }

    // Bounding box is the bounding box of a perl object Slic3r::Print::Object (c++ object Slic3r::PrintObject)
    // The bounding box is only undefined in unit tests.
    Point out_shift = empty(this->bounding_box) ?
    	surface->expolygon.contour.bounding_box().center() :
        this->bounding_box.center();

#if 0
    if (empty(this->bounding_box)) {
        printf("Fill::_infill_direction: empty bounding box!");
    } else {
        printf("Fill::_infill_direction: reference point %d, %d\n", out_shift.x, out_shift.y);
    }
#endif

    if (surface->bridge_angle >= 0) {
	    // use bridge angle
		//FIXME Vojtech: Add a debugf?
        // Slic3r::debugf "Filling bridge with angle %d\n", rad2deg($surface->bridge_angle);
#ifdef SLIC3R_DEBUG
        printf("Filling bridge with angle %f\n", surface->bridge_angle);
#endif /* SLIC3R_DEBUG */
        out_angle = float(surface->bridge_angle);
    } else if (this->layer_id != size_t(-1)) {
        // alternate fill direction
        //Orca: if template angle is not empty, don't apply layer angle
        if(!is_using_template_angle) 
            out_angle += this->_layer_angle(this->layer_id / surface->thickness_layers);
    } else {
//    	printf("Layer_ID undefined!\n");
    }

    out_angle += float(M_PI/2.);
    return std::pair<float, Point>(out_angle, out_shift);
}

// A single T joint of an infill line to a closed contour or one of its holes.
struct ContourIntersectionPoint {
    // Contour and point on a contour where an infill line is connected to.
    size_t                      contour_idx;
    size_t                      point_idx;
    // Eucleidean parameter of point_idx along its contour.
    double                      param;
    // Other intersection points along the same contour. If there is only a single T-joint on a contour
    // with an intersection line, then the prev_on_contour and next_on_contour remain nulls.
    ContourIntersectionPoint*   prev_on_contour { nullptr };
    ContourIntersectionPoint*   next_on_contour { nullptr };
    // Length of the contour not yet allocated to some extrusion path going back (clockwise), or masked out by some overlapping infill line.
    double                      contour_not_taken_length_prev { std::numeric_limits<double>::max() };
    // Length of the contour not yet allocated to some extrusion path going forward (counter-clockwise), or masked out by some overlapping infill line.
    double                      contour_not_taken_length_next { std::numeric_limits<double>::max() };
    // End point is consumed if an infill line connected to this T-joint was already connected left or right along the contour,
    // or if the infill line was processed, but it was not possible to connect it left or right along the contour.
    bool                        consumed { false };
    // Whether the contour was trimmed by an overlapping infill line, or whether part of this contour was connected to some infill line.
    bool                        prev_trimmed { false };
    bool                        next_trimmed { false };

    void                        consume_prev() { this->contour_not_taken_length_prev = 0.; this->prev_trimmed = true; this->consumed = true; }
    void                        consume_next() { this->contour_not_taken_length_next = 0.; this->next_trimmed = true; this->consumed = true; }

    void                        trim_prev(const double new_len) {
        if (new_len < this->contour_not_taken_length_prev) {
            this->contour_not_taken_length_prev = new_len;
            this->prev_trimmed = true;
        }
    }
    void                        trim_next(const double new_len) {
        if (new_len < this->contour_not_taken_length_next) {
            this->contour_not_taken_length_next = new_len;
            this->next_trimmed = true;
        }
    }

    // The end point of an infill line connected to this T-joint was not processed yet and a piece of the contour could be extruded going backwards.
    bool                        could_take_prev() const throw() { return ! this->consumed && this->contour_not_taken_length_prev > SCALED_EPSILON; }
    // The end point of an infill line connected to this T-joint was not processed yet and a piece of the contour could be extruded going forward.
    bool                        could_take_next() const throw() { return ! this->consumed && this->contour_not_taken_length_next > SCALED_EPSILON; }

    // Could extrude a complete segment from this to this->prev_on_contour.
    bool                        could_connect_prev() const throw()
        { return ! this->consumed && this->prev_on_contour != this && ! this->prev_on_contour->consumed && ! this->prev_trimmed && ! this->prev_on_contour->next_trimmed; }
    // Could extrude a complete segment from this to this->next_on_contour.
    bool                        could_connect_next() const throw()
        { return ! this->consumed && this->next_on_contour != this && ! this->next_on_contour->consumed && ! this->next_trimmed && ! this->next_on_contour->prev_trimmed; }
};

// Distance from param1 to param2 when going counter-clockwise.
static inline double closed_contour_distance_ccw(double param1, double param2, double contour_length)
{
    assert(param1 >= 0. && param1 <= contour_length);
    assert(param2 >= 0. && param2 <= contour_length);
    double d = param2 - param1;
    if (d < 0.)
        d += contour_length;
    return d;
}

// Distance from param1 to param2 when going clockwise.
static inline double closed_contour_distance_cw(double param1, double param2, double contour_length)
{
    return closed_contour_distance_ccw(param2, param1, contour_length);
}

// Length along the contour from cp1 to cp2 going counter-clockwise.
double path_length_along_contour_ccw(const ContourIntersectionPoint *cp1, const ContourIntersectionPoint *cp2, double contour_length)
{
    assert(cp1 != nullptr);
    assert(cp2 != nullptr);
    assert(cp1->contour_idx == cp2->contour_idx);
    assert(cp1 != cp2);
    return closed_contour_distance_ccw(cp1->param, cp2->param, contour_length);
}

// Lengths along the contour from cp1 to cp2 going CCW and going CW.
std::pair<double, double> path_lengths_along_contour(const ContourIntersectionPoint *cp1, const ContourIntersectionPoint *cp2, double contour_length)
{
    // Zero'th param is the length of the contour.
    double param_lo  = cp1->param;
    double param_hi  = cp2->param;
    assert(param_lo >= 0. && param_lo <= contour_length);
    assert(param_hi >= 0. && param_hi <= contour_length);
    bool  reversed  = false;
    if (param_lo > param_hi) {
        std::swap(param_lo, param_hi);
        reversed = true;
    }
    auto out = std::make_pair(param_hi - param_lo, param_lo + contour_length - param_hi);
    if (reversed)
        std::swap(out.first, out.second);
    return out;
}

// Add contour points from interval (idx_start, idx_end> to polyline.
static inline void take_cw_full(Polyline &pl, const Points &contour, size_t idx_start, size_t idx_end)
{
    assert(! pl.empty() && pl.points.back() == contour[idx_start]);
    size_t i = (idx_start == 0) ? contour.size() - 1 : idx_start - 1;
    while (i != idx_end) {
        pl.points.emplace_back(contour[i]);
        if (i == 0)
            i = contour.size();
        -- i;
    }
    pl.points.emplace_back(contour[i]);
}

// Add contour points from interval (idx_start, idx_end> to polyline, limited by the Eucleidean length taken.
static inline double take_cw_limited(Polyline &pl, const Points &contour, const std::vector<double> &params, size_t idx_start, size_t idx_end, double length_to_take)
{
    // If appending to an infill line, then the start point of a perimeter line shall match the end point of an infill line.
    assert(pl.empty() || pl.points.back() == contour[idx_start]);
    assert(contour.size() + 1 == params.size());
    assert(length_to_take > SCALED_EPSILON);
    // Length of the contour.
    double length = params.back();
    // Parameter (length from contour.front()) for the first point.
    double p0     = params[idx_start];
    // Current (2nd) point of the contour.
    size_t i      = (idx_start == 0) ? contour.size() - 1 : idx_start - 1;
    // Previous point of the contour.
    size_t iprev  = idx_start;
    // Length of the contour curve taken for iprev.
    double lprev  = 0.;

    for (;;) {
        double l = closed_contour_distance_cw(p0, params[i], length);
        if (l >= length_to_take) {
            // Trim the last segment.
            double t = double(length_to_take - lprev) / (l - lprev);
            pl.points.emplace_back(lerp(contour[iprev], contour[i], t));
            return length_to_take;
        }
        // Continue with the other segments.
        pl.points.emplace_back(contour[i]);
        if (i == idx_end)
            return l;
        iprev = i;
        lprev = l;
        if (i == 0)
            i = contour.size();
        -- i;
    }
    assert(false);
    return 0;
}

// Add contour points from interval (idx_start, idx_end> to polyline.
static inline void take_ccw_full(Polyline &pl, const Points &contour, size_t idx_start, size_t idx_end)
{
    assert(! pl.empty() && pl.points.back() == contour[idx_start]);
    size_t i = idx_start;
    if (++ i == contour.size())
        i = 0;
    while (i != idx_end) {
        pl.points.emplace_back(contour[i]);
        if (++ i == contour.size())
            i = 0;
    }
    pl.points.emplace_back(contour[i]);
}

// Add contour points from interval (idx_start, idx_end> to polyline, limited by the Eucleidean length taken.
// Returns length of the contour taken.
static inline double take_ccw_limited(Polyline &pl, const Points &contour, const std::vector<double> &params, size_t idx_start, size_t idx_end, double length_to_take)
{
    // If appending to an infill line, then the start point of a perimeter line shall match the end point of an infill line.
    assert(pl.empty() || pl.points.back() == contour[idx_start]);
    assert(contour.size() + 1 == params.size());
    assert(length_to_take > SCALED_EPSILON);
    // Length of the contour.
    double length = params.back();
    // Parameter (length from contour.front()) for the first point.
    double p0     = params[idx_start];
    // Current (2nd) point of the contour.
    size_t i      = idx_start;
    if (++ i == contour.size())
        i = 0;
    // Previous point of the contour.
    size_t iprev  = idx_start;
    // Length of the contour curve taken at iprev.
    double lprev  = 0;
    for (;;) {
        double l = closed_contour_distance_ccw(p0, params[i], length);
        if (l >= length_to_take) {
            // Trim the last segment.
            double t = double(length_to_take - lprev) / (l - lprev);
            pl.points.emplace_back(lerp(contour[iprev], contour[i], t));
            return length_to_take;
        }
        // Continue with the other segments.
        pl.points.emplace_back(contour[i]);
        if (i == idx_end)
            return l;
        iprev = i;
        lprev = l;
        if (++ i == contour.size())
            i = 0;
    }
    assert(false);
    return 0;
}

// Connect end of pl1 to the start of pl2 using the perimeter contour.
// If clockwise, then a clockwise segment from idx_start to idx_end is taken, otherwise a counter-clockwise segment is being taken.
static void take(Polyline &pl1, const Polyline &pl2, const Points &contour, size_t idx_start, size_t idx_end, bool clockwise)
{
#ifndef NDEBUG
	assert(idx_start != idx_end);
    assert(pl1.size() >= 2);
    assert(pl2.size() >= 2);
#endif /* NDEBUG */

	{
		// Reserve memory at pl1 for the connecting contour and pl2.
		int new_points = int(idx_end) - int(idx_start) - 1;
		if (new_points < 0)
			new_points += int(contour.size());
		pl1.points.reserve(pl1.points.size() + size_t(new_points) + pl2.points.size());
	}

	if (clockwise)
        take_cw_full(pl1, contour, idx_start, idx_end);
	else
        take_ccw_full(pl1, contour, idx_start, idx_end);

    pl1.points.insert(pl1.points.end(), pl2.points.begin() + 1, pl2.points.end());
}

static void take(Polyline &pl1, const Polyline &pl2, const Points &contour, ContourIntersectionPoint *cp_start, ContourIntersectionPoint *cp_end, bool clockwise)
{
    assert(cp_start->prev_on_contour != nullptr);
    assert(cp_start->next_on_contour != nullptr);
    assert(cp_end  ->prev_on_contour != nullptr);
    assert(cp_end  ->next_on_contour != nullptr);
    assert(cp_start != cp_end);

    take(pl1, pl2, contour, cp_start->point_idx, cp_end->point_idx, clockwise);

    // Mark the contour segments in between cp_start and cp_end as consumed.
    if (clockwise)
        std::swap(cp_start, cp_end);
    if (cp_start->next_on_contour != cp_end)
        for (auto *cp = cp_start->next_on_contour; cp->next_on_contour != cp_end; cp = cp->next_on_contour) {
            cp->consume_prev();
            cp->consume_next();
        }
    cp_start->consume_next();
    cp_end->consume_prev();
}

static void take_limited(
    Polyline &pl1, const Points &contour, const std::vector<double> &params,
    ContourIntersectionPoint *cp_start, ContourIntersectionPoint *cp_end, bool clockwise, double take_max_length, double line_half_width)
{
#ifndef NDEBUG
    // This is a valid case, where a single infill line connect to two different contours (outer contour + hole or two holes).
//    assert(cp_start != cp_end);
    assert(cp_start->prev_on_contour != nullptr);
    assert(cp_start->next_on_contour != nullptr);
    assert(cp_end  ->prev_on_contour != nullptr);
    assert(cp_end  ->next_on_contour != nullptr);
    assert(pl1.size() >= 2);
    assert(contour.size() + 1 == params.size());
#endif /* NDEBUG */

    if (! (clockwise ? cp_start->could_take_prev() : cp_start->could_take_next()))
        return;

    assert(pl1.points.front() == contour[cp_start->point_idx] || pl1.points.back() == contour[cp_start->point_idx]);
    bool        add_at_start = pl1.points.front() == contour[cp_start->point_idx];
    Points      pl_tmp;
    if (add_at_start) {
        pl_tmp = std::move(pl1.points);
        pl1.points.clear();
    }

    {
        // Reserve memory at pl1 for the perimeter segment.
        // Pessimizing - take the complete segment.
        int new_points = int(cp_end->point_idx) - int(cp_start->point_idx) - 1;
        if (new_points < 0)
            new_points += int(contour.size());
        pl1.points.reserve(pl1.points.size() + pl_tmp.size() + size_t(new_points));
    }

    double length = params.back();
    double length_to_go = take_max_length;
    cp_start->consumed = true;
    if (cp_start == cp_end) {
        length_to_go = std::max(0., std::min(length_to_go, length - line_half_width));
        length_to_go = std::min(length_to_go, clockwise ? cp_start->contour_not_taken_length_prev : cp_start->contour_not_taken_length_next);
        cp_start->consume_prev();
        cp_start->consume_next();
        if (length_to_go > SCALED_EPSILON)
            clockwise ?
                take_cw_limited (pl1, contour, params, cp_start->point_idx, cp_start->point_idx, length_to_go) :
                take_ccw_limited(pl1, contour, params, cp_start->point_idx, cp_start->point_idx, length_to_go);
    } else if (clockwise) {
        // Going clockwise from cp_start to cp_end.
        assert(cp_start != cp_end);
        for (ContourIntersectionPoint *cp = cp_start; cp != cp_end; cp = cp->prev_on_contour) {
            // Length of the segment from cp to cp->prev_on_contour.
            double l = closed_contour_distance_cw(cp->param, cp->prev_on_contour->param, length);
            length_to_go = std::min(length_to_go, cp->contour_not_taken_length_prev);
            //if (cp->prev_on_contour->consumed)
                // Don't overlap with an already extruded infill line.
                length_to_go = std::max(0., std::min(length_to_go, l - line_half_width));
            cp->consume_prev();
            if (l >= length_to_go) {
                if (length_to_go > SCALED_EPSILON) {
                    cp->prev_on_contour->trim_next(l - length_to_go);
                    take_cw_limited(pl1, contour, params, cp->point_idx, cp->prev_on_contour->point_idx, length_to_go);
                }
                break;
            } else {
                cp->prev_on_contour->trim_next(0.);
                take_cw_full(pl1, contour, cp->point_idx, cp->prev_on_contour->point_idx);
                length_to_go -= l;
            }
        }
    } else {
        assert(cp_start != cp_end);
        for (ContourIntersectionPoint *cp = cp_start; cp != cp_end; cp = cp->next_on_contour) {
            double l = closed_contour_distance_ccw(cp->param, cp->next_on_contour->param, length);
            length_to_go = std::min(length_to_go, cp->contour_not_taken_length_next);
            //if (cp->next_on_contour->consumed)
                // Don't overlap with an already extruded infill line.
                length_to_go = std::max(0., std::min(length_to_go, l - line_half_width));
            cp->consume_next();
            if (l >= length_to_go) {
                if (length_to_go > SCALED_EPSILON) {
                    cp->next_on_contour->trim_prev(l - length_to_go);
                    take_ccw_limited(pl1, contour, params, cp->point_idx, cp->next_on_contour->point_idx, length_to_go);
                }
                break;
            } else {
                cp->next_on_contour->trim_prev(0.);
                take_ccw_full(pl1, contour, cp->point_idx, cp->next_on_contour->point_idx);
                length_to_go -= l;
            }
        }
    }

    if (add_at_start) {
        pl1.reverse();
        append(pl1.points, pl_tmp);
    }
}

// Return an index of start of a segment and a point of the clipping point at distance from the end of polyline.
struct SegmentPoint {
	// Segment index, defining a line <idx_segment, idx_segment + 1).
	size_t idx_segment = std::numeric_limits<size_t>::max();
	// Parameter of point in <0, 1) along the line <idx_segment, idx_segment + 1)
	double t;
	Vec2d  point;

	bool valid() const { return idx_segment != std::numeric_limits<size_t>::max(); }
};

static inline SegmentPoint clip_start_segment_and_point(const Points &polyline, double distance)
{
	assert(polyline.size() >= 2);
	assert(distance > 0.);
	// Initialized to "invalid".
	SegmentPoint out;
	if (polyline.size() >= 2) {
	    Vec2d pt_prev = polyline.front().cast<double>();
        for (size_t i = 1; i < polyline.size(); ++ i) {
			Vec2d pt = polyline[i].cast<double>();
			Vec2d v = pt - pt_prev;
	        double l = v.norm();
	        if (l > distance) {
	        	out.idx_segment = i - 1;
	        	out.t 			= distance / l;
	        	out.point 		= pt_prev + out.t * v;
	            break;
	        }
	        distance -= l;
	        pt_prev = pt;
	    }
	}
	return out;
}

static inline SegmentPoint clip_end_segment_and_point(const Points &polyline, double distance)
{
	assert(polyline.size() >= 2);
	assert(distance > 0.);
	// Initialized to "invalid".
	SegmentPoint out;
	if (polyline.size() >= 2) {
	    Vec2d pt_next = polyline.back().cast<double>();
		for (int i = int(polyline.size()) - 2; i >= 0; -- i) {
			Vec2d pt = polyline[i].cast<double>();
			Vec2d v = pt - pt_next;
	        double l = v.norm();
	        if (l > distance) {
	        	out.idx_segment = i;
	        	out.t 			= distance / l;
	        	out.point 		= pt_next + out.t * v;
				// Store the parameter referenced to the starting point of a segment.
				out.t			= 1. - out.t;
	            break;
	        }
	        distance -= l;
	        pt_next = pt;
	    }
	}
	return out;
}

// Calculate intersection of a line with a thick segment.
// Returns Eucledian parameters of the line / thick segment overlap.
static inline bool line_rounded_thick_segment_collision(
    const Vec2d &line_a,    const Vec2d &line_b,
    const Vec2d &segment_a, const Vec2d &segment_b, const double offset,
    std::pair<double, double> &out_interval)
{
    const Vec2d  line_v0   = line_b - line_a;
    double       lv        = line_v0.squaredNorm();

    const Vec2d  segment_v = segment_b - segment_a;
    const double segment_l = segment_v.norm();
    const double offset2   = offset * offset;

    bool intersects = false;
    if (lv < SCALED_EPSILON * SCALED_EPSILON)
    {
        // Very short line vector. Just test whether the center point is inside the offset line.
        Vec2d lpt = 0.5 * (line_a + line_b);
        if (segment_l > SCALED_EPSILON) {
            intersects = line_alg::distance_to_squared(Linef{ segment_a, segment_b }, lpt) < offset2;
        } else
            intersects = (0.5 * (segment_a + segment_b) - lpt).squaredNorm() < offset2;
        if (intersects) {
            out_interval.first = 0.;
            out_interval.second = sqrt(lv);
        }
    }
    else
    {
        // Output interval.
        double tmin = std::numeric_limits<double>::max();
        double tmax = -tmin;
        auto extend_interval = [&tmin, &tmax](double atmin, double atmax) {
            tmin = std::min(tmin, atmin);
            tmax = std::max(tmax, atmax);
        };

        // Intersections with the inflated segment end points.
        auto ray_circle_intersection_interval_extend = [&extend_interval](const Vec2d &segment_pt, const double offset2, const Vec2d &line_pt, const Vec2d &line_vec) {
            std::pair<Vec2d, Vec2d> pts;
            Vec2d  p0 = line_pt - segment_pt;
            double lv2 = line_vec.squaredNorm();
            if (Geometry::ray_circle_intersections_r2_lv2_c(offset2, line_vec.y(), - line_vec.x(), lv2, - line_vec.y() * p0.x() + line_vec.x() * p0.y(), pts)) {
                double tmin = (pts.first  - p0).dot(line_vec) / lv2;
                double tmax = (pts.second - p0).dot(line_vec) / lv2;
                if (tmin > tmax)
                    std::swap(tmin, tmax);
                tmin = std::max(tmin, 0.);
                tmax = std::min(tmax, 1.);
                if (tmin <= tmax)
                    extend_interval(tmin, tmax);
            }
        };

        // Intersections with the inflated segment.
        if (segment_l > SCALED_EPSILON) {
            ray_circle_intersection_interval_extend(segment_a, offset2, line_a, line_v0);
            ray_circle_intersection_interval_extend(segment_b, offset2, line_a, line_v0);
            // Clip the line segment transformed into a coordinate space of the segment,
            // where the segment spans (0, 0) to (segment_l, 0).
            const Vec2d dir_x = segment_v / segment_l;
            const Vec2d dir_y(- dir_x.y(), dir_x.x());
            const Vec2d line_p0(line_a - segment_a);
            std::pair<double, double> interval;
            if (Geometry::liang_barsky_line_clipping_interval(
                    Vec2d(line_p0.dot(dir_x), line_p0.dot(dir_y)),
                    Vec2d(line_v0.dot(dir_x), line_v0.dot(dir_y)),
                    BoundingBoxf(Vec2d(0., - offset), Vec2d(segment_l, offset)),
                    interval))
                extend_interval(interval.first, interval.second);
        } else
            ray_circle_intersection_interval_extend(0.5 * (segment_a + segment_b), offset, line_a, line_v0);

        intersects = tmin <= tmax;
        if (intersects) {
            lv = sqrt(lv);
            out_interval.first  = tmin * lv;
            out_interval.second = tmax * lv;
        }
    }

#if 0
    {
        BoundingBox bbox;
        bbox.merge(line_a.cast<coord_t>());
        bbox.merge(line_a.cast<coord_t>());
        bbox.merge(segment_a.cast<coord_t>());
        bbox.merge(segment_b.cast<coord_t>());
        static int iRun = 0;
        ::Slic3r::SVG svg(debug_out_path("%s-%03d.svg", "line-thick-segment-intersect", iRun ++), bbox);
        svg.draw(Line(line_a.cast<coord_t>(), line_b.cast<coord_t>()), "black");
        svg.draw(Line(segment_a.cast<coord_t>(), segment_b.cast<coord_t>()), "blue", offset * 2.);
        svg.draw(segment_a.cast<coord_t>(), "blue", offset);
        svg.draw(segment_b.cast<coord_t>(), "blue", offset);
        svg.draw(Line(segment_a.cast<coord_t>(), segment_b.cast<coord_t>()), "black");
        if (intersects)
            svg.draw(Line((line_a + (line_b - line_a).normalized() * out_interval.first).cast<coord_t>(),
                          (line_a + (line_b - line_a).normalized() * out_interval.second).cast<coord_t>()), "red");
    }
#endif

    return intersects;
}

#ifndef NDEBUG
static inline bool inside_interval(double low, double high, double p)
{
    return p >= low && p <= high;
}

static inline bool interval_inside_interval(double outer_low, double outer_high, double inner_low, double inner_high, double epsilon)
{
    outer_low -= epsilon;
    outer_high += epsilon;
    return inside_interval(outer_low, outer_high, inner_low) && inside_interval(outer_low, outer_high, inner_high);
}

static inline bool cyclic_interval_inside_interval(double outer_low, double outer_high, double inner_low, double inner_high, double length)
{
    if (outer_low > outer_high)
        outer_high += length;
    if (inner_low > inner_high)
        inner_high += length;
    else if (inner_high < outer_low) {
        inner_low += length;
        inner_high += length;
    }
    return interval_inside_interval(outer_low, outer_high, inner_low, inner_high, double(SCALED_EPSILON));
}
#endif // NDEBUG

#ifdef INFILL_DEBUG_OUTPUT
static void export_infill_to_svg(
    // Boundary contour, along which the perimeter extrusions will be drawn.
    const std::vector<Points>                              &boundary,
    // Parametrization of boundary with Euclidian length.
    const std::vector<std::vector<double>>                 &boundary_parameters,
    // Intersections (T-joints) of the infill lines with the boundary.
    std::vector<std::vector<ContourIntersectionPoint*>>    &boundary_intersections,
    // Infill lines, either completely inside the boundary, or touching the boundary.
    const Polylines                                        &infill,
    const coord_t                                           scaled_spacing,
    const std::string                                      &path,
    const Polylines                                        &overlap_lines = Polylines(),
    const Polylines                                        &polylines = Polylines(),
    const Points                                           &pts = Points())
{
    Polygons    polygons;
    std::transform(boundary.begin(), boundary.end(), std::back_inserter(polygons), [](auto &pts) { return Polygon(pts); });
    ExPolygons  expolygons = union_ex(polygons);
    BoundingBox bbox = get_extents(polygons);
    bbox.offset(scale_(3.));

    ::Slic3r::SVG svg(path, bbox);
    // Draw the filled infill polygons.
    svg.draw(expolygons);

    // Draw the pieces of boundary allowed to be used as anchors of infill lines, not yet consumed.
    const std::string color_boundary_trimmed     = "blue";
    const std::string color_boundary_not_trimmed = "yellow";
    const coordf_t    boundary_line_width        = scaled_spacing;
    svg.draw_outline(polygons, "red", boundary_line_width);
    for (const std::vector<ContourIntersectionPoint*> &intersections : boundary_intersections) {
        const size_t                 boundary_idx  = &intersections - boundary_intersections.data();
        const Points                &contour       = boundary[boundary_idx];
        const std::vector<double>   &contour_param = boundary_parameters[boundary_idx];
        for (const ContourIntersectionPoint *ip : intersections) {
            assert(ip->next_trimmed == ip->next_on_contour->prev_trimmed);
            assert(ip->prev_trimmed == ip->prev_on_contour->next_trimmed);
            {
                Polyline pl { contour[ip->point_idx] };
                if (ip->next_trimmed) {
                    if (ip->contour_not_taken_length_next > SCALED_EPSILON) {
                        take_ccw_limited(pl, contour, contour_param, ip->point_idx, ip->next_on_contour->point_idx, ip->contour_not_taken_length_next);
                        svg.draw(pl, color_boundary_trimmed, boundary_line_width);
                    }
                } else {
                    take_ccw_full(pl, contour, ip->point_idx, ip->next_on_contour->point_idx);
                    svg.draw(pl, color_boundary_not_trimmed, boundary_line_width);
                }
            }
            {
                Polyline pl { contour[ip->point_idx] };
                if (ip->prev_trimmed) {
                    if (ip->contour_not_taken_length_prev > SCALED_EPSILON) {
                        take_cw_limited(pl, contour, contour_param, ip->point_idx, ip->prev_on_contour->point_idx, ip->contour_not_taken_length_prev);
                        svg.draw(pl, color_boundary_trimmed, boundary_line_width);
                    }
                } else {
                    take_cw_full(pl, contour, ip->point_idx, ip->prev_on_contour->point_idx);
                    svg.draw(pl, color_boundary_not_trimmed, boundary_line_width);
                }
            }
        }
    }

    // Draw the full infill polygon boundary.
    svg.draw_outline(polygons, "green");

    // Draw the infill lines, first the full length with red color, then a slightly shortened length with black color.
    svg.draw(infill, "brown");
    static constexpr double trim_length = scale_(0.15);
    for (Polyline polyline : infill)
        if (! polyline.empty()) {
            Vec2d a = polyline.points.front().cast<double>();
            Vec2d d = polyline.points.back().cast<double>();
            if (polyline.size() == 2) {
                Vec2d v = d - a;
                double l = v.norm();
                if (l > 2. * trim_length) {
                    a += v * trim_length / l;
                    d -= v * trim_length / l;
                    polyline.points.front() = a.cast<coord_t>();
                    polyline.points.back() = d.cast<coord_t>();
                } else
                    polyline.points.clear();
            } else if (polyline.size() > 2) {
                Vec2d b = polyline.points[1].cast<double>();
                Vec2d c = polyline.points[polyline.points.size() - 2].cast<double>();
                Vec2d v = b - a;
                double l = v.norm();
                if (l > trim_length) {
                    a += v * trim_length / l;
                    polyline.points.front() = a.cast<coord_t>();
                } else
                    polyline.points.erase(polyline.points.begin());
                v = d - c;
                l = v.norm();
                if (l > trim_length)
                    polyline.points.back() = (d - v * trim_length / l).cast<coord_t>();
                else
                    polyline.points.pop_back();
            }
            svg.draw(polyline, "black");
        }

    svg.draw(overlap_lines, "red", scale_(0.05));
    svg.draw(polylines, "magenta", scale_(0.05));
    svg.draw(pts, "magenta");
}
#endif // INFILL_DEBUG_OUTPUT

#ifndef NDEBUG
bool validate_boundary_intersections(const std::vector<std::vector<ContourIntersectionPoint*>> &boundary_intersections)
{
    for (const std::vector<ContourIntersectionPoint*>& contour : boundary_intersections) {
        for (ContourIntersectionPoint* ip : contour) {
            assert(ip->next_trimmed == ip->next_on_contour->prev_trimmed);
            assert(ip->prev_trimmed == ip->prev_on_contour->next_trimmed);
        }
    }
    return true;
}
#endif // NDEBUG

// Mark the segments of split boundary as consumed if they are very close to some of the infill line.
void mark_boundary_segments_touching_infill(
    // Boundary contour, along which the perimeter extrusions will be drawn.
	const std::vector<Points>                              &boundary,
    // Parametrization of boundary with Euclidian length.
	const std::vector<std::vector<double>>                 &boundary_parameters,
    // Intersections (T-joints) of the infill lines with the boundary.
    std::vector<std::vector<ContourIntersectionPoint*>>    &boundary_intersections,
    // Bounding box around the boundary.
	const BoundingBox 		                               &boundary_bbox,
    // Infill lines, either completely inside the boundary, or touching the boundary.
	const Polylines 		                               &infill,
    // How much of the infill ends should be ignored when marking the boundary segments?
	const double			                                clip_distance,
    // Roughly width of the infill line.
	const double 				                            distance_colliding)
{
    assert(boundary.size() == boundary_parameters.size());
#ifndef NDEBUG
    for (size_t i = 0; i < boundary.size(); ++ i)
        assert(boundary[i].size() + 1 == boundary_parameters[i].size());
    assert(validate_boundary_intersections(boundary_intersections));
#endif

#ifdef INFILL_DEBUG_OUTPUT
    static int iRun = 0;
    ++ iRun;
    int iStep = 0;
    export_infill_to_svg(boundary, boundary_parameters, boundary_intersections, infill, distance_colliding * 2, debug_out_path("%s-%03d.svg", "FillBase-mark_boundary_segments_touching_infill-start", iRun));
    Polylines perimeter_overlaps;
#endif // INFILL_DEBUG_OUTPUT

	EdgeGrid::Grid grid;
    // Make sure that the the grid is big enough for queries against the thick segment.
	grid.set_bbox(boundary_bbox.inflated(distance_colliding * 1.43));
	// Inflate the bounding box by a thick line width.
	grid.create(boundary, coord_t(std::max(clip_distance, distance_colliding) + scale_(10.)));

    // Visitor for the EdgeGrid to trim boundary_intersections with existing infill lines.
	struct Visitor {
		Visitor(const EdgeGrid::Grid &grid,
                const std::vector<Points> &boundary, const std::vector<std::vector<double>> &boundary_parameters, std::vector<std::vector<ContourIntersectionPoint*>> &boundary_intersections,
                const double radius) :
			grid(grid), boundary(boundary), boundary_parameters(boundary_parameters), boundary_intersections(boundary_intersections), radius(radius), trim_l_threshold(0.5 * radius) {}

        // Init with a segment of an infill line.
		void init(const Vec2d &infill_pt1, const Vec2d &infill_pt2) {
			this->infill_pt1 = &infill_pt1;
			this->infill_pt2 = &infill_pt2;
            this->infill_bbox.reset();
            this->infill_bbox.merge(infill_pt1);
            this->infill_bbox.merge(infill_pt2);
            this->infill_bbox.offset(this->radius + SCALED_EPSILON);
        }

		bool operator()(coord_t iy, coord_t ix) {
			// Called with a row and colum of the grid cell, which is intersected by a line.
			auto cell_data_range = this->grid.cell_data_range(iy, ix);
			for (auto it_contour_and_segment = cell_data_range.first; it_contour_and_segment != cell_data_range.second; ++ it_contour_and_segment) {
				// End points of the line segment and their vector.
				auto segment = this->grid.segment(*it_contour_and_segment);
                std::vector<ContourIntersectionPoint*> &intersections = boundary_intersections[it_contour_and_segment->first];
                if (intersections.empty())
                    // There is no infil line touching this contour, thus effort will be saved to calculate overlap with other infill lines.
                    continue;
				const Vec2d seg_pt1 = segment.first.cast<double>();
				const Vec2d seg_pt2 = segment.second.cast<double>();
                std::pair<double, double> interval;
                BoundingBoxf bbox_seg;
                bbox_seg.merge(seg_pt1);
                bbox_seg.merge(seg_pt2);
#ifdef INFILL_DEBUG_OUTPUT
                //if (this->infill_bbox.overlap(bbox_seg)) this->perimeter_overlaps.push_back({ segment.first, segment.second });
#endif // INFILL_DEBUG_OUTPUT
                if (this->infill_bbox.overlap(bbox_seg) && line_rounded_thick_segment_collision(seg_pt1, seg_pt2, *this->infill_pt1, *this->infill_pt2, this->radius, interval)) {
                    // The boundary segment intersects with the infill segment thickened by radius.
                    // Interval is specified in Euclidian length from seg_pt1 to seg_pt2.
                    // 1) Find the Euclidian parameters of seg_pt1 and seg_pt2 on its boundary contour.
                    const std::vector<double> &contour_parameters = boundary_parameters[it_contour_and_segment->first];
                    const double contour_length = contour_parameters.back();
					const double param_seg_pt1  = contour_parameters[it_contour_and_segment->second];
                    const double param_seg_pt2  = contour_parameters[it_contour_and_segment->second + 1];
#ifdef INFILL_DEBUG_OUTPUT
                    this->perimeter_overlaps.push_back({ Point((seg_pt1 + (seg_pt2 - seg_pt1).normalized() * interval.first).cast<coord_t>()),
                                                         Point((seg_pt1 + (seg_pt2 - seg_pt1).normalized() * interval.second).cast<coord_t>()) });
#endif // INFILL_DEBUG_OUTPUT
                    assert(interval.first >= 0.);
                    assert(interval.second >= 0.);
                    assert(interval.first <= interval.second);
                    const auto param_overlap1 = std::min(param_seg_pt2, param_seg_pt1 + interval.first);
                    const auto param_overlap2 = std::min(param_seg_pt2, param_seg_pt1 + interval.second);
                    // 2) Find the ContourIntersectionPoints before param_overlap1 and after param_overlap2.
                    // Find the span of ContourIntersectionPoints, that is trimmed by the interval (param_overlap1, param_overlap2).
                    ContourIntersectionPoint *ip_low, *ip_high;
                    if (intersections.size() == 1) {
                        // Only a single infill line touches this contour.
                        ip_low = ip_high = intersections.front();
                    } else {
                        assert(intersections.size() > 1);
                        auto it_low  = Slic3r::lower_bound_by_predicate(intersections.begin(), intersections.end(), [param_overlap1](const ContourIntersectionPoint *l) { return l->param < param_overlap1; });
                        auto it_high = Slic3r::lower_bound_by_predicate(intersections.begin(), intersections.end(), [param_overlap2](const ContourIntersectionPoint *l) { return l->param < param_overlap2; });
                        ip_low  = it_low  == intersections.end() ? intersections.front() : *it_low;
                        ip_high = it_high == intersections.end() ? intersections.front() : *it_high;
                        if (ip_low->param != param_overlap1)
                            ip_low = ip_low->prev_on_contour;
                        assert(ip_low != ip_high);
                        // Verify that the interval (param_overlap1, param_overlap2) is inside the interval (ip_low->param, ip_high->param).
                        assert(cyclic_interval_inside_interval(ip_low->param, ip_high->param, param_overlap1, param_overlap2, contour_length));
                    }
                    assert(validate_boundary_intersections(boundary_intersections));
                    // Mark all ContourIntersectionPoints between ip_low and ip_high as consumed.
                    if (ip_low->next_on_contour != ip_high)
                        for (ContourIntersectionPoint *ip = ip_low->next_on_contour; ip != ip_high; ip = ip->next_on_contour) {
                            ip->consume_prev();
                            ip->consume_next();
                        }
                    // Subtract the interval from the first and last segments.
                    double trim_l = closed_contour_distance_ccw(ip_low->param, param_overlap1, contour_length);
                    //if (trim_l > trim_l_threshold)
                        ip_low->trim_next(trim_l);
                    trim_l = closed_contour_distance_ccw(param_overlap2, ip_high->param, contour_length);
                    //if (trim_l > trim_l_threshold)
                        ip_high->trim_prev(trim_l);
                    assert(ip_low->next_trimmed == ip_high->prev_trimmed);
                    assert(validate_boundary_intersections(boundary_intersections));
                    //FIXME mark point as consumed?
                    //FIXME verify the sequence between prev and next?
#ifdef INFILL_DEBUG_OUTPUT
					{
#if 0
                        static size_t iRun = 0;
						ExPolygon expoly(Polygon(*grid.contours().front()));
						for (size_t i = 1; i < grid.contours().size(); ++i)
							expoly.holes.emplace_back(Polygon(*grid.contours()[i]));
						SVG svg(debug_out_path("%s-%d.svg", "FillBase-mark_boundary_segments_touching_infill", iRun ++).c_str(), get_extents(expoly));
						svg.draw(expoly, "green");
						svg.draw(Line(segment.first, segment.second), "red");
						svg.draw(Line(this->infill_pt1->cast<coord_t>(), this->infill_pt2->cast<coord_t>()), "magenta");
#endif
                    }
#endif // INFILL_DEBUG_OUTPUT
				}
			}
			// Continue traversing the grid along the edge.
			return true;
		}

		const EdgeGrid::Grid 			   			        &grid;
		const std::vector<Points> 					        &boundary;
        const std::vector<std::vector<double>>              &boundary_parameters;
        std::vector<std::vector<ContourIntersectionPoint*>> &boundary_intersections;
		// Maximum distance between the boundary and the infill line allowed to consider the boundary not touching the infill line.
		const double								         radius;
        // Region around the contour / infill line intersection point, where the intersections are ignored.
        const double                                         trim_l_threshold;

		const Vec2d 								        *infill_pt1;
		const Vec2d 								        *infill_pt2;
        BoundingBoxf                                         infill_bbox;

#ifdef INFILL_DEBUG_OUTPUT
        Polylines                                            perimeter_overlaps;
#endif // INFILL_DEBUG_OUTPUT
	} visitor(grid, boundary, boundary_parameters, boundary_intersections, distance_colliding);

	for (const Polyline &polyline : infill) {
#ifdef INFILL_DEBUG_OUTPUT
        ++ iStep;
#endif // INFILL_DEBUG_OUTPUT
		// Clip the infill polyline by the Eucledian distance along the polyline.
		SegmentPoint start_point = clip_start_segment_and_point(polyline.points, clip_distance);
		SegmentPoint end_point   = clip_end_segment_and_point(polyline.points, clip_distance);
		if (start_point.valid() && end_point.valid() &&
			(start_point.idx_segment < end_point.idx_segment || (start_point.idx_segment == end_point.idx_segment && start_point.t < end_point.t))) {
			// The clipped polyline is non-empty.
#ifdef INFILL_DEBUG_OUTPUT
            visitor.perimeter_overlaps.clear();
#endif // INFILL_DEBUG_OUTPUT
			for (size_t point_idx = start_point.idx_segment; point_idx <= end_point.idx_segment; ++ point_idx) {
//FIXME extend the EdgeGrid to suport tracing a thick line.
#if 0
				Point pt1, pt2;
				Vec2d pt1d, pt2d;
				if (point_idx == start_point.idx_segment) {
					pt1d = start_point.point;
					pt1  = pt1d.cast<coord_t>();
				} else {
					pt1  = polyline.points[point_idx];
					pt1d = pt1.cast<double>();
				}
				if (point_idx == start_point.idx_segment) {
					pt2d = end_point.point;
					pt2  = pt1d.cast<coord_t>();
				} else {
					pt2  = polyline.points[point_idx];
					pt2d = pt2.cast<double>();
				}
				visitor.init(pt1d, pt2d);
				grid.visit_cells_intersecting_thick_line(pt1, pt2, distance_colliding, visitor);
#else
				Vec2d pt1 = (point_idx == start_point.idx_segment) ? start_point.point : polyline.points[point_idx    ].cast<double>();
				Vec2d pt2 = (point_idx == end_point  .idx_segment) ? end_point  .point : polyline.points[point_idx + 1].cast<double>();
#if 0
					{
						static size_t iRun = 0;
						ExPolygon expoly(Polygon(*grid.contours().front()));
						for (size_t i = 1; i < grid.contours().size(); ++i)
							expoly.holes.emplace_back(Polygon(*grid.contours()[i]));
						SVG svg(debug_out_path("%s-%d.svg", "FillBase-mark_boundary_segments_touching_infill0", iRun ++).c_str(), get_extents(expoly));
						svg.draw(expoly, "green");
						svg.draw(polyline, "blue");
						svg.draw(Line(pt1.cast<coord_t>(), pt2.cast<coord_t>()), "magenta", scale_(0.1));
					}
#endif
				visitor.init(pt1, pt2);
				// Simulate tracing of a thick line. This only works reliably if distance_colliding <= grid cell size.
				Vec2d v = (pt2 - pt1).normalized() * distance_colliding;
				Vec2d vperp = perp(v);
				Vec2d a = pt1 - v - vperp;
				Vec2d b = pt2 + v - vperp;
                assert(grid.bbox().contains(a.cast<coord_t>()));
                assert(grid.bbox().contains(b.cast<coord_t>()));
				grid.visit_cells_intersecting_line(a.cast<coord_t>(), b.cast<coord_t>(), visitor);
				a = pt1 - v + vperp;
				b = pt2 + v + vperp;
                assert(grid.bbox().contains(a.cast<coord_t>()));
                assert(grid.bbox().contains(b.cast<coord_t>()));
                grid.visit_cells_intersecting_line(a.cast<coord_t>(), b.cast<coord_t>(), visitor);
#endif
#ifdef INFILL_DEBUG_OUTPUT
//                export_infill_to_svg(boundary, boundary_parameters, boundary_intersections, infill, distance_colliding * 2, debug_out_path("%s-%03d-%03d-%03d.svg", "FillBase-mark_boundary_segments_touching_infill-step", iRun, iStep, int(point_idx)), { polyline });
#endif // INFILL_DEBUG_OUTPUT
			}
#ifdef INFILL_DEBUG_OUTPUT
            Polylines perimeter_overlaps;
            export_infill_to_svg(boundary, boundary_parameters, boundary_intersections, infill, distance_colliding * 2, debug_out_path("%s-%03d-%03d.svg", "FillBase-mark_boundary_segments_touching_infill-step", iRun, iStep), visitor.perimeter_overlaps, { polyline });
            append(perimeter_overlaps, std::move(visitor.perimeter_overlaps));
            perimeter_overlaps.clear();
#endif // INFILL_DEBUG_OUTPUT
        }
	}

#ifdef INFILL_DEBUG_OUTPUT
    export_infill_to_svg(boundary, boundary_parameters, boundary_intersections, infill, distance_colliding * 2, debug_out_path("%s-%03d.svg", "FillBase-mark_boundary_segments_touching_infill-end", iRun), perimeter_overlaps);
#endif // INFILL_DEBUG_OUTPUT
    assert(validate_boundary_intersections(boundary_intersections));
}

void Fill::connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary_src, Polylines &polylines_out, const double spacing, const FillParams &params)
{
	assert(! boundary_src.contour.points.empty());
    auto polygons_src = reserve_vector<const Polygon*>(boundary_src.holes.size() + 1);
    polygons_src.emplace_back(&boundary_src.contour);
    for (const Polygon &polygon : boundary_src.holes)
        polygons_src.emplace_back(&polygon);

    connect_infill(std::move(infill_ordered), polygons_src, get_extents(boundary_src.contour), polylines_out, spacing, params);
}

void Fill::connect_infill(Polylines &&infill_ordered, const Polygons &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params)
{
    auto polygons_src = reserve_vector<const Polygon*>(boundary_src.size());
    for (const Polygon &polygon : boundary_src)
        polygons_src.emplace_back(&polygon);

    connect_infill(std::move(infill_ordered), polygons_src, bbox, polylines_out, spacing, params);
}

static constexpr auto boundary_idx_unconnected = std::numeric_limits<size_t>::max();

struct BoundaryInfillGraph
{
    std::vector<Points>                     boundary;
    std::vector<std::vector<double>>        boundary_params;
    std::vector<ContourIntersectionPoint>   map_infill_end_point_to_boundary;

    const Point&    point(const ContourIntersectionPoint &cp) const {
        assert(cp.contour_idx != size_t(-1));
        assert(cp.point_idx != size_t(-1));
        return this->boundary[cp.contour_idx][cp.point_idx];
    }

    const Point&    infill_end_point(size_t infill_end_point_idx) const {
        return this->point(this->map_infill_end_point_to_boundary[infill_end_point_idx]);
    }

    const Point     interpolate_contour_point(const ContourIntersectionPoint &cp, double param) {
        const Points                &contour        = this->boundary[cp.contour_idx];
        const std::vector<double>   &contour_params = this->boundary_params[cp.contour_idx];
        // Find the start of a contour segment with param.
        auto it = std::lower_bound(contour_params.begin(), contour_params.end(), param);
        if (*it != param) {
            assert(it != contour_params.begin());
            -- it;
        }
        size_t i = it - contour_params.begin();
        if (i == contour.size())
            i = 0;
        double t1 = contour_params[i];
        double t2 = next_value_modulo(i, contour_params);
        return lerp(contour[i], next_value_modulo(i, contour), (param - t1) / (t2 - t1));
    }

    enum Direction {
        Left,
        Right,
        Up,
        Down,
        Taken,
    };

    static Direction dir(const Point &p1, const Point &p2) {
        return p1.x() == p2.x() ?
            (p1.y() < p2.y() ? Up : Down) :
            (p1.x() < p2.x() ? Right : Left);
    }

    const Direction dir_prev(const ContourIntersectionPoint &cp) const {
        assert(cp.prev_on_contour);
        return cp.could_take_prev() ?
            dir(this->point(cp), this->point(*cp.prev_on_contour)) :
            Taken;
    }

    const Direction dir_next(const ContourIntersectionPoint &cp) const {
        assert(cp.next_on_contour);
        return cp.could_take_next() ?
            dir(this->point(cp), this->point(*cp.next_on_contour)) :
            Taken;
    }

    bool            first(const ContourIntersectionPoint &cp) const {
        return ((&cp - this->map_infill_end_point_to_boundary.data()) & 1) == 0;
    }

    const ContourIntersectionPoint& other(const ContourIntersectionPoint &cp) const {
        return this->map_infill_end_point_to_boundary[((&cp - this->map_infill_end_point_to_boundary.data()) ^ 1)];
    }

    ContourIntersectionPoint& other(const ContourIntersectionPoint &cp) {
        return this->map_infill_end_point_to_boundary[((&cp - this->map_infill_end_point_to_boundary.data()) ^ 1)];
    }

    bool            prev_vertical(const ContourIntersectionPoint &cp) const {
        return this->point(cp).x() == this->point(*cp.prev_on_contour).x();
    }

    bool            next_vertical(const ContourIntersectionPoint &cp) const {
        return this->point(cp).x() == this->point(*cp.next_on_contour).x();
    }

};


// After mark_boundary_segments_touching_infill() marks boundary segments overlapping trimmed infill lines,
// there are possibly some very short boundary segments unmarked, but overlapping the untrimmed infill lines fully
// Mark those short boundary segments.
static inline void mark_boundary_segments_overlapping_infill(
    BoundaryInfillGraph                                    &graph,
    // Infill lines, either completely inside the boundary, or touching the boundary.
    const Polylines                                        &infill,
    // Spacing (width) of the infill lines.
    const double                                            spacing)
{
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        const Points                &contour         = graph.boundary[cp.contour_idx];
        const std::vector<double>   &contour_params  = graph.boundary_params[cp.contour_idx];
        const Polyline              &infill_polyline = infill[(&cp - graph.map_infill_end_point_to_boundary.data()) / 2];
        const double                 radius          = 0.5 * (spacing + SCALED_EPSILON);
        assert(infill_polyline.size() == 2);
        const Linef                  infill_line { infill_polyline.points.front().cast<double>(), infill_polyline.points.back().cast<double>() };
        if (cp.could_take_next()) {
            bool inside = true;
            for (size_t i = cp.point_idx; i != cp.next_on_contour->point_idx; ) {
                size_t j = next_idx_modulo(i, contour);
                const Vec2d seg_pt2 = contour[j].cast<double>();
                if (line_alg::distance_to_squared(infill_line, seg_pt2) < radius * radius) {
                    // The segment is completely inside.
                } else {
                    std::pair<double, double> interval;
                    line_rounded_thick_segment_collision(contour[i].cast<double>(), seg_pt2, infill_line.a, infill_line.b, radius, interval);
                    assert(interval.first == 0.);
                    double len_out = closed_contour_distance_ccw(contour_params[cp.point_idx], contour_params[i], contour_params.back()) + interval.second;
                    if (len_out < cp.contour_not_taken_length_next) {
                        // Leaving the infill line region before exiting cp.contour_not_taken_length_next,
                        // thus at least some of the contour is outside and we will extrude this segment.
                        inside = false;
                        break;
                    }
                }
                if (closed_contour_distance_ccw(contour_params[cp.point_idx], contour_params[j], contour_params.back()) >= cp.contour_not_taken_length_next)
                    break;
                i = j;
            }
            if (inside) {
                if (! cp.next_trimmed)
                    // The arc from cp to cp.next_on_contour was not trimmed yet, however it is completely overlapping the infill line.
                    cp.next_on_contour->trim_prev(0);
                cp.trim_next(0);
            }
        } else
            cp.trim_next(0);
        if (cp.could_take_prev()) {
            bool inside = true;
            for (size_t i = cp.point_idx; i != cp.prev_on_contour->point_idx; ) {
                size_t j = prev_idx_modulo(i, contour);
                const Vec2d seg_pt2 = contour[j].cast<double>();
                // Distance of the second segment line from the infill line.
                if (line_alg::distance_to_squared(infill_line, seg_pt2) < radius * radius) {
                    // The segment is completely inside.
                } else {
                    std::pair<double, double> interval;
                    line_rounded_thick_segment_collision(contour[i].cast<double>(), seg_pt2, infill_line.a, infill_line.b, radius, interval);
                    assert(interval.first == 0.);
                    double len_out = closed_contour_distance_cw(contour_params[cp.point_idx], contour_params[i], contour_params.back()) + interval.second;
                    if (len_out < cp.contour_not_taken_length_prev) {
                        // Leaving the infill line region before exiting cp.contour_not_taken_length_next,
                        // thus at least some of the contour is outside and we will extrude this segment.
                        inside = false;
                        break;
                    }
                }
                if (closed_contour_distance_cw(contour_params[cp.point_idx], contour_params[j], contour_params.back()) >= cp.contour_not_taken_length_prev)
                    break;
                i = j;
            }
            if (inside) {
                if (! cp.prev_trimmed)
                    // The arc from cp to cp.prev_on_contour was not trimmed yet, however it is completely overlapping the infill line.
                    cp.prev_on_contour->trim_next(0);
                cp.trim_prev(0);
            }
        } else
            cp.trim_prev(0);
    }
}

BoundaryInfillGraph create_boundary_infill_graph(const Polylines &infill_ordered, const std::vector<const Polygon*> &boundary_src, const BoundingBox &bbox, const double spacing, const bool skip_trimming = false)
{
    BoundaryInfillGraph out;
    out.boundary.assign(boundary_src.size(), Points());
    out.boundary_params.assign(boundary_src.size(), std::vector<double>());
    out.map_infill_end_point_to_boundary.assign(infill_ordered.size() * 2, ContourIntersectionPoint{ boundary_idx_unconnected, boundary_idx_unconnected });
    {
        // Project the infill_ordered end points onto boundary_src.
        std::vector<std::pair<EdgeGrid::Grid::ClosestPointResult, size_t>> intersection_points;
        {
            EdgeGrid::Grid grid;
            grid.set_bbox(bbox.inflated(SCALED_EPSILON));
            grid.create(boundary_src, coord_t(scale_(10.)));
            intersection_points.reserve(infill_ordered.size() * 2);
            for (const Polyline &pl : infill_ordered)
                for (const Point *pt : { &pl.points.front(), &pl.points.back() }) {
                    EdgeGrid::Grid::ClosestPointResult cp = grid.closest_point_signed_distance(*pt, coord_t(SCALED_EPSILON));
                    if (cp.valid()) {
                        // The infill end point shall lie on the contour.
                        assert(cp.distance <= 3.);
                        intersection_points.emplace_back(cp, (&pl - infill_ordered.data()) * 2 + (pt == &pl.points.front() ? 0 : 1));
                    }
                }
            std::sort(intersection_points.begin(), intersection_points.end(), [](const std::pair<EdgeGrid::Grid::ClosestPointResult, size_t> &cp1, const std::pair<EdgeGrid::Grid::ClosestPointResult, size_t> &cp2) {
                return   cp1.first.contour_idx < cp2.first.contour_idx ||
                        (cp1.first.contour_idx == cp2.first.contour_idx &&
                            (cp1.first.start_point_idx < cp2.first.start_point_idx ||
                                (cp1.first.start_point_idx == cp2.first.start_point_idx && cp1.first.t < cp2.first.t)));
            });
        }
        auto it = intersection_points.begin();
        auto it_end = intersection_points.end();
        std::vector<std::vector<ContourIntersectionPoint*>> boundary_intersection_points(out.boundary.size(), std::vector<ContourIntersectionPoint*>());
        for (size_t idx_contour = 0; idx_contour < boundary_src.size(); ++ idx_contour) {
            // Copy contour_src to contour_dst while adding intersection points.
            // Map infill end points map_infill_end_point_to_boundary to the newly inserted boundary points of contour_dst.
            // chain the points of map_infill_end_point_to_boundary along their respective contours.
            const Polygon &contour_src = *boundary_src[idx_contour];
            Points        &contour_dst = out.boundary[idx_contour];
            std::vector<ContourIntersectionPoint*> &contour_intersection_points = boundary_intersection_points[idx_contour];
            ContourIntersectionPoint *pfirst = nullptr;
            ContourIntersectionPoint *pprev  = nullptr;
            {
                // Reserve intersection points.
                size_t n_intersection_points = 0;
                for (auto itx = it; itx != it_end && itx->first.contour_idx == idx_contour; ++ itx)
                    ++ n_intersection_points;
                contour_intersection_points.reserve(n_intersection_points);
            }
            for (size_t idx_point = 0; idx_point < contour_src.points.size(); ++ idx_point) {
                const Point &ipt = contour_src.points[idx_point];
                if (contour_dst.empty() || contour_dst.back() != ipt)
                    contour_dst.emplace_back(ipt);
                for (; it != it_end && it->first.contour_idx == idx_contour && it->first.start_point_idx == idx_point; ++ it) {
                    // Add these points to the destination contour.
                    const Polyline  &infill_line = infill_ordered[it->second / 2];
                    const Point     &pt          = (it->second & 1) ? infill_line.points.back() : infill_line.points.front();
//#ifndef NDEBUG
//                    {
//                      const Vec2d pt1 = ipt.cast<double>();
//                      const Vec2d pt2 = (idx_point + 1 == contour_src.size() ? contour_src.points.front() : contour_src.points[idx_point + 1]).cast<double>();
//                      const Vec2d ptx = lerp(pt1, pt2, it->first.t);
//                      assert(std::abs(ptx.x() - pt.x()) < SCALED_EPSILON);
//                      assert(std::abs(ptx.y() - pt.y()) < SCALED_EPSILON);
//                    }
//#endif // NDEBUG
                    size_t idx_tjoint_pt = 0;
                    if (idx_point + 1 < contour_src.size() || pt != contour_dst.front()) {
                        if (pt != contour_dst.back())
                            contour_dst.emplace_back(pt);
                        idx_tjoint_pt = contour_dst.size() - 1;
                    }
                    out.map_infill_end_point_to_boundary[it->second] = ContourIntersectionPoint{ /* it->second, */ idx_contour, idx_tjoint_pt };
                    ContourIntersectionPoint *pthis = &out.map_infill_end_point_to_boundary[it->second];
                    if (pprev) {
                        pprev->next_on_contour = pthis;
                        pthis->prev_on_contour = pprev;
                    } else
                        pfirst = pthis;
                    contour_intersection_points.emplace_back(pthis);
                    pprev = pthis;
                }
                if (pfirst) {
                    pprev->next_on_contour = pfirst;
                    pfirst->prev_on_contour = pprev;
                }
            }
            // Parametrize the new boundary with the intersection points inserted.
            std::vector<double> &contour_params = out.boundary_params[idx_contour];
            contour_params.assign(contour_dst.size() + 1, 0.);
            for (size_t i = 1; i < contour_dst.size(); ++i) {
                contour_params[i] = contour_params[i - 1] + (contour_dst[i].cast<double>() - contour_dst[i - 1].cast<double>()).norm();
                assert(contour_params[i] > contour_params[i - 1]);
            }
            contour_params.back() = contour_params[contour_params.size() - 2] + (contour_dst.back().cast<double>() - contour_dst.front().cast<double>()).norm();
            assert(contour_params.back() > contour_params[contour_params.size() - 2]);
            // Map parameters from contour_params to boundary_intersection_points.
            for (ContourIntersectionPoint *ip : contour_intersection_points)
                ip->param = contour_params[ip->point_idx];
            // and measure distance to the previous and next intersection point.
            const double contour_length = contour_params.back();
            for (ContourIntersectionPoint *ip : contour_intersection_points)
                if (ip->next_on_contour == ip) {
                    assert(ip->prev_on_contour == ip);
                    ip->contour_not_taken_length_prev = ip->contour_not_taken_length_next = contour_length;
                } else {
                    assert(ip->prev_on_contour != ip);
                    ip->contour_not_taken_length_prev = closed_contour_distance_ccw(ip->prev_on_contour->param, ip->param, contour_length);
                    ip->contour_not_taken_length_next = closed_contour_distance_ccw(ip->param, ip->next_on_contour->param, contour_length);
                }
        }

        assert(out.boundary.size() == boundary_src.size());
#if 0
        // Adaptive Cubic Infill produces infill lines, which not always end at the outer boundary.
        assert(std::all_of(out.map_infill_end_point_to_boundary.begin(), out.map_infill_end_point_to_boundary.end(),
            [&out.boundary](const ContourIntersectionPoint &contour_point) {
                return contour_point.contour_idx < out.boundary.size() && contour_point.point_idx < out.boundary[contour_point.contour_idx].size();
            }));
#endif

        // Mark the points and segments of split out.boundary as consumed if they are very close to some of the infill line.
        // When connecting infill into a single path (Cura-style), we must NOT trim boundary segments that are close to
        // infill lines: tracing the whole inner wall is exactly what we want, so the trimming would create gaps in the
        // single continuous path (especially with Fill Multiline > 1, where infill lines run very close to the wall).
        if (! skip_trimming) {
            // @supermerill used 2. * scale_(spacing)
            const double clip_distance      = 1.7 * scale_(spacing);
            // Allow a bit of overlap. This value must be slightly higher than the overlap of FillAdaptive, otherwise
            // the anchors of the adaptive infill will mask the other side of the perimeter line.
            // (see connect_lines_using_hooks() in FillAdaptive.cpp)
            const double distance_colliding = 0.8 * scale_(spacing);
            mark_boundary_segments_touching_infill(out.boundary, out.boundary_params, boundary_intersection_points, bbox, infill_ordered, clip_distance, distance_colliding);
        }
    }

    return out;
}

// The extended bounding box of the whole object that covers any rotation of every layer.
BoundingBox Fill::extended_object_bounding_box() const
{
    BoundingBox out = bounding_box;
    out.merge(Point(out.min.y(), out.min.x()));
    out.merge(Point(out.max.y(), out.max.x()));

    // The bounding box is scaled by sqrt(2.) to ensure that the bounding box
    // covers any possible rotations.
    return out.scaled(sqrt(2.));
}

// ---------------------------------------------------------------------------------------------
// GINGER_SP_PROFILE=1: per-phase wall-clock profiler of the single-path connector. Pure
// observation - decisions are never touched; when the env var is unset the cost is one cached
// branch per scope. Totals are atomics (TBB threads aggregate lock-free) and are dumped to
// stderr at process exit.
namespace {

struct SPProfile
{
    enum Phase : unsigned {
        phGapBlocked, phExactSolve, phInitPhase, phPhaseSwap, phSectorFlips,
        phFreeRunClosure, phDefectSlide, phLastResort, phAugmentation, phHierholzerEmit,
        phJoinWeld, phSpliceRingScan, phSpliceAttachScan, phRebuildRetrace, phLinkValid,
        phEmitTrims, phEmitRetraceShorts,
        phSpliceGather, phSpliceOrder, phSpliceCorners, phSpliceMergeBuild,
        N_PHASES
    };
    static const char *name(unsigned i) {
        static const char *names[N_PHASES] = {
            "gap_blocked", "exact_solve", "init_phase", "phase_swap", "sector_flips",
            "freerun_closure", "defect_slide", "last_resort", "augmentation", "hierholzer_emit",
            "join_weld", "splice_ring_scan", "splice_attach_scan", "rebuild_retrace", "link_valid",
            "emit_trims", "emit_retrace_shorts",
            "splice_gather(cand per coppia)", "splice_order(banda/spigoli/affollamento/sort)", "splice_corners", "splice_merge_build"
        };
        return names[i];
    }
    std::atomic<uint64_t> ns[N_PHASES] {};
    std::atomic<uint64_t> cnt[N_PHASES] {};
    // Work counters paired with the timers (what scales, not just how long).
    std::atomic<uint64_t> flip_iters {}, flip_cands {}, trails_calls {}, slide_steps {},
                          augment_pairs {}, splice_merges {}, clipper_calls {}, islands {};
    // Scansione anelli: candidati classificati, quanti finiscono in banda con gli spigoli come
    // criterio, e quante volte si valuta davvero l'affollamento (dal 2026-09-08 e' pigro).
    std::atomic<uint64_t> splice_cands {}, splice_band {}, splice_crowd {};

    static bool enabled() {
        static const bool on = std::getenv("GINGER_SP_PROFILE") != nullptr;
        return on;
    }
    static SPProfile& get() {
        static SPProfile p;
        static const bool registered = []() { std::atexit(&SPProfile::dump); return true; }();
        (void)registered;
        return p;
    }
    static void dump() {
        SPProfile &p = get();
        uint64_t total = 0;
        for (unsigned i = 0; i < N_PHASES; ++ i)
            total += p.ns[i].load(std::memory_order_relaxed);
        fprintf(stderr, "[SPPROF] ============ single-path connector profile ============\n");
        for (unsigned i = 0; i < N_PHASES; ++ i) {
            const uint64_t t = p.ns[i].load(std::memory_order_relaxed);
            if (t == 0)
                continue;
            fprintf(stderr, "[SPPROF] %-20s %10.1f ms  (%8llu calls, %5.1f%%)\n",
                    name(i), double(t) * 1e-6,
                    (unsigned long long) p.cnt[i].load(std::memory_order_relaxed),
                    total > 0 ? 100. * double(t) / double(total) : 0.);
        }
        fprintf(stderr, "[SPPROF] phases total %.1f ms (threads overlap: wall time is lower)\n", double(total) * 1e-6);
        fprintf(stderr, "[SPPROF] islands=%llu flip_iters=%llu flip_cands=%llu trails_calls=%llu"
                        " slide_steps=%llu augment_pairs=%llu splice_merges=%llu clipper_calls=%llu\n",
                (unsigned long long) p.islands.load(), (unsigned long long) p.flip_iters.load(),
                (unsigned long long) p.flip_cands.load(), (unsigned long long) p.trails_calls.load(),
                (unsigned long long) p.slide_steps.load(), (unsigned long long) p.augment_pairs.load(),
                (unsigned long long) p.splice_merges.load(), (unsigned long long) p.clipper_calls.load());
        fprintf(stderr, "[SPPROF] splice: cand=%llu banda=%llu affollamento_valutato=%llu\n",
                (unsigned long long) p.splice_cands.load(), (unsigned long long) p.splice_band.load(),
                (unsigned long long) p.splice_crowd.load());
    }
};

// RAII scope timer: negligible when profiling is off (one cached-static branch).
class SPTimer
{
public:
    SPTimer(SPProfile::Phase phase) : m_phase(phase), m_on(SPProfile::enabled()) {
        if (m_on)
            m_t0 = std::chrono::steady_clock::now();
    }
    ~SPTimer() {
        if (m_on) {
            const uint64_t dt = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - m_t0).count();
            SPProfile &p = SPProfile::get();
            p.ns[m_phase].fetch_add(dt, std::memory_order_relaxed);
            p.cnt[m_phase].fetch_add(1, std::memory_order_relaxed);
        }
    }
private:
    SPProfile::Phase                      m_phase;
    bool                                  m_on;
    std::chrono::steady_clock::time_point m_t0;
};

inline void sp_profile_count(std::atomic<uint64_t> SPProfile::*counter, uint64_t n = 1) {
    if (SPProfile::enabled())
        (SPProfile::get().*counter).fetch_add(n, std::memory_order_relaxed);
}

} // anonymous namespace
// ---------------------------------------------------------------------------------------------

// Splice a set of closed loops (e.g. the outline walls of a dilated infill band: one outer wall plus
// the hole walls of the pockets it encloses) into a single closed loop. Loops are linked pairwise at
// their closest approach with two short link segments crossing the empty space in between; each loop is
// cut open for ~one extrusion width and the two gaps face each other (2026-10-03, build_merge), so the
// links are the two parallel sides of the same gap and land in it instead of over extruded material. Rings that remain (no other ring within reach) are attached to the
// closest open polyline as a detour; open polylines are otherwise left untouched.
// z del layer corrente, solo per i print di debug (il fill lavora un layer per thread).
static thread_local double s_sp_debug_z = -1.;

void single_path_debug_set_z(double z) { s_sp_debug_z = z; }

// Ginger (2026-09-04, Davide "direzioni strane"): la saldatura fra anelli sceglie il punto di
// contatto piu' vicino, che cambia da un layer all'altro con la geometria; i due raccordi della
// saldatura (una Z di 3-4 mm) serpeggiavano lungo il muro. Il chiamante puo' indicare i punti in
// cui il layer sotto aveva le sue inversioni (i tappi): fra i candidati validi si provano prima
// quelli entro `radius` da uno di questi punti, cosi' la saldatura resta in colonna.
static thread_local const Points *s_splice_prefer   = nullptr;
static thread_local double        s_splice_prefer_r = 0.;
void single_path_splice_set_preferred(const Points *pts, double radius)
{
    s_splice_prefer   = pts;
    s_splice_prefer_r = radius;
}
// Ginger (2026-09-04, Davide "risolviamo questo problema"): posizione DETERMINISTICA dei raccordi.
// Una coppia di rotaie (anello esterno + anello-foro) sta a un cordone di distanza lungo tutta la
// coppia, quindi "massima vicinanza" e' ambigua e il raccordo cadeva in un punto arbitrario per
// layer. Regola: fra i candidati entro mezzo cordone dal piu' vicino, si prova prima quello piu'
// vicino a un raccordo del LAYER SOTTO (registrato qui, esplicitamente, non dedotto dalla
// geometria); senza layer sotto, quello piu' vicino a un'ancora stabile dell'anello da fondere (il
// suo vertice a x minima). Il riempimento single-path e' sequenziale per layer: begin_layer sposta
// i raccordi registrati nel "layer sotto" quando cambia layer_id.
// Ginger (2026-09-10): i raccordi del layer sotto NON sono piu' per thread. Le superfici di uno
// stesso layer si riempiono in parallelo (Layer::make_fills), e i layer restano in fila: dentro un
// layer questi punti si leggono soltanto (li ha scritti il layer precedente, che e' gia' finito) e
// si accodano quelli scelti, il cui ORDINE non conta - servono come insieme di punti da cui si
// misura una distanza minima. Il lucchetto copre l'accodamento e lo scambio di fine layer.
// Ginger (2026-10-08, sedile racing): lo scambio lo facevano i singoli riempitori (rettilineo, lightning) DENTRO
// il riempimento parallelo: il top concentrico, che non lo chiamava, leggeva s_links_prev prima o dopo lo scambio
// a seconda dei tempi (raccordi del layer sotto o di due layer sotto, ~1 slicing su 7 diverso) e lo leggeva
// senza lucchetto mentre un altro thread lo svuotava. Ora lo scambio e' uno solo per layer, in Layer::make_fills
// PRIMA del parallelo, e dentro il layer s_links_prev resta fermo. Con i layer riempiti in parallelo (nessuna
// connessione dello sparse) un "layer sotto" non esiste ancora quando si riempie questo: l'isteresi e' spenta e
// vale la regola senza layer sotto (lontano dagli spigoli), deterministica.
static std::mutex s_links_mutex;
static Points     s_links_prev, s_links_cur;
static long       s_links_layer = -1;
static bool       s_links_on    = false;
// raccordi di una fusione di PROVA (candidati del top concentrico): si raccolgono a parte e si registra solo il
// candidato tenuto (single_path_splice_record_links)
static thread_local Points *s_links_capture = nullptr;
void single_path_splice_start_object(bool hysteresis)
{
    std::lock_guard<std::mutex> lock(s_links_mutex);
    s_links_prev.clear();
    s_links_cur.clear();
    s_links_layer = -1;
    s_links_on    = hysteresis;
}
void single_path_splice_begin_layer(long layer_id)
{
    std::lock_guard<std::mutex> lock(s_links_mutex);
    if (s_links_on && layer_id != s_links_layer) {
        s_links_prev.swap(s_links_cur);
        s_links_cur.clear();
        s_links_layer = layer_id;
    }
}
void single_path_splice_capture_links(Points *dst) { s_links_capture = dst; }
void single_path_splice_record_links(const Points &pts)
{
    std::lock_guard<std::mutex> lock(s_links_mutex);
    if (s_links_on)
        append(s_links_cur, pts);
}

void single_path_splice_loops(Polylines &loops, double max_link_distance, double stagger, const Polygons *island, bool barrier_only)
{
    // Separate the closed loops (normalized to an open ring representation) from open polylines.
    Polylines rings, open;
    for (Polyline &pl : loops) {
        if (pl.size() > 3 && pl.points.front() == pl.points.back()) {
            pl.points.pop_back();
            rings.emplace_back(std::move(pl));
        } else if (pl.size() > 1)
            open.emplace_back(std::move(pl));
    }
    loops.clear();

    const bool splice_debug = ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr && island != nullptr;
    if (splice_debug && (! rings.empty() || open.size() > 1)) {
        for (size_t i = 0; i < rings.size(); ++ i)
            std::fprintf(stderr, "[SPPIECE] ring %zu len=%.1fmm a=(%.1f,%.1f)\n", i,
                         rings[i].length() * SCALING_FACTOR,
                         rings[i].points.front().x() * SCALING_FACTOR, rings[i].points.front().y() * SCALING_FACTOR);
        for (size_t i = 0; i < open.size(); ++ i)
            std::fprintf(stderr, "[SPPIECE] open %zu len=%.1fmm a=(%.1f,%.1f) b=(%.1f,%.1f)\n", i,
                         open[i].length() * SCALING_FACTOR,
                         open[i].points.front().x() * SCALING_FACTOR, open[i].points.front().y() * SCALING_FACTOR,
                         open[i].points.back().x() * SCALING_FACTOR, open[i].points.back().y() * SCALING_FACTOR);
    }

    // The closest point on the segment (a, b) to p. Clipper outlines have vertices only at corners and
    // caps: the closest approach between two rings (or a ring and a path) usually falls in the middle
    // of a long straight segment, so all searches below project onto segments instead of comparing
    // vertices - a vertex-based link can come out many millimeters long and run nearly parallel to an
    // already extruded wall.
    auto closest_on_segment = [](const Point &p, const Point &a, const Point &b) -> Point {
        Vec2d  ab   = (b - a).cast<double>();
        double len2 = ab.squaredNorm();
        if (len2 <= 0.)
            return a;
        double t = std::clamp((p - a).cast<double>().dot(ab) / len2, 0., 1.);
        return Point((a.cast<double>() + ab * t).cast<coord_t>());
    };

    // Physical link rule (Davide): a link may be ANY length, but (a) it must stay inside the
    // island - it is a real extruded bead - and (b) it must not RETRACE an already extruded
    // line: nearly parallel (<25deg) closer than 0.8 stagger over more than 1.5 stagger
    // accumulated, the same coincidence the gap_blocked rule measures (stagger is the line
    // width at every caller that passes an island). Links up to 1.5 stagger skip the test:
    // too short to accumulate more overlap than a legal gap arc is allowed anyway.
    // With island == nullptr (the trapezoidal multiline caller) every link is accepted.
    const double guard_free = 1.5 * stagger;
    std::vector<Line> retrace_lines;
    std::optional<AABBTreeLines::LinesDistancer<Line>> retrace;
    std::optional<AABBTreeLines::LinesDistancer<Line>> island_lines; // bordo dell'isola, per il test "lungo il bordo"
    auto rebuild_retrace = [&]() {
        if (island == nullptr)
            return;
        SPTimer sp_timer_(SPProfile::phRebuildRetrace);
        retrace_lines.clear();
        for (const Polylines *set : { &rings, &open })
            for (const Polyline &pl : *set)
                for (size_t i = 0; i + 1 < pl.size(); ++ i)
                    retrace_lines.emplace_back(pl.points[i], pl.points[i + 1]);
        // A normalized ring is stored open: close it so the seam segment is testable too.
        for (const Polyline &pl : rings)
            if (pl.size() > 2)
                retrace_lines.emplace_back(pl.points.back(), pl.points.front());
        retrace.emplace(retrace_lines);
    };
    auto link_valid = [&](const Point &la, const Point &lb) -> bool {
        if (island == nullptr)
            return true;
        SPTimer sp_timer_(SPProfile::phLinkValid);
        const Vec2d  v   = (lb - la).cast<double>();
        const double len = v.norm();
        if (len <= guard_free)
            return true;
        // No-retrace first: the AABB scan is much cheaper than the Clipper clip below, and it is
        // the test that rejects most invalid candidates (links riding an existing bead).
        // barrier_only (tasche lightning): solo il test di contenimento nell'isola.
        if (retrace && ! barrier_only) {
            const Vec2d  dir     = v / len;
            const double step    = 0.5 * stagger;
            const double d_close = 0.8 * stagger;
            const double cos_par = 0.90630779; // cos 25deg, as in gap_blocked
            double coinc = 0.;
            for (double s = 0.5 * step; s < len && coinc <= guard_free; s += step) {
                const Point p((la.cast<double>() + dir * s).cast<coord_t>());
                const auto [d, idx, np] = retrace->distance_from_lines_extra<false>(p);
                if (std::abs(d) < d_close) {
                    const Vec2d  t  = (retrace_lines[size_t(idx)].b - retrace_lines[size_t(idx)].a).cast<double>();
                    const double tn = t.norm();
                    if (tn > 0. && std::abs(dir.dot(t)) > cos_par * tn)
                        coinc += step;
                }
            }
            if (coinc > guard_free)
                return false;
        }
        // Ginger (2026-09-06, figure plate 3 di Davide, riga 613617): oltre la scala anchor un
        // raccordo deve CORRERE LUNGO IL BORDO (ogni campione entro 2 stagger dal contorno), la
        // stessa regola dei ponti del connettore (bridge_hugs_boundary). Sul lightning l'isola e'
        // tutto l'interno del pezzo, vuoto: il solo contenimento lasciava passare la saldatura
        // finale di un pezzo residuo con due fianchi da 86 mm nel nulla (94% senza materiale
        // sotto). Come Cura: cio' che non e' adiacente si raggiunge con un travel.
        if (! barrier_only && len > 3. * stagger) {
            if (! island_lines) {
                Lines ls;
                for (const Polygon &pg : *island)
                    append(ls, pg.lines());
                island_lines.emplace(std::move(ls));
            }
            const Vec2d  dir  = v / len;
            const double step = 0.5 * stagger;
            for (double s = 0.5 * step; s < len; s += step) {
                const Point p((la.cast<double>() + dir * s).cast<coord_t>());
                if (std::abs(island_lines->distance_from_lines<false>(p)) > 2. * stagger)
                    return false;
            }
        }
        sp_profile_count(&SPProfile::clipper_calls);
        Lines  kept = intersection_ln(Line(la, lb), *island);
        double tot  = 0.;
        for (const Line &l : kept)
            tot += l.length();
        return tot + SCALED_EPSILON >= 0.999 * len; // else: would extrude across void outside the part
    };
    // Ginger (2026-08-26, stool): connections ride the WALL, never the open interior. A long
    // straight attach link is a pair of near-parallel chords converging on the junction - at
    // 60mm and one stagger apart they retrace each other for most of their length, in the
    // middle of the island ("spina"). Long links are therefore ROUTED along the boundary:
    // the outbound rail follows the island contour between the two nearest projections, the
    // return rail follows the contour shrunk by one stagger - two staggered flanks hugging
    // the wall, the same physical pattern as a rib link pair. The straight link stays legal
    // only at anchor scale (<= 3 stagger).
    const double straight_link_max = 3. * stagger;
    Polygons     inner_rail;
    bool         inner_rail_built = false;
    auto inner_rail_polys = [&]() -> const Polygons & {
        if (! inner_rail_built) {
            inner_rail_built = true;
            if (island != nullptr)
                inner_rail = offset(*island, -float(stagger));
        }
        return inner_rail;
    };
    struct BProj { size_t poly, seg; Point pt; double d2; };
    auto boundary_project = [](const Point &p, const Polygons &polys) -> BProj {
        BProj best{ size_t(-1), 0, p, std::numeric_limits<double>::max() };
        for (size_t pi = 0; pi < polys.size(); ++ pi) {
            const Points &P = polys[pi].points;
            for (size_t s = 0; s < P.size(); ++ s) {
                const Point &a = P[s], &b = P[(s + 1) % P.size()];
                Vec2d  ab   = (b - a).cast<double>();
                double len2 = ab.squaredNorm();
                double t    = len2 <= 0. ? 0. : std::clamp((p - a).cast<double>().dot(ab) / len2, 0., 1.);
                Point  q((a.cast<double>() + ab * t).cast<coord_t>());
                double d2 = (p - q).cast<double>().squaredNorm();
                if (d2 < best.d2)
                    best = { pi, s, q, d2 };
            }
        }
        return best;
    };
    // Contour arc between two projections on the SAME polygon, in one direction (fwd = rising
    // indices). Returns the points (projections included, ends excluded) and the arc length.
    auto boundary_arc_dir = [](const BProj &from, const BProj &to, const Polygons &polys, bool fwd) -> std::pair<Points, double> {
        if (from.poly != to.poly || from.poly == size_t(-1))
            return { {}, std::numeric_limits<double>::max() };
        const Points &P = polys[from.poly].points;
        const size_t  m = P.size();
        Points out;
        double len = 0.;
        out.emplace_back(from.pt);
        size_t i = from.seg;
        for (size_t guard = 0; guard <= m; ++ guard) {
            if (i == to.seg && (guard > 0 || from.seg != to.seg ||
                                (fwd ? (to.pt - from.pt).cast<double>().dot((P[(i + 1) % m] - P[i]).cast<double>()) >= 0.
                                     : (to.pt - from.pt).cast<double>().dot((P[(i + 1) % m] - P[i]).cast<double>()) <= 0.)))
                break;
            const Point &nxt = fwd ? P[(i + 1) % m] : P[i];
            len += (nxt - out.back()).cast<double>().norm();
            out.emplace_back(nxt);
            i = fwd ? (i + 1) % m : (i + m - 1) % m;
        }
        len += (to.pt - out.back()).cast<double>().norm();
        out.emplace_back(to.pt);
        return { std::move(out), len };
    };
    // The shorter of the two directions.
    auto boundary_arc = [&boundary_arc_dir](const BProj &from, const BProj &to, const Polygons &polys) -> Points {
        auto [pf, lf] = boundary_arc_dir(from, to, polys, true);
        auto [pb, lb] = boundary_arc_dir(from, to, polys, false);
        return lf <= lb ? std::move(pf) : std::move(pb);
    };
    // No-retrace over a whole routed polyline: the same sampled coincidence test link_valid
    // runs on a straight link, per consecutive segment.
    auto polyline_retraces = [&](const Points &pts) -> bool {
        if (! retrace)
            return false;
        const double step    = 0.5 * stagger;
        const double d_close = 0.8 * stagger;
        const double cos_par = 0.90630779;
        for (size_t k = 0; k + 1 < pts.size(); ++ k) {
            const Vec2d  v   = (pts[k + 1] - pts[k]).cast<double>();
            const double len = v.norm();
            if (len <= 0.)
                continue;
            const Vec2d dir = v / len;
            double coinc = 0.;
            for (double s = 0.5 * step; s < len && coinc <= guard_free; s += step) {
                const Point p((pts[k].cast<double>() + dir * s).cast<coord_t>());
                const auto [d, idx, np] = retrace->distance_from_lines_extra<false>(p);
                if (std::abs(d) < d_close) {
                    const Vec2d  t  = (retrace_lines[size_t(idx)].b - retrace_lines[size_t(idx)].a).cast<double>();
                    const double tn = t.norm();
                    if (tn > 0. && std::abs(dir.dot(t)) > cos_par * tn)
                        coinc += step;
                }
            }
            if (coinc > guard_free)
                return true;
        }
        return false;
    };
    // Build the two rails for one attach: out = junction -> entry along the island contour,
    // ret = exit -> junction along the inner (shrunk) contour. Empty on failure.
    // Ginger GORGE ATTACH (2026-08-27, pattern di Davide dalla wall fusion lightning): un
    // pezzo chiuso raggiungibile solo da un cul-de-sac va visitato ENTRANDO E USCENDO con due
    // FIANCHI PARALLELI a interasse esattamente 1 stagger - mai una V convergente (la vecchia
    // "spina": i due link condividevano la junction e si ricalcavano per meta' lunghezza), mai
    // rotaie appoggiate al muro sopra il lining (3 cordoni di parete). Come nel merge ring-ring,
    // il taglio da 1 stagger sta su ENTRAMBI i lati: il ring si apre fra entry ed exit, e il
    // PATH si apre fra J1 e J2 (J2 = 1 stagger piu' avanti lungo il path); i due link atterrano
    // nei tagli e corrono paralleli. Spessore ovunque: 2 cordoni fusi, che si impilano in z
    // come le gorge della fusion (il cul-de-sac evolve lentamente con la quota).
    struct GorgePlan { size_t erase_from, erase_to; Points repl; };

    // A candidate scan validates at most this many (distance-ordered) candidates before giving
    // up for the round: on an unweldable piece every candidate fails, and each validation ends
    // in a Clipper call - unbounded, that is 100k+ clips on a single pathological layer. The
    // budget counts DISTINCT regions: a failed candidate vetoes its neighborhood, because the
    // invalid cluster around a void (hundreds of point pairs through the same notch, measured
    // on the H part) would otherwise exhaust any budget before the first geometrically distinct
    // candidate gets a chance.
    // Ginger gorge: la coppia richiede una junction TRASVERSALE al link (dove il path e'
    // parallelo la retta offset non incrocia e il candidato fallisce in cutJ2) - servono
    // molti piu' candidati di prima per raggiungerla. Il costo per candidato resta basso
    // (niente Clipper finche' i tagli non validano).
    constexpr size_t max_validations = 256;
    const double     dedup_r  = 3. * stagger;
    std::vector<std::pair<Point, Point>> failed_links;
    auto near_failed = [&failed_links, dedup_r](const Point &a, const Point &b) -> bool {
        for (const auto &f : failed_links) {
            if ((a - f.first).cast<double>().norm() < dedup_r && (b - f.second).cast<double>().norm() < dedup_r)
                return true;
            if ((a - f.second).cast<double>().norm() < dedup_r && (b - f.first).cast<double>().norm() < dedup_r)
                return true;
        }
        return false;
    };
    rebuild_retrace();

    // Traverse the whole ring once, entering at `entry` (a point on the segment R[seg] -> R[seg+1]) and
    // exiting at the point one `stagger` away from the entry on the far side of the walk; the arc
    // between exit and entry is the cut gap the link segments land in. `walk_forward` selects the
    // traversal direction (the cut gap is always on the side the walk does NOT start towards).
    auto walk_ring = [](const Points &R, size_t seg, const Point &entry, double stagger, bool walk_forward) -> Points {
        const size_t m = R.size();
        Points out;
        out.reserve(m + 2);
        out.emplace_back(entry);
        // Locate the exit point at arc distance `stagger` from the entry, moving against the walk
        // direction; the vertices inside that arc belong to the cut gap and are skipped.
        double remaining = stagger;
        Point  cur    = entry;
        size_t n_skip = 0;
        size_t ni     = walk_forward ? seg : (seg + 1) % m;
        while (true) {
            double seg_len = (R[ni] - cur).cast<double>().norm();
            if (seg_len >= remaining || n_skip + 2 >= m)
                break;
            remaining -= seg_len;
            cur = R[ni];
            ni  = walk_forward ? (ni + m - 1) % m : (ni + 1) % m;
            ++ n_skip;
        }
        Vec2d  dir = (R[ni] - cur).cast<double>();
        double dl  = dir.norm();
        Point  exit_pt = dl <= 0. ? cur : Point((cur.cast<double>() + dir * std::min(1., remaining / dl)).cast<coord_t>());
        size_t first   = walk_forward ? (seg + 1) % m : seg;
        for (size_t cnt = 0; cnt < m - n_skip; ++ cnt)
            out.emplace_back(R[walk_forward ? (first + cnt) % m : (first + m - cnt) % m]);
        out.emplace_back(exit_pt);
        return out;
    };

    // Costruisce il piano gorge per un candidato di attach: J2 a 1 stagger da J1 lungo il
    // path (avanti, poi indietro come ripiego), walk del ring scelto per non-incrocio dei
    // link, entrambi i link validati (inside island + no-retrace). Ritorna erase-span e
    // punti sostitutivi per open[path_idx].
    int    gorge_why[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    double gorge_min_clen = std::numeric_limits<double>::max();
    auto build_gorge = [&](size_t ring_idx, size_t path_idx, size_t c_k, size_t c_seg,
                           const Point &entry, const Point &junction, bool insert_junction)
            -> std::optional<GorgePlan> {
        const Points &P = open[path_idx].points;
        const Points &R = rings[ring_idx].points;
        const size_t  mR = R.size();
        (void) c_seg;
        auto cross = [](const Point &a1, const Point &a2, const Point &b1, const Point &b2) -> bool {
            auto ccw = [](const Point &p, const Point &q, const Point &r) -> double {
                return double(q.x() - p.x()) * double(r.y() - p.y()) - double(q.y() - p.y()) * double(r.x() - p.x());
            };
            return ccw(a1, a2, b1) * ccw(a1, a2, b2) < 0. && ccw(b1, b2, a1) * ccw(b1, b2, a2) < 0.;
        };
        // I due fianchi sono TRASLATI: J2 = proiezione di J1+off sul path, X = proiezione di
        // E+off sul ring, off = n * stagger perpendicolare al link. Cosi' l'interasse resta
        // ~1 stagger per tutta la lunghezza (il taglio ad arco produceva coppie convergenti,
        // interasse minimo misurato 0.71 w: retrace).
        const Vec2d dlink = (entry - junction).cast<double>();
        const double llen = dlink.norm();
        if (llen <= 0.)
            return std::nullopt;
        const Vec2d nperp(-dlink.y() / llen, dlink.x() / llen);
        // proiezione su un set di segmenti (indice segmento, punto, dist2)
        auto project_near = [&](const Points &pts, bool ring, size_t s_lo, size_t s_hi, const Point &target)
                -> std::tuple<size_t, Point, double> {
            size_t bs = size_t(-1);
            Point  bp;
            double bd = std::numeric_limits<double>::max();
            const size_t n = pts.size();
            for (size_t s = s_lo; s <= s_hi; ++ s) {
                const size_t i = ring ? s % n : s;
                if (! ring && i + 1 >= n)
                    break;
                const Point &a = pts[i], &b = pts[ring ? (i + 1) % n : i + 1];
                Point q = closest_on_segment(target, a, b);
                double d = (target - q).cast<double>().squaredNorm();
                if (d < bd) { bd = d; bp = q; bs = i; }
            }
            return { bs, bp, bd };
        };
        // giro LUNGO del ring da E a X (il corto e' il taglio)
        auto ring_walk_between = [&](size_t segE, const Point &E, size_t segX, const Point &X) -> Points {
            auto walk_dir = [&](bool fwd) -> std::pair<Points, double> {
                Points out;
                out.emplace_back(E);
                double len = 0.;
                size_t i = segE;
                for (size_t guard = 0; guard <= mR; ++ guard) {
                    if (i == segX && guard > 0)
                        break;
                    if (i == segX && segE != segX)
                        break;
                    const Point &nxt = fwd ? R[(i + 1) % mR] : R[i];
                    len += (nxt - out.back()).cast<double>().norm();
                    out.emplace_back(nxt);
                    i = fwd ? (i + 1) % mR : (i + mR - 1) % mR;
                }
                len += (X - out.back()).cast<double>().norm();
                out.emplace_back(X);
                return { std::move(out), len };
            };
            auto [pf, lf] = walk_dir(true);
            auto [pb, lb] = walk_dir(false);
            return lf >= lb ? std::move(pf) : std::move(pb);
        };
        // Intersezione della retta L (origine o, direzione d) con un set di segmenti;
        // ritorna l intersezione piu' vicina a `near_to`.
        auto line_isect_near = [&](const Points &pts, bool ring, size_t s_lo, size_t s_hi,
                                   const Vec2d &o, const Vec2d &d, const Point &near_to)
                -> std::tuple<size_t, Point, double> {
            size_t bs = size_t(-1);
            Point  bp;
            double bd = std::numeric_limits<double>::max();
            const size_t n = pts.size();
            for (size_t s = s_lo; s <= s_hi; ++ s) {
                const size_t i = ring ? s % n : s;
                if (! ring && i + 1 >= n)
                    break;
                const Vec2d a = pts[i].cast<double>();
                const Vec2d b = pts[ring ? (i + 1) % n : i + 1].cast<double>();
                const Vec2d ab = b - a;
                const double den = d.x() * ab.y() - d.y() * ab.x();
                if (std::abs(den) < 1e-9)
                    continue;
                const double t = ((a.x() - o.x()) * d.y() - (a.y() - o.y()) * d.x()) / den;
                if (t < 0. || t > 1.)
                    continue;
                const Vec2d q = a + ab * t;
                const double dd = (q - near_to.cast<double>()).squaredNorm();
                if (dd < bd) { bd = dd; bp = Point(q.cast<coord_t>()); bs = i; }
            }
            return { bs, bp, bd };
        };
        for (int side = 0; side < 2; ++ side) {
            const Vec2d off = nperp * (side == 0 ? stagger : -stagger);
            const Vec2d oL  = junction.cast<double>() + off;   // la retta offset L: parallela al link a 1 stagger
            // J2 = intersezione di L col path in una finestra locale attorno a c_k
            const size_t lo = c_k > 6 ? c_k - 6 : 0;
            const size_t hi = std::min(P.size() >= 2 ? P.size() - 2 : 0, c_k + 6);
            auto [sj, j2, dj] = line_isect_near(P, false, lo, hi, oL, dlink, junction);
            // il TAGLIO deve restare piccolo: J2 a non piu' di 2 stagger da J1, X a non piu'
            // di 2 stagger da E - oltre, la "coppia" degenera in un cuneo (misurato: X a 32mm
            // dall'entry quando la retta offset manca l'intorno e becca l'altro lato del ring)
            if (sj == size_t(-1) || dj > (3. * stagger) * (3. * stagger)) {
                ++ gorge_why[sj == size_t(-1) ? 0 : 1];
                continue; // il path localmente non offre la sponda parallela
            }
            // X = intersezione di L col ring (scan completo, vicina a entry)
            auto [sx, x, dx] = line_isect_near(R, true, 0, mR - 1, oL, dlink, entry);
            if (sx == size_t(-1) || dx > (3. * stagger) * (3. * stagger)) {
                ++ gorge_why[sx == size_t(-1) ? 2 : 3];
                continue;
            }
            // interasse reale dei due fianchi (campionato): mai sotto 0.85 stagger
            bool pinch = false;
            for (double t = 0.; t <= 1.001; t += 0.25) {
                const Vec2d p1 = junction.cast<double>() * (1. - t) + entry.cast<double>() * t;
                const Vec2d p2 = j2.cast<double>() * (1. - t) + x.cast<double>() * t;
                if ((p1 - p2).norm() < 0.85 * stagger) { pinch = true; break; }
            }
            if (pinch || cross(junction, entry, j2, x)) {
                ++ gorge_why[pinch ? 4 : 5];
                continue;
            }
            if (! link_valid(junction, entry)) { ++ gorge_why[6]; continue; }
            if (! link_valid(j2, x))           { ++ gorge_why[7]; continue; }
            // segmento E: serve l indice per il walk; E giace sul ring vicino a entry
            auto [se, epr, de] = project_near(R, true, 0, mR - 1, entry);
            if (se == size_t(-1))
                continue;
            Points walk = ring_walk_between(se, entry, sx, x);
            if (walk.size() < 2)
                continue;
            // ordine lungo il path: J1 e' su c_k (vertice o proiezione), J2 su sj
            const bool j2_after = sj > c_k || (sj == c_k && insert_junction &&
                (j2 - P[c_k]).cast<double>().squaredNorm() > (junction - P[c_k]).cast<double>().squaredNorm());
            GorgePlan plan;
            if (j2_after) {
                plan.erase_from = c_k + 1;
                plan.erase_to   = std::min(sj + 1, P.size());
                if (insert_junction)
                    plan.repl.emplace_back(junction);
                plan.repl.insert(plan.repl.end(), walk.begin(), walk.end()); // E ... X
                plan.repl.emplace_back(j2);
            } else {
                plan.erase_from = sj + 1;
                plan.erase_to   = insert_junction ? c_k + 1 : c_k;
                if (plan.erase_from > plan.erase_to)
                    continue;
                plan.repl.emplace_back(j2);
                plan.repl.insert(plan.repl.end(), walk.rbegin(), walk.rend()); // X ... E
                if (insert_junction)
                    plan.repl.emplace_back(junction);
            }
            if (plan.erase_to > P.size())
                continue;
            return plan;
        }
        return std::nullopt;
    };

    const double max_link2 = max_link_distance * max_link_distance;
    // Ginger (2026-09-04, Davide): la fusione di due anelli viene COSTRUITA gia' durante la scelta
    // del candidato e scartata se il percorso fuso si taglia da solo vicino al raccordo (misurato:
    // con il raccordo in posizione fissa il taglio a X compariva in 211 layer su 277 allo spigolo
    // della gamba; a spostarlo di qualche mm non incrocia). Il candidato successivo prende il posto.
    auto build_merge = [&](size_t ci, size_t cj, size_t cv, size_t cs, const Point &cproj, const Point &cpb, Polyline &out) -> bool {
        const Points &A = rings[ci].points;
        const Points &B = rings[cj].points;
        Points pieceB   = walk_ring(B, cv, cpb, stagger, false);
        Points pieceA_f = walk_ring(A, cs, cproj, stagger, true);
        Points pieceA_b = walk_ring(A, cs, cproj, stagger, false);
        auto segments_cross = [](const Point &a1, const Point &a2, const Point &b1, const Point &b2) -> bool {
            auto ccw = [](const Point &p, const Point &q, const Point &r) -> double {
                return double(q.x() - p.x()) * double(r.y() - p.y()) - double(q.y() - p.y()) * double(r.x() - p.x());
            };
            return ccw(a1, a2, b1) * ccw(a1, a2, b2) < 0. && ccw(b1, b2, a1) * ccw(b1, b2, a2) < 0.;
        };
        if (pieceB.empty() || pieceA_f.empty() || pieceA_b.empty())
            return false;
        // auto-incrocio locale: tutti i tratti del fuso entro 4 cordoni dal raccordo, a coppie
        auto self_crosses_near_link = [&](const Polyline &pl) -> bool {
            const size_t n = pl.points.size();
            std::vector<size_t> near;
            const double rr = 4. * stagger;
            for (size_t i = 0; i < n; ++ i) {
                const Point &p0 = pl.points[i], &p1 = pl.points[(i + 1) % n];
                if ((p0 - cproj).cast<double>().norm() < rr || (p1 - cproj).cast<double>().norm() < rr)
                    near.push_back(i);
            }
            for (size_t a = 0; a < near.size(); ++ a)
                for (size_t b = a + 1; b < near.size(); ++ b) {
                    const size_t i = near[a], j = near[b];
                    if (j == i + 1 || (i == 0 && j == n - 1))
                        continue;
                    if (segments_cross(pl.points[i], pl.points[(i + 1) % n], pl.points[j], pl.points[(j + 1) % n]))
                        return true;
                }
            return false;
        };
        // Ginger (2026-10-03, Davide: "in alcune connessioni si intreccia creando una zona di
        // sovraestrusione"). Interasse minimo fra i due ponti, campionato su entrambi: con cordoni piu'
        // larghi del passo due ponti piu' vicini di cosi' si stampano uno sopra l'altro. Il test di
        // incrocio guarda solo le LINEE CENTRALI, e due ponti lunghi quasi paralleli in versi opposti a
        // 0.5-1.8 mm l'uno dall'altro non si incrociano: passavano, e in anteprima sono una X di cordoni.
        auto rung_gap = [](const Point &a1, const Point &a2, const Point &b1, const Point &b2) -> double {
            auto seg_dist = [](const Vec2d &p, const Vec2d &s1, const Vec2d &s2) {
                const Vec2d  d  = s2 - s1;
                const double l2 = d.squaredNorm();
                const double t  = l2 <= 0. ? 0. : std::clamp((p - s1).dot(d) / l2, 0., 1.);
                return (s1 + d * t - p).norm();
            };
            const Vec2d A1 = a1.cast<double>(), A2 = a2.cast<double>(), B1 = b1.cast<double>(), B2 = b2.cast<double>();
            double g = std::numeric_limits<double>::max();
            for (int k = 0; k <= 8; ++ k) {
                const double t = k / 8.;
                g = std::min(g, seg_dist(A1 + (A2 - A1) * t, B1, B2));
                g = std::min(g, seg_dist(B1 + (B2 - B1) * t, A1, A2));
            }
            return g;
        };
        // Soglia 0.6 stagger: le X misurate stavano a 0.2-0.45 stagger (due ponti in versi opposti quasi
        // coincidenti), mentre i ponti allineati fra anelli Arachne a larghezza variabile (anelli a 3.5-4.3 mm
        // invece che a un passo) restano a 0.63-0.82 stagger, affiancati e nello stesso verso: a 0.85 (la
        // soglia della gorge) venivano rifiutati e il top si spezzava in piu' tratti (Bar Stool, 4 -> 10 per
        // layer, e l'anellino centrale isolato).
        // Con island == nullptr (trapezoidale multiline) ogni raccordo e' accettato, come prima.
        // Anelli piccoli (raggio sotto 1.5 stagger, l'anellino centrale di un top concentrico: 9-35 mm di
        // giro): due ponti a uno stagger non ci stanno fisicamente - l'anello e' grande come tre cordoni e si
        // sovrappone gia' a se stesso - e con le guardie restava isolato (Bar Stool, centro dei montanti e
        // degli sgabelli). Li' niente guardie, come prima: la sovrapposizione resta dentro pochi millimetri.
        const double small_ring_len = 2. * M_PI * 1.5 * stagger;
        const bool   small_ring     = Polyline(A).length() < small_ring_len || Polyline(B).length() < small_ring_len;
        const bool   guards         = island != nullptr && ! small_ring;
        const double min_rung_gap   = guards ? 0.6 * stagger : 0.;
        const Point &b_exit = pieceB.back();
        // Un ponte non deve attraversare nessuna linea gia' presente (anelli e tratti aperti, l'indice di
        // link_valid): il test di auto-incrocio qui sotto guarda solo entro 4 cordoni dal raccordo, e un
        // ponte lungo (lightning: 17 mm) puo' tagliare un tratto piu' in la'. Le intersezioni ai capi del
        // ponte sono gli anelli stessi su cui atterra, e non contano.
        // Attivo anche sugli anelli piccoli (2026-10-10): senza il veto a disco sui build_merge falliti, la fusione arriva
        // a candidati che prima non provava, e su un anello piccolo un raccordo che ATTRAVERSA un altro anello passava
        // (sedile z 381.6: raccordo attraverso un anello da 54 mm, 4 incroci). L'esenzione dei piccoli riguarda la
        // distanza fra i ponti (min_rung_gap), non gli incroci con altre linee.
        auto rung_hits_lines = [&](const Point &p, const Point &q) -> bool {
            if (! retrace)
                return false;
            const double end_r2 = sqr(0.25 * stagger);
            for (const auto &hit : retrace->intersections_with_line<false>(Line(p, q))) {
                const Vec2d h = hit.first.template cast<double>();
                if ((h - p.cast<double>()).squaredNorm() > end_r2 && (h - q.cast<double>()).squaredNorm() > end_r2)
                    return true;
            }
            return false;
        };
        // Ginger (2026-10-09, sedile, fusione per superficie): OGNI ponte posato deve stare dentro l'isola, non solo il
        // raccordo candidato (che passa da link_valid). Fra anelli concentrici dello stesso pezzo il secondo ponte corre
        // parallelo al primo e non usciva mai; attraverso un collo a strozzatura diverge: z 98.5 un ponte da 7.8 mm con
        // 3.3 mm sopra lo sparse, fuori dalla superficie. Solo il contenimento: le altre regole di link_valid (ripasso,
        // aderenza al bordo sopra 3 stagger) sono per la scelta del raccordo e rifiutavano ponti buoni dentro i pezzi.
        auto rung_valid = [&](const Point &p, const Point &q) -> bool {
            if (island == nullptr || (q - p).cast<double>().norm() <= guard_free)
                return true;
            sp_profile_count(&SPProfile::clipper_calls);
            double tot = 0.;
            for (const Line &l : intersection_ln(Line(p, q), *island))
                tot += l.length();
            return tot + SCALED_EPSILON >= 0.999 * (q - p).cast<double>().norm();
        };

        // 1) VARCHI ALLINEATI. Il varco su B va da cpb a b_exit (uno stagger); quello su A va da cproj a
        //    a_exit, uno stagger nel verso in cui a_exit cade di fronte a b_exit. A si percorre AL
        //    CONTRARIO (da a_exit a cproj), cosi' i due ponti sono i due lati dello stesso varco:
        //    b_exit -> a_exit e, alla chiusura, cproj -> cpb (il raccordo candidato). Su anelli concentrici
        //    a un passo vengono radiali e paralleli a uno stagger, come il PolygonConnector di Cura.
        //    Prima i ponti erano b_exit -> cproj e a_exit -> cpb: ciascuno legava la fine di un varco
        //    all'inizio dell'altro, quindi diagonali per costruzione (interasse 0.71 stagger nel caso
        //    migliore), e con un raccordo inclinato due ponti lunghi in versi opposti quasi coincidenti.
        {
            // Prima il verso in cui a_exit cade di fronte a b_exit, poi l'altro: su un anello piccolo (l'anellino
            // centrale di un top concentrico, 10 mm di giro) uno stagger e' un terzo del giro e il lato "piu'
            // vicino" puo' essere quello che incrocia - con l'altro i due ponti si aprono a V senza toccarsi.
            const bool f_first = (pieceA_f.back() - b_exit).cast<double>().squaredNorm() <=
                                 (pieceA_b.back() - b_exit).cast<double>().squaredNorm();
            for (int attempt = 0; attempt < 2; ++ attempt) {
                const Points &pieceA = (attempt == 0) == f_first ? pieceA_f : pieceA_b;
                const Point  &a_exit = pieceA.back();
                out.points.clear();
                out.points.reserve(pieceA.size() + pieceB.size());
                out.points.insert(out.points.end(), pieceB.begin(), pieceB.end());
                out.points.insert(out.points.end(), pieceA.rbegin(), pieceA.rend());
                if (! segments_cross(b_exit, a_exit, cproj, cpb) &&
                    rung_gap(b_exit, a_exit, cproj, cpb) >= min_rung_gap &&
                    ! rung_hits_lines(b_exit, a_exit) && ! rung_hits_lines(cproj, cpb) &&
                    rung_valid(b_exit, a_exit) && ! self_crosses_near_link(out))
                    return true;
            }
        }

        // 2) Ripiego: la costruzione di prima (ponti b_exit -> cproj e a_exit -> cpb), accettata solo se
        //    rispetta lo stesso interasse. Se nemmeno questa regge si passa al candidato successivo.
        bool   f_cross = segments_cross(b_exit, cproj, pieceA_f.back(), pieceB.front());
        bool   b_cross = segments_cross(b_exit, cproj, pieceA_b.back(), pieceB.front());
        double f_len   = (pieceA_f.back() - pieceB.front()).cast<double>().squaredNorm();
        double b_len   = (pieceA_b.back() - pieceB.front()).cast<double>().squaredNorm();
        Points &pieceA = (f_cross != b_cross) ? (b_cross ? pieceA_f : pieceA_b)
                                              : (f_len <= b_len ? pieceA_f : pieceA_b);
        if (rung_gap(b_exit, cproj, pieceA.back(), pieceB.front()) < min_rung_gap ||
            rung_hits_lines(b_exit, cproj) || rung_hits_lines(pieceA.back(), pieceB.front()) ||
            ! rung_valid(b_exit, cproj) || ! rung_valid(pieceA.back(), pieceB.front()))
            return false;
        out.points.clear();
        out.points.reserve(pieceA.size() + pieceB.size());
        out.points.insert(out.points.end(), pieceB.begin(), pieceB.end());
        out.points.insert(out.points.end(), pieceA.begin(), pieceA.end());
        return ! self_crosses_near_link(out);
    };
    // Ginger (2026-09-04): alberi per anello e candidati per coppia PERSISTENTI fra le passate di
    // fusione. A ogni fusione cambia solo l'anello fuso (bi) e sparisce bj: gli altri restano
    // identici, ma tutto veniva ricostruito e riscansionato a ogni passata, O(fusioni x anelli x
    // vertici) = 134 s di CPU sulla plate 2 di figure_production. Ogni anello ha un id stabile
    // (nuovo id dopo una fusione) cosi' la cache regge anche quando gli indici scalano dopo un erase.
    // L'ordine dei candidati resta (i, j, v, s) crescente sugli indici correnti: pareggi come prima.
    // Ginger (2026-09-09): l'albero nudo invece di LinesDistancer, perche' la query "tutti i lati
    // entro r" del distancer restituisce un vettore NUOVO a ogni chiamata e qui si chiama una volta
    // per campione: 1.7 s dei 3.1 della scansione anelli sulla plate 3, in buona parte malloc e
    // free. Sono le stesse funzioni di libreria che il distancer chiama, con il risultato in un
    // buffer riusato: stessi lati, stesso ordine, stesse distanze.
    using RingTree = AABBTreeIndirect::Tree<2, coord_t>;
    auto lines_in_radius = [](const std::vector<Line> &lines, const RingTree &tree,
                              const Point &q, double radius, std::vector<size_t> &out) {
        out.clear();
        if (tree.empty())
            return;
        auto distancer = AABBTreeLines::detail::IndexedLinesDistancer<Line, RingTree, Vec2d> { lines, tree, q.cast<double>() };
        AABBTreeIndirect::detail::indexed_primitives_within_distance_squared_recurisve(distancer, size_t(0), radius * radius, out);
    };
    // Equivalente esatto di distance_from_lines_extra<false>: distanza, indice del lato, punto.
    auto nearest_line = [](const std::vector<Line> &lines, const RingTree &tree,
                           const Point &q, size_t &idx_out, Vec2d &pt_out) -> double {
        idx_out = size_t(-1);
        pt_out  = Vec2d::Zero();
        const Vec2d  p  = q.cast<double>();
        const double d2 = AABBTreeLines::squared_distance_to_indexed_lines(lines, tree, p, idx_out, pt_out);
        return d2 < 0. ? std::numeric_limits<double>::infinity() : std::sqrt(d2);
    };
    std::vector<std::vector<Line>>          ring_lines_p(rings.size());
    std::vector<std::optional<RingTree>>    ring_tree_p(rings.size());
    std::vector<size_t>                                             ring_id(rings.size());
    size_t next_ring_id = 0;
    for (size_t i = 0; i < rings.size(); ++ i)
        ring_id[i] = next_ring_id ++;
    struct CandKey { size_t id_i, id_j; unsigned step; bool operator==(const CandKey &o) const { return id_i == o.id_i && id_j == o.id_j && step == o.step; } };
    struct CandKeyHash { size_t operator()(const CandKey &k) const { return (k.id_i * 1000003u) ^ (k.id_j * 7919u) ^ (size_t(k.step) * 0x9e3779b9u); } };
    struct RingCandRaw { double d2; size_t v, s; Point proj; Point pb; }; // pb: punto su B (vertice o campione sul lato v)
    std::unordered_map<CandKey, std::vector<RingCandRaw>, CandKeyHash> cand_cache;
    // Ginger (2026-09-08): tre cache per ANELLO (chiave = id stabile) di roba che prima si rifaceva
    // per ogni COPPIA e a ogni passata. I campioni di B (vertici piu' un punto ogni due cordoni sui
    // lati lunghi) erano rigenerati una volta per ogni anello i, cioe' N volte; gli spigoli erano
    // ricalcolati per TUTTI gli anelli a ogni finestra di raggio anche se servivano solo per i due
    // anelli del candidato; la bbox e' il prefiltro - se due anelli distano piu' del raggio corrente
    // la finestra e' vuota per costruzione e non c'e' niente da campionare ne' da interrogare.
    std::unordered_map<size_t, std::vector<std::pair<size_t, Point>>> samples_cache;
    std::unordered_map<size_t, BoundingBox>                           bbox_cache;
    std::unordered_map<size_t, Points>                                corners_cache;
    auto bbox_of = [&](size_t k) -> const BoundingBox & {
        auto it = bbox_cache.find(ring_id[k]);
        if (it == bbox_cache.end())
            it = bbox_cache.emplace(ring_id[k], BoundingBox(rings[k].points)).first;
        return it->second;
    };
    auto bbox_gap = [&](size_t a, size_t b) -> double {
        const BoundingBox &A = bbox_of(a);
        const BoundingBox &B = bbox_of(b);
        const double dx = std::max(0., std::max(double(A.min.x()) - double(B.max.x()), double(B.min.x()) - double(A.max.x())));
        const double dy = std::max(0., std::max(double(A.min.y()) - double(B.max.y()), double(B.min.y()) - double(A.max.y())));
        return std::sqrt(dx * dx + dy * dy);
    };
    auto samples_of = [&](size_t k) -> const std::vector<std::pair<size_t, Point>> & {
        auto it = samples_cache.find(ring_id[k]);
        if (it != samples_cache.end())
            return it->second;
        // Ginger (2026-09-05, Davide): i candidati non sono solo i VERTICI dell'anello ma anche
        // punti campionati ogni due cordoni lungo i lati lunghi. I vertici di un anello di grid
        // stanno tutti sugli spigoli (innesti delle corde, cappucci): con le righe dritte il
        // raccordo poteva cadere SOLO su uno spigolo, a nodo (misurato: stool, 277 layer su 277
        // sull innesto della gamba; prima finiva a meta lato solo grazie ai vertici della gobba
        // "graze", ora tolta).
        const Points &B = rings[k].points;
        std::vector<std::pair<size_t, Point>> smp;
        smp.reserve(B.size() * 2);
        for (size_t v = 0; v < B.size(); ++ v) {
            smp.emplace_back(v, B[v]);
            const Point &b1 = B[(v + 1) % B.size()];
            const Vec2d  dv = (b1 - B[v]).cast<double>();
            const double dl = dv.norm();
            for (double t = 2. * stagger; t < dl - stagger; t += 2. * stagger)
                smp.emplace_back(v, Point((B[v].cast<double>() + dv * (t / dl)).cast<coord_t>()));
        }
        return samples_cache.emplace(ring_id[k], std::move(smp)).first->second;
    };
    auto corners_of = [&](size_t k) -> const Points & {
        auto it = corners_cache.find(ring_id[k]);
        if (it != corners_cache.end())
            return it->second;
        SPTimer sp_timer_corners_scope(SPProfile::phSpliceCorners);
        const Points &P = rings[k].points;
        const size_t  n = P.size();
        Points        cs;
        // "spigolo" = svolta di oltre 30 gradi accumulata su una finestra di due cordoni
        // (la punta della gamba e' un semicerchio di piccoli segmenti: nessun vertice
        // supera i 30 gradi, ma in 6 mm gira di 70 - e li' il raccordo tagliava le rotaie).
        // Ginger (2026-09-05, Davide): il riferimento e' il tratto che ENTRA nel vertice.
        // Con il tratto in uscita, su un lato lungo (76 mm) la finestra restava dentro
        // lo stesso lato e la svolta di 122 gradi all'innesto delle corde non veniva
        // mai vista: il raccordo finiva proprio li', a nodo, su 277 layer su 277.
        for (size_t i = 0; i < n && n >= 3; ++ i) {
            const Vec2d  a  = (P[i] - P[(i + n - 1) % n]).cast<double>();
            const double la = a.norm();
            if (la <= 0.)
                continue;
            double walked = 0.;
            size_t j = i;
            while (walked < 2. * stagger && j + 1 < i + n) {
                walked += (P[(j + 1) % n] - P[j % n]).cast<double>().norm();
                ++ j;
            }
            const Vec2d  b  = (P[(j + 1) % n] - P[j % n]).cast<double>();
            const double lb = b.norm();
            if (lb > 0. && a.dot(b) / (la * lb) < 0.866)
                cs.emplace_back(P[i]);
        }
        // ordinati per x: la distanza minima da un punto si trova senza guardarli tutti (sotto)
        std::sort(cs.begin(), cs.end(), [](const Point &l, const Point &r) {
            return l.x() != r.x() ? l.x() < r.x() : l.y() < r.y(); });
        return corners_cache.emplace(ring_id[k], std::move(cs)).first->second;
    };
    // Distanza (al quadrato) dal piu' vicino degli spigoli, cercata a partire dalla x del punto e
    // fermata appena lo scarto in x da solo supera il migliore: e' lo STESSO minimo del confronto
    // con tutti (si saltano solo spigoli che non possono essere piu' vicini), ma sulla plate 3
    // erano 225 mila candidati in banda per qualche centinaio di spigoli ciascuno.
    auto corners_min2 = [](const Points &C, const Vec2d &mid, double best2) -> double {
        size_t lo = size_t(std::lower_bound(C.begin(), C.end(), mid.x(),
                           [](const Point &p, double x) { return double(p.x()) < x; }) - C.begin());
        for (size_t k = lo; k < C.size(); ++ k) {
            const Vec2d  v  = C[k].cast<double>() - mid;
            const double dx = v.x();
            if (dx * dx >= best2)
                break;
            best2 = std::min(best2, v.squaredNorm());
        }
        for (size_t k = lo; k-- > 0; ) {
            const Vec2d  v  = C[k].cast<double>() - mid;
            const double dx = v.x();
            if (dx * dx >= best2)
                break;
            best2 = std::min(best2, v.squaredNorm());
        }
        return best2;
    };
    for (bool merged_any = true; merged_any && rings.size() > 1; ) {
        merged_any = false;
        SPTimer sp_timer_(SPProfile::phSpliceRingScan);
        // Globally closest approach between any two rings: vertices of one against segments of the
        // other. The candidate set is conceptually ALL pairs under max_link_distance, but only a
        // d2-sorted prefix is ever consumed (the first VALID link wins and validation is
        // budget-capped), so enumerating every pair - O(V^2), measured 43s of a 52s slice on the
        // stool racetrack rings - buys nothing. Candidates are collected inside a GROWING RADIUS
        // instead: per-ring segment trees answer all-lines-in-radius queries, the radius only
        // grows while nothing within it validates and budget remains, and each pass processes the
        // exact d2 window [r_prev^2, r^2) so no candidate is seen twice. Ties on d2 order by
        // enumeration (i, j, v, s) via stable_sort: canonical, subset-independent.
        struct RingCand { double d2; size_t i, j, v, s; Point proj; Point pb; };
        std::vector<RingCand> rcands;
        rcands.reserve(256);
        // Per-ring segment sets, index-aligned with the s of the original enumeration
        // (segment s = A[s] .. A[(s+1) % size], ring-closing seam included).
        auto &ring_lines = ring_lines_p;
        auto &ring_tree  = ring_tree_p;
        for (size_t i = 0; i < rings.size(); ++ i)
            if (! ring_tree[i]) {
                const Points &A = rings[i].points;
                ring_lines[i].clear();
                ring_lines[i].reserve(A.size());
                for (size_t s = 0; s < A.size(); ++ s)
                    ring_lines[i].emplace_back(A[s], A[(s + 1) % A.size()]);
                ring_tree[i] = AABBTreeLines::build_aabb_tree_over_indexed_lines(ring_lines[i]);
            }
        size_t bi = 0, bj = 0, b_vert = 0, b_seg = 0;
        Point  b_proj, b_pb;
        bool   b_found = false;
        Polyline merged_best;
        size_t tried   = 0;
        failed_links.clear();
        std::vector<size_t> crowd_buf;
        double r_prev2 = 0.; // exclusive-below bound of the d2 window already processed
        unsigned step = 0;   // indice della finestra di raggio: chiave della cache
        for (double r = std::min(std::max(8. * stagger, scale_(1.)), max_link_distance); ; ) {
            const double r2 = std::min(r * r, max_link2);
            rcands.clear();
            { SPTimer sp_timer_gather(SPProfile::phSpliceGather);
            // Ginger (2026-09-10): il calcolo dei candidati di una coppia di anelli non dipende
            // dalle altre coppie, e il riempimento single path e' SEQUENZIALE per layer (l'isteresi
            // dei raccordi lega ogni layer al precedente), quindi qui i core sono fermi. Le coppie
            // che mancano dalla cache si calcolano in parallelo e si inseriscono dopo, nell'ordine
            // di enumerazione: rcands esce identico, decisioni comprese.
            struct Miss { size_t i, j; CandKey key; };
            std::vector<Miss> misses;
            for (size_t i = 0; i < rings.size(); ++ i)
                for (size_t j = 0; j < rings.size(); ++ j) {
                    if (i == j)
                        continue;
                    const CandKey key{ ring_id[i], ring_id[j], step };
                    if (cand_cache.find(key) == cand_cache.end()) {
                        // le cache per anello si riempiono ORA, in sequenziale: dentro il ciclo
                        // parallelo si leggono soltanto (unordered_map non regge scritture concorrenti)
                        (void) samples_of(j);
                        (void) bbox_of(i);
                        (void) bbox_of(j);
                        misses.push_back({ i, j, key });
                    }
                }
            std::vector<std::vector<RingCandRaw>> miss_raw(misses.size());
            auto compute_pair = [&](size_t m) {
                const size_t i = misses[m].i, j = misses[m].j;
                std::vector<RingCandRaw> raw;
                std::vector<size_t>      near_local;

                // Prefiltro: oltre la distanza fra le bbox non c'e' nessun candidato nella
                // finestra corrente (i campioni stanno dentro la bbox di B, le proiezioni
                // dentro quella di A), quindi la coppia si salta senza campionare.
                if (bbox_gap(i, j) <= r * 1.01) {
                    const std::vector<std::pair<size_t, Point>> &samples = samples_of(j);
                    if (step == 0) {
                        for (const auto &[v, q] : samples) {
                            // Inflated superset query; the exact filter below uses the same
                            // closest_on_segment arithmetic as the original full enumeration.
                            lines_in_radius(ring_lines[i], *ring_tree[i], q, r * 1.01, near_local);
                            std::sort(near_local.begin(), near_local.end());
                            for (size_t s : near_local) {
                                const Line &ln   = ring_lines[i][s];
                                Point       proj = closest_on_segment(q, ln.a, ln.b);
                                double      d    = (q - proj).cast<double>().squaredNorm();
                                if (d >= r_prev2 && d < r2)
                                    raw.push_back({ d, v, s, proj, q });
                            }
                        }
                    } else {
                        // Ginger (2026-09-04): oltre la prima finestra il raggio arriva
                        // all'estensione dell'isola (lightning: tutto il pezzo) e la query
                        // "tutti i lati entro r" restituiva TUTTO l'anello per OGNI vertice:
                        // O(V_i x V_j) candidati da ordinare, 150 s di CPU sulla plate 2 di
                        // figure_production. Qui per ogni vertice entra solo il lato piu'
                        // vicino: e' il candidato che verrebbe provato per primo da quel
                        // vertice, e il budget di validazione e' di poche decine di prove.
                        for (const auto &[v, q] : samples) {
                            size_t idx = 0;
                            Vec2d  np;
                            const double dist = nearest_line(ring_lines[i], *ring_tree[i], q, idx, np);
                            const double d = dist * dist;
                            if (d >= r_prev2 && d < r2)
                                raw.push_back({ d, v, size_t(idx), Point(np.cast<coord_t>()), q });
                        }
                    }
                }
                miss_raw[m] = std::move(raw);
            };
            // isolato: chi aspetta qui non deve prendersi il riempimento di un'ALTRA superficie del layer (Fill.cpp
            // le riempie in parallelo), che girerebbe con gli stati per thread di questa fusione (raccordi catturati
            // di un candidato del top concentrico, punti preferiti, z di debug) e li cambierebbe uscendo
            if (misses.size() >= 8)
                tbb::this_task_arena::isolate([&]() {
                    tbb::parallel_for(tbb::blocked_range<size_t>(0, misses.size()),
                                      [&](const tbb::blocked_range<size_t> &r) {
                                          for (size_t m = r.begin(); m < r.end(); ++ m)
                                              compute_pair(m);
                                      });
                });
            else
                for (size_t m = 0; m < misses.size(); ++ m)
                    compute_pair(m);
            for (size_t m = 0; m < misses.size(); ++ m)
                cand_cache.emplace(misses[m].key, std::move(miss_raw[m]));
            for (size_t i = 0; i < rings.size(); ++ i)
                for (size_t j = 0; j < rings.size(); ++ j) {
                    if (i == j)
                        continue;
                    const CandKey key{ ring_id[i], ring_id[j], step };
                    auto it = cand_cache.find(key);
                    if (it == cand_cache.end())
                        continue; // non puo' succedere: le mancanti sono appena state inserite
                    for (const RingCandRaw &c : it->second)
                        rcands.push_back({ c.d2, i, j, c.v, c.s, c.proj, c.pb });
                }
            }
            // ordine di prova (deterministico): entro mezzo cordone dal candidato piu' vicino,
            // prima il piu' vicino a un raccordo del layer sotto (entro 3 cordoni), poi il piu'
            // vicino all'ancora stabile dell'anello da fondere; fuori dalla banda, per distanza.
            // `crowd`: nel criterio originale il valore era (affollato ? 1e12 : 0) - dcorner, quindi
            // quando un candidato non ha NESSUNO spigolo vicino (dcorner = DBL_MAX, tipico delle
            // tasche lisce del lightning) i due valori coincidono e l'affollamento non sposta nulla.
            // Il flag conserva quella regola: si valuta l'affollamento solo dove cambia l'ordine.
            struct Key { int cls; double v; double d2; uint32_t i; bool crowd; };
            // Ginger (2026-09-08): in banda finisce il 3% dei candidati (misurato: 216k su 7.0 M sulla
            // plate 3) ma prima si ordinava TUTTO - due volte, prima i candidati per d2 e poi le
            // chiavi - mentre il ciclo di prova ne consuma quasi sempre uno solo. Ora si ordinano solo
            // le chiavi in banda (classi 0 e 1) e i candidati fuori banda restano indici, materializzati
            // a blocchi con nth_element quando il ciclo arriva davvero a chiederli. L'ordine e'
            // (classe, valore, distanza, ordine di enumerazione): totale, cioe' identico a quello che
            // davano i due stable_sort in cascata, quindi le decisioni non cambiano.
            std::vector<Key>      keys;
            std::vector<uint32_t> rest;
            static const bool sp_hyst = ::getenv("GINGER_SP_HYST") != nullptr;
            if (! rcands.empty()) {
                SPTimer sp_timer_order(SPProfile::phSpliceOrder);
                // Ginger (2026-09-05, Davide): la banda parte dalla distanza NOMINALE fra rotaie
                // gemelle (un cordone), non dal minimo assoluto. Dove due coppie si innestano ad
                // angolo (stool: spigolo della gamba, corda a 135 gradi su corda a 77) le rotaie
                // convergono a cuneo e la distanza scende sotto il cordone: il minimo assoluto
                // stava li', la banda di mezzo cordone conteneva SOLO l'apice del cuneo e il
                // raccordo ci finiva su tutti i 277 layer, a nodo sulla giunzione (link di 2.9 mm
                // con cordone da 3.2). Sotto 0.9 cordoni non e' un affiancamento, e' un innesto.
                double d_ref = -1., d_min = std::numeric_limits<double>::max();
                for (const RingCand &c : rcands) {
                    const double d = std::sqrt(c.d2);
                    d_min = std::min(d_min, d);
                    if (d >= 0.9 * stagger && (d_ref < 0. || d < d_ref)) d_ref = d;
                }
                const double band_lo = d_ref < 0. ? 0. : 0.9 * stagger;
                if (d_ref < 0.)
                    d_ref = d_min;
                const double band = d_ref + 0.5 * stagger;
                // senza layer sotto: il raccordo va nel tratto piu' LISCIO, lontano dagli spigoli
                // di entrambi gli anelli (misurato: l'ancora "vertice a x minima" lo metteva su un
                // innesto e il raccordo tagliava la coppia di corde in 298 layer su 277... cioe'
                // sempre; sulla parete piana invece non incrocia). Gli spigoli arrivano dalla cache
                // per anello: si calcolano solo per gli anelli che compaiono in un candidato, e nel
                // ciclo si passano per puntatore (la ricerca hash costava piu' del confronto).
                std::vector<const Points *> corners_p(rings.size(), nullptr);
                uint64_t n_band = 0;
                rest.reserve(rcands.size());
                for (size_t i = 0; i < rcands.size(); ++ i) {
                    const RingCand &c = rcands[i];
                    const double    d = std::sqrt(c.d2);
                    if (d < band_lo || d > band) {
                        rest.push_back(uint32_t(i));
                        continue;
                    }
                    const Vec2d mid = 0.5 * (c.proj.cast<double>() + c.pb.cast<double>());
                    double dprev = std::numeric_limits<double>::max();
                    for (const Point &q : s_links_prev)
                        dprev = std::min(dprev, (q.cast<double>() - mid).norm());
                    if (dprev <= 3. * stagger) {
                        keys.push_back({ 0, dprev, c.d2, uint32_t(i), false });
                        continue;
                    }
                    double dcorner2 = std::numeric_limits<double>::max();
                    for (size_t r2 : { c.i, c.j }) {
                        if (corners_p[r2] == nullptr)
                            corners_p[r2] = &corners_of(r2);
                        dcorner2 = corners_min2(*corners_p[r2], mid, dcorner2);
                    }
                    // la radice del minimo dei quadrati e' lo stesso double del minimo delle radici
                    const double dcorner = dcorner2 < std::numeric_limits<double>::max() ?
                                           std::sqrt(dcorner2) : dcorner2;
                    // piu' lontano dagli spigoli = prima
                    keys.push_back({ 1, -dcorner, c.d2, uint32_t(i), dcorner < std::numeric_limits<double>::max() });
                    ++ n_band;
                }
                std::sort(keys.begin(), keys.end(), [](const Key &l, const Key &r) {
                    if (l.cls != r.cls) return l.cls < r.cls;
                    if (l.v   != r.v)   return l.v   < r.v;
                    if (l.d2  != r.d2)  return l.d2  < r.d2;
                    return l.i < r.i;
                });
                sp_profile_count(&SPProfile::splice_cands, rcands.size());
                sp_profile_count(&SPProfile::splice_band, n_band);
                if (sp_hyst)
                    std::fprintf(stderr, "[SPRING] z=%.1f anelli=%zu cand=%zu d_ref=%.2f banda=[%.2f,%.2f] spigoli=%zu/%zu prev=%zu\n",
                                 s_sp_debug_z, rings.size(), rcands.size(), d_ref * SCALING_FACTOR,
                                 band_lo * SCALING_FACTOR, band * SCALING_FACTOR,
                                 rings.size() > 0 ? corners_of(0).size() : size_t(0),
                                 rings.size() > 1 ? corners_of(1).size() : size_t(0),
                                 s_links_prev.size());
            }
            // Ginger (2026-09-08): l'AFFOLLAMENTO (un terzo anello entro 1.5 cordoni dal raccordo:
            // alla punta della gamba convergono quattro rotaie e il raccordo le tagliava, 76 layer)
            // e' una query ad albero per OGNI anello su OGNI candidato in banda, ma non cambia la
            // classe: sposta solo il candidato in CODA alla classe 1. Quindi si valuta soltanto sui
            // candidati che vengono davvero provati - di solito il primo - e quelli affollati vanno in
            // una lista che riparte quando la classe 1 e' esaurita, prima di quelli fuori banda.
            auto crowded_of = [&](const RingCand &c) {
                const Vec2d mid = 0.5 * (c.proj.cast<double>() + c.pb.cast<double>());
                for (size_t r2 = 0; r2 < rings.size(); ++ r2)
                    if (r2 != c.i && r2 != c.j && ring_tree[r2]) {
                        lines_in_radius(ring_lines[r2], *ring_tree[r2], Point(mid.cast<coord_t>()), 1.5 * stagger, crowd_buf);
                        if (! crowd_buf.empty())
                            return true;
                    }
                return false;
            };
            auto rest_less = [&rcands](uint32_t a, uint32_t b) {
                return rcands[a].d2 != rcands[b].d2 ? rcands[a].d2 < rcands[b].d2 : a < b;
            };
            std::vector<uint32_t> deferred; // candidati in banda affollati, nell'ordine della classe 1
            size_t ki = 0, di = 0, ri = 0, rest_ready = 0;
            auto next_cand = [&](int &cls_out, double &val_out) -> const RingCand * {
                for (;;) {
                    if (ki < keys.size()) {
                        const Key k = keys[ki ++];
                        if (k.cls == 1 && k.crowd) {
                            sp_profile_count(&SPProfile::splice_crowd, 1);
                            if (crowded_of(rcands[k.i])) { deferred.push_back(k.i); continue; }
                        }
                        cls_out = k.cls; val_out = k.v; return &rcands[k.i];
                    }
                    if (di < deferred.size()) {
                        const uint32_t idx = deferred[di ++];
                        cls_out = 1; val_out = 0.; return &rcands[idx];
                    }
                    if (ri >= rest.size())
                        return nullptr;
                    if (ri >= rest_ready) {
                        // blocco successivo dell'ordine per (d2, enumerazione): nth_element porta
                        // davanti i k piu' piccoli senza ordinare la coda.
                        const size_t k = std::min(rest.size(), std::max(rest_ready * 8, size_t(64)));
                        if (k < rest.size())
                            std::nth_element(rest.begin() + rest_ready, rest.begin() + k, rest.end(), rest_less);
                        std::sort(rest.begin() + rest_ready, rest.begin() + k, rest_less);
                        rest_ready = k;
                    }
                    const uint32_t idx = rest[ri ++];
                    cls_out = 2; val_out = rcands[idx].d2; return &rcands[idx];
                }
            };
            bool   budget_out = false;
            size_t oi_pos = 0;
            for (;;) {
                int    cand_cls = -1;
                double cand_val = 0.;
                const RingCand *cand_p = next_cand(cand_cls, cand_val);
                if (cand_p == nullptr)
                    break;
                const size_t    my_pos = oi_pos ++;
                const RingCand &c  = *cand_p;
                const Point    &pb = c.pb;
                if (sp_hyst && my_pos < 6) {
                    const Vec2d mid = 0.5 * (c.proj.cast<double>() + c.pb.cast<double>());
                    std::fprintf(stderr, "[SPRING]   #%zu cls=%d v=%.2f d=%.2f mid=(%.1f,%.1f)\n", my_pos, cand_cls,
                                 (cand_cls == 1 ? -cand_val : cand_val) * SCALING_FACTOR,
                                 std::sqrt(c.d2) * SCALING_FACTOR, mid.x() * SCALING_FACTOR, mid.y() * SCALING_FACTOR);
                }
                if (near_failed(c.proj, pb))
                    continue; // same invalid region: skip without spending budget
                if (++ tried > max_validations) {
                    budget_out = true;
                    break;
                }
                // Ginger (2026-08-31, figure_knee lightning 70% ml=2): il merge fra anelli non
                // aveva alcun tetto sulla lunghezza del link - solo l'attach ce l'ha
                // (straight_link_max). Su lightning l'isola e' TUTTO l'interno del pezzo, che pero'
                // e' vuoto: link_valid vede la corda "dentro l'isola" e la accetta, e il risultato
                // e' un cordone teso sul niente. Misurato: 7.84 m di cordone senza appoggio sotto,
                // il piu' lungo 221 mm, che scompaiono (0.04 m) disattivando la saldatura.
                // Qui il link dritto porta lo stesso tetto dell'attach: piu' lungo di cosi' non e'
                // un raccordo, e' un ponte - e i ponti si fanno sul cordolo, non in mezzo al vuoto.
                // barrier_only (2026-09-06, tasche lightning, figure plate 3 di Davide): l'isola serve
                // solo da barriera (contenimento in link_valid: niente raccordi attraverso una
                // parete), senza il tetto 3 stagger sul merge ne' il pattern gorge sull'attach.
                // Misurato: isola piena 1092 unita / 21.4 m di travel, barriera 884 / 19.0 m,
                // nessuna isola 751 / 18.3 m ma 110 raccordi attraverso un muro.
                if (island != nullptr && ! barrier_only &&
                    (pb - c.proj).cast<double>().norm() > straight_link_max) {
                    failed_links.emplace_back(c.proj, pb);
                    continue;
                }
                bool merged_ok = false;
                const bool link_ok = link_valid(c.proj, pb);
                if (link_ok) { SPTimer sp_timer_mb(SPProfile::phSpliceMergeBuild); merged_ok = build_merge(c.i, c.j, c.v, c.s, c.proj, pb, merged_best); }
                if (merged_ok) {
                    bi = c.i; bj = c.j; b_vert = c.v; b_seg = c.s; b_proj = c.proj; b_pb = pb;
                    b_found = true;
                    if (sp_hyst)
                        std::fprintf(stderr, "[SPRING]   SCELTO pos=%zu cls=%d prove=%zu d=%.2f link=(%.1f,%.1f)-(%.1f,%.1f)\n",
                                     my_pos, cand_cls, tried,
                                     std::sqrt(c.d2) * SCALING_FACTOR,
                                     c.proj.x() * SCALING_FACTOR, c.proj.y() * SCALING_FACTOR, pb.x() * SCALING_FACTOR, pb.y() * SCALING_FACTOR);
                    break;
                }
                // Ginger (2026-10-10, sedile, Davide): si veta il vicinato solo quando e' il RACCORDO a essere invalido
                // (fuori dall'isola, sopra un cordone: la zona e' sbagliata, i vicini lo sono anche loro - l'intaglio del
                // commento sopra). Un build_merge fallito (ponti incrociati, autointersezione, ponte fuori isola) dipende
                // dalla posizione esatta e dal verso: un candidato a 2 mm puo' riuscire. Su un anello piccolo il disco di
                // 3 stagger copriva tutto l'anello e dopo il primo fallimento - spesso il candidato dell'isteresi - non si
                // provava piu' nulla: 34 top spezzati sul sedile, con un candidato costruibile in 45 coppie su 46. I
                // tentativi in piu' restano sotto il tetto max_validations.
                // Senza isola (grid, rettilineo) non c'e' l'indice delle linee e nessun incrocio viene controllato: li' il
                // veto resta l'unica protezione e si applica come prima (verifica 2026-10-10: stool grid 25% un incrocio
                // su 51 layer, grid 60% un tratto avanti e indietro).
                if (! link_ok || island == nullptr)
                    failed_links.emplace_back(c.proj, pb);
            }
            if (b_found || budget_out || r >= max_link_distance)
                break;
            r_prev2 = r2;
            r       = std::min(r * 4., max_link_distance);
            ++ step;
        }
        if (! b_found)
            break;
        if (splice_debug)
            std::fprintf(stderr, "[SPLINK] ring-ring (%.1f,%.1f)->(%.1f,%.1f) len=%.1fmm\n",
                         b_proj.x() * SCALING_FACTOR, b_proj.y() * SCALING_FACTOR,
                         b_pb.x() * SCALING_FACTOR, b_pb.y() * SCALING_FACTOR,
                         (b_pb - b_proj).cast<double>().norm() * SCALING_FACTOR);
        Polyline merged = std::move(merged_best);
        if (s_links_capture != nullptr)
            s_links_capture->emplace_back((b_proj + b_pb) / 2);
        else
            single_path_splice_record_links(Points{ (b_proj + b_pb) / 2 });
        rings[bi] = std::move(merged);
        rings.erase(rings.begin() + bj);
        ring_tree[bi].reset();
        ring_lines[bi].clear();
        ring_id[bi] = next_ring_id ++;
        ring_tree.erase(ring_tree.begin() + bj);
        ring_lines.erase(ring_lines.begin() + bj);
        ring_id.erase(ring_id.begin() + bj);
        merged_any = true;
        sp_profile_count(&SPProfile::splice_merges);
        rebuild_retrace();
    }

    // Attach any leftover ring to the closest open polyline (odd multiline with an open centerline:
    // a serpentine over an odd number of rows cannot close, so the centerline stays an open path and
    // the ring wall around it must be reached from it). The path detours from its closest point
    // around the whole ring and back: the out and return links share the junction point but land on
    // the ring one stagger apart, so they diverge instead of overlapping.
    for (bool attached_any = true; attached_any && ! rings.empty() && ! open.empty(); ) {
        attached_any = false;
        SPTimer sp_timer_(SPProfile::phSpliceAttachScan);
        // Same growing-radius collection as the ring-ring scan above (the all-pairs enumeration
        // was 5.2s of the stool slice): per-set segment trees, exact d2 windows, stable_sort with
        // enumeration-order ties - decision-preserving for the same reasons.
        struct AttCand { double d2; size_t r, o, k, seg; Point entry, junction; bool insert_junction; };
        std::vector<AttCand> acands;
        acands.reserve(256);
        std::vector<std::vector<Line>>                                  ring_lines(rings.size()), open_lines(open.size());
        std::vector<std::optional<AABBTreeLines::LinesDistancer<Line>>> ring_tree(rings.size()), open_tree(open.size());
        for (size_t r = 0; r < rings.size(); ++ r) {
            const Points &R = rings[r].points;
            ring_lines[r].reserve(R.size());
            for (size_t s = 0; s < R.size(); ++ s)
                ring_lines[r].emplace_back(R[s], R[(s + 1) % R.size()]);
            ring_tree[r].emplace(ring_lines[r]);
        }
        for (size_t o = 0; o < open.size(); ++ o) {
            const Points &P = open[o].points;
            if (P.size() >= 2) {
                open_lines[o].reserve(P.size() - 1);
                for (size_t k = 0; k + 1 < P.size(); ++ k)
                    open_lines[o].emplace_back(P[k], P[k + 1]);
                open_tree[o].emplace(open_lines[o]);
            }
        }
        size_t br = 0, bo = 0, bk = 0, b_seg = 0;
        Point  b_entry, b_junction;
        bool   b_insert_junction = false;
        std::optional<GorgePlan> b_gorge;
        bool   b_found = false;
        size_t tried   = 0;
        failed_links.clear();
        std::vector<size_t> near_segs2;
        double r_prev2 = 0.;
        for (double rad = std::min(std::max(8. * stagger, scale_(1.)), max_link_distance); ; ) {
            const double r2 = std::min(rad * rad, max_link2);
            acands.clear();
            for (size_t r = 0; r < rings.size(); ++ r)
                for (size_t o = 0; o < open.size(); ++ o) {
                    const Points &R = rings[r].points;
                    const Points &P = open[o].points;
                    // Ginger (2026-09-04): stessa cura della scansione fra anelli - oltre la prima
                    // finestra (r_prev2 > 0) il raggio arriva all'estensione dell'isola e "tutti i
                    // lati entro r" era l'intero anello per ogni vertice: per ogni vertice entra
                    // solo il lato piu' vicino (30 s di CPU sulla plate 2 di figure_production).
                    const bool nearest_only = r_prev2 > 0.;
                    // Path vertex against ring segments...
                    for (size_t k = 0; k < P.size(); ++ k) {
                        if (nearest_only) {
                            const auto [dist, idx, np] = ring_tree[r]->distance_from_lines_extra<false>(P[k]);
                            const double d = dist * dist;
                            if (d >= r_prev2 && d < r2)
                                acands.push_back({ d, r, o, k, size_t(idx), Point(np.cast<coord_t>()), P[k], false });
                            continue;
                        }
                        near_segs2 = ring_tree[r]->all_lines_in_radius(P[k], rad * 1.01);
                        std::sort(near_segs2.begin(), near_segs2.end());
                        for (size_t s : near_segs2) {
                            const Line &ln   = ring_lines[r][s];
                            Point       proj = closest_on_segment(P[k], ln.a, ln.b);
                            double      d    = (P[k] - proj).cast<double>().squaredNorm();
                            if (d >= r_prev2 && d < r2)
                                acands.push_back({ d, r, o, k, s, proj, P[k], false });
                        }
                    }
                    // ... and ring vertex against path segments (the junction is inserted into the path).
                    if (open_tree[o])
                        for (size_t v = 0; v < R.size(); ++ v) {
                            if (nearest_only) {
                                const auto [dist, idx, np] = open_tree[o]->distance_from_lines_extra<false>(R[v]);
                                const double d = dist * dist;
                                if (d >= r_prev2 && d < r2)
                                    acands.push_back({ d, r, o, size_t(idx), v, R[v], Point(np.cast<coord_t>()), true });
                                continue;
                            }
                            near_segs2 = open_tree[o]->all_lines_in_radius(R[v], rad * 1.01);
                            std::sort(near_segs2.begin(), near_segs2.end());
                            for (size_t k : near_segs2) {
                                const Line &ln   = open_lines[o][k];
                                Point       proj = closest_on_segment(R[v], ln.a, ln.b);
                                double      d    = (R[v] - proj).cast<double>().squaredNorm();
                                if (d >= r_prev2 && d < r2)
                                    acands.push_back({ d, r, o, k, v, R[v], proj, true });
                            }
                        }
                }
            std::stable_sort(acands.begin(), acands.end(), [](const AttCand &l, const AttCand &r) { return l.d2 < r.d2; });
            bool budget_out = false;
            for (const AttCand &c : acands) {
                // Ginger: oltre la scala anchor la V convergente non e' mai legale - il pezzo
                // si visita col pattern GORGE: due fianchi paralleli a 1 stagger, taglio su
                // entrambi i lati, i link atterrano nei tagli. La validazione gorge e' cheap
                // (niente Clipper fino a link_valid) e la sua riuscita dipende dall'ANGOLO
                // locale del path, non dalla regione: il veto di vicinato dei falliti (pensato
                // per la validazione Clipper) qui NON si applica, o i capi trasversali dei
                // chord vengono saltati perche' a 2mm da un candidato-parete fallito.
                const double clen = (c.entry - c.junction).cast<double>().norm();
                if (clen < gorge_min_clen) gorge_min_clen = clen;
                const bool   gorge_path = ! (island == nullptr || barrier_only || clen <= straight_link_max);
                if (! gorge_path && near_failed(c.junction, c.entry))
                    continue; // same invalid region: skip without spending budget
                if (++ tried > max_validations) {
                    budget_out = true;
                    break;
                }
                bool ok = false;
                std::optional<GorgePlan> plan;
                if (! gorge_path) {
                    ok = link_valid(c.junction, c.entry);
                } else {
                    plan = build_gorge(c.r, c.o, c.k, c.seg, c.entry, c.junction, c.insert_junction);
                    ok   = plan.has_value();
                }
                if (ok) {
                    br = c.r; bo = c.o; bk = c.k; b_seg = c.seg;
                    b_entry = c.entry; b_junction = c.junction; b_insert_junction = c.insert_junction;
                    b_gorge = std::move(plan);
                    b_found = true;
                    break;
                }
                if (! gorge_path)
                    failed_links.emplace_back(c.junction, c.entry);
            }
            if (b_found || budget_out || rad >= max_link_distance)
                break;
            r_prev2 = r2;
            rad     = std::min(rad * 4., max_link_distance);
        }
        if (! b_found) {
            if (splice_debug && ! rings.empty() && ! open.empty())
                std::fprintf(stderr, "[SPGORGE] z=%.1f min_clen=%.1f attach FALLITO: noJ2=%d cutJ2=%d noX=%d cutX=%d pinch=%d cross=%d link1=%d link2=%d\n",
                             s_sp_debug_z, gorge_min_clen * SCALING_FACTOR, gorge_why[0], gorge_why[1], gorge_why[2], gorge_why[3],
                             gorge_why[4], gorge_why[5], gorge_why[6], gorge_why[7]);
            break;
        }
        if (splice_debug)
            std::fprintf(stderr, "[SPLINK] attach junction=(%.1f,%.1f) entry=(%.1f,%.1f) len=%.1fmm ring_len=%.1fmm gorge=%d\n",
                         b_junction.x() * SCALING_FACTOR, b_junction.y() * SCALING_FACTOR,
                         b_entry.x() * SCALING_FACTOR, b_entry.y() * SCALING_FACTOR,
                         (b_entry - b_junction).cast<double>().norm() * SCALING_FACTOR,
                         rings[br].length() * SCALING_FACTOR, int(b_gorge.has_value()));
        if (b_gorge) {
            // Gorge: il tratto J1..J2 del path e' il taglio; al suo posto entra la sequenza
            // [.. link1, ring aperto, link2 ..] a fianchi paralleli.
            Points &P = open[bo].points;
            P.erase(P.begin() + b_gorge->erase_from, P.begin() + b_gorge->erase_to);
            P.insert(P.begin() + b_gorge->erase_from, b_gorge->repl.begin(), b_gorge->repl.end());
        } else {
            // Link corto (scala anchor): V semplice come sempre.
            const Points &R      = rings[br].points;
            Points        walk_f = walk_ring(R, b_seg, b_entry, stagger, true);
            Points        walk_b = walk_ring(R, b_seg, b_entry, stagger, false);
            Points       &walk   = (walk_f.back() - b_junction).cast<double>().squaredNorm() <
                                   (walk_b.back() - b_junction).cast<double>().squaredNorm() ? walk_f : walk_b;
            Points ins;
            ins.reserve(walk.size() + 2);
            if (b_insert_junction)
                ins.emplace_back(b_junction);
            ins.insert(ins.end(), walk.begin(), walk.end());
            ins.emplace_back(b_junction); // return link, back to the junction point
            open[bo].points.insert(open[bo].points.begin() + bk + 1, ins.begin(), ins.end());
        }
        rings.erase(rings.begin() + br);
        attached_any = true;
        rebuild_retrace();
    }

    // Ginger (2026-08-26): CLOSE THE MOUTH. When the two alternating phases disconnect, the
    // Euler graph structurally cannot make one closed circuit (a cycle has exactly two perfect
    // matchings) and the trail stays open with a fixed pair of far ends - the "mouth". An open
    // trail costs an arrival travel whenever the mouth MOVES between layers (measured on the
    // stool: ~25 mode flips, 250-375mm each, all of them retract+wipe+hop stringing events).
    // Closing it into a loop makes the entry FREE on every layer: the closing route rides the
    // CORDOLO - the island contour where it is bare, the offset(-1 width) rail where the
    // boundary already carries a bead (fused flank, the rib-pair pattern) - and is validated
    // by the same no-retrace sampler as everything else. Material buys structural zero travel;
    // on pellet that trade is explicitly wanted.
    // Default OFF (2026-08-27, protezione lightning): l'arco nudo non esiste mai sul grid
    // (l'alternanza occupa un gap si' e uno no) e su lightning provava chiusure indesiderate.
    // Riattivabile per esperimenti con GINGER_SP_CLOSE=1.
    if (island != nullptr && ::getenv("GINGER_SP_CLOSE") != nullptr) {
        const double mouth_min = 6. * stagger;
        for (Polyline &P : open) {
            if (P.size() < 3)
                continue;
            const double mouth = (P.points.back() - P.points.front()).cast<double>().norm();
            if (mouth <= mouth_min)
                continue;
            const BProj pa = boundary_project(P.points.back(),  *island);
            const BProj pb = boundary_project(P.points.front(), *island);
            if (pa.poly != pb.poly || pa.poly == size_t(-1))
                continue;
            auto arc_f = boundary_arc_dir(pa, pb, *island, true);
            auto arc_b = boundary_arc_dir(pa, pb, *island, false);
            if (arc_b.second < arc_f.second)
                std::swap(arc_f, arc_b); // arc_f = shorter first
            bool closed = false;
            for (auto *arc : { &arc_f, &arc_b }) {
                if (arc->first.size() < 2 || arc->second == std::numeric_limits<double>::max())
                    continue;
                const Points &A = arc->first;
                // Per-segment occupancy: a stretch of the contour already carrying a parallel
                // bead cannot be ridden again - those vertices drop to the inner (-1 stagger)
                // rail, the fused-flank position.
                std::vector<char> seg_occ(A.size() > 0 ? A.size() - 1 : 0, 0);
                if (retrace) {
                    const double step    = 0.5 * stagger;
                    const double d_close = 0.8 * stagger;
                    const double cos_par = 0.90630779;
                    for (size_t k = 0; k + 1 < A.size(); ++ k) {
                        const Vec2d  v   = (A[k + 1] - A[k]).cast<double>();
                        const double len = v.norm();
                        if (len <= 0.)
                            continue;
                        const Vec2d dir = v / len;
                        double coinc = 0.;
                        for (double s = 0.5 * step; s < len; s += step) {
                            const Point p((A[k].cast<double>() + dir * s).cast<coord_t>());
                            const auto [d, idx, np] = retrace->distance_from_lines_extra<false>(p);
                            if (std::abs(d) < d_close) {
                                const Vec2d  t  = (retrace_lines[size_t(idx)].b - retrace_lines[size_t(idx)].a).cast<double>();
                                const double tn = t.norm();
                                if (tn > 0. && std::abs(dir.dot(t)) > cos_par * tn)
                                    coinc += step;
                            }
                        }
                        seg_occ[k] = coinc > std::min(guard_free, 0.5 * len) ? 1 : 0;
                    }
                }
                // BARE ARC ONLY (2026-08-26, verdetto di Davide sul layer 235): la rotaia
                // interna e' fusa solo di lato e ha ARIA sotto - e siccome archi e occupazione
                // cambiano da layer a layer non si impila mai: ogni layer e' un cordone a sbalzo.
                // La chiusura e' legale SOLO dove giace sul fill boundary nudo: li' sta dove
                // starebbe il lining - fusa al muro (infill_wall_overlap), colonna verticale del
                // boundary sotto - e stampa come il lining. Se l'arco porta gia' un cordone, il
                // sampler no-retrace sotto lo boccia e la bocca resta aperta (meglio un travel
                // pulito di un cordone in aria).
                if (std::find(seg_occ.begin(), seg_occ.end(), char(1)) != seg_occ.end())
                    continue; // arco non nudo: qualche tratto porta gia' un cordone
                Points route;
                route.reserve(A.size() + 2);
                for (const Point &pt : A)
                    if (route.empty() || (pt - route.back()).cast<double>().norm() > 0.1 * stagger)
                        route.emplace_back(pt);
                if (route.size() < 2)
                    continue;
                // Full closing polyline for the no-retrace check: trail end -> route -> trail start.
                Points test;
                test.reserve(route.size() + 2);
                test.emplace_back(P.points.back());
                test.insert(test.end(), route.begin(), route.end());
                test.emplace_back(P.points.front());
                if (polyline_retraces(test))
                    continue;
                for (const Point &pt : route)
                    if ((pt - P.points.back()).cast<double>().norm() > SCALED_EPSILON)
                        P.points.emplace_back(pt);
                P.points.emplace_back(P.points.front()); // closed: downstream emits an ExtrusionLoop
                closed = true;
                if (splice_debug)
                    std::fprintf(stderr, "[SPCLOSEM] mouth=%.1fmm arc=%.1fmm route_pts=%zu\n",
                                 mouth * SCALING_FACTOR, arc->second * SCALING_FACTOR, route.size());
                rebuild_retrace();
                break;
            }
            if (! closed && splice_debug)
                std::fprintf(stderr, "[SPCLOSEM] mouth=%.1fmm UNCLOSED (no valid rail)\n", mouth * SCALING_FACTOR);
        }
    }

    // Re-close the rings and emit everything.
    for (Polyline &pl : rings) {
        if (pl.points.front() != pl.points.back())
            pl.points.emplace_back(pl.points.front());
        loops.emplace_back(std::move(pl));
    }
    append(loops, std::move(open));
}

// Append the boundary points from the vertex at idx_from to the vertex at idx_to (excluding the start
// point, including the end point), walking the contour forward (increasing indices) or backward.
static inline void single_path_append_arc(Points &dst, const Points &contour, size_t idx_from, size_t idx_to, bool forward)
{
    if (idx_from == idx_to)
        return;
    size_t i = idx_from;
    do {
        if (forward) {
            if (++ i == contour.size())
                i = 0;
        } else {
            if (i == 0)
                i = contour.size();
            -- i;
        }
        dst.emplace_back(contour[i]);
    } while (i != idx_to);
}

// Cura-style single-path infill: Eulerian-trail connector.
// Builds a small multigraph and extracts as few extrusion trails as possible:
//   - vertices:        infill fragment end points projected onto the boundary contours,
//   - mandatory edges: the infill fragments themselves (each extruded exactly once),
//   - optional edges:  boundary "gaps" between consecutive vertices along a contour, each usable at
//                      most once (a gap is extruded along the inner wall, never twice).
// Gap selection: (1) greedy in-order matching along each contour (the natural serpentine, CuraEngine's
// connectLines rule of never joining two ends of the same chain), then (2) a repair pass merging the
// remaining components with unused gaps - an extrusion along the inner wall, never a travel move.
// A single gap between two components always exists when they share a contour (the component id has to
// change somewhere along the contour, and that boundary gap cannot have been selected), so all
// components sharing a boundary always merge; the repair simply prefers merges that do not increase the
// number of odd-degree vertices. (3) Odd-degree reduction: loose ends cancel pairwise against free gaps,
// "walking" along the contour when needed, which turns open serpentines into closed circuits; a closed
// trail is emitted as an ExtrusionLoop downstream, so the G-code generator starts it wherever the
// previous wall ended -> no wall->infill travel. Finally Hierholzer's algorithm extracts maximal trails;
// every trail is one travel-free path (components with more than two odd-degree vertices decompose into
// several trails gracefully).
// Ginger twin: rifila ~1w di percorso attorno ai due capi di ogni dogleg gemello, cosi' la
// passata del gemello non tocca i vertici A/B (gia' coperti dalla passata del chord): via la
// rientranza a V e il nodo a 4 rami in un punto. Gli span sono (idx_ta, idx_tb) in pl.points;
// si rifila dal fondo per tenere validi gli indici.
// Ginger RIENTRANZE (2026-08-30, Davide): un vertice dove il percorso esce e rientra con DUE
// tratti piu' corti del cordone e una svolta netta e' un dentino - il movimento sta tutto dentro
// l'impronta di un bead, quindi non produce geometria: produce accumulo, e su pellet (tau
// 0.15-0.5 s) l'ERS non fa in tempo a seguirlo. Misurati 499 tratti sotto i 3.2 mm attorno ai
// capi della forcina, 1.10 m in totale. Qui il vertice si toglie e i due tratti diventano uno,
// ma SOLO se la scorciatoia non taglia il percorso li' attorno (altrimenti si sposta il problema
// da un accumulo a un incrocio). Il giro in punta della forcina e' lungo esattamente un cordone,
// quindi la soglia stretta lo lascia stare.
// Ginger RIPASSI (2026-08-30, Davide): un tratto CORTO che cade sull'interasse di un cordone
// gia' posato e' materiale doppio nello stesso posto. Misurato al layer 1 dello stool: il percorso
// scende lungo una diagonale (49.5 mm) e piu' avanti ci RISALE sopra con 10 passi da 1 mm, a
// 0.04-0.51 mm dall'asse - 9.7 mm di cordone raddoppiato. Sono i punti fitti del contorno curvo,
// che il percorso ripercorre. Qui il tratto si SPOSTA di lato fino a un interasse pieno, come fa
// gia' la deviazione delle scansioni radenti: la traiettoria resta quella, cambia solo di quanto
// sta discosta. Se lo spostamento uscirebbe dall'isola o finirebbe sopra un altro cordone, si
// lascia com'e' (meglio un ripasso noto che un cordone in aria).
static void offset_retracing_shorts(Polyline &pl, double line_w, const Polygons &island,
                                    AABBTreeLines::LinesDistancer<Line> *island_tree = nullptr)
{
    // Ginger (2026-09-04): il test "il tratto spostato resta dentro l'isola" era una chiamata
    // Clipper (intersection_ln) per OGNI tratto spostato e per ognuna delle 3 passate, contro
    // l'intera isola (su lightning: tutto l'interno del pezzo, migliaia di vertici) - 160 s di
    // CPU sulla plate 2 di figure_production, il 99% dell'emissione. Con l'albero dei lati
    // dell'isola basta verificare che ne' il tratto spostato ne' i due spostamenti dei capi
    // attraversino il bordo: il tratto originale era dentro, e un quadrilatero che non taglia
    // il bordo resta dentro.
    auto crosses_boundary = [island_tree](const Point &a, const Point &b) -> bool {
        auto ccw = [](const Point &o, const Point &p, const Point &q) {
            return (double(p.x()) - o.x()) * (double(q.y()) - o.y()) -
                   (double(p.y()) - o.y()) * (double(q.x()) - o.x());
        };
        const Vec2d  mid  = 0.5 * (a.cast<double>() + b.cast<double>());
        const double half = 0.5 * (b - a).cast<double>().norm();
        for (size_t li : island_tree->all_lines_in_radius(Point(mid.cast<coord_t>()), half + 2. * SCALED_EPSILON)) {
            const Line &l = island_tree->get_line(li);
            const double d1 = ccw(l.a, l.b, a), d2 = ccw(l.a, l.b, b), d3 = ccw(a, b, l.a), d4 = ccw(a, b, l.b);
            if (((d1 > 0.) != (d2 > 0.)) && ((d3 > 0.) != (d4 > 0.)))
                return true;
        }
        return false;
    };
    const size_t n = pl.points.size();
    if (n < 6)
        return;
    const double d_close = 0.9 * line_w;
    const double cos_par = 0.90630779;   // cos 25 gradi
    std::vector<Vec2d> want(n, Vec2d(0., 0.));
    std::vector<int>   cnt(n, 0);
    // Ginger (2026-09-04): griglia dei segmenti. La scansione di tutti i segmenti per ogni tratto
    // corto era O(n^2): sui rami lightning (migliaia di punti per isola) valeva il 99% del tempo
    // di emissione (159 s di CPU sulla plate 2 di figure_production). Un tratto candidato deve
    // passare entro d_close dal punto medio m: basta guardare le celle attorno a m. L'ordine di
    // visita resta crescente in j, cosi' i pareggi si risolvono come prima.
    const double cell = 2.0 * line_w;
    std::unordered_map<int64_t, std::vector<size_t>> grid;
    auto cell_key = [](int64_t cx, int64_t cy) { return (cx << 32) ^ (cy & 0xffffffffLL); };
    for (size_t j = 0; j + 1 < n; ++ j) {
        const Vec2d c = pl.points[j].cast<double>(), d = pl.points[j + 1].cast<double>();
        const int64_t x0 = int64_t(std::floor(std::min(c.x(), d.x()) / cell)), x1 = int64_t(std::floor(std::max(c.x(), d.x()) / cell));
        const int64_t y0 = int64_t(std::floor(std::min(c.y(), d.y()) / cell)), y1 = int64_t(std::floor(std::max(c.y(), d.y()) / cell));
        for (int64_t cx = x0; cx <= x1; ++ cx)
            for (int64_t cy = y0; cy <= y1; ++ cy)
                grid[cell_key(cx, cy)].emplace_back(j);
    }
    std::vector<size_t> cand;
    for (size_t i = 0; i + 1 < n; ++ i) {
        const Vec2d a = pl.points[i].cast<double>(), b = pl.points[i + 1].cast<double>();
        const double L = (b - a).norm();
        if (L <= 0. || L >= 2.0 * line_w)
            continue;                     // solo i tratti corti
        const Vec2d m = 0.5 * (a + b), dir = (b - a) / L;
        double best = d_close; Vec2d away(0., 0.); bool found = false;
        cand.clear();
        {
            const int64_t cx0 = int64_t(std::floor((m.x() - d_close) / cell)), cx1 = int64_t(std::floor((m.x() + d_close) / cell));
            const int64_t cy0 = int64_t(std::floor((m.y() - d_close) / cell)), cy1 = int64_t(std::floor((m.y() + d_close) / cell));
            for (int64_t cx = cx0; cx <= cx1; ++ cx)
                for (int64_t cy = cy0; cy <= cy1; ++ cy) {
                    auto it = grid.find(cell_key(cx, cy));
                    if (it != grid.end())
                        cand.insert(cand.end(), it->second.begin(), it->second.end());
                }
            std::sort(cand.begin(), cand.end());
            cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
        }
        for (size_t j : cand) {
            if (j + 4 >= i && i + 4 >= j)
                continue;                 // vicini nell'indice: e' lo stesso tratto di percorso
            const Vec2d c = pl.points[j].cast<double>(), d = pl.points[j + 1].cast<double>();
            const Vec2d v = d - c; const double Lv = v.norm();
            if (Lv <= 0.)
                continue;
            if (std::abs(dir.dot(v / Lv)) < cos_par)
                continue;                 // non parallelo: e' un incrocio, non un ripasso
            const double t  = std::clamp((m - c).dot(v) / (Lv * Lv), 0., 1.);
            const Vec2d  q  = c + v * t;
            const double dd = (m - q).norm();
            if (dd >= best)
                continue;
            best = dd; away = m - q; found = true;
        }
        if (! found || away.norm() <= SCALED_EPSILON)
            continue;
        const Vec2d push = away.normalized() * (line_w - best);
        // Ginger (2026-09-03, Davide): un capo condiviso con un tratto LUNGO (una corda del
        // reticolo) non si tocca. Spostarlo di un cordone ruotava l'intera corda: sullo sgabolo
        // a ml=1 la diagonale da 237 mm usciva dalla linea del grid di 1.7-2.7 mm in 76 layer
        // su 277 (capo trascinato dal tratto corto d'arco accanto al vertice), e vista dall'alto
        // le corde non erano piu' impilate. Il tratto corto si sposta solo dal capo libero.
        const bool i_pinned  = i > 0 && (pl.points[i] - pl.points[i - 1]).cast<double>().norm() >= 2.0 * line_w;
        const bool i1_pinned = i + 2 < n && (pl.points[i + 2] - pl.points[i + 1]).cast<double>().norm() >= 2.0 * line_w;
        if (! i_pinned)  { want[i] += push;     ++ cnt[i]; }
        if (! i1_pinned) { want[i + 1] += push; ++ cnt[i + 1]; }
    }
    Points moved = pl.points;
    bool any = false;
    for (size_t i = 0; i < n; ++ i)
        if (cnt[i] > 0) {
            const Vec2d p = pl.points[i].cast<double>() + want[i] / double(cnt[i]);
            moved[i] = p.cast<coord_t>();
            any = true;
        }
    if (! any)
        return;
    // ogni tratto spostato deve restare dentro l'isola: il controllo e' PUNTUALE, chi non passa
    // torna dov'era senza annullare gli spostamenti degli altri (con un veto globale restavano
    // proprio i casi peggiori, quelli in cui un solo tratto sforava).
    for (int pass = 0; pass < 3; ++ pass) {
        bool reverted = false;
        for (size_t i = 0; i + 1 < n; ++ i) {
            if (cnt[i] == 0 && cnt[i + 1] == 0)
                continue;
            const double L = (moved[i + 1] - moved[i]).cast<double>().norm();
            if (L <= 0.)
                continue;
            bool bad;
            if (island_tree != nullptr) {
                bad = crosses_boundary(moved[i], moved[i + 1]) ||
                      (cnt[i] > 0     && crosses_boundary(pl.points[i], moved[i])) ||
                      (cnt[i + 1] > 0 && crosses_boundary(pl.points[i + 1], moved[i + 1]));
                // Ginger (2026-09-06, figure plate 3 di Davide, riga 537050): un tratto che giace SUL
                // contorno (la lining lungo il muro) parte da un lato collineare col bordo e il test
                // di incrocio a disuguaglianze strette non vede l'uscita: il tratto finiva a 0.18 mm
                // dall'asse della parete (2.2 m di sparse sopra il muro, 107 attraversamenti).
                // Misurato con [SPORS]: il punto parte a 0.00 dal bordo e arriva a 1.32 mm - FUORI
                // (la distanza non ha segno). Regola semplice: un punto spostato deve restare
                // dentro l'isola.
                auto outside = [&](const Point &to) -> bool { return ! Slic3r::contains(island, to, true); };
                bad = bad || (cnt[i] > 0 && outside(moved[i])) || (cnt[i + 1] > 0 && outside(moved[i + 1]));
                static const bool ors_dbg = ::getenv("GINGER_SP_ORSDBG") != nullptr;
                if (ors_dbg)
                    std::fprintf(stderr, "[SPORS] w=%.2f i=%zu bad=%d from=(%.2f,%.2f) to=(%.2f,%.2f) d_from=%.2f d_to=%.2f | from1=(%.2f,%.2f) to1=(%.2f,%.2f) d_from1=%.2f d_to1=%.2f\n",
                                 line_w * SCALING_FACTOR, i, int(bad),
                                 pl.points[i].x() * SCALING_FACTOR, pl.points[i].y() * SCALING_FACTOR, moved[i].x() * SCALING_FACTOR, moved[i].y() * SCALING_FACTOR,
                                 std::abs(island_tree->distance_from_lines<false>(pl.points[i])) * SCALING_FACTOR, std::abs(island_tree->distance_from_lines<false>(moved[i])) * SCALING_FACTOR,
                                 pl.points[i + 1].x() * SCALING_FACTOR, pl.points[i + 1].y() * SCALING_FACTOR, moved[i + 1].x() * SCALING_FACTOR, moved[i + 1].y() * SCALING_FACTOR,
                                 std::abs(island_tree->distance_from_lines<false>(pl.points[i + 1])) * SCALING_FACTOR, std::abs(island_tree->distance_from_lines<false>(moved[i + 1])) * SCALING_FACTOR);
            } else {
                double tot = 0.;
                for (const Line &l : intersection_ln(Line(moved[i], moved[i + 1]), island))
                    tot += l.length();
                bad = tot + SCALED_EPSILON < 0.99 * L;
            }
            // ...e non deve tagliare il percorso li' attorno: spostare un punto puo' creare un
            // incrocio che prima non c'era (misurati 10 layer su 277 al primo tentativo).
            if (! bad) {
                auto ccw = [](const Point &o, const Point &p, const Point &q) {
                    return (double(p.x()) - o.x()) * (double(q.y()) - o.y()) -
                           (double(p.y()) - o.y()) * (double(q.x()) - o.x());
                };
                const size_t lo = i > 10 ? i - 10 : 0, hi = std::min(n - 1, i + 11);
                for (size_t k = lo; k + 1 < hi && ! bad; ++ k) {
                    if (k + 1 >= i && i + 1 >= k)
                        continue;
                    const double d1 = ccw(moved[k], moved[k + 1], moved[i]);
                    const double d2 = ccw(moved[k], moved[k + 1], moved[i + 1]);
                    const double d3 = ccw(moved[i], moved[i + 1], moved[k]);
                    const double d4 = ccw(moved[i], moved[i + 1], moved[k + 1]);
                    bad = ((d1 > 0.) != (d2 > 0.)) && ((d3 > 0.) != (d4 > 0.));
                }
            }
            if (! bad)
                continue;
            if (cnt[i] > 0)     { moved[i]     = pl.points[i];     cnt[i] = 0;     reverted = true; }
            if (cnt[i + 1] > 0) { moved[i + 1] = pl.points[i + 1]; cnt[i + 1] = 0; reverted = true; }
        }
        if (! reverted)
            break;
    }
    pl.points = std::move(moved);
}

static void trim_notches(Polyline &pl, double line_w)
{
    const double arm_max = 0.95 * line_w;
    auto seg_cross = [](const Point &a, const Point &b, const Point &c, const Point &d) {
        auto cr = [](const Point &o, const Point &p, const Point &q) {
            return (double(p.x()) - o.x()) * (double(q.y()) - o.y()) -
                   (double(p.y()) - o.y()) * (double(q.x()) - o.x());
        };
        const double d1 = cr(c, d, a), d2 = cr(c, d, b), d3 = cr(a, b, c), d4 = cr(a, b, d);
        return ((d1 > 0.) != (d2 > 0.)) && ((d3 > 0.) != (d4 > 0.));
    };
    for (size_t k = 1; k + 1 < pl.points.size(); ) {
        const Vec2d a = pl.points[k - 1].cast<double>();
        const Vec2d b = pl.points[k].cast<double>();
        const Vec2d c = pl.points[k + 1].cast<double>();
        const double l1 = (b - a).norm(), l2 = (c - b).norm();
        if (l1 >= arm_max || l2 >= arm_max || l1 <= 0. || l2 <= 0.) { ++ k; continue; }
        // svolta netta: i due bracci formano un angolo sotto i 120 gradi (dentino, non curva)
        if ((b - a).dot(c - b) / (l1 * l2) > -0.5) { ++ k; continue; }
        bool crosses = false;
        const size_t lo = k > 6 ? k - 6 : 0, hi = std::min(pl.points.size() - 1, k + 7);
        for (size_t m = lo; m + 1 < hi && ! crosses; ++ m)
            if (m + 1 < k - 1 || m > k + 1)
                crosses = seg_cross(pl.points[k - 1], pl.points[k + 1], pl.points[m], pl.points[m + 1]);
        if (crosses) { ++ k; continue; }
        pl.points.erase(pl.points.begin() + k);   // il vertice sparisce: i due tratti diventano uno
    }
}

static void trim_doglegs(Polyline &pl, std::vector<std::pair<size_t, size_t>> &spans, double line_w)
{
    const double trim = 1.0 * line_w;
    for (auto it = spans.rbegin(); it != spans.rend(); ++ it) {
        const size_t ia = it->first, ib = it->second;
        if (ib + 1 >= pl.points.size() || ia == 0)
            continue;
        // lato USCITA: consuma `trim` di lunghezza dopo tb (il vertice B e l'inizio del
        // tratto successivo)
        {
            double left = trim;
            size_t j = ib + 1;
            while (j < pl.points.size() - 1 && left > 0.) {
                const Vec2d v = (pl.points[j + 1] - pl.points[j]).cast<double>();
                const double l = v.norm();
                if (l <= left) {
                    left -= l;
                    pl.points.erase(pl.points.begin() + j);
                } else {
                    pl.points[j] = Point((pl.points[j].cast<double>() + v * (left / l)).cast<coord_t>());
                    left = 0.;
                }
            }
        }
        // lato INGRESSO: consuma `trim` prima di ta (il vertice A e la coda del tratto precedente)
        {
            double left = trim;
            size_t j = ia - 1;
            while (j > 0 && left > 0.) {
                const Vec2d v = (pl.points[j - 1] - pl.points[j]).cast<double>();
                const double l = v.norm();
                if (l <= left) {
                    left -= l;
                    pl.points.erase(pl.points.begin() + j);
                    -- j;
                } else {
                    pl.points[j] = Point((pl.points[j].cast<double>() + v * (left / l)).cast<coord_t>());
                    left = 0.;
                }
            }
        }
    }
    spans.clear();
}

static void connect_infill_single_path(Polylines &&infill_ordered, const BoundaryInfillGraph &graph, const double spacing, Polylines &polylines_out, const bool final_emission, const double line_w, const double anchor_max, const bool wall_lining = false,
                                       // Ginger crossing-weave (2026-08-27): quando l'exact solver chiude con
                                       // comps >= 2, riporta l'etichetta di componente di ogni frammento (indice
                                       // frammento -> radice union-find; -1 = standalone/fuori ring) e il punto
                                       // medio della bocca, cosi' il chiamante puo' INTRECCIARE due frammenti di
                                       // componenti diverse al loro incrocio e ritentare.
                                       std::vector<int> *comp_out = nullptr, Point *mouth_mid_out = nullptr, bool *mouth_valid_out = nullptr,
                                       // Ginger twin (2026-08-28, disegno di Davide): se il solver trova che
                                       // RADDOPPIARE un chord (fianco gemello a 1w) rende l'anello un solo
                                       // componente con 2 soli difetti, riporta l'indice del frammento: il
                                       // chiamante inietta il gemello e ritenta - un solo segmento raddoppiato
                                       // al posto di ponti, gorge e triangoli.
                                       int *twin_frag_out = nullptr,
                                       // Ginger (2026-09-01): copertura di contorno del layer sotto,
                                       // per l'isteresi (vedi FillParams::prev_cover).
                                       const Polylines *prev_cover = nullptr,
                                       // Ginger (2026-09-04): nella passata intermedia (centerline da
                                       // allargare a ml rotaie) la forcina simmetrica va emessa con le
                                       // rotaie a +-(ml/2)w: dopo l'allargamento diventano ml*2 rotaie
                                       // adiacenti centrate sulla linea del reticolo. Senza, il gemello
                                       // restava uno split e il centerline usciva in due pezzi che la
                                       // saldatura ricuciva con raccordi a Z lungo il muro, in un punto
                                       // diverso a ogni layer ("direzioni strane", Davide).
                                       int hairpin_mult = 1)
{
    sp_profile_count(&SPProfile::islands);
    // Cost of one OPEN trail, measured in closed pieces (see count_trails below). For the final
    // emission an open trail's two fixed ends each force a long, arrival-independent travel, so it
    // is worth up to (open_trail_cost - 1) extra closed loops to avoid one. Intermediate multiline
    // rows are re-closed by connect-before-multiply anyway: keep the plain trail count there (1).
    // `line_w` is the reliable extrusion width in scaled units (lightning's `spacing` is not);
    // `anchor_max` (scaled) is the user's material-generosity knob for closure overlap.
    const size_t open_trail_cost = final_emission ? 4 : 1;
    const std::vector<ContourIntersectionPoint> &cps = graph.map_infill_end_point_to_boundary;
    const size_t n_fragments = infill_ordered.size();
    // Ginger (2026-09-01): che corde entrano davvero nel connettore? Una corda corta porta due
    // vertici come una lunga, e due vertici ribaltano la parita' dell'alternanza a valle.
    if (::getenv("GINGER_SP_FRAG") != nullptr) {
        std::vector<double> ll;
        for (const Polyline &q : infill_ordered)
            ll.emplace_back(q.length() * SCALING_FACTOR);
        std::sort(ll.begin(), ll.end());
        std::fprintf(stderr, "[SPFRAG] corde=%zu  le piu' corte:", ll.size());
        for (size_t i = 0; i < ll.size() && i < 6; ++ i)
            std::fprintf(stderr, " %.1f", ll[i]);
        std::fprintf(stderr, "  (la piu' lunga %.1f)\n", ll.empty() ? 0. : ll.back());
    }
    const size_t n_vertices  = 2 * n_fragments;
    assert(cps.size() == n_vertices);
    const size_t out_begin = polylines_out.size();
    // Island region for the physical link checks (bridges and welds are real extruded beads:
    // they must stay inside the part). Built lazily: most calls never bridge nor weld.
    Polygons island_polys;
    auto island_region = [&island_polys, &graph]() -> const Polygons & {
        if (island_polys.empty() && ! graph.boundary.empty()) {
            island_polys.reserve(graph.boundary.size());
            for (const Points &c : graph.boundary)
                island_polys.emplace_back(c);
        }
        return island_polys;
    };
    // Ginger (2026-08-29, code review): la stessa isola DILATATA di mezzo cordone, per i test di
    // contenimento di tratti che corrono SUL contorno (le rotaie fuse): li' island_region() e'
    // collineare col segmento e Clipper torna lunghezza zero. La dilatazione stringe i fori della
    // stessa misura, quindi non apre la strada ai ponti sopra i vuoti.
    // Ginger (2026-08-30, Davide): la regione EROSA di un cordone pieno. Il cordone di infill che
    // fodera il muro corre sul contorno, quindi restare dentro questa regione significa tenere
    // l'asse della rotaia a un interasse pieno dal suo: i due fianchi si toccano e si fondono
    // invece di sovrapporsi. Misurato prima: l'asse del giro stava a 0.54mm da quello del cordone
    // di infill, cioe' 2.66mm di impronta sovrapposta su 270 forcine su 270. Stessa tecnica della
    // fusione dei rami lightning in WallFusion.cpp (dilata il cordone e sottrailo dalla regione),
    // invece di inseguire le intersezioni segmento per segmento.
    Polygons island_inset;
    bool     island_inset_built = false;
    Polygons island_grown;
    bool     island_grown_built = false;
    auto island_region_inset = [&island_inset, &island_inset_built, &island_region, line_w]() -> const Polygons & {
        if (! island_inset_built) {
            island_inset_built = true;
            if (! island_region().empty())
                island_inset = offset(island_region(), - float(line_w));
        }
        return island_inset;
    };
    auto island_region_grown = [&island_grown, &island_grown_built, &island_region, line_w]() -> const Polygons & {
        if (! island_grown_built) {
            island_grown_built = true;
            if (! island_region().empty())
                island_grown = offset(island_region(), float(0.5 * line_w));
        }
        return island_grown;
    };
    // Ginger (2026-09-04): albero dei lati dell'isola, costruito una volta per isola, per i test
    // di attraversamento del bordo senza Clipper (offset_retracing_shorts).
    std::optional<AABBTreeLines::LinesDistancer<Line>> island_tree_cache;
    auto island_tree = [&island_tree_cache, &island_region]() -> AABBTreeLines::LinesDistancer<Line> * {
        if (! island_tree_cache) {
            Lines ls;
            for (const Polygon &pg : island_region())
                append(ls, pg.lines());
            island_tree_cache.emplace(std::move(ls));
        }
        return &*island_tree_cache;
    };

    // Fragments that cannot take part in the graph: degenerate, closed (e.g. a ring lying fully inside
    // the surface) or with an end point that could not be projected onto the boundary.
    std::vector<bool> standalone(n_fragments, false);
    for (size_t i = 0; i < n_fragments; ++ i) {
        const Polyline &pl = infill_ordered[i];
        standalone[i] = pl.size() < 2 || pl.points.front() == pl.points.back() ||
                        cps[2 * i].contour_idx == boundary_idx_unconnected ||
                        cps[2 * i + 1].contour_idx == boundary_idx_unconnected;
    }

    struct SinglePathEdge {
        size_t v1, v2;      // vertex = index into cps; for fragment edges v1 = 2i (front), v2 = 2i + 1 (back)
        bool   is_gap;
        bool   is_virtual;  // odd-degree pairing edge: never extruded, splits the trail (one travel move)
        size_t contour_idx; // gaps only
        size_t gap_pos;     // gaps only: gap index along the contour
        bool   active;      // a released gap stays in the adjacency lists but is skipped everywhere
        bool   used;
    };
    std::vector<SinglePathEdge>      edges;
    std::vector<std::vector<size_t>> adjacency(n_vertices);
    // Union-find over vertices, tracking connected components while gaps are only being added
    // (passes 1 and 2). Pass 3 releases gaps, where connectivity is re-checked with a BFS instead.
    std::vector<size_t> uf_parent(n_vertices);
    std::iota(uf_parent.begin(), uf_parent.end(), 0);
    auto uf_find = [&uf_parent](size_t x) -> size_t {
        while (uf_parent[x] != x) {
            uf_parent[x] = uf_parent[uf_parent[x]];
            x = uf_parent[x];
        }
        return x;
    };
    auto add_edge = [&edges, &adjacency, &uf_parent, &uf_find](size_t v1, size_t v2, bool is_gap, size_t contour_idx, size_t gap_pos) {
        adjacency[v1].emplace_back(edges.size());
        adjacency[v2].emplace_back(edges.size());
        edges.push_back({ v1, v2, is_gap, false, contour_idx, gap_pos, true, false });
        uf_parent[uf_find(v1)] = uf_find(v2);
    };

    bool has_fragments = false;
    for (size_t i = 0; i < n_fragments; ++ i)
        if (! standalone[i]) {
            add_edge(2 * i, 2 * i + 1, false, 0, 0);
            has_fragments = true;
        }

    if (has_fragments) {
        // Vertices of each contour, sorted along the contour.
        std::vector<std::vector<size_t>> contour_vertices(graph.boundary.size());
        for (size_t v = 0; v < n_vertices; ++ v)
            if (! standalone[v / 2] && cps[v].contour_idx != boundary_idx_unconnected)
                contour_vertices[cps[v].contour_idx].emplace_back(v);
        for (std::vector<size_t> &cv : contour_vertices)
            std::sort(cv.begin(), cv.end(), [&cps](size_t l, size_t r) { return cps[l].param < cps[r].param; });

        // A gap arc that runs nearly PARALLEL to an infill fragment at less than one extrusion width
        // apart would re-extrude that fragment: a row nearly tangent to the wall plus the boundary
        // stretch right under it would be printed twice (an out-and-back spur in the path). Block such
        // gaps for good - the solver treats them as nonexistent and routes around them.
        std::vector<std::vector<char>> gap_blocked(graph.boundary.size());
        {
            SPTimer sp_timer_(SPProfile::phGapBlocked);
            std::vector<Line> fragment_lines;
            for (size_t i = 0; i < n_fragments; ++ i)
                if (! standalone[i])
                    for (size_t j = 1; j < infill_ordered[i].size(); ++ j)
                        fragment_lines.emplace_back(infill_ordered[i].points[j - 1], infill_ordered[i].points[j]);
            AABBTreeLines::LinesDistancer<Line> distancer(fragment_lines);
            const double dist_colliding      = 0.8 * scale_(spacing);
            const double max_coincident      = 1.5 * scale_(spacing);
            const double cos_parallel        = cos(25. * M_PI / 180.);
            for (size_t c = 0; c < contour_vertices.size(); ++ c) {
                const std::vector<size_t> &cv = contour_vertices[c];
                gap_blocked[c].assign(cv.size(), 0);
                const Points &contour = graph.boundary[c];
                for (size_t k = 0; k < cv.size(); ++ k) {
                    size_t idx_from = cps[cv[k]].point_idx;
                    size_t idx_to   = cps[cv[(k + 1) % cv.size()]].point_idx;
                    double coincident = 0.;
                    for (size_t i = idx_from; i != idx_to && coincident <= max_coincident; ) {
                        const Point &prev = contour[i];
                        if (++ i == contour.size())
                            i = 0;
                        Vec2d  seg = (contour[i] - prev).cast<double>();
                        double len = seg.norm();
                        if (len <= 0.)
                            continue;
                        Point mid((prev + contour[i]) / 2);
                        auto [dist, line_idx, np] = distancer.distance_from_lines_extra<false>(mid);
                        if (dist < dist_colliding) {
                            Vec2d frag = (fragment_lines[line_idx].b - fragment_lines[line_idx].a).cast<double>();
                            double frag_len = frag.norm();
                            if (frag_len > 0. && std::abs(seg.dot(frag)) > cos_parallel * len * frag_len)
                                coincident += len;
                        }
                    }
                    if (coincident > max_coincident)
                        gap_blocked[c][k] = 1;
                }
            }
        }

        // Gap k of a contour joins its k-th and (k+1 modulo m)-th vertex along the contour.
        std::vector<std::vector<char>>   gap_taken(graph.boundary.size());
        std::vector<std::vector<size_t>> gap_edge(graph.boundary.size()); // (contour, gap) -> edge index
        std::vector<unsigned>            gap_degree(n_vertices, 0);
        for (size_t c = 0; c < contour_vertices.size(); ++ c) {
            gap_taken[c].assign(contour_vertices[c].size(), 0);
            gap_edge[c].assign(contour_vertices[c].size(), std::numeric_limits<size_t>::max());
        }
        auto take_gap = [&contour_vertices, &gap_taken, &gap_edge, &gap_degree, &edges, &add_edge, &gap_blocked](size_t c, size_t k, bool force_blocked = false) {
            if (gap_blocked[c][k] && ! force_blocked)
                // Re-extrusion of a coincident fragment - this gap may never be selected. Callers
                // (the initial phase and the sector flips) just leave a defect here; the repair
                // machinery and the Euler augmentation handle it like any other deleted gap.
                // force_blocked is the trail-closure LAST RESORT only (pass 3a (c) below).
                return;
            const std::vector<size_t> &cv = contour_vertices[c];
            size_t v1 = cv[k];
            size_t v2 = cv[(k + 1) % cv.size()];
            if (gap_edge[c][k] != std::numeric_limits<size_t>::max() && ! edges[gap_edge[c][k]].active)
                // Re-activate a previously released gap edge.
                edges[gap_edge[c][k]].active = true;
            else {
                gap_edge[c][k] = edges.size();
                add_edge(v1, v2, true, c, k);
            }
            gap_taken[c][k] = 1;
            ++ gap_degree[v1];
            ++ gap_degree[v2];
        };
        auto release_gap = [&contour_vertices, &gap_taken, &gap_edge, &gap_degree, &edges](size_t c, size_t k) {
            const std::vector<size_t> &cv = contour_vertices[c];
            assert(gap_taken[c][k] && gap_edge[c][k] != std::numeric_limits<size_t>::max());
            edges[gap_edge[c][k]].active = false;
            gap_taken[c][k] = 0;
            -- gap_degree[cv[k]];
            -- gap_degree[cv[(k + 1) % cv.size()]];
        };
        auto gap_length = [&graph, &cps](size_t c, size_t v_from, size_t v_to) -> double {
            double d = cps[v_to].param - cps[v_from].param;
            if (d < 0.)
                d += graph.boundary_params[c].back();
            return d;
        };

        // Pass 1+2: alternating-phase selection with greedy sector flips.
        // With every gap available each boundary contour is a ring and the fragments are chords, so
        // every vertex has degree 3. A selection where every vertex keeps exactly ONE of its two gaps
        // (all degrees even) is an alternating "phase" of kept gaps along the ring; a phase boundary
        // ("defect") makes its vertex odd. The number of trails is max(1, odd/2): a pure connected
        // phase is one closed loop, two defects give one open path, and so on. Strategy: start from
        // the per-contour phase that minimizes the component count, then greedily flip sectors
        // (toggling every gap state inside a range) - a flip merges components across its boundary
        // and flips that start or end at existing defects move or cancel them. Whatever odd vertices
        // survive are paired by the Euler augmentation below (one travel each).
        {
            auto component_labels = [&adjacency, &edges, &standalone, n_vertices](std::vector<int> &comp) -> size_t {
                comp.assign(n_vertices, -1);
                std::vector<size_t> stack;
                int                 count = 0;
                for (size_t v = 0; v < n_vertices; ++ v) {
                    if (standalone[v / 2] || comp[v] >= 0)
                        continue;
                    comp[v] = count;
                    stack.assign(1, v);
                    while (! stack.empty()) {
                        size_t u = stack.back();
                        stack.pop_back();
                        for (size_t e : adjacency[u])
                            if (edges[e].active) {
                                size_t w = edges[e].v1 == u ? edges[e].v2 : edges[e].v1;
                                if (comp[w] < 0) {
                                    comp[w] = count;
                                    stack.emplace_back(w);
                                }
                            }
                    }
                    ++ count;
                }
                return size_t(count);
            };
            auto count_odd = [&contour_vertices, &gap_degree]() -> size_t {
                size_t odd = 0;
                for (const std::vector<size_t> &cv : contour_vertices)
                    for (size_t v : cv)
                        if ((gap_degree[v] % 2) == 0)
                            ++ odd;
                return odd;
            };
            // Cost of a selection, in TRAVEL terms at G-code export. A component with all degrees
            // even comes out as ONE CLOSED loop: the exporter enters it wherever the toolhead
            // happens to arrive (free seam), so it costs one short hop. A component with 2k odd
            // vertices comes out as k OPEN trails whose two fixed ends the toolhead must reach and
            // leave EXACTLY there, wherever the construction dropped them - on the real part those
            // forced approaches were 60-290mm each, repeated identically on every layer. An open
            // trail is therefore priced as `open_trail_cost` closed pieces: the selection prefers
            // splitting into a couple of closed loops over one open trail (e.g. a RING region can
            // only close as two stacked serpentine cycles), but does not shatter the surface into
            // arbitrarily many pieces. Note that splitting a component CAN reduce the cost when it
            // splits the odd vertices as well (releasing the one bridge gap between the two ends of
            // an open ring trail turns it into two closed loops).
            auto count_trails = [&contour_vertices, &gap_degree, &component_labels, open_trail_cost]() -> size_t {
                sp_profile_count(&SPProfile::trails_calls);
                std::vector<int> comp;
                size_t n_comp = component_labels(comp);
                if (n_comp == 0)
                    return 0;
                std::vector<size_t> odd(n_comp, 0);
                for (const std::vector<size_t> &cv : contour_vertices)
                    for (size_t v : cv)
                        if ((gap_degree[v] % 2) == 0)
                            ++ odd[size_t(comp[v])];
                size_t cost = 0;
                for (size_t o : odd)
                    cost += o == 0 ? size_t(1) : open_trail_cost * (o / 2);
                return cost;
            };
            auto toggle_gap = [&contour_vertices, &gap_taken, &take_gap, &release_gap](size_t c, size_t k) {
                gap_taken[c][k] ? release_gap(c, k) : take_gap(c, k);
            };
            auto toggle_range = [&contour_vertices, &toggle_gap](size_t c, size_t first, size_t len) {
                const size_t m = contour_vertices[c].size();
                for (size_t l = 0; l < len; ++ l)
                    toggle_gap(c, (first + l) % m);
            };

            // Exact min-pieces solve for a SINGLE-contour island: with 0 defects the selection must
            // alternate (2 candidates); fixing a defect PAIR determines the whole selection up to the
            // same phase bit (the alternation propagates across every non-defect vertex and holds at
            // a defect). The full space is 2 + 2*C(m,2) candidates, small enough to enumerate, and
            // the greedy passes below cannot reach many of its optima: from k closed loops down to
            // one open trail the count_trails cost rises before it falls, which a strictly improving
            // search never crosses (measured on the fumidai H layers: 9 pieces greedy vs 1 exact).
            // Under wall lining (lightning) the cost model carries the max-wall-coverage tie-break
            // as its FINAL criterion, mirroring the greedy swap below. The solver used to be skipped
            // there, leaving the greedy - whose landing spot depends on the contour's point-0
            // ROTATION on degenerate inputs (a junction fragment lying ON the contour): identical
            // three-fragment layers of the real part flipped between the 1-trail mega loop (full
            // wall hug) and 2 closed blobs reached by 130-360mm travels, three layers out of sixty.
            bool exact_solved = false;
            const bool lining_tiebreak = wall_lining && final_emission;
            // Ginger (2026-08-31, gamba dello stool a grid 5% ml=2): senza arbitro il pareggio fra
            // due selezioni equivalenti lo vince quella che l'enumerazione incontra prima, e l'ordine
            // dipende dalla ROTAZIONE del punto 0 del contorno, che cambia da un layer all'altro.
            // Risultato misurato: la gamba prende la seconda fodera un layer si' e uno no (98 layer
            // su 276), e la coppia in piu' resta a sbalzo perche' sotto non c'e' niente. Il muro
            // percorso (cov) e' l'arbitro: nel passaggio intermedio vince chi ne cammina di MENO,
            // perche' li' ogni millimetro di centerline diventa DUE cordoni. GINGER_SP_TIE=max
            // rovescia la preferenza, qualunque altro valore ('off') spegne l'arbitro.
            // Sotto wall lining (lightning) resta l'arbitro esistente, intatto.
            static const int sp_tie_mode = [] {
                const char *e = ::getenv("GINGER_SP_TIE");
                if (e == nullptr)
                    return -1;                      // predefinito: meno muro percorso
                if (e[0] == 'm' && e[1] == 'a')     // "max"
                    return 1;
                if (e[0] == 'm' && e[1] == 'i')     // "min"
                    return -1;
                return 0;                           // "off"
            }();
            // L'arbitro vale SOLO nel passaggio intermedio del connect-before-multiply (ml>1):
            // e' li' che nasce il centerline che verra' raddoppiato, ed e' li' che il passaggio in
            // piu' dentro un'appendice costa due cordoni invece di uno. Sull'emissione finale
            // (ml=1 e lightning) resta tutto com'era: misurato, accenderlo anche li' riporta i
            // travel di G1_probe da 15/1.58m a 17/2.37m.
            const int sp_tie = final_emission ? 0 : sp_tie_mode;
            const bool cov_tiebreak = lining_tiebreak || sp_tie != 0;
            if (contour_vertices.size() == 1 && contour_vertices[0].size() >= 4 &&
                contour_vertices[0].size() <= 160 && (contour_vertices[0].size() % 2) == 0) {
                SPTimer sp_timer_(SPProfile::phExactSolve);
                const std::vector<size_t> &cv = contour_vertices[0];
                const size_t m = cv.size();
                // Fragment (chord) connectivity is selection-independent: precompute per-vertex pairs.
                std::vector<std::pair<size_t, size_t>> chord_pairs; // ring positions
                std::vector<size_t> pos_of(n_vertices, std::numeric_limits<size_t>::max());
                {
                    for (size_t p = 0; p < m; ++ p)
                        pos_of[cv[p]] = p;
                    for (size_t i = 0; i < n_fragments; ++ i)
                        if (! standalone[i])
                            chord_pairs.emplace_back(pos_of[2 * i], pos_of[2 * i + 1]);
                }
                std::vector<size_t> uf(m);
                auto solve_components = [&](const std::vector<char> &sel) -> size_t {
                    std::iota(uf.begin(), uf.end(), 0);
                    auto find = [&](size_t x) {
                        while (uf[x] != x) { uf[x] = uf[uf[x]]; x = uf[x]; }
                        return x;
                    };
                    for (const auto &cp : chord_pairs)
                        uf[find(cp.first)] = find(cp.second);
                    for (size_t k = 0; k < m; ++ k)
                        if (sel[k])
                            uf[find(k)] = find((k + 1) % m);
                    size_t comps = 0;
                    for (size_t v = 0; v < m; ++ v)
                        if (find(v) == v)
                            ++ comps;
                    return comps;
                };
                // Build the selection determined by a defect set (ring positions) and the phase bit.
                // sel[k] is the state of the gap between vertex k and k+1; crossing a NON-defect
                // vertex flips it, a defect keeps it. Consistent iff the wrap parity matches.
                auto build_sel = [&](size_t da, size_t db, bool phase, std::vector<char> &sel) -> bool {
                    bool cur = phase;
                    for (size_t k = 0; k < m; ++ k) {
                        sel[k] = cur;
                        const size_t v = (k + 1) % m;
                        if (v != da && v != db)
                            cur = ! cur;
                    }
                    const bool v0_defect = (da == 0 || db == 0);
                    return v0_defect ? (sel[0] == sel[m - 1]) : (sel[0] != sel[m - 1]);
                };
                auto vpt = [&](size_t pos) -> const Point & {
                    const size_t v = cv[pos];
                    return graph.boundary[cps[v].contour_idx][cps[v].point_idx];
                };
                // Ginger (2026-09-01, Davide): ISTERESI. Per ogni arco, quanta della sua lunghezza
                // ricalca la copertura del layer sotto (entro un cordone). A pari costo vince la
                // selezione che ne ricalca di piu': cosi' il cordolo resta sullo stesso muro invece
                // di saltare, e il layer sopra trova sempre materiale sotto.
                std::vector<double> gap_prev(prev_cover != nullptr ? m : 0, 0.);
                if (prev_cover != nullptr && ! prev_cover->empty()) {
                    Lines pl;
                    for (const Polyline &q : *prev_cover)
                        append(pl, q.lines());
                    if (! pl.empty()) {
                        AABBTreeLines::LinesDistancer<Line> dist(std::move(pl));
                        for (size_t k = 0; k < m; ++ k) {
                            Points arc;
                            single_path_append_arc(arc, graph.boundary[0], cps[cv[k]].point_idx,
                                                   cps[cv[(k + 1) % m]].point_idx, /* forward */ true);
                            if (arc.size() < 2)
                                continue;
                            double tot = 0., on = 0.;
                            for (size_t i = 1; i < arc.size(); ++ i) {
                                const double seg = (arc[i] - arc[i - 1]).cast<double>().norm();
                                const Point  mid = (arc[i - 1] + arc[i]) / 2;
                                tot += seg;
                                if (std::get<0>(dist.distance_from_lines_extra<false>(mid)) < line_w)
                                    on += seg;
                            }
                            gap_prev[k] = on;
                        }
                    }
                }
                // Ginger (2026-09-04, Davide "direzioni strane"): i TAPPI del layer sotto. Con ml pari
                // l'anello viene aperto alla bocca e le due estremita' diventano due inversioni a U
                // corte; se la bocca cambia posto a ogni layer i tappi serpeggiano lungo il muro e a
                // volte si tagliano a X. Qui si cercano le inversioni corte del layer sotto (tratti
                // sotto 2w che invertono di oltre 135 gradi) per preferire, a parita' di ricalco, la
                // bocca che ci sta piu' vicina.
                std::vector<Vec2d> prev_caps;
                if (prev_cover != nullptr)
                    for (const Polyline &q : *prev_cover)
                        for (size_t i = 1; i + 1 < q.size(); ++ i) {
                            const Vec2d va = (q.points[i] - q.points[i - 1]).cast<double>();
                            const Vec2d vb = (q.points[i + 1] - q.points[i]).cast<double>();
                            const double la = va.norm(), lb = vb.norm();
                            if (la <= 0. || lb <= 0. || la > 2. * line_w || lb > 2. * line_w)
                                continue;
                            if (va.dot(vb) / (la * lb) < -0.7)
                                prev_caps.emplace_back(q.points[i].cast<double>());
                        }
                auto cap_dist = [&prev_caps](const Point &p) -> double {
                    double best = 0.;
                    if (prev_caps.empty()) return 0.;
                    best = std::numeric_limits<double>::max();
                    const Vec2d pp = p.cast<double>();
                    for (const Vec2d &c : prev_caps) best = std::min(best, (c - pp).norm());
                    return best;
                };
                // Cost: pieces first, then blocked gaps taken (each is a stretch of doubled bead),
                // then open ends, then the mouth span (shorter = cheaper arrival if unclosed); on
                // the final lightning emission, ties break toward the selection covering MORE wall
                // (the lining "second wall" - material is explicitly not a concern on pellet).
                struct ExactBest { size_t comps, blocked, defects; double prev, mouth, coverage, air; std::vector<char> sel; };
                ExactBest best { std::numeric_limits<size_t>::max(), 0, 0, -1., 0., -1., 0., {} };
                size_t best_da = std::numeric_limits<size_t>::max(), best_db = std::numeric_limits<size_t>::max();
                std::vector<char> sel(m);
                auto consider = [&](size_t da, size_t db, bool phase) {
                    if (! build_sel(da, db, phase, sel))
                        return;
                    const size_t comps = solve_components(sel);
                    size_t blocked_used = 0;
                    for (size_t k = 0; k < m; ++ k)
                        if (sel[k] && gap_blocked[0][k])
                            ++ blocked_used;
                    const size_t ndef  = (da == db) ? 0 : 2;
                    const double mouth = ndef ? (vpt(da) - vpt(db)).cast<double>().norm() : 0.;
                    double       cov   = 0.;
                    if (cov_tiebreak)
                        for (size_t k = 0; k < m; ++ k)
                            if (sel[k])
                                cov += gap_length(0, cv[k], cv[(k + 1) % m]);
                    double prev_score = 0., sel_len = 0.;
                    if (! gap_prev.empty())
                        for (size_t k = 0; k < m; ++ k)
                            if (sel[k]) {
                                prev_score += gap_prev[k];
                                sel_len    += gap_length(0, cv[k], cv[(k + 1) % m]);
                            }
                    // Ginger (2026-09-05): ARIA della selezione = muro percorso che NON ricalca il layer
                    // sotto. E' la metrica di Davide (overlap.py) portata dentro la scelta: il ricalco
                    // da solo premia chi cammina di piu' (un soprainsieme ricalca tutto e aggiunge
                    // archi nuovi sul vuoto: layer 13->14, +1.2 m in aria con ricalco massimo).
                    const double air_len = gap_prev.empty() ? 0. : sel_len - prev_score;
                    const bool tie_better = lining_tiebreak ? cov > best.coverage :
                                            sp_tie > 0 ? cov > best.coverage :
                                            sp_tie < 0 ? cov < best.coverage : false;
                    // Ginger (2026-09-05, Davide): ORDINE dei criteri selezionabile per le prove
                    // (GINGER_SP_RANK). Misurato sullo sgabello 20% ml=2 senza pareti: la fase del
                    // cordolo (900 mm di muro contro 1630) si ribaltava 33 volte su 277 layer, 1-2.3 m
                    // in aria a volta, perche' l'isteresi arbitra solo fra selezioni a PARI costo e
                    // basta un arco bloccato in piu' (o un pezzo in meno) per buttare via la
                    // continuita' col layer sotto. Modi: 0 = pezzi, bloccati, difetti, isteresi,
                    // bocca (storico); 1 = pezzi, difetti, isteresi, bloccati, bocca; 2 = isteresi,
                    // pezzi, bloccati, difetti, bocca; 3 = pezzi, isteresi, bloccati, difetti, bocca.
                    static const int rank_mode = [] { const char *e = ::getenv("GINGER_SP_RANK"); return e ? ::atoi(e) : 0; }();
                    const bool has_prev_rank = ! gap_prev.empty();
                    auto key_of = [&](size_t c_comps, size_t c_blocked, size_t c_ndef, double c_prev, double c_mouth, double c_air) {
                        // valori piccoli = meglio; l'isteresi entra negata. Modi 4-6: l'aria (muro nuovo
                        // senza niente sotto) entra come criterio: 4 = pezzi, aria, bloccati, difetti,
                        // isteresi, bocca; 5 = aria, pezzi, bloccati, difetti, isteresi, bocca;
                        // 6 = pezzi, bloccati, aria, difetti, isteresi, bocca.
                        std::array<double, 6> k;
                        const double ip = has_prev_rank ? -c_prev : 0.;
                        const double ar = has_prev_rank ? std::round(c_air / scale_(1.)) : 0.; // al mm: niente pareggi rotti dal rumore
                        switch (rank_mode) {
                        case 1:  k = { double(c_comps), double(c_ndef), ip, double(c_blocked), c_mouth, 0. }; break;
                        case 2:  k = { ip, double(c_comps), double(c_blocked), double(c_ndef), c_mouth, 0. }; break;
                        case 3:  k = { double(c_comps), ip, double(c_blocked), double(c_ndef), c_mouth, 0. }; break;
                        case 4:  k = { double(c_comps), ar, double(c_blocked), double(c_ndef), ip, c_mouth }; break;
                        case 5:  k = { ar, double(c_comps), double(c_blocked), double(c_ndef), ip, c_mouth }; break;
                        case 6:  k = { double(c_comps), double(c_blocked), ar, double(c_ndef), ip, c_mouth }; break;
                        default: k = { double(c_comps), double(c_blocked), double(c_ndef), ip, c_mouth, 0. }; break;
                        }
                        return k;
                    };
                    bool better;
                    if (best.sel.empty())
                        better = true;
                    else {
                        const auto kc = key_of(comps, blocked_used, ndef, prev_score, mouth, air_len);
                        const auto kb = key_of(best.comps, best.blocked, best.defects, best.prev, best.mouth, best.air);
                        better = kc < kb || (kc == kb && tie_better);
                    }
                    if (better) {
                        best = { comps, blocked_used, ndef, prev_score, mouth, cov, air_len, sel };
                        best_da = da; best_db = db;
                    }
                };
                // 0-defect candidates: the sentinel matches no vertex, so the alternation runs the
                // whole ring (the two pure phases).
                const size_t no_defect = std::numeric_limits<size_t>::max();
                for (int phase = 0; phase < 2; ++ phase)
                    consider(no_defect, no_defect, phase != 0);
                for (size_t da = 0; da < m; ++ da)
                    for (size_t db = da + 1; db < m; ++ db)
                        for (int phase = 0; phase < 2; ++ phase)
                            consider(da, db, phase != 0);
                // Ginger (2026-08-31): chi ha perso, e di quanto? Rienumera i candidati con lo
                // stesso (pezzi, blocked, difetti) del vincitore e stampa i tre con la bocca piu'
                // corta col loro muro percorso: serve a capire se la scelta che alterna fra layer
                // e' un pareggio vero (stessa bocca) o una gara vinta per pochi mm di bocca.
                if (::getenv("GINGER_SP_TIEDBG") != nullptr && ! best.sel.empty()) {
                    std::vector<std::pair<double, double>> rank; // (mouth, cov)
                    std::vector<char> selq(m);
                    auto collect = [&](size_t da, size_t db, bool phase) {
                        if (! build_sel(da, db, phase, selq))
                            return;
                        if (solve_components(selq) != best.comps)
                            return;
                        size_t bl = 0;
                        for (size_t k = 0; k < m; ++ k)
                            if (selq[k] && gap_blocked[0][k])
                                ++ bl;
                        const size_t nd = (da == db) ? 0 : 2;
                        if (bl != best.blocked || nd != best.defects)
                            return;
                        double c = 0.;
                        for (size_t k = 0; k < m; ++ k)
                            if (selq[k])
                                c += gap_length(0, cv[k], cv[(k + 1) % m]);
                        rank.emplace_back(nd ? (vpt(da) - vpt(db)).cast<double>().norm() : 0., c);
                    };
                    for (int phase = 0; phase < 2; ++ phase)
                        collect(no_defect, no_defect, phase != 0);
                    for (size_t da = 0; da < m; ++ da)
                        for (size_t db = da + 1; db < m; ++ db)
                            for (int phase = 0; phase < 2; ++ phase)
                                collect(da, db, phase != 0);
                    std::sort(rank.begin(), rank.end());
                    std::fprintf(stderr, "[SPTIE] m=%zu pezzi=%zu candidati=%zu", m, best.comps, rank.size());
                    for (size_t i = 0; i < rank.size() && i < 3; ++ i)
                        std::fprintf(stderr, "  #%zu bocca=%.2fmm muro=%.1fmm", i + 1,
                                     rank[i].first * SCALING_FACTOR, rank[i].second * SCALING_FACTOR);
                    std::fprintf(stderr, "\n");
                }
                // Ginger TWIN (2026-08-28, IL disegno di Davide): prova a RADDOPPIARE un chord.
                // Il gemello a 1 width aggiunge +1 grado ai due capi del chord: con 2 flip li'
                // e 2 flip liberi altrove, l'anello puo' chiudersi in UN componente con 2 soli
                // difetti (la bocca stabile che l'alternanza assorbe). Costo: un solo segmento
                // raddoppiato (fianco fuso legale), niente ponti ne' triangoli. Verificato sul
                // ring dello stool: l'unico twin vincente e' esattamente il chord indicato da
                // Davide (42mm), bocca alla gola. MAI sotto wall lining (lightning intatto).
                if (best.comps > 1 && m <= 48 && ! lining_tiebreak && twin_frag_out != nullptr) {
                    SPTimer sp_timer_t_(SPProfile::phExactSolve);
                    std::vector<char> selt(m);
                    int    tw_frag  = -1;
                    double tw_mouth = std::numeric_limits<double>::max();
                    double tw_len   = std::numeric_limits<double>::max();
                    for (size_t fi = 0; fi < n_fragments; ++ fi) {
                        if (standalone[fi])
                            continue;
                        const size_t pf1 = pos_of[2 * fi], pf2 = pos_of[2 * fi + 1];
                        if (pf1 == std::numeric_limits<size_t>::max() || pf2 == std::numeric_limits<size_t>::max())
                            continue;
                        const double flen = (vpt(pf1) - vpt(pf2)).cast<double>().norm();
                        for (size_t da = 0; da < m; ++ da) {
                            if (da == pf1 || da == pf2) continue;
                            for (size_t db = da + 1; db < m; ++ db) {
                                if (db == pf1 || db == pf2) continue;
                                for (int phase = 0; phase < 2; ++ phase) {
                                    size_t fl[4] = { pf1, pf2, da, db };
                                    std::sort(fl, fl + 4);
                                    bool cur = phase != 0;
                                    for (size_t k = 0; k < m; ++ k) {
                                        selt[k] = cur;
                                        const size_t v = (k + 1) % m;
                                        if (v != fl[0] && v != fl[1] && v != fl[2] && v != fl[3])
                                            cur = ! cur;
                                    }
                                    const bool v0_defect = fl[0] == 0;
                                    if (v0_defect ? (selt[0] != selt[m - 1]) : (selt[0] == selt[m - 1]))
                                        continue;
                                    // comps con il lato gemello (stessi capi del chord)
                                    std::iota(uf.begin(), uf.end(), 0);
                                    auto find2 = [&](size_t x) { while (uf[x] != x) { uf[x] = uf[uf[x]]; x = uf[x]; } return x; };
                                    auto uni2  = [&](size_t x, size_t y) { x = find2(x); y = find2(y); if (x != y) uf[x] = y; };
                                    for (size_t k = 0; k < m; ++ k)
                                        if (selt[k]) uni2(k, (k + 1) % m);
                                    for (const auto &cp : chord_pairs)
                                        uni2(cp.first, cp.second);
                                    size_t comps_t = 0;
                                    for (size_t v = 0; v < m; ++ v)
                                        if (find2(v) == v) ++ comps_t;
                                    if (comps_t != 1)
                                        continue;
                                    size_t blocked_t = 0;
                                    for (size_t k = 0; k < m; ++ k)
                                        if (selt[k] && gap_blocked[0][k]) ++ blocked_t;
                                    if (blocked_t > 0)
                                        continue;
                                    const double mo = (vpt(da) - vpt(db)).cast<double>().norm();
                                    if (mo < tw_mouth || (mo == tw_mouth && flen < tw_len)) {
                                        tw_mouth = mo; tw_len = flen; tw_frag = int(fi);
                                    }
                                }
                            }
                        }
                    }
                    if (tw_frag >= 0) {
                        *twin_frag_out = tw_frag;
                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                            std::fprintf(stderr, "[SPTWIN] raddoppio frammento %d (len=%.1fmm), bocca residua %.1fmm - reinvio al chiamante\n",
                                         tw_frag, tw_len * SCALING_FACTOR, tw_mouth * SCALING_FACTOR);
                    }
                }
                // Ginger 4-FLIP (2026-08-27, dagli schizzi di Davide + simulatore esatto): con
                // due soli flip un desiderio locale (i capi del trail alla punta) ribalta la fase
                // su mezzo anello e frantuma il resto (misurato: comps 5-6), quindi il minimo
                // resta comps=2 e la cella avanzata va pagata in attach o travel. Con QUATTRO
                // flip esistono selezioni con comps=1 (375 sul ring dello stool, sia nei layer
                // normali sia nei flip): un solo componente, quattro capi che il pairing greedy
                // accoppia (punta ~34mm + gola) - stesse posizioni su OGNI layer, zero attach,
                // zero cordoni extra. Enumerazione C(m,4)*2, gated su m piccolo e MAI sotto
                // wall lining (lightning resta identico, per scelta esplicita).
                if (best.comps > 1 && m <= 36 && ! lining_tiebreak &&
                    ! (twin_frag_out != nullptr && *twin_frag_out >= 0)) {
                    SPTimer sp_timer4_(SPProfile::phExactSolve);
                    std::vector<char> sel4(m);
                    size_t f[4];
                    struct Cand4 { size_t blocked; double prev, d_small, d_large, cov; size_t f[4]; bool phase; double mouth_d; };
                    std::vector<Cand4> cand4;
                    cand4.reserve(1024);
                    auto build_sel4 = [&](const size_t fl[4], bool phase, std::vector<char> &out) -> bool {
                        bool cur = phase;
                        for (size_t k = 0; k < m; ++ k) {
                            out[k] = cur;
                            const size_t v = (k + 1) % m;
                            if (v != fl[0] && v != fl[1] && v != fl[2] && v != fl[3])
                                cur = ! cur;
                        }
                        const bool v0_defect = fl[0] == 0;
                        return v0_defect ? (out[0] == out[m - 1]) : (out[0] != out[m - 1]);
                    };
                    for (f[0] = 0; f[0] + 3 < m; ++ f[0])
                    for (f[1] = f[0] + 1; f[1] + 2 < m; ++ f[1])
                    for (f[2] = f[1] + 1; f[2] + 1 < m; ++ f[2])
                    for (f[3] = f[2] + 1; f[3] < m; ++ f[3])
                        for (int phase = 0; phase < 2; ++ phase) {
                            if (! build_sel4(f, phase != 0, sel4))
                                continue;
                            if (solve_components(sel4) != 1)
                                continue; // solo il premio pieno giustifica 4 capi
                            size_t blocked_used = 0;
                            for (size_t k = 0; k < m; ++ k)
                                if (sel4[k] && gap_blocked[0][k])
                                    ++ blocked_used;
                            // Costo di EMISSIONE, non di grafo: dei due virtual edge il router paga
                            // come salto solo la bocca PICCOLA (l'accoppiamento greedy prende prima
                            // la coppia piu' vicina), l'altra la assorbe l'alternanza fra layer
                            // (arrivo su un capo, uscita dall'altro). Quindi: minimizza la bocca
                            // piccola (il salto reale, ~34mm alla punta), a parita' la grande.
                            auto dd = [&](size_t a, size_t b) { return (vpt(a) - vpt(b)).cast<double>().norm(); };
                            double d_small = std::numeric_limits<double>::max(), d_large = 0., mouth_d = 0.;
                            {
                                size_t bi = 0, bj = 1;
                                for (size_t i = 0; i < 4; ++ i)
                                    for (size_t j = i + 1; j < 4; ++ j)
                                        if (dd(f[i], f[j]) < d_small) { d_small = dd(f[i], f[j]); bi = i; bj = j; }
                                size_t rest[2], r = 0;
                                for (size_t i = 0; i < 4; ++ i)
                                    if (i != bi && i != bj)
                                        rest[r ++] = i;
                                d_large = dd(f[rest[0]], f[rest[1]]);
                                // bocca = la coppia grande: distanza dei suoi capi dai tappi del layer sotto
                                mouth_d = cap_dist(vpt(f[rest[0]])) + cap_dist(vpt(f[rest[1]]));
                            }
                            double cov4 = 0.;
                            for (size_t k = 0; k < m; ++ k)
                                if (sel4[k])
                                    cov4 += gap_length(0, cv[k], cv[(k + 1) % m]);
                            double prev4 = 0.;
                            if (! gap_prev.empty())
                                for (size_t k = 0; k < m; ++ k)
                                    if (sel4[k]) prev4 += gap_prev[k];
                            cand4.push_back({ blocked_used, prev4, d_small, d_large, cov4, { f[0], f[1], f[2], f[3] }, phase != 0, mouth_d });
                        }
                    // Post-filtro (2026-08-27): il salto piccolo va ESTRUSO come diagonale Z
                    // (schizzo di Davide), quindi la corda fra i suoi due difetti deve stare
                    // DENTRO l'isola - la coppia geometricamente migliore puo' correre lungo un
                    // bordo concavo e uscirne (misurato alla punta: entrambe sul lato destro).
                    // Si ordina per (blocked, bocca piccola, bocca grande) e si prende il primo
                    // quad col ponte interno; se nessuno, il migliore e basta (il salto resta
                    // un travel corto).
                    if (! cand4.empty()) {
                        const bool has_prev = ! gap_prev.empty();
                        std::sort(cand4.begin(), cand4.end(), [sp_tie, has_prev](const Cand4 &a, const Cand4 &b) {
                            // PROVA (GINGER_SP_PREVFIRST=1): la continuita' col layer sotto viene
                            // prima dei gap bloccati, cioe' si accetta un tratto di cordone
                            // raddoppiato pur di non spostare il cordolo.
                            static const bool prev_first = ::getenv("GINGER_SP_PREVFIRST") != nullptr;
                            if (prev_first && a.prev != b.prev)
                                return a.prev > b.prev;
                            if (a.blocked != b.blocked)
                                return a.blocked < b.blocked;
                            // Ginger (2026-09-04, Davide): prima di tutto il cordone NUOVO nel vuoto,
                            // cioe' muro percorso che il layer sotto non aveva (cov - prev). Con il solo
                            // ricalco davanti, sullo sgabolo solo-infill un quad con 12 mm di ricalco in
                            // piu' comprava 185 mm di forcina in aria in punta alla gamba (layer 10 e 19).
                            // Misurato (stool solo-infill): col cordone nuovo davanti a TUTTO, quando
                            // il layer sotto non e' riproducibile per intero il connettore ripiega su
                            // un giro piu' corto (meno cordone nuovo = meno muro) e la fodera cala del
                            // 10% per tutta la stampa. Quindi: il ricalco resta il primo criterio, ma
                            // a PARITA' SOSTANZIALE di ricalco (entro 30 mm) vince chi posa meno nuovo.
                            if (has_prev && std::abs(a.prev - b.prev) <= scale_(30.)) {
                                const double na = a.cov - a.prev, nb = b.cov - b.prev;
                                if (std::abs(na - nb) > scale_(0.5))
                                    return na < nb;
                                // stessa quantita' di nuovo: la bocca resta dov'era nel layer sotto
                                if (std::abs(a.mouth_d - b.mouth_d) > scale_(1.))
                                    return a.mouth_d < b.mouth_d;
                            } else if (! has_prev && a.cov != b.cov) {
                                // Primo layer (niente sotto): il muro percorso e' la seconda parete,
                                // se ne prende il piu' possibile; da qui in su il criterio del
                                // cordone nuovo tiene questa scelta per tutta la stampa.
                                return a.cov > b.cov;
                            }
                            if (a.prev != b.prev)
                                return a.prev > b.prev;
                            // Nel passaggio intermedio (ml>1) il muro percorso viene PRIMA della
                            // bocca: la bocca la riassorbono allargamento e ricucitura (misurato:
                            // travel identici, 553 / 1.37 m), il muro percorso invece si paga
                            // raddoppiato. Con la bocca davanti vinceva un quad diverso a ogni
                            // layer e la gamba dello stool prendeva la seconda fodera a layer
                            // alterni. Provata anche come tolleranza (10/30/100/200mm): l'effetto
                            // satura a 100mm, cioe' proprio quando il muro passa davanti del tutto.
                            if (sp_tie != 0 && a.cov != b.cov)
                                return sp_tie > 0 ? a.cov > b.cov : a.cov < b.cov;
                            return a.d_small != b.d_small ? a.d_small < b.d_small : a.d_large < b.d_large;
                        });
                        // Ginger (2026-09-01): quanto della copertura del layer sotto e'
                        // RAGGIUNGIBILE? Fra tutti i quad che chiudono in un pezzo solo, il
                        // migliore quanto la ricalca? Serve a distinguere "il solver ha scelto
                        // male" da "quella copertura non esiste piu' con queste corde".
                        if (! gap_prev.empty() && ::getenv("GINGER_SP_HYST") != nullptr) {
                            double disponibile = 0.;
                            for (double v : gap_prev) disponibile += v;
                            double meglio = 0.;
                            for (const Cand4 &c4 : cand4) meglio = std::max(meglio, c4.prev);
                            std::fprintf(stderr, "[SPHYST] m=%zu quad_1pezzo=%zu  sotto=%.0fmm  "
                                                 "max_ricalcabile=%.0fmm (%.0f%%)  scelto=%.0fmm\n",
                                         m, cand4.size(), disponibile * SCALING_FACTOR,
                                         meglio * SCALING_FACTOR,
                                         disponibile > 0. ? 100. * meglio / disponibile : 0.,
                                         cand4.empty() ? 0. : cand4.front().prev * SCALING_FACTOR);
                        }
                        size_t pick = 0;
                        bool   picked = false;
                        int    tw_no_pair = 0, tw_pair_found = 0, tw_side_fail = 0;
                        // Sonda (GINGER_SP_HYST): non fermarsi al primo quad accettato, contare
                        // quanti altri passerebbero lo stesso filtro e con quanto ricalco.
                        static const bool hyst_probe = ::getenv("GINGER_SP_HYST") != nullptr;
                        int    pick_by = 0;            // 1 = twin, 2 = ponte
                        int    ok_twin = 0, ok_bridge = 0;
                        double alt_prev_twin = -1., alt_prev_bridge = -1.;
                        size_t alt_ci_twin = 0, alt_ci_bridge = 0;
                        // PASSATA TWIN (il disegno di Davide): un quad la cui coppia piccola
                        // sono i DUE CAPI di un chord si chiude RADDOPPIANDO quel chord (dogleg
                        // gemello a 1w in emissione) - un solo segmento raddoppiato, zero
                        // travel, zero diagonali. Se esiste, vince su tutto.
                        for (size_t ci = 0; ci < std::min<size_t>(cand4.size(), 256) && (! picked || hyst_probe); ++ ci) {
                            const Cand4 &c4 = cand4[ci];
                            size_t si = 0, sj = 1;
                            double dmin = std::numeric_limits<double>::max();
                            for (size_t i = 0; i < 4; ++ i)
                                for (size_t j = i + 1; j < 4; ++ j) {
                                    const double d = (vpt(c4.f[i]) - vpt(c4.f[j])).cast<double>().norm();
                                    if (d < dmin) { dmin = d; si = i; sj = j; }
                                }
                            // vale per ENTRAMBE le coppie del pairing: se una delle due e'
                            // formata dai capi dello stesso frammento, quel virtual si estrude
                            // come gemello (l'altra coppia resta bocca/ponte come sempre)
                            size_t oi = 4, oj = 4;
                            {
                                size_t rest[2], r = 0;
                                for (size_t i = 0; i < 4; ++ i)
                                    if (i != si && i != sj) rest[r ++] = i;
                                oi = rest[0]; oj = rest[1];
                            }
                            size_t pa = si, pb = sj;
                            if (cv[c4.f[pa]] / 2 != cv[c4.f[pb]] / 2) {
                                pa = oi; pb = oj;
                                if (cv[c4.f[pa]] / 2 != cv[c4.f[pb]] / 2) {
                                    ++ tw_no_pair;
                                    continue; // nessuna delle due coppie e' un frammento
                                }
                            }
                            ++ tw_pair_found;
                            // lato del gemello: dentro l'isola
                            const Vec2d a2 = vpt(c4.f[pa]).cast<double>(), b2 = vpt(c4.f[pb]).cast<double>();
                            const Vec2d dv = b2 - a2;
                            const double dl = dv.norm();
                            if (dl <= 0.) continue;
                            const Vec2d np2(-dv.y() / dl, dv.x() / dl);
                            bool ok_side = false;
                            const Vec2d u2f = dv / dl;
                            for (int sd = 0; sd < 2 && ! ok_side; ++ sd) {
                                const Vec2d off = np2 * (sd == 0 ? line_w : -line_w);
                                const Line  lt(Point((a2 + off + u2f * line_w).cast<coord_t>()),
                                               Point((b2 + off - u2f * line_w).cast<coord_t>()));
                                double kept = 0.;
                                for (const Line &l : intersection_ln(lt, island_region()))
                                    kept = std::max(kept, l.length());
                                // basta che il TRATTO CENTRALE stia dentro: gli stub del dogleg
                                // si inclinano verso i capi come la punta della gorge fusion
                                ok_side = kept + SCALED_EPSILON >= 0.6 * dl;
                            }
                            if (hyst_probe)
                                std::fprintf(stderr, "[SPTWOK] z=%.1f #%zu frag=%zu (%.1f,%.1f)-(%.1f,%.1f) len=%.0f ok_side=%d prev=%.0f cov=%.0f dsmall=%.0f\n",
                                             s_sp_debug_z, ci, cv[c4.f[pa]] / 2,
                                             a2.x() * SCALING_FACTOR, a2.y() * SCALING_FACTOR, b2.x() * SCALING_FACTOR, b2.y() * SCALING_FACTOR,
                                             dl * SCALING_FACTOR, int(ok_side), c4.prev * SCALING_FACTOR, c4.cov * SCALING_FACTOR, c4.d_small * SCALING_FACTOR);
                            if (ok_side) {
                                ++ ok_twin;
                                if (! picked) { pick = ci; picked = true; pick_by = 1; }
                                else if (c4.prev > alt_prev_twin) { alt_prev_twin = c4.prev; alt_ci_twin = ci; }
                            } else ++ tw_side_fail;
                        }
                        if (! picked && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                            std::fprintf(stderr, "[SPTW2] twin niet: cand=%zu no_pair=%d pair=%d side_fail=%d%s",
                                         cand4.size(), tw_no_pair, tw_pair_found, tw_side_fail, "\n");
                        int q_gate = 0, q_out = 0, q_retrace = 0;
                        double q_best_inside = 0.;
                        for (size_t ci = 0; ci < std::min<size_t>(cand4.size(), 256) && (! picked || hyst_probe); ++ ci) {
                            const Cand4 &c4 = cand4[ci];
                            // coppia piccola del quad
                            size_t si = 0, sj = 1;
                            double dmin = std::numeric_limits<double>::max();
                            for (size_t i = 0; i < 4; ++ i)
                                for (size_t j = i + 1; j < 4; ++ j) {
                                    const double d = (vpt(c4.f[i]) - vpt(c4.f[j])).cast<double>().norm();
                                    if (d < dmin) { dmin = d; si = i; sj = j; }
                                }
                            const Line lz(vpt(c4.f[si]), vpt(c4.f[sj]));
                            // Sonda (GINGER_SP_HYST): perche' i quad in testa alla lista vengono
                            // scartati - coppia piccola, coppia grande, motivo.
                            auto rej = [&](const char *why) {
                                if (! hyst_probe || ci >= 24) return;
                                size_t oi2 = 4, oj2 = 4;
                                for (size_t i = 0; i < 4; ++ i)
                                    if (i != si && i != sj) { if (oi2 == 4) oi2 = i; else oj2 = i; }
                                std::fprintf(stderr, "[SPREJ] z=%.1f #%zu %s piccola=%.1fmm (%.1f,%.1f)-(%.1f,%.1f) frag=%zu/%zu grande=(%.1f,%.1f)-(%.1f,%.1f) frag=%zu/%zu prev=%.0f cov=%.0f\n",
                                             s_sp_debug_z, ci, why, dmin * SCALING_FACTOR,
                                             lz.a.x() * SCALING_FACTOR, lz.a.y() * SCALING_FACTOR, lz.b.x() * SCALING_FACTOR, lz.b.y() * SCALING_FACTOR,
                                             cv[c4.f[si]] / 2, cv[c4.f[sj]] / 2,
                                             vpt(c4.f[oi2]).x() * SCALING_FACTOR, vpt(c4.f[oi2]).y() * SCALING_FACTOR,
                                             vpt(c4.f[oj2]).x() * SCALING_FACTOR, vpt(c4.f[oj2]).y() * SCALING_FACTOR,
                                             cv[c4.f[oi2]] / 2, cv[c4.f[oj2]] / 2,
                                             c4.prev * SCALING_FACTOR, c4.cov * SCALING_FACTOR);
                            };
                            if (dmin > 22. * line_w) {
                                ++ q_gate;
                                rej("GATE>22w");
                                continue; // oltre il gate del ponte in emissione
                            }
                            if (hyst_probe && dmin < 3. * line_w) {
                                double tot_p = 0.;
                                for (const Line &l : intersection_ln(lz, island_region_grown()))
                                    tot_p += l.length();
                                std::fprintf(stderr, "[SPBSHORT] z=%.1f #%zu ponte=%.1fmm (%.1f,%.1f)-(%.1f,%.1f) dentro=%.0f%% prev=%.0f\n",
                                             s_sp_debug_z, ci, dmin * SCALING_FACTOR,
                                             lz.a.x() * SCALING_FACTOR, lz.a.y() * SCALING_FACTOR, lz.b.x() * SCALING_FACTOR, lz.b.y() * SCALING_FACTOR,
                                             dmin > 0. ? 100. * tot_p / dmin : 0., c4.prev * SCALING_FACTOR);
                            }
                            // Ginger (2026-08-30): isola DILATATA di mezzo cordone, come in
                            // bridge_valid. I capi del quad sono vertici SUL contorno, quindi la
                            // corda fra due di essi e' spesso collineare al bordo: con l'isola
                            // cruda Clipper la riporta "dentro allo 0%" e il quad viene buttato.
                            // Misurato sullo stool: 33 quad su 256 scartati cosi', e nei 7 layer
                            // dove il solver resta a 2 pezzi era proprio questo a impedire
                            // l'unico percorso possibile (niente forcina, layer spezzato).
                            double tot = 0.;
                            for (const Line &l : intersection_ln(lz, island_region_grown()))
                                tot += l.length();
                            if (tot + SCALED_EPSILON < 0.999 * dmin) {
                                ++ q_out;
                                q_best_inside = std::max(q_best_inside, dmin > 0. ? tot / dmin : 0.);
                                rej("FUORI_ISOLA");
                                continue; // esce dall'isola
                            }
                            // ... e non deve RICALCARE un frammento esistente (la coppia
                            // "migliore" e' spesso i due estremi di un chord adiacente: il
                            // ponte sarebbe collineare col chord stesso).
                            {
                                const Vec2d va = lz.a.cast<double>(), vb = lz.b.cast<double>();
                                const Vec2d dir = (vb - va) / std::max(1., (vb - va).norm());
                                double coinc = 0.;
                                const double step = 0.5 * line_w;
                                const double len  = (vb - va).norm();
                                for (double t = 0.5 * step; t < len && coinc <= 1.5 * line_w; t += step) {
                                    const Vec2d p = va + dir * t;
                                    for (size_t fi2 = 0; fi2 < n_fragments && coinc <= 1.5 * line_w; ++ fi2) {
                                        if (standalone[fi2])
                                            continue;
                                        const Points &F = infill_ordered[fi2].points;
                                        for (size_t k2 = 0; k2 + 1 < F.size(); ++ k2) {
                                            const Vec2d fa = F[k2].cast<double>(), fb = F[k2 + 1].cast<double>();
                                            const Vec2d fv = fb - fa;
                                            const double fl = fv.norm();
                                            if (fl <= 0.)
                                                continue;
                                            const double u = std::clamp((p - fa).dot(fv) / (fl * fl), 0., 1.);
                                            const Vec2d q = fa + fv * u;
                                            if ((p - q).norm() < 0.8 * line_w && std::abs(dir.dot(fv / fl)) > 0.90630779) {
                                                coinc += step;
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (coinc > 1.5 * line_w) {
                                    ++ q_retrace;
                                    rej("RICALCO_CHORD");
                                    continue; // ricalca un chord: non estrudibile
                                }
                            }
                            ++ ok_bridge;
                            if (hyst_probe)
                                std::fprintf(stderr, "[SPBROK] z=%.1f #%zu ponte=%.1fmm (%.1f,%.1f)-(%.1f,%.1f) prev=%.0f cov=%.0f dlarge=%.0f\n",
                                             s_sp_debug_z, ci, dmin * SCALING_FACTOR,
                                             lz.a.x() * SCALING_FACTOR, lz.a.y() * SCALING_FACTOR, lz.b.x() * SCALING_FACTOR, lz.b.y() * SCALING_FACTOR,
                                             c4.prev * SCALING_FACTOR, c4.cov * SCALING_FACTOR, c4.d_large * SCALING_FACTOR);
                            if (! picked) { pick = ci; picked = true; pick_by = 2; }
                            else if (c4.prev > alt_prev_bridge) { alt_prev_bridge = c4.prev; alt_ci_bridge = ci; }
                        }
                        if (hyst_probe) {
                            double sotto = 0.;
                            for (double v : gap_prev) sotto += v;
                            std::fprintf(stderr, "[SPDECIDE] z=%.1f m=%zu quad=%zu decide=%s pick=#%zu prev=%.0f/%.0fmm dsmall=%.0f blocked=%zu | "
                                                 "twin_ok=%d (alt #%zu prev=%.0f) ponte_ok=%d (alt #%zu prev=%.0f)\n",
                                         s_sp_debug_z, m, cand4.size(),
                                         pick_by == 1 ? "TWIN" : pick_by == 2 ? "PONTE" : "NESSUNO",
                                         pick, cand4[pick].prev * SCALING_FACTOR, sotto * SCALING_FACTOR,
                                         cand4[pick].d_small * SCALING_FACTOR, cand4[pick].blocked,
                                         ok_twin, alt_ci_twin, alt_prev_twin * SCALING_FACTOR,
                                         ok_bridge, alt_ci_bridge, alt_prev_bridge * SCALING_FACTOR);
                        }
                        if (! picked && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                            std::fprintf(stderr, "[SPQ4] nessun quad ponteggiabile (cand=%zu, d_small=%.1fmm) motivi: gate=%d fuori_isola=%d (dentro al piu' %.0f%%) ricalco=%d\n",
                                         cand4.size(), cand4.front().d_small * SCALING_FACTOR,
                                         q_gate, q_out, 100. * q_best_inside, q_retrace);
                        const Cand4 &w = cand4[pick];
                        if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr) {
                            size_t si2 = 0, sj2 = 1; double dm2 = std::numeric_limits<double>::max();
                            for (size_t i = 0; i < 4; ++ i)
                                for (size_t j = i + 1; j < 4; ++ j) {
                                    const double d = (vpt(w.f[i]) - vpt(w.f[j])).cast<double>().norm();
                                    if (d < dm2) { dm2 = d; si2 = i; sj2 = j; }
                                }
                            std::fprintf(stderr, "[SPQPICK] z=%.1f picked=%d dsmall=%.1fmm coppia=(%.1f,%.1f)-(%.1f,%.1f)%s",
                                         s_sp_debug_z, int(picked), dm2 * SCALING_FACTOR,
                                         vpt(w.f[si2]).x() * SCALING_FACTOR, vpt(w.f[si2]).y() * SCALING_FACTOR,
                                         vpt(w.f[sj2]).x() * SCALING_FACTOR, vpt(w.f[sj2]).y() * SCALING_FACTOR,
                                         "\n");
                        }
                        size_t wf[4] = { w.f[0], w.f[1], w.f[2], w.f[3] };
                        // Ginger (2026-08-29, code review): se NESSUN quad ha passato i due
                        // filtri, non si committa niente. Il quad in testa alla lista e' stato
                        // rifiutato: i suoi due virtual non passeranno bridge_valid e il layer
                        // uscirebbe come DUE trail aperti con quattro capi fissi, al posto della
                        // selezione comps=2/defects=0 gia' in `best` - due anelli CHIUSI a seam
                        // libera. Nelle unita' del modulo (open_trail_cost=4) e' 8 contro 2.
                        if (picked && build_sel4(wf, w.phase, sel4)) {
                            best = { 1, w.blocked, 4, w.prev, w.d_small, w.d_large, 0., sel4 };
                            best_da = w.f[0]; best_db = w.f[1];
                        }
                    }
                }
                if (::getenv("GINGER_SP_DUMP") != nullptr && ! best.sel.empty()) {
                    solve_components(best.sel);
                    auto uf_find2 = [&uf](size_t x) { while (uf[x] != x) { uf[x] = uf[uf[x]]; x = uf[x]; } return x; };
                    std::string dump;
                    char buf[256];
                    std::snprintf(buf, sizeof(buf), "[SPDUMP] m=%zu comps=%zu defects=%zu\n", m, best.comps, best.defects);
                    dump += buf;
                    for (size_t p = 0; p < m; ++ p) {
                        const size_t v = cv[p];
                        std::snprintf(buf, sizeof(buf), "[SPDUMP] pos=%2zu frag=%2zu %s pt=(%.1f,%.1f) comp=%zu gap_next=%s%s\n",
                                      p, v / 2, (v & 1) ? "back " : "front",
                                      vpt(p).x() * SCALING_FACTOR, vpt(p).y() * SCALING_FACTOR,
                                      uf_find2(p),
                                      best.sel[p] ? "TAKEN" : "free ",
                                      gap_blocked[0][p] ? " BLOCKED" : "");
                        dump += buf;
                    }
                    std::fwrite(dump.data(), 1, dump.size(), stderr);
                }
                if (comp_out != nullptr && ! best.sel.empty()) {
                    // Etichette di componente per l'intreccio del chiamante: union-find della
                    // selezione migliore, un'etichetta per frammento (la radice della posizione
                    // ring del suo front).
                    solve_components(best.sel); // uf <- stato della selezione migliore
                    auto uf_find = [&uf](size_t x) { while (uf[x] != x) { uf[x] = uf[uf[x]]; x = uf[x]; } return x; };
                    comp_out->assign(n_fragments, -1);
                    for (size_t i = 0; i < n_fragments; ++ i)
                        if (! standalone[i] && pos_of[2 * i] != std::numeric_limits<size_t>::max())
                            (*comp_out)[i] = int(uf_find(pos_of[2 * i]));
                    if (mouth_valid_out != nullptr) {
                        *mouth_valid_out = false;
                        if (best.defects == 2 && best_da != std::numeric_limits<size_t>::max() && mouth_mid_out != nullptr) {
                            *mouth_mid_out   = Point(((vpt(best_da).cast<double>() + vpt(best_db).cast<double>()) / 2.).cast<coord_t>());
                            *mouth_valid_out = true;
                        }
                    }
                }
                if (! best.sel.empty()) {
                    for (size_t k = 0; k < m; ++ k)
                        if (best.sel[k])
                            take_gap(0, k, /* force_blocked */ gap_blocked[0][k] != 0);
                    exact_solved = true;
                    if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr) {
                        if (best.defects == 2 && best_da != std::numeric_limits<size_t>::max())
                            std::fprintf(stderr, "[SPEXACT] m=%zu pieces=%zu blocked=%zu defects=%zu mouth=%.1fmm coverage=%.1fmm da=(%.1f,%.1f) db=(%.1f,%.1f)\n",
                                         m, best.comps, best.blocked, best.defects, best.mouth * SCALING_FACTOR,
                                         best.coverage * SCALING_FACTOR,
                                         vpt(best_da).x() * SCALING_FACTOR, vpt(best_da).y() * SCALING_FACTOR,
                                         vpt(best_db).x() * SCALING_FACTOR, vpt(best_db).y() * SCALING_FACTOR);
                        else
                            std::fprintf(stderr, "[SPEXACT] m=%zu pieces=%zu blocked=%zu defects=%zu mouth=%.1fmm coverage=%.1fmm lin=%d fin=%d tie=%d\n",
                                         m, best.comps, best.blocked, best.defects, best.mouth * SCALING_FACTOR,
                                         best.coverage * SCALING_FACTOR, int(lining_tiebreak), int(final_emission), sp_tie);
                    }
                }
            }

            // Initial alternating phase per contour.
            if (! exact_solved) {
                SPTimer sp_timer_(SPProfile::phInitPhase);
                for (size_t c = 0; c < contour_vertices.size(); ++ c)
                    if (contour_vertices[c].size() >= 2)
                        for (size_t k = 0; k < contour_vertices[c].size(); k += 2)
                            if (k + 1 < contour_vertices[c].size() || (contour_vertices[c].size() % 2) == 0)
                                take_gap(c, k);
            }
            // Extruded wall coverage of one contour's current phase (taken gap length).
            auto contour_coverage = [&contour_vertices, &gap_taken, &gap_length](size_t c) -> double {
                const std::vector<size_t> &cv = contour_vertices[c];
                double cov = 0.;
                for (size_t k = 0; k < cv.size(); ++ k)
                    if (gap_taken[c][k])
                        cov += gap_length(c, cv[k], cv[(k + 1) % cv.size()]);
                return cov;
            };
            // Greedy per-contour phase swap (toggle all gaps of one contour) while it helps.
            // WALL LINING (final lightning emission): the two phases of a contour often cost the
            // same in trails - e.g. a lone tree rooted on the wall gives one phase with two tiny
            // arcs and one with the whole wall hug. Demand-driven lightning leaves whole bands of
            // layers with such lone trees, and the tiny-arc phase drops the inner lining bead
            // ("second wall") that every high-demand layer has: banding on the inner surface and
            // no rail carrying the walk to the wall seam (rib). On ties, prefer the phase that
            // covers MORE wall - material is explicitly not a concern (pellet printing).
            if (! exact_solved) {
                SPTimer sp_timer_(SPProfile::phPhaseSwap);
                size_t trails = count_trails();
                for (size_t c = 0; c < contour_vertices.size(); ++ c) {
                    const size_t m = contour_vertices[c].size();
                    if (m < 2)
                        continue;
                    const size_t odds_before = wall_lining ? count_odd() : 0;
                    const double cov_before  = wall_lining ? contour_coverage(c) : 0.;
                    toggle_range(c, 0, m);
                    size_t trails_swapped = count_trails();
                    if (trails_swapped < trails)
                        trails = trails_swapped;
                    else if (wall_lining && final_emission && trails_swapped == trails &&
                             count_odd() == odds_before && contour_coverage(c) > cov_before)
                        ; // equal cost, more wall covered: keep the lining phase
                    else
                        toggle_range(c, 0, m); // revert
                }
            }

            // Greedy sector flips. Candidate sector boundaries: gaps adjacent to defect vertices and
            // deleted gaps on a component frontier; a sector is any range between two candidates of
            // the same contour. Accept the flip that lexicographically improves
            // (components, odd vertices, flipped range length).
            for (size_t guard = 0; ! exact_solved && guard < n_vertices + 16; ++ guard) {
                SPTimer sp_timer_(SPProfile::phSectorFlips);
                sp_profile_count(&SPProfile::flip_iters);
                std::vector<int> comp;
                component_labels(comp);
                size_t trails = count_trails();
                size_t odds   = count_odd();
                if (trails <= 1 && odds == 0)
                    break;
                size_t best_c = 0, best_first = 0, best_len = 0;
                size_t best_trails = trails, best_odds = odds;
                for (size_t c = 0; c < contour_vertices.size(); ++ c) {
                    const std::vector<size_t> &cv = contour_vertices[c];
                    const size_t m = cv.size();
                    if (m < 2)
                        continue;
                    // Candidate boundary gap positions on this contour.
                    std::vector<size_t> cand;
                    for (size_t pos = 0; pos < m; ++ pos) {
                        if ((gap_degree[cv[pos]] % 2) == 0) {
                            // defect vertex: both its gaps qualify as boundaries
                            cand.emplace_back((pos + m - 1) % m);
                            cand.emplace_back(pos);
                        }
                        if (! gap_taken[c][pos] && comp[cv[pos]] != comp[cv[(pos + 1) % m]]) {
                            // deleted frontier gap
                            cand.emplace_back(pos);
                            cand.emplace_back((pos + 1) % m);
                        }
                    }
                    std::sort(cand.begin(), cand.end());
                    cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
                    if (cand.size() < 2)
                        continue;
                    if (cand.size() > 48)
                        // Keep the search bounded on huge islands; the guard loop iterates anyway.
                        cand.resize(48);
                    for (size_t a = 0; a < cand.size(); ++ a)
                        for (size_t b = 0; b < cand.size(); ++ b) {
                            if (a == b)
                                continue;
                            size_t first = cand[a];
                            size_t len   = (cand[b] + m - cand[a]) % m;
                            if (len == 0 || len >= m)
                                continue;
                            sp_profile_count(&SPProfile::flip_cands);
                            toggle_range(c, first, len);
                            size_t trails2 = count_trails();
                            size_t odds2   = count_odd();
                            toggle_range(c, first, len); // revert
                            if (trails2 < best_trails ||
                                (trails2 == best_trails && odds2 < best_odds) ||
                                (trails2 == best_trails && odds2 == best_odds && best_len != 0 && len < best_len)) {
                                best_c = c; best_first = first; best_len = len;
                                best_trails = trails2; best_odds = odds2;
                            }
                        }
                }
                if (best_len == 0 || (best_trails == trails && best_odds >= odds))
                    break;
                toggle_range(best_c, best_first, best_len);
            }

            // Pass 3a: the flips above minimize the trail / defect COUNT, but they leave the surviving
            // defects wherever the search stopped, and every defect pair still costs one travel move
            // (a virtual edge below) whose LENGTH nobody optimized - measured on the real part, those
            // were 60-290mm jumps at a fixed, arrival-independent spot. Two mitigations, both pure
            // extrusion (no travel, no re-extrusion):
            //
            // (a) free-run closure: when two defects are joined by a run of consecutive FREE gaps, take
            //     the whole run. The run's interior vertices gain degree 2 (parity kept), the two ends
            //     gain 1 each -> both defects resolved, and every component the run touches merges into
            //     one, so the trail count can only drop. The run is extruded along the inner wall like
            //     any other gap. Shortest runs first; a run longer than a quarter of its contour is
            //     rejected (a near-full wall-hug is worse than the travel it saves). The flip search
            //     above can miss these: its candidate list is capped and a blocked gap inside a range
            //     silently breaks a flip.
            //
            // (b) defect sliding: pair the remaining defects like the virtual pairing below will
            //     (greedy nearest, per component) and walk them toward each other one gap at a time.
            //     Toggling a single gap flips the parity of exactly its two end vertices, i.e. it
            //     moves the defect to the adjacent vertex. Taking an untaken gap only ever merges
            //     components (always safe); releasing a taken gap may disconnect the serpentine, so
            //     that step is validated with count_trails() and rolled back when it hurts. A blocked
            //     gap stops the walk. Sliding does not remove the final travel move, but it shrinks
            //     it - and once the two ends are within stitch range, run_trail below closes the
            //     trail into a LOOP whose seam the G-code generator places freely (that is the real
            //     prize: a closed sparse path is entered wherever the toolhead happens to arrive).
            if (final_emission && ! exact_solved) {
            size_t sp_runs_closed = 0, sp_slide_steps = 0;
            {
            SPTimer sp_timer_(SPProfile::phFreeRunClosure);
            for (;;) {
                size_t best_c = 0, best_first = 0, best_len = 0;
                double best_cost = std::numeric_limits<double>::max();
                for (size_t c = 0; c < contour_vertices.size(); ++ c) {
                    const std::vector<size_t> &cv = contour_vertices[c];
                    const size_t m = cv.size();
                    if (m < 2)
                        continue;
                    // Free runs hug the wall with clean (non-overlapped) bead; a quarter contour is
                    // the conservative default, the user's anchor length raises it (unlimited for
                    // Davide: the wall-hug connection IS the desired behaviour, material is not a
                    // concern on these prints).
                    const double max_run = std::max(0.25 * graph.boundary_params[c].back(), anchor_max);
                    std::vector<size_t> defects;
                    for (size_t k = 0; k < m; ++ k)
                        if ((gap_degree[cv[k]] % 2) == 0)
                            defects.emplace_back(k);
                    for (size_t a = 0; a + 1 < defects.size(); ++ a)
                        for (size_t b = a + 1; b < defects.size(); ++ b)
                            for (int dir = 0; dir < 2; ++ dir) {
                                const size_t from = dir ? defects[b] : defects[a];
                                const size_t to   = dir ? defects[a] : defects[b];
                                const size_t len  = (to + m - from) % m;
                                if (len == 0 || len >= m)
                                    continue;
                                const double cost = gap_length(c, cv[from], cv[to]);
                                if (cost > max_run || cost >= best_cost)
                                    continue;
                                bool free_run = true;
                                for (size_t l = 0; l < len && free_run; ++ l) {
                                    const size_t k = (from + l) % m;
                                    free_run = ! gap_taken[c][k] && ! gap_blocked[c][k];
                                }
                                if (free_run) {
                                    best_cost = cost; best_c = c; best_first = from; best_len = len;
                                }
                            }
                }
                if (best_len == 0)
                    break;
                const size_t m = contour_vertices[best_c].size();
                for (size_t l = 0; l < best_len; ++ l)
                    take_gap(best_c, (best_first + l) % m);
                ++ sp_runs_closed;
            }
            } // free-run timer scope
            {
                SPTimer sp_timer_(SPProfile::phDefectSlide);
                std::vector<int> comp;
                component_labels(comp);
                constexpr size_t no_pos = std::numeric_limits<size_t>::max();
                // vertex -> its position along its contour (index into contour_vertices[c]).
                std::vector<std::pair<size_t, size_t>> vpos(n_vertices, { no_pos, 0 });
                for (size_t c = 0; c < contour_vertices.size(); ++ c)
                    for (size_t k = 0; k < contour_vertices[c].size(); ++ k)
                        vpos[contour_vertices[c][k]] = { c, k };
                auto defect_point = [&graph, &cps](size_t v) -> const Point& {
                    return graph.boundary[cps[v].contour_idx][cps[v].point_idx];
                };
                std::vector<std::vector<size_t>> defects_by_comp;
                for (const std::vector<size_t> &cv : contour_vertices)
                    for (size_t v : cv)
                        if ((gap_degree[v] % 2) == 0) {
                            if (defects_by_comp.size() <= size_t(comp[v]))
                                defects_by_comp.resize(size_t(comp[v]) + 1);
                            defects_by_comp[size_t(comp[v])].emplace_back(v);
                        }
                for (std::vector<size_t> &defs : defects_by_comp)
                    while (defs.size() >= 2) {
                        // Nearest pair first, mirroring the virtual pairing of pass 3b.
                        size_t bi = 0, bj = 1;
                        double bd = std::numeric_limits<double>::max();
                        for (size_t i = 0; i < defs.size(); ++ i)
                            for (size_t j = i + 1; j < defs.size(); ++ j) {
                                const double d = (defect_point(defs[j]) - defect_point(defs[i])).cast<double>().squaredNorm();
                                if (d < bd) { bd = d; bi = i; bj = j; }
                            }
                        size_t va = defs[bi], vb = defs[bj];
                        defs.erase(defs.begin() + bj);
                        defs.erase(defs.begin() + bi);
                        bool closed = false;
                        for (int who = 0; who < 2 && ! closed; ++ who) {
                            size_t self  = who ? vb : va;
                            size_t other = who ? va : vb;
                            for (int guard2 = 0; guard2 < 512; ++ guard2) {
                                const auto [c, k] = vpos[self];
                                if (c == no_pos)
                                    break;
                                const std::vector<size_t> &cv = contour_vertices[c];
                                const size_t m = cv.size();
                                if (m < 2)
                                    break;
                                const double d_cur = (defect_point(other) - defect_point(self)).cast<double>().norm();
                                size_t best_gap = no_pos, best_to = 0;
                                double best_d   = d_cur;
                                for (int dir = 0; dir < 2; ++ dir) {
                                    const size_t gk = dir ? (k + m - 1) % m : k;
                                    const size_t vt = dir ? cv[(k + m - 1) % m] : cv[(k + 1) % m];
                                    if (vt == self || gap_blocked[c][gk])
                                        continue;
                                    const double d = (defect_point(other) - defect_point(vt)).cast<double>().norm();
                                    if (d < best_d - SCALED_EPSILON) { best_d = d; best_gap = gk; best_to = vt; }
                                }
                                if (best_gap == no_pos)
                                    break;
                                const bool   releases      = gap_taken[c][best_gap] != 0;
                                const size_t trails_before = releases ? count_trails() : 0;
                                const size_t odds_before   = count_odd();
                                toggle_gap(c, best_gap);
                                if (releases && count_trails() > trails_before) {
                                    toggle_gap(c, best_gap); // roll back: it would split the serpentine
                                    break;
                                }
                                ++ sp_slide_steps;
                                sp_profile_count(&SPProfile::slide_steps);
                                if (count_odd() + 2 <= odds_before) {
                                    // Stepped onto another defect: both resolved, the trail closed here.
                                    closed = true;
                                    break;
                                }
                                self = best_to;
                            }
                        }
                    }
            }

            // (c) LAST RESORT: the surviving pairs sit behind arcs the earlier passes cannot use -
            // BLOCKED gaps (the arc runs parallel to a racetrack hugging the wall: taking it is a
            // stretch of overlapped bead) and/or TAKEN gaps (already serving as serpentine links).
            // On the real part these are the top-ring layers, whose 3-metre trails stay open with a
            // 30-140mm mouth that costs a ~250mm fixed-end arrival travel on EVERY layer. Fix by
            // TOGGLING a whole arc between the two defects: a range toggle flips the parity of
            // exactly its two boundary vertices (both defects -> both resolved), releasing the taken
            // gaps inside (the serpentine re-routes; under the seam-free cost splitting into CLOSED
            // pieces is acceptable) and taking the untaken ones, including short blocked stretches
            // (force_blocked). Guards: the forced overlapped-bead length is hard-capped, and the
            // toggle is reverted unless the defect pair is resolved without raising the cost.
            {
            SPTimer sp_timer_(SPProfile::phLastResort);
            for (;;) {
                // Overlap budget for the forced blocked stretches: at least 25 line widths, and
                // beyond that whatever the user's infill-anchor length allows (Davide runs it
                // unlimited: closing the trail into a loop outranks material use on pellet).
                const double max_blocked_take = std::max(25. * line_w, anchor_max);
                bool applied = false;
                // Candidate arcs, shortest first, so the rewiring stays local.
                struct Arc3c { size_t c, first, len; double cost; };
                std::vector<Arc3c> cand;
                for (size_t c = 0; c < contour_vertices.size(); ++ c) {
                    const std::vector<size_t> &cv = contour_vertices[c];
                    const size_t m = cv.size();
                    if (m < 2)
                        continue;
                    std::vector<size_t> defects;
                    for (size_t k = 0; k < m; ++ k)
                        if ((gap_degree[cv[k]] % 2) == 0)
                            defects.emplace_back(k);
                    for (size_t a = 0; a + 1 < defects.size(); ++ a)
                        for (size_t b = a + 1; b < defects.size(); ++ b)
                            for (int dir = 0; dir < 2; ++ dir) {
                                const size_t from = dir ? defects[b] : defects[a];
                                const size_t to   = dir ? defects[a] : defects[b];
                                const size_t len  = (to + m - from) % m;
                                if (len == 0 || len >= m)
                                    continue;
                                double blocked_take = 0.;
                                for (size_t l = 0; l < len; ++ l) {
                                    const size_t k = (from + l) % m;
                                    if (gap_blocked[c][k] && ! gap_taken[c][k])
                                        blocked_take += gap_length(c, cv[k], cv[(k + 1) % m]);
                                }
                                if (blocked_take <= max_blocked_take)
                                    cand.push_back({ c, from, len, gap_length(c, cv[from], cv[to]) });
                            }
                }
                std::sort(cand.begin(), cand.end(), [](const Arc3c &l, const Arc3c &r) { return l.cost < r.cost; });
                for (const Arc3c &a : cand) {
                    const std::vector<size_t> &cv = contour_vertices[a.c];
                    const size_t m = cv.size();
                    // The defect pair may already be resolved by a previous toggle.
                    if ((gap_degree[cv[a.first]] % 2) != 0 || (gap_degree[cv[(a.first + a.len) % m]] % 2) != 0)
                        continue;
                    const size_t trails_before = count_trails();
                    const size_t odds_before   = count_odd();
                    auto flip_range = [&]() {
                        for (size_t l = 0; l < a.len; ++ l) {
                            const size_t k = (a.first + l) % m;
                            if (gap_taken[a.c][k])
                                release_gap(a.c, k);
                            else
                                take_gap(a.c, k, /* force_blocked */ true);
                        }
                    };
                    flip_range();
                    if (count_odd() + 2 <= odds_before && count_trails() <= trails_before) {
                        ++ sp_runs_closed;
                        applied = true;
                        break;
                    }
                    flip_range(); // revert
                }
                if (! applied)
                    break;
            }
            } // last-resort timer scope
            if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr) {
                std::fprintf(stderr, "[SPCLOSE] runs_closed=%zu slide_steps=%zu odds_left=%zu\n",
                             sp_runs_closed, sp_slide_steps, count_odd());
                for (const std::vector<size_t> &cv : contour_vertices)
                    for (size_t v : cv)
                        if ((gap_degree[v] % 2) == 0) {
                            const Point &p = graph.boundary[cps[v].contour_idx][cps[v].point_idx];
                            std::fprintf(stderr, "[SPDEFECT] v=%zu contour=%zu at (%.1f, %.1f) gap_taken(prev,next)=(%d,%d) gap_blocked(prev,next)=(%d,%d)\n",
                                         v, cps[v].contour_idx, p.x() * SCALING_FACTOR, p.y() * SCALING_FACTOR,
                                         [&]{ const auto pr = std::find(contour_vertices[cps[v].contour_idx].begin(), contour_vertices[cps[v].contour_idx].end(), v);
                                              const size_t k = size_t(pr - contour_vertices[cps[v].contour_idx].begin());
                                              const size_t m = contour_vertices[cps[v].contour_idx].size();
                                              return int(gap_taken[cps[v].contour_idx][(k + m - 1) % m]); }(),
                                         [&]{ const auto pr = std::find(contour_vertices[cps[v].contour_idx].begin(), contour_vertices[cps[v].contour_idx].end(), v);
                                              const size_t k = size_t(pr - contour_vertices[cps[v].contour_idx].begin());
                                              return int(gap_taken[cps[v].contour_idx][k]); }(),
                                         [&]{ const auto pr = std::find(contour_vertices[cps[v].contour_idx].begin(), contour_vertices[cps[v].contour_idx].end(), v);
                                              const size_t k = size_t(pr - contour_vertices[cps[v].contour_idx].begin());
                                              const size_t m = contour_vertices[cps[v].contour_idx].size();
                                              return int(gap_blocked[cps[v].contour_idx][(k + m - 1) % m]); }(),
                                         [&]{ const auto pr = std::find(contour_vertices[cps[v].contour_idx].begin(), contour_vertices[cps[v].contour_idx].end(), v);
                                              const size_t k = size_t(pr - contour_vertices[cps[v].contour_idx].begin());
                                              return int(gap_blocked[cps[v].contour_idx][k]); }());
                        }
            }
            } // if (final_emission)
        }

        // Pass 3b: Euler augmentation. The stack-based Hierholzer below is only valid on Eulerian
        // components (all degrees even, or exactly two odd ones when starting at an odd vertex);
        // anything else corrupts the vertex/edge association and materializes retraced segments
        // (double extrusion). Pair ALL remaining odd-degree vertices of each component with virtual
        // edges - a virtual edge is never extruded, it splits the trail there (one travel move), which
        // is exactly the topological lower bound. Components without odd vertices come out as closed
        // loops, components with 2k odd vertices as k open trails.
        {
            SPTimer sp_timer_(SPProfile::phAugmentation);
            // Component labels (BFS over active edges).
            std::vector<int> comp(n_vertices, -1);
            int              n_comp = 0;
            {
                std::vector<size_t> stack;
                for (size_t v = 0; v < n_vertices; ++ v) {
                    if (standalone[v / 2] || comp[v] >= 0)
                        continue;
                    comp[v] = n_comp;
                    stack.assign(1, v);
                    while (! stack.empty()) {
                        size_t u = stack.back();
                        stack.pop_back();
                        for (size_t e : adjacency[u])
                            if (edges[e].active) {
                                size_t w = edges[e].v1 == u ? edges[e].v2 : edges[e].v1;
                                if (comp[w] < 0) {
                                    comp[w] = n_comp;
                                    stack.emplace_back(w);
                                }
                            }
                    }
                    ++ n_comp;
                }
            }
            // Odd-degree vertices per component (degree = 1 fragment + gap_degree -> odd when
            // gap_degree is even). A virtual edge is where the trail gets split, i.e. where the
            // printer travels: pair the odd vertices greedily by EUCLIDEAN distance so that every
            // travel move is as short as possible.
            std::vector<std::vector<size_t>> odd_by_comp(n_comp);
            for (size_t v = 0; v < n_vertices; ++ v)
                if (! standalone[v / 2] && (gap_degree[v] % 2) == 0)
                    odd_by_comp[size_t(comp[v])].emplace_back(v);
            for (std::vector<size_t> &odd : odd_by_comp) {
                assert((odd.size() % 2) == 0);
                while (odd.size() >= 2) {
                    size_t best_i = 0, best_j = 1;
                    double best_d = std::numeric_limits<double>::max();
                    for (size_t i = 0; i < odd.size(); ++ i)
                        for (size_t j = i + 1; j < odd.size(); ++ j) {
                            const Point &pi = graph.boundary[cps[odd[i]].contour_idx][cps[odd[i]].point_idx];
                            const Point &pj = graph.boundary[cps[odd[j]].contour_idx][cps[odd[j]].point_idx];
                            double d = (pj - pi).cast<double>().squaredNorm();
                            if (d < best_d) {
                                best_d = d;
                                best_i = i;
                                best_j = j;
                            }
                        }
                    sp_profile_count(&SPProfile::augment_pairs);
                    adjacency[odd[best_i]].emplace_back(edges.size());
                    adjacency[odd[best_j]].emplace_back(edges.size());
                    edges.push_back({ odd[best_i], odd[best_j], false, true, 0, 0, true, false });
                    // best_j > best_i: erase in this order to keep indices valid.
                    odd.erase(odd.begin() + best_j);
                    odd.erase(odd.begin() + best_i);
                }
            }
        }

        // Pass 4: extract Eulerian trails (Hierholzer) and materialize them into polylines.
        std::vector<size_t> cursor(n_vertices, 0);
        auto next_unused = [&adjacency, &edges, &cursor](size_t v) -> int {
            const std::vector<size_t> &lst = adjacency[v];
            size_t                    &cur = cursor[v];
            while (cur < lst.size() && (edges[lst[cur]].used || ! edges[lst[cur]].active))
                ++ cur;
            return cur < lst.size() ? int(lst[cur]) : -1;
        };
        auto vertex_point = [&graph, &cps](size_t v) -> const Point& {
            return graph.boundary[cps[v].contour_idx][cps[v].point_idx];
        };
        // Mouth-stitch limit for nearly-closed trails: ends this close get joined by one extruded
        // segment so the trail is emitted as a closed loop (seam freely placeable at export). A few
        // line spacings covers ends facing each other across a hole / rib corridor, which the defect
        // sliding above brings together but can never merge exactly (different contours).
        // Ginger (2026-08-29, caso di Davide - lightning ml=2 all'80%): una bocca residua lascia
        // il layer come path APERTO, e un path aperto si puo' entrare SOLO dai suoi due capi. Se
        // quei capi cadono lontano da dove arriva l'utensile, il cambio layer paga un travel
        // enorme: misurato sullo stool, bocca di 16.4mm -> 481mm di travel al layer 265, con i
        // layer vicini a 2.5mm. Su pellet il cordone e' quasi gratis mentre il travel costa
        // retract + z-hop + transizione ERS, quindi il tetto sale; sopra la soglia storica e'
        // bridge_valid a decidere (dentro l'isola, senza ricalcare cordoni gia' posati).
        const double stitch_free = 2.5 * line_w;
        const double stitch_max  = final_emission ? 8. * line_w : 0.;
        // Virtual edges are extruded (bridged) instead of split whenever physically sound. Up to
        // 1.5 line widths no check is needed: too short to lay more doubled bead than a legal gap
        // arc is allowed anyway. Beyond that the PHYSICAL rule applies (no length policy): the
        // bridge must stay inside the island and must not retrace an extruded fragment.
        const double bridge_free = final_emission ? 1.5 * line_w : 0.;
        size_t sp_bridged = 0;
        double sp_bridged_len = 0.;
        std::vector<Line> bridge_frag_lines;
        std::optional<AABBTreeLines::LinesDistancer<Line>> bridge_dist;
        // Ginger (2026-08-26, stool): a bridge between defects on the SAME contour must ride
        // the wall, never cut across the open interior - measured on the stool, the straight
        // defect-to-defect chord in the curved leg ran up to 60mm from either wall AND the
        // travel it was meant to replace survived anyway (paid twice). Different contours
        // (hole to outer wall) keep the old rule: there the interior between them is real
        // material and a crossing bead is anchor-like by nature.
        std::vector<Line> boundary_hug_lines;
        std::optional<AABBTreeLines::LinesDistancer<Line>> boundary_hug;
        auto bridge_hugs_boundary = [&](const Point &a, const Point &b) -> bool {
            if (! boundary_hug) {
                for (const Points &c : graph.boundary)
                    for (size_t i = 0; i < c.size(); ++ i)
                        boundary_hug_lines.emplace_back(c[i], c[(i + 1) % c.size()]);
                boundary_hug.emplace(boundary_hug_lines);
            }
            if (boundary_hug_lines.empty())
                return false;
            const Vec2d  v   = (b - a).cast<double>();
            const double len = v.norm();
            if (len <= 0.)
                return true;
            const Vec2d  dir  = v / len;
            const double step = 0.5 * line_w;
            for (double s = 0.5 * step; s < len; s += step) {
                const Point p((a.cast<double>() + dir * s).cast<coord_t>());
                if (std::abs(boundary_hug->distance_from_lines<false>(p)) > 2.0 * line_w)
                    return false;
            }
            return true;
        };
        auto bridge_valid = [&](const Point &a, const Point &b, bool same_contour) -> bool {
            if (! final_emission)
                return false;
            // Ginger (2026-08-27, schizzo di Davide): un ponte CORTO fra due difetti e' la
            // diagonale dello zigzag - trasversale ai chord (il no-retrace sotto lo garantisce),
            // dentro materia, scala anchor: e' il tratto che fonde i due trail del 4-flip in un
            // percorso unico (fino a ~20w: la Z della punta misura 34-62mm coi capi sul bordo). I ponti lunghi same-contour restano
            // vietati fuori dal bordo (i 294mm dello stool tagliavano la gamba in aria).
            const double jump_len = (b - a).cast<double>().norm();
            if (same_contour && jump_len > 22. * line_w && ! bridge_hugs_boundary(a, b))
                return false;
            // Ginger (2026-09-06, figure plate 3 di Davide): sulle isole lightning (wall_lining)
            // l'isola e' l'interno vuoto del pezzo e il contenimento non dice niente sul sostegno:
            // oltre la scala anchor OGNI ponte, su qualunque contorno, deve correre lungo il bordo
            // (misurate corde da 39-76 mm a 7-68 mm dal muro, 58-95% senza materiale sotto).
            if (wall_lining && jump_len > 3. * line_w && ! bridge_hugs_boundary(a, b))
                return false;
            const Vec2d  v   = (b - a).cast<double>();
            const double len = v.norm();
            if (len <= 0.)
                return true;
            {
                sp_profile_count(&SPProfile::clipper_calls);
                // Ginger (2026-08-29): contenimento sull'isola DILATATA di mezzo cordone.
                // island_region() sono i contorni verbatim, quindi un tratto che giace ESATTAMENTE
                // sul contorno (la rotaia fusa: capi proiettati sul bordo) e' un caso collineare
                // degenere e Clipper lo riporta di lunghezza zero - misurato su lightning ml=2
                // all'80%, una bocca di 16.4mm sul cordolo rifiutata con "dentro_isola=0%": il
                // layer restava aperto e il cambio layer pagava 481mm. Mezzo cordone e' quanto un
                // bead centrato sul contorno sporge davvero, e NON basta a scavalcare un vuoto:
                // i fori si stringono della stessa misura, quindi un ponte sopra un foro piu'
                // largo di una larghezza resta vietato (l'eccezione bridge_hugs_boundary provata
                // prima era troppo larga: 2 line width di tolleranza = fori fino a ~4w passavano).
                Lines  kept = intersection_ln(Line(a, b), island_region_grown());
                double tot  = 0.;
                for (const Line &l : kept)
                    tot += l.length();
                if (tot + SCALED_EPSILON < 0.999 * len)
                    return false;
            }
            if (! bridge_dist) {
                for (size_t i = 0; i < n_fragments; ++ i)
                    if (! standalone[i])
                        for (size_t k = 1; k < infill_ordered[i].size(); ++ k)
                            bridge_frag_lines.emplace_back(infill_ordered[i].points[k - 1], infill_ordered[i].points[k]);
                bridge_dist.emplace(bridge_frag_lines);
            }
            if (bridge_frag_lines.empty())
                return true;
            const Vec2d  dir     = v / len;
            const double step    = 0.5 * line_w;
            const double cos_par = 0.90630779; // cos 25deg
            double coinc = 0.;
            for (double s = 0.5 * step; s < len && coinc <= 1.5 * line_w; s += step) {
                const Point p((a.cast<double>() + dir * s).cast<coord_t>());
                const auto [d, idx, np] = bridge_dist->distance_from_lines_extra<false>(p);
                if (std::abs(d) < 0.8 * line_w) {
                    const Vec2d  t  = (bridge_frag_lines[size_t(idx)].b - bridge_frag_lines[size_t(idx)].a).cast<double>();
                    const double tn = t.norm();
                    if (tn > 0. && std::abs(dir.dot(t)) > cos_par * tn)
                        coinc += step;
                }
            }
            return coinc <= 1.5 * line_w;
        };
        auto run_trail = [&adjacency, &edges, &cps, &graph, &infill_ordered, &polylines_out, &next_unused, &vertex_point, stitch_free, stitch_max, bridge_free, &bridge_valid, &island_region_grown, &island_region_inset, &sp_bridged, &sp_bridged_len, &island_region, &island_tree, line_w, final_emission, hairpin_mult](size_t start) {
            std::vector<std::pair<size_t, int>> stack, trail; // (vertex, edge used to arrive)
            stack.emplace_back(start, -1);
            while (! stack.empty()) {
                std::pair<size_t, int> top = stack.back();
                int e = -1;
                // Ginger HAIRPIN (Davide, 2026-08-28): al capo del segmento raddoppiato,
                // accoppia gemello <-> il SUO chord: il doppio segmento si chiude su se
                // stesso a forcina (come la foglia della gorge) e la linea che prima veniva
                // incrociata dal tuffo del gemello tira dritta - un incrocio in meno.
                if (top.second >= 0) {
                    const SinglePathEdge &in = edges[size_t(top.second)];
                    const bool in_twin = in.is_virtual && in.v1 / 2 == in.v2 / 2;
                    const bool in_frag = ! in.is_virtual && ! in.is_gap;
                    if (in_twin || in_frag) {
                        for (size_t ei : adjacency[top.first]) {
                            const SinglePathEdge &cand = edges[ei];
                            const bool cand_twin = cand.is_virtual && cand.v1 / 2 == cand.v2 / 2;
                            const bool cand_frag = ! cand.is_virtual && ! cand.is_gap;
                            const bool is_partner = in.v1 / 2 == cand.v1 / 2 &&
                                                    ((in_twin && cand_frag) || (in_frag && cand_twin));
                            if (! is_partner)
                                continue;
                            if (cand.used || ! cand.active)
                                continue;
                            e = int(ei);
                            break;
                        }
                    }
                }
                if (e < 0)
                    e = next_unused(top.first);
                if (e < 0) {
                    trail.emplace_back(top);
                    stack.pop_back();
                } else {
                    edges[size_t(e)].used = true;
                    stack.emplace_back(edges[size_t(e)].v1 == top.first ? edges[size_t(e)].v2 : edges[size_t(e)].v1, e);
                }
            }
            if (trail.size() < 2)
                return;
            std::reverse(trail.begin(), trail.end());
            // Ginger (2026-08-30): a che distanza finiscono chord e gemello NEL PERCORSO EMESSO?
            if (final_emission && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr) {
                std::vector<int> frag_at(infill_ordered.size(), -1), twin_at(infill_ordered.size(), -1);
                for (size_t i = 1; i < trail.size(); ++ i) {
                    const SinglePathEdge &te = edges[size_t(trail[i].second)];
                    const size_t f = te.v1 / 2;
                    if (f >= frag_at.size())
                        continue;
                    if (te.is_virtual && te.v1 / 2 == te.v2 / 2)
                        twin_at[f] = int(i);
                    else if (! te.is_virtual && ! te.is_gap)
                        frag_at[f] = int(i);
                }
                for (size_t f = 0; f < twin_at.size(); ++ f)
                    if (twin_at[f] >= 0)
                        std::fprintf(stderr, "[SPHPD] z=%.1f frag=%zu pos_chord=%d pos_gemello=%d distanza=%d\n",
                                     s_sp_debug_z, f, frag_at[f], twin_at[f],
                                     frag_at[f] < 0 ? -9999 : twin_at[f] - frag_at[f]);
            }
            Polylines pieces;
            Polyline  pl;
            // Ginger FORCINA SIMMETRICA (2026-08-30, Davide): il raddoppio va CENTRATO sul
            // segmento del reticolo, non appoggiato da un lato. Con l'offset a una larghezza
            // piena il ritorno finiva 1w di lato (misurato al layer 10: capo a 4.5mm dalla
            // partenza) e la prosecuzione doveva rientrare tagliando l'andata - la spina.
            // Con due rotaie a mezza larghezza per parte l'interasse resta 1w ma l'asse della
            // coppia coincide con la linea del reticolo: i capi tornano sui vertici e, impilando
            // i layer, il lato scelto non sposta piu' la colonna di materiale. Stessa regola
            // della fusione dei wall: loop = d( P \ (rami (+) spacing/2) ).
            int   sym_twin_edge = -1;    // indice arco del gemello gia' pianificato
            Point  sym_p1, sym_p2, sym_p3, sym_p4;  // le due rotaie della forcina
            Vec2d  sym_n;                           // normale al chord, verso il lato d'ingresso
            // Ginger twin: span (idx_ta, idx_tb) dei dogleg emessi in pl - il post-pass sotto
            // rifila ~1w di percorso attorno ai vertici A/B cosi' la passata del gemello non
            // tocca il punto esatto gia' usato dalla passata del chord (la "rientranza").
            std::vector<std::pair<size_t, size_t>> dogleg_span;
            pl.points.emplace_back(vertex_point(trail.front().first));
            for (size_t i = 1; i < trail.size(); ++ i) {
                size_t                v_from = trail[i - 1].first;
                size_t                v_to   = trail[i].first;
                const SinglePathEdge &e      = edges[size_t(trail[i].second)];
                const size_t sp_dbg_before = pl.points.size();
                if (e.is_virtual) {
                    const double jump = (vertex_point(v_to) - vertex_point(v_from)).cast<double>().norm();
                    const bool same_contour = cps[v_from].contour_idx == cps[v_to].contour_idx;
                    // Ginger TWIN DOGLEG (il disegno di Davide): il virtual fra i DUE CAPI dello
                    // stesso frammento si estrude come RADDOPPIO del frammento - stub da 1w,
                    // gemello parallelo a 1w, stub di rientro. Il ponte dritto qui sarebbe
                    // collineare col frammento (retrace): il gemello e' il fianco fuso legale.
                    if (sym_twin_edge >= 0 && trail[i].second == sym_twin_edge) {
                        // chiusura della forcina simmetrica: giro in punta (gia' fatto da p2->p3)
                        // e rotaia di ritorno fino al vertice di partenza.
                        pl.points.emplace_back(sym_p3);
                        pl.points.emplace_back(sym_p4);
                        // Ginger (2026-08-30, Davide): NON si torna sul vertice. Con entrambi i
                        // monconi ancorati allo stesso punto i due cordoni si coprivano quasi del
                        // tutto e l'angolo veniva tirato verso l'asse della coppia: la spina che
                        // Davide vede alla giunzione. Lasciando il percorso su p4, la feature
                        // successiva riparte dal contorno subito dopo il vertice: un solo moncone
                        // al capo invece di due che convergono.
                        // ...tranne quando l'uscita incrocerebbe davvero la rotaia d'andata:
                        // li' il giro dal vertice costa un raccordo in piu' ma niente incrocio.
                        // Ginger (2026-08-30, Davide): la RIENTRANZA non deve restare. Qui si
                        // passa dal vertice solo quando serve a non incrociare (la prosecuzione
                        // riparte dal lato d'ingresso); a valle trim_notches toglie il dentino
                        // ovunque la scorciatoia non tagli il percorso - cosi' si ottengono sia
                        // zero incroci sia il minimo di tratti sotto la larghezza del cordone.
                        if (i + 1 < trail.size()) {
                            const Vec2d W = vertex_point(trail[i + 1].first).cast<double>();
                            const Vec2d A = vertex_point(v_to).cast<double>();
                            if (sym_n.dot(W - A) > 0.)
                                pl.points.emplace_back(vertex_point(v_to));
                        }
                        sym_twin_edge = -1;
                        ++ sp_bridged;
                        sp_bridged_len += (vertex_point(v_to) - vertex_point(v_from)).cast<double>().norm();
                        continue;
                    }
                    if (final_emission && v_from / 2 == v_to / 2) {
                        const Vec2d a2 = vertex_point(v_from).cast<double>();
                        const Vec2d b2 = vertex_point(v_to).cast<double>();
                        const Vec2d dv = b2 - a2;
                        const double dl = dv.norm();
                        // Ginger (2026-08-29, code review): il gemello e' rifilato di 1w a OGNI
                        // capo, quindi sotto 2w i due tagli si scavalcano e il segmento parte
                        // all'indietro - un tratto incrociato piu' lungo del chord da raddoppiare.
                        if (dl > 2.5 * line_w) {
                            const Vec2d np2(-dv.y() / dl, dv.x() / dl);
                            bool done = false;
                            const Vec2d u2 = dv / dl;
                            for (int sd = 0; sd < 2 && ! done; ++ sd) {
                                const Vec2d off = np2 * (sd == 0 ? line_w : -line_w);
                                // gemello RIFILATO di 1w ai capi: gli stub partono a ~45 gradi
                                // (chiusura a cuneo come i tip delle gorge della fusion) invece
                                // del gradino perpendicolare - che, dove la parete e' ortogonale
                                // al chord, ricalcava la lining appena stampata per ~1w.
                                const Point ta((a2 + off + u2 * line_w).cast<coord_t>());
                                const Point tb((b2 + off - u2 * line_w).cast<coord_t>());
                                Line best_piece(ta, tb);
                                double kept = 0.;
                                {
                                    sp_profile_count(&SPProfile::clipper_calls);
                                    for (const Line &l : intersection_ln(Line(ta, tb), island_region()))
                                        if (l.length() > kept) { kept = l.length(); best_piece = l; }
                                }
                                if (kept + SCALED_EPSILON < 0.6 * dl)
                                    continue; // niente corridoio per il gemello
                                // orienta il pezzo tenuto nel verso ta->tb
                                if ((best_piece.a - ta).cast<double>().norm() > (best_piece.b - ta).cast<double>().norm())
                                    std::swap(best_piece.a, best_piece.b);
                                // Ginger (2026-08-29, code review): dalla clip esce SOLO il tratto
                                // centrale; i due stub (v_from->a e b->v_to) non passano da nessun
                                // test. Se il pezzo tenuto e' un frammento centrale - il gemello
                                // esce dall'isola vicino a un capo - quegli stub sarebbero cordone
                                // non validato fuori dal pezzo. Si accetta solo se il pezzo tenuto
                                // arriva fino a entrambi gli estremi rifilati.
                                if ((best_piece.a - ta).cast<double>().norm() > 1.5 * line_w ||
                                    (best_piece.b - tb).cast<double>().norm() > 1.5 * line_w)
                                    continue;
                                dogleg_span.emplace_back(pl.points.size(), pl.points.size() + 1);
                                pl.points.emplace_back(best_piece.a);
                                pl.points.emplace_back(best_piece.b);
                                pl.points.emplace_back(vertex_point(v_to));
                                ++ sp_bridged;
                                sp_bridged_len += kept + 2. * line_w;
                                done = true;
                            }
                            if (done)
                                continue;
                        }
                    }
                    const bool ok_bridge = jump <= bridge_free || bridge_valid(vertex_point(v_from), vertex_point(v_to), same_contour);
                    if (::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                        std::fprintf(stderr, "[SPVIRT] z=%.1f jump=%.1fmm same=%d bridge=%d (%.1f,%.1f)->(%.1f,%.1f)\n",
                                     s_sp_debug_z, jump * SCALING_FACTOR, int(same_contour), int(ok_bridge),
                                     vertex_point(v_from).x() * SCALING_FACTOR, vertex_point(v_from).y() * SCALING_FACTOR,
                                     vertex_point(v_to).x() * SCALING_FACTOR, vertex_point(v_to).y() * SCALING_FACTOR);
                    if (ok_bridge) {
                        // Bridge: extrude across the split instead of traveling (a hop costs a
                        // retract/wipe cycle and an ERS transition; the bead costs nothing on
                        // pellet). Also the only way to join defects on DIFFERENT contours,
                        // which no gap arc can ever connect.
                        pl.points.emplace_back(vertex_point(v_to));
                        ++ sp_bridged;
                        sp_bridged_len += jump;
                    } else {
                        // Trail split point: never extruded, the printer travels here.
                        if (pl.size() > 1) {
                            // Ginger (2026-09-04): trim_notches + offset_retracing_shorts erano
                            // chiamate DUE volte di seguito (righe duplicate): la seconda passata
                            // costava un altro O(n^2) senza cambiare nulla.
                            {
                                SPTimer sp_timer_trim_(SPProfile::phEmitTrims);
                                trim_doglegs(pl, dogleg_span, line_w);
                                trim_notches(pl, line_w);
                            }
                            {
                                SPTimer sp_timer_ors_(SPProfile::phEmitRetraceShorts);
                                // Sonda (2026-09-04): GINGER_SP_NO_ORS=1 salta lo spostamento dei tratti corti.
                                static const bool no_ors = ::getenv("GINGER_SP_NO_ORS") != nullptr;
                                if (! no_ors)
                                    offset_retracing_shorts(pl, line_w, island_region(), island_tree());
                            }
                            pieces.emplace_back(std::move(pl));
                        }
                        dogleg_span.clear();
                        pl = Polyline();
                        pl.points.emplace_back(vertex_point(v_to));
                    }
                } else if (e.is_gap)
                    single_path_append_arc(pl.points, graph.boundary[e.contour_idx],
                                           cps[v_from].point_idx, cps[v_to].point_idx, /* forward */ v_from == e.v1);
                // (diagnostica sotto)
                else {
                    const Polyline &frag = infill_ordered[v_from / 2];
                    // Il gemello di questo chord e' l'arco immediatamente successivo? (misurato:
                    // lo e' sempre, 270 su 270 - la preferenza a forcina funziona). Allora la
                    // coppia si emette qui, centrata: rotaia di andata a -w/2, giro, ritorno a +w/2.
                    bool sym = false;
                    if ((final_emission || hairpin_mult > 1) && i + 1 < trail.size()) {
                        const SinglePathEdge &nx = edges[size_t(trail[i + 1].second)];
                        if (nx.is_virtual && nx.v1 / 2 == nx.v2 / 2 && nx.v1 / 2 == v_from / 2) {
                            const Vec2d A = vertex_point(v_from).cast<double>();
                            const Vec2d B = vertex_point(v_to).cast<double>();
                            const Vec2d dv = B - A;
                            const double dl = dv.norm();
                            // solo su un chord dritto: la rotaia e' un segmento, non un offset di polilinea
                            const bool straight = frag.length() <= 1.02 * dl + SCALED_EPSILON;
                            if (dl > 2.5 * line_w && straight) {
                                const Vec2d u = dv / dl, nrm(-u.y(), u.x());
                                const double h = 0.5 * line_w * (final_emission ? 1. : double(hairpin_mult));
                                // Capi a cuneo (45 gradi): la traversina perpendicolare provata
                                // il 2026-08-30 toglieva sovrapposizione ma faceva incrociare la
                                // prosecuzione con il fianco (pulite 270 -> 51). Il cuneo non
                                // incrocia; per non farne una SPINA il percorso non torna sul
                                // vertice a fine forcina - vedi la chiusura piu' sotto.
                                // Ginger (2026-08-30, Davide): il LATO della rotaia d'andata non
                                // e' libero - deve essere quello da cui il percorso ARRIVA. Se si
                                // entra dal lato sbagliato bisogna scavalcare l'altra rotaia, ed
                                // e' li' che nasce l'incrocio (misurato: 82 layer su 277). Si
                                // legge la direzione d'arrivo dall'ultimo tratto gia' emesso.
                                double sgn = 0.;
                                if (pl.points.size() >= 2) {
                                    const Vec2d prev = pl.points[pl.points.size() - 2].cast<double>();
                                    const double side = nrm.dot(prev - A);
                                    if (std::abs(side) > 0.05 * line_w)
                                        sgn = side > 0. ? 1. : -1.;
                                }
                                if (sgn == 0.)
                                    sgn = 1.;
                                const Vec2d nh = nrm * (h * sgn);
                                Point p1((A + u * h + nh).cast<coord_t>());
                                Point p2((B - u * h + nh).cast<coord_t>());
                                Point p3((B - u * h - nh).cast<coord_t>());
                                Point p4((A + u * h - nh).cast<coord_t>());
                                // ogni rotaia si RITAGLIA nella regione erosa: si ferma da sola a un
                                // interasse pieno dal cordone che fodera il muro, a tutti e due i capi.
                                auto rail_clip = [&](Point &x, Point &y) -> bool {
                                    sp_profile_count(&SPProfile::clipper_calls);
                                    double best = 0.; Line keep(x, y);
                                    for (const Line &l : intersection_ln(Line(x, y), island_region_inset()))
                                        if (l.length() > best) { best = l.length(); keep = l; }
                                    if (best + SCALED_EPSILON < 0.5 * (y - x).cast<double>().norm())
                                        return false;             // corridoio troppo corto: niente raddoppio
                                    if ((keep.a - x).cast<double>().norm() > (keep.b - x).cast<double>().norm())
                                        std::swap(keep.a, keep.b);
                                    x = keep.a; y = keep.b;
                                    return true;
                                };
                                Point q1 = p1, q2 = p2, q3 = p3, q4 = p4;
                                if (rail_clip(q1, q2) && rail_clip(q4, q3)) {
                                    p1 = q1; p2 = q2; p3 = q3; p4 = q4;
                                    pl.points.emplace_back(p1);
                                    pl.points.emplace_back(p2);
                                    sym_twin_edge = trail[i + 1].second;
                                    sym_p1 = p1; sym_p2 = p2; sym_p3 = p3; sym_p4 = p4;
                                    sym_n = nrm * sgn;
                                    sym = true;
                                }
                            }
                        }
                    }
                    if (! sym) {
                        if ((v_from & 1) == 0)
                            pl.points.insert(pl.points.end(), frag.points.begin() + 1, frag.points.end());
                        else
                            pl.points.insert(pl.points.end(), frag.points.rbegin() + 1, frag.points.rend());
                    }
                }
                // Ginger (2026-08-31): da dove esce un tratto LUNGO? Serve a distinguere il
                // pattern dalle nostre connessioni quando compaiono cordoni in aria.
                if (final_emission && ::getenv("GINGER_SP_LONG") != nullptr && sp_dbg_before > 0)
                    for (size_t q = sp_dbg_before; q < pl.points.size(); ++ q) {
                        const double d = (pl.points[q] - pl.points[q - 1]).cast<double>().norm();
                        if (d > 30. * line_w)
                            std::fprintf(stderr, "[SPLONG] z=%.1f %.1fmm tipo=%s (%.1f,%.1f)->(%.1f,%.1f)\n",
                                         s_sp_debug_z, d * SCALING_FACTOR,
                                         e.is_virtual ? "virtual" : (e.is_gap ? "arco" : "frammento"),
                                         pl.points[q - 1].x() * SCALING_FACTOR, pl.points[q - 1].y() * SCALING_FACTOR,
                                         pl.points[q].x() * SCALING_FACTOR, pl.points[q].y() * SCALING_FACTOR);
                    }
                // Sonda (2026-09-04 notte): GINGER_SP_TRAIL=<z> stampa OGNI lato del cammino di quel
                // layer (anche nella passata intermedia) con i punti che ha aggiunto al percorso.
                {
                    static const double trail_z = [] { const char *v = ::getenv("GINGER_SP_TRAIL"); return v ? ::atof(v) : -1.; }();
                    if (trail_z >= 0. && std::abs(s_sp_debug_z - trail_z) < 0.05) {
                        std::fprintf(stderr, "[SPTRAIL] z=%.1f finale=%d i=%zu tipo=%s v=%zu->%zu (%.1f,%.1f)->(%.1f,%.1f) punti+%zu:",
                                     s_sp_debug_z, int(final_emission), i,
                                     e.is_virtual ? (e.v1 / 2 == e.v2 / 2 ? "gemello" : "ponte") : (e.is_gap ? "arco" : "frammento"),
                                     v_from, v_to,
                                     vertex_point(v_from).x() * SCALING_FACTOR, vertex_point(v_from).y() * SCALING_FACTOR,
                                     vertex_point(v_to).x() * SCALING_FACTOR, vertex_point(v_to).y() * SCALING_FACTOR,
                                     pl.points.size() - std::min(sp_dbg_before, pl.points.size()));
                        for (size_t q = std::min(sp_dbg_before, pl.points.size()); q < pl.points.size(); ++ q)
                            std::fprintf(stderr, " %.1f,%.1f", pl.points[q].x() * SCALING_FACTOR, pl.points[q].y() * SCALING_FACTOR);
                        std::fprintf(stderr, "\n");
                    }
                }
            }
            if (pl.size() > 1) {
                trim_doglegs(pl, dogleg_span, line_w);
                pieces.emplace_back(std::move(pl));
            }
            dogleg_span.clear();
            // The circuit starts at an arbitrary vertex: when it was split by virtual edges, the first
            // and the last piece are the two halves of one and the same trail - join them back.
            if (pieces.size() > 1 && pieces.front().points.front() == pieces.back().points.back()) {
                pieces.back().points.insert(pieces.back().points.end(), pieces.front().points.begin() + 1, pieces.front().points.end());
                pieces.front() = std::move(pieces.back());
                pieces.pop_back();
            }
            // Close a nearly-closed piece: extrude one short segment across the mouth so the polyline
            // is closed and gets emitted as an ExtrusionLoop downstream - the G-code generator then
            // starts this whole trail wherever the toolhead arrives (a fixed pair of open ends was the
            // single biggest source of long, arrival-independent travels on the real part).
            if (stitch_max > 0.) {
                const bool sp_debug = ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr;
                for (Polyline &piece : pieces)
                    if (piece.size() > 2 && piece.points.front() != piece.points.back()) {
                        const double mouth = (piece.points.back() - piece.points.front()).cast<double>().norm();
                        const bool   ok    = mouth <= stitch_free ||
                                             (mouth <= stitch_max &&
                                              bridge_valid(piece.points.back(), piece.points.front(), true));
                        if (ok)
                            piece.points.emplace_back(piece.points.front());
                        else if (sp_debug) {
                            double inside = 0.;
                            for (const Line &l : intersection_ln(Line(piece.points.back(), piece.points.front()), island_region()))
                                inside += l.length();
                            std::fprintf(stderr, "[SPOPEN] mouth=%.1fmm len=%.1fmm max=%.1fmm dentro_isola=%.0f%%\n",
                                         mouth * SCALING_FACTOR, piece.length() * SCALING_FACTOR,
                                         stitch_max * SCALING_FACTOR,
                                         mouth > 0. ? 100. * inside / mouth : 0.);
                        }
                    }
            }
            append(polylines_out, std::move(pieces));
        };
        // After the Euler augmentation every component is a circuit; any vertex with unused edges may
        // start it. A circuit containing k virtual edges materializes into k open trails.
        {
            SPTimer sp_timer_(SPProfile::phHierholzerEmit);
            for (size_t v = 0; v < n_vertices; ++ v)
                if (! standalone[v / 2] && next_unused(v) >= 0)
                    run_trail(v);
        }
        if (sp_bridged > 0 && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
            std::fprintf(stderr, "[SPBRIDGE] bridged=%zu total=%.1fmm\n", sp_bridged, sp_bridged_len * SCALING_FACTOR);
    }

    // Emit the fragments that could not take part in the graph.
    for (size_t i = 0; i < n_fragments; ++ i)
        if (standalone[i] && infill_ordered[i].size() > 1)
            polylines_out.emplace_back(std::move(infill_ordered[i]));

    // Close-range weld of the emitted pieces (splice, per Davide). A residual closed loop next to
    // another piece costs two chainer hops per layer (enter at the free seam, hop back out); welding
    // it in costs two extruded links instead. Link budget 2.5 line widths: below that the doubled
    // stretch where the diverging links leave the shared junction stays within the coincidence the
    // blocked rule already tolerates on a legal gap arc.
    if (final_emission && polylines_out.size() - out_begin > 1) {
        SPTimer sp_timer_(SPProfile::phJoinWeld);
        Polylines tail(std::make_move_iterator(polylines_out.begin() + out_begin),
                       std::make_move_iterator(polylines_out.end()));
        polylines_out.erase(polylines_out.begin() + out_begin, polylines_out.end());
        const size_t before_join = tail.size();
        // Join OPEN pieces whose ends nearly touch: a trail split re-emitted as two pieces sharing
        // an almost-exact endpoint otherwise survives as a sub-bead travel move. The joint segment
        // is extruded; 1.5 line widths keeps it inside the tolerated coincidence.
        const double join_max2 = (1.5 * line_w) * (1.5 * line_w);
        for (bool joined = true; joined; ) {
            joined = false;
            for (size_t i = 0; i < tail.size() && ! joined; ++ i) {
                Polyline &a = tail[i];
                if (a.size() < 2 || a.points.front() == a.points.back())
                    continue;
                for (size_t j = i + 1; j < tail.size(); ++ j) {
                    Polyline &b = tail[j];
                    if (b.size() < 2 || b.points.front() == b.points.back())
                        continue;
                    const double d_bf = (a.points.back()  - b.points.front()).cast<double>().squaredNorm();
                    const double d_bb = (a.points.back()  - b.points.back()).cast<double>().squaredNorm();
                    const double d_ff = (a.points.front() - b.points.front()).cast<double>().squaredNorm();
                    const double d_fb = (a.points.front() - b.points.back()).cast<double>().squaredNorm();
                    const double dmin = std::min(std::min(d_bf, d_bb), std::min(d_ff, d_fb));
                    if (dmin > join_max2)
                        continue;
                    if      (dmin == d_bb) b.reverse();
                    else if (dmin == d_ff) a.reverse();
                    else if (dmin == d_fb) { a.reverse(); b.reverse(); }
                    a.points.insert(a.points.end(),
                                    a.points.back() == b.points.front() ? b.points.begin() + 1 : b.points.begin(),
                                    b.points.end());
                    tail.erase(tail.begin() + j);
                    joined = true;
                    break;
                }
            }
        }
        // Weld residual pieces into the walk under the physical rule only (no length policy):
        // the search is bounded by the island extent, acceptance by inside-island + no-retrace.
        const size_t before_weld = tail.size();
        BoundingBox  bb;
        for (const Polygon &p : island_region())
            bb.merge(get_extents(p));
        const double search_reach = std::max((bb.max - bb.min).cast<double>().norm(), 10. * line_w);
        single_path_splice_loops(tail, search_reach, line_w, &island_region());
        if (tail.size() != before_join && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
            std::fprintf(stderr, "[SPWELD] pieces %zu -> %zu (join %zu, weld %zu)\n",
                         before_join, tail.size(), before_join - before_weld, before_weld - tail.size());
        append(polylines_out, std::move(tail));
    }
}

void Fill::connect_infill(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params)
{
	assert(! infill_ordered.empty());
    assert(params.anchor_length     >= 0.);
    assert(params.anchor_length_max >= 0.01f);
    assert(params.anchor_length_max >= params.anchor_length);
    double anchor_length     = scale_(params.anchor_length);
    double anchor_length_max = scale_(params.anchor_length_max);

#if 0
    append(polylines_out, infill_ordered);
    return;
#endif

    // Cura-style single-path infill: multiline_fill() produces closed rings whose seam vertex can fall
    // inside the fill surface. intersection_pl() then splits such a ring into two open fragments that meet
    // at the seam - an interior point which can never be projected onto the boundary graph below, leaving
    // the fragments unconnectable. Stitch fragments sharing an exact endpoint back together first; this is
    // always valid (no travel, no extra extrusion) wherever the shared point lies.
    if (params.connect_polygons && infill_ordered.size() > 1) {
        for (bool stitched = true; stitched; ) {
            stitched = false;
            for (size_t i = 0; i < infill_ordered.size() && ! stitched; ++ i) {
                Polyline &a = infill_ordered[i];
                if (a.empty() || a.points.front() == a.points.back())
                    continue;
                for (size_t j = i + 1; j < infill_ordered.size(); ++ j) {
                    Polyline &b = infill_ordered[j];
                    if (b.empty() || b.points.front() == b.points.back())
                        continue;
                    if      (a.points.back()  == b.points.front()) {}
                    else if (a.points.back()  == b.points.back())  b.reverse();
                    else if (a.points.front() == b.points.front()) a.reverse();
                    else if (a.points.front() == b.points.back())  { a.reverse(); b.reverse(); }
                    else continue;
                    a.points.insert(a.points.end(), b.points.begin() + 1, b.points.end());
                    b.points.clear();
                    stitched = true;
                    break;
                }
            }
        }
        infill_ordered.erase(std::remove_if(infill_ordered.begin(), infill_ordered.end(), [](const Polyline &pl) { return pl.empty(); }), infill_ordered.end());
        if (infill_ordered.empty())
            return;
    }

    // Deviate a fill-line stretch that grazes the boundary (Davide's green line): a stretch running
    // nearly tangent to the contour inside the collision distance makes gap_blocked veto the whole
    // arc under it - on the H part the only arcs that could weld the leg cells into the serpentine
    // (a 157mm scanline tangent to each leg fillet for ~27mm). Re-route just that stretch to sit
    // exactly one line width off the boundary: bead beside bead, the arc becomes legal, and the
    // endpoints stay put so the boundary graph is untouched. Interior stretches only - line ends
    // legitimately land on the contour. NOT under wall lining (lightning): there a wall-hugging
    // stretch is the PRODUCT - the racetrack lining is the "second wall" fused to the perimeter -
    // while on scanline patterns it is a geometric accident. Same signature, opposite meaning.
    if (params.connect_polygons && ! params.sparse_wall_lining) {
        const double line_w = params.flow.scaled_width() > 0 ? double(params.flow.scaled_width()) : scale_(spacing);
        Lines bnd;
        for (const Polygon *p : boundary_src)
            append(bnd, p->lines());
        if (! bnd.empty() && line_w > 0.) {
            AABBTreeLines::LinesDistancer<Line> wall(bnd);
            // Ginger (2026-10-29, matrice multiline sullo stool): nel passaggio intermedio del
            // connect-before-multiply questa e' una centerline che multiline_fill allarga a ml cordoni.
            // Un tratto a UN cordone dalla camminata di bordo diventava, allargato, un binario sopra il
            // binario interno della camminata (cubic ml2 layer 186: 66 mm a 0.36 mm). Due tratti
            // paralleli si allargano senza sovrapporsi solo se distano ml cordoni: la soglia e la
            // destinazione scalano con ml. A ml == 1 e nell'emissione finale non cambia niente.
            const double ml_k      = params.multiline_intermediate ? double(std::max(1, params.multiline)) : 1.;
            const double d_trip    = (ml_k - 0.2) * line_w; // the gap_blocked collision distance (0.8 bead at ml 1)
            const double d_target  = ml_k * line_w;         // deviated stretch: ml beads off the wall
            const double end_guard = 2.0 * line_w;
            const double scan_step = 0.5 * line_w;
            const double min_run   = 1.5 * line_w;  // the gap_blocked coincidence threshold
            auto point_at = [](const Polyline &pl, double s) -> Point {
                for (size_t i = 0; i + 1 < pl.size(); ++ i) {
                    const double l = (pl.points[i + 1] - pl.points[i]).cast<double>().norm();
                    if (s <= l || i + 2 == pl.size()) {
                        const double t = l > 0. ? std::min(1., s / l) : 0.;
                        return Point((pl.points[i].cast<double>() * (1. - t) + pl.points[i + 1].cast<double>() * t).cast<coord_t>());
                    }
                    s -= l;
                }
                return pl.points.back();
            };
            // Direction of the polyline SEGMENT containing arc length s - same walk as point_at.
            // The riding test must compare segment vs segment (as gap_blocked does): a forward
            // difference taken across a pattern corner points into the next flank and would break
            // a legitimate grazing run right where the trapezoid wave folds.
            auto seg_dir_at = [](const Polyline &pl, double s) -> Vec2d {
                for (size_t i = 0; i + 1 < pl.size(); ++ i) {
                    const Vec2d  v = (pl.points[i + 1] - pl.points[i]).cast<double>();
                    const double l = v.norm();
                    if (s <= l || i + 2 == pl.size())
                        return v;
                    s -= l;
                }
                return Vec2d(0., 0.);
            };
            size_t sp_deviated = 0;
            for (Polyline &pl : infill_ordered) {
                if (pl.size() < 2)
                    continue;
                const double len = pl.length();
                if (len <= 2. * end_guard + min_run)
                    continue;
                // Scan the interior for grazing runs. Same riding metric as gap_blocked: a
                // sample counts only when the line also runs PARALLEL (<25deg) to the projected
                // boundary segment - an angled near-miss (a concave spike reaching toward the
                // line) is not a graze and must not trigger a reroute.
                std::vector<std::pair<double, double>> runs;
                double run_start = -1.;
                for (double s = end_guard; s <= len - end_guard + 0.5 * scan_step; s += scan_step) {
                    const Point q = point_at(pl, s);
                    const auto [d, li, np] = wall.distance_from_lines_extra<false>(q);
                    bool grazing = std::abs(d) < d_trip;
                    if (grazing) {
                        const Line  &bl = bnd[size_t(li)];
                        const Vec2d  bt = (bl.b - bl.a).cast<double>();
                        const Vec2d  ct = seg_dir_at(pl, s);
                        const double bn = bt.norm(), cn = ct.norm();
                        grazing = bn > 0. && cn > 0. && std::abs(ct.dot(bt)) > 0.90630779 * bn * cn; // cos 25deg
                    }
                    if (grazing) {
                        if (run_start < 0.)
                            run_start = s;
                    } else if (run_start >= 0.) {
                        if (s - run_start > min_run)
                            runs.emplace_back(run_start, s);
                        run_start = -1.;
                    }
                }
                if (run_start >= 0. && len - end_guard - run_start > min_run)
                    runs.emplace_back(run_start, len - end_guard);
                // Ginger (2026-09-05, Davide): un tratto radente che ARRIVA alla guardia di un capo
                // non e' una tangenza, e' la riga che sta finendo sul contorno con un angolo
                // stretto (stool: riga a 45 gradi su parete a 57, 12 gradi di convergenza).
                // Spostarlo faceva una gobba di 1.5 mm che poi rientrava sul capo intoccabile
                // (21 layer su 277, 39 righe). La tangenza vera - la scanlinea sul raccordo
                // della sezione H - sta nel mezzo della riga e resta trattata.
                static const bool graze_ends = ::getenv("GINGER_SP_GRAZE_ENDS") != nullptr; // sonda A/B: comportamento vecchio
                if (! graze_ends)
                    runs.erase(std::remove_if(runs.begin(), runs.end(), [&](const std::pair<double, double> &r) {
                        return r.first <= end_guard + 0.5 * scan_step || r.second >= len - end_guard - 0.5 * scan_step;
                    }), runs.end());
                if (runs.empty())
                    continue;
                // Compute the replacement points per run - the offset direction comes from the
                // projected boundary SEGMENT's left normal (material is always to the left of a
                // Slic3r contour/hole), which stays stable at distance ~0 where the
                // point-to-projection direction does not - and validate them against the OTHER
                // fill lines: at high densities the deviated stretch could land on the next
                // scanline. A colliding run keeps its original geometry (its arc simply stays
                // blocked, exactly as before this pass existed).
                std::vector<Points> repl(runs.size());
                {
                    std::vector<Line> other_lines;
                    for (const Polyline &pl2 : infill_ordered)
                        if (&pl2 != &pl)
                            for (size_t i2 = 0; i2 + 1 < pl2.size(); ++ i2)
                                other_lines.emplace_back(pl2.points[i2], pl2.points[i2 + 1]);
                    std::optional<AABBTreeLines::LinesDistancer<Line>> others;
                    if (! other_lines.empty())
                        others.emplace(other_lines);
                    for (size_t r = 0; r < runs.size(); ++ r) {
                        double coinc = 0.; // parallel-coincident stretch vs the other fill lines
                        bool   neck  = false;
                        for (double s = runs[r].first; s <= runs[r].second + 1e-9 && coinc <= 1.5 * line_w && ! neck; s += scan_step) {
                            const Point  q = point_at(pl, std::min(s, runs[r].second));
                            const auto [d, li, np] = wall.distance_from_lines_extra<false>(q);
                            const Line  &bl  = bnd[size_t(li)];
                            Vec2d        dir = (bl.b - bl.a).cast<double>();
                            const double dn  = dir.norm();
                            if (dn <= 0.)
                                continue;
                            const Vec2d nrm(-dir.y() / dn, dir.x() / dn); // left normal = inward
                            const Point dev((Vec2d(np.x(), np.y()) + nrm * d_target).cast<coord_t>());
                            // Ginger (2026-10-30, verifica su figure cubic ml3): a ml cordoni lo
                            // spostamento e' grande (5.7 mm) e in un collo stretto il punto finiva
                            // oltre il bordo opposto; senza ritaglio finale il nastro allargato usciva
                            // dal muro esterno (layer 37: 2.3 mm). Il bordo qui e' gia' la superficie
                            // ristretta di mezzo nastro: basta che il punto spostato stia dentro,
                            // altrimenti il tratto resta com'era. Non serve di piu': chiedere anche
                            // distanza dagli altri tratti di bordo scartava deviazioni buone e il
                            // connect cambiava giro (stool cubic ml3 layer 80: +45% di sparse).
                            if (params.multiline_intermediate && wall.distance_from_lines<true>(dev) > - 0.1 * line_w)
                                neck = true;
                            if (others) {
                                // Same physical rule as everywhere else: only RIDING another line
                                // is a collision - parallel (<25deg) closer than 0.8 bead for more
                                // than 1.5 bead accumulated. Passing near a chord end at an angle
                                // is the normal neighborhood of the fillet and must not veto.
                                const auto [od, oi, onp] = others->distance_from_lines_extra<false>(dev);
                                if (std::abs(od) < d_trip) {
                                    const Line  &ol = (*others).get_line(size_t(oi));
                                    const Vec2d  ot = (ol.b - ol.a).cast<double>();
                                    const double on = ot.norm();
                                    if (on > 0. && std::abs(dir.dot(ot)) > 0.90630779 * dn * on) // cos 25deg
                                        coinc += scan_step;
                                }
                            }
                            if (repl[r].empty() || (dev - repl[r].back()).cast<double>().norm() > 0.2 * line_w)
                                repl[r].emplace_back(dev);
                        }
                        if (coinc > 1.5 * line_w || neck)
                            repl[r].clear(); // would ride another line or leave the region: keep the original geometry
                    }
                }
                {
                    std::vector<std::pair<double, double>> keep;
                    std::vector<Points>                    keep_repl;
                    for (size_t r = 0; r < runs.size(); ++ r)
                        if (! repl[r].empty()) {
                            keep.emplace_back(runs[r]);
                            keep_repl.emplace_back(std::move(repl[r]));
                        }
                    runs = std::move(keep);
                    repl = std::move(keep_repl);
                }
                if (runs.empty())
                    continue;
                // Rebuild: original vertices outside the runs, the precomputed points inside.
                Points  out;
                out.reserve(pl.size() + runs.size() * 32);
                double  acc = 0.;
                size_t  ri  = 0;
                bool    ri_emitted = false;
                out.emplace_back(pl.points.front());
                for (size_t i = 0; i + 1 < pl.size(); ++ i) {
                    const double l = (pl.points[i + 1] - pl.points[i]).cast<double>().norm();
                    const double s1 = acc + l;
                    while (ri < runs.size() && runs[ri].first < s1) {
                        if (! ri_emitted) {
                            for (const Point &dev : repl[ri])
                                if (out.empty() || (dev - out.back()).cast<double>().norm() > 0.2 * line_w)
                                    out.emplace_back(dev);
                            ri_emitted = true;
                        }
                        if (runs[ri].second <= s1 + 1e-9) {
                            ++ ri;
                            ri_emitted = false;
                        } else
                            break;
                    }
                    const bool inside_run = ri < runs.size() && runs[ri].first <= s1 && runs[ri].second >= s1;
                    if (! inside_run && (pl.points[i + 1] - out.back()).cast<double>().norm() > 0.)
                        out.emplace_back(pl.points[i + 1]);
                    acc = s1;
                }
                if (out.back() != pl.points.back())
                    out.emplace_back(pl.points.back());
                if (out.size() >= 2) {
                    pl.points = std::move(out);
                    ++ sp_deviated;
                }
            }
            if (sp_deviated > 0 && ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr)
                std::fprintf(stderr, "[SPDEVIATE] lines=%zu\n", sp_deviated);
        }
    }

    if (params.connect_polygons) {
        // Cura-style single-path infill: dedicated Eulerian-trail connector, replaces the greedy
        // anchor-based machinery below entirely.
        //
        // Ginger CROSSING-WEAVE (idea di Davide, 2026-08-27): quando le due fasi alternanti della
        // serpentina restano SCONNESSE (comps >= 2 -> bocca fissa, travel d'arrivo a ogni salto di
        // modo), la connettivita' che manca al bordo c'e' gia' IN MEZZO: i chord delle due famiglie
        // del grid si INCROCIANO. Un incrocio e' un vertice di grado 4 - pari - quindi aprire le
        // due linee nel punto di incrocio e scambiare le continuazioni (la X diventa due gomiti che
        // si baciano) unisce le componenti senza toccare la parita': circuito chiuso, zero
        // materiale extra, zero travel. L'intreccio si fa sull'incrocio PIU' VICINO alla bocca e
        // si ritenta il connettore da zero (le proiezioni e il grafo dipendono dall'accoppiamento).
        const double line_w_arg = params.flow.scaled_width() > 0 ? double(params.flow.scaled_width()) : scale_(spacing);
        const bool   sp_debug   = ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr;
        auto seg_isect = [](const Point &a, const Point &b, const Point &c, const Point &d, Point &out) -> bool {
            const Vec2d r = (b - a).cast<double>(), s = (d - c).cast<double>();
            const double den = r.x() * s.y() - r.y() * s.x();
            if (std::abs(den) < 1e-9 * std::max(1., r.norm() * s.norm()))
                return false; // paralleli
            const Vec2d ac = (c - a).cast<double>();
            const double t = (ac.x() * s.y() - ac.y() * s.x()) / den;
            const double u = (ac.x() * r.y() - ac.y() * r.x()) / den;
            const double e = 0.02; // margine dagli estremi: un tocco d'estremita' non e' un incrocio
            if (t <= e || t >= 1. - e || u <= e || u >= 1. - e)
                return false;
            out = Point((a.cast<double>() + r * t).cast<coord_t>());
            return true;
        };
        for (int weave_round = 0; ; ++ weave_round) {
            Polylines        attempt = infill_ordered; // il connettore consuma i frammenti
            Polylines        out_tmp;
            std::vector<int> comp_of;
            Point            mouth_mid;
            bool             mouth_valid = false;
            BoundaryInfillGraph graph = create_boundary_infill_graph(attempt, boundary_src, bbox, spacing, params.connect_polygons);
            connect_infill_single_path(std::move(attempt), graph, spacing, out_tmp, ! params.multiline_intermediate,
                                       line_w_arg, double(scale_(params.anchor_length_max)),
                                       params.sparse_wall_lining, &comp_of, &mouth_mid, &mouth_valid,
                                       nullptr, params.prev_cover,
                                       // forcina nella passata intermedia: PROVATA e disattivata (2026-09-04 sera):
                                       // a ml=2 le 4 rotaie non stanno nella punta della gamba (rail_clip
                                       // fallisce) e altrove ha raddoppiato i salti (241 -> 470). Resta 1.
                                       1);
            bool multi = false;
            for (size_t i = 0; i < comp_of.size() && ! multi; ++ i)
                for (size_t j = i + 1; j < comp_of.size() && ! multi; ++ j)
                    multi = comp_of[i] >= 0 && comp_of[j] >= 0 && comp_of[i] != comp_of[j];
            if (! multi || weave_round >= 4) {
                append(polylines_out, std::move(out_tmp));
                return;
            }
            // Cerca l'incrocio fra frammenti di componenti diverse piu' vicino alla bocca
            // (o al centro dell'isola quando la bocca non c'e').
            Point ref = mouth_valid ? mouth_mid : Point(bbox.center());
            double best_d2 = std::numeric_limits<double>::max();
            size_t bi = 0, bj = 0, bsi = 0, bsj = 0;
            Point  bp;
            bool   found = false;
            for (size_t i = 0; i < infill_ordered.size(); ++ i) {
                if (i >= comp_of.size() || comp_of[i] < 0)
                    continue;
                for (size_t j = i + 1; j < infill_ordered.size(); ++ j) {
                    if (j >= comp_of.size() || comp_of[j] < 0 || comp_of[i] == comp_of[j])
                        continue;
                    const Points &A = infill_ordered[i].points;
                    const Points &B = infill_ordered[j].points;
                    for (size_t si = 0; si + 1 < A.size(); ++ si)
                        for (size_t sj = 0; sj + 1 < B.size(); ++ sj) {
                            Point p;
                            if (! seg_isect(A[si], A[si + 1], B[sj], B[sj + 1], p))
                                continue;
                            const double d2 = (p - ref).cast<double>().squaredNorm();
                            if (d2 < best_d2) {
                                best_d2 = d2; bi = i; bj = j; bsi = si; bsj = sj; bp = p;
                                found = true;
                            }
                        }
                }
            }
            if (! found) {
                // Niente incroci: le componenti vivono in regioni disgiunte e la strettoia fra
                // loro e' rimasta VUOTA (a bassa densita' nessuna linea del reticolo cade nel
                // collo). Seconda leva di Davide ("carta bianca sull'inizio del grid"): INIETTA
                // il chord che il pattern ha mancato - una linea in direzione-famiglia, muro a
                // muro, passante per la bocca. E' infill vero in una zona non campionata: corto,
                // appoggiato alle due pareti, e da' al solver la connettivita' per chiudere.
                double fam[2] = { 0., 0. };
                {
                    double best_len[2] = { 0., 0. };
                    std::map<int, double> hist;
                    for (const Polyline &pl : infill_ordered)
                        for (size_t k = 0; k + 1 < pl.size(); ++ k) {
                            const Vec2d v = (pl.points[k + 1] - pl.points[k]).cast<double>();
                            const double l = v.norm();
                            if (l < 2. * line_w_arg)
                                continue;
                            const int a = int(std::round(std::fmod(std::atan2(v.y(), v.x()) * 180. / M_PI + 180., 180.) / 3.)) * 3 % 180;
                            hist[a] += l;
                        }
                    for (const auto &kv : hist) {
                        for (int f = 0; f < 2; ++ f)
                            if (kv.second > best_len[f] &&
                                (f == 0 || std::min(std::abs(kv.first - fam[0]), 180. - std::abs(kv.first - fam[0])) > 20.)) {
                                fam[f] = kv.first; best_len[f] = kv.second;
                                break;
                            }
                    }
                }
                Polygons bpolys;
                bpolys.reserve(boundary_src.size());
                for (const Polygon *p : boundary_src)
                    bpolys.emplace_back(*p);
                const double diag = (bbox.max - bbox.min).cast<double>().norm();
                Polyline inj;
                double   inj_len = std::numeric_limits<double>::max();
                for (int f = 0; f < 2; ++ f) {
                    const double th = fam[f] * M_PI / 180.;
                    const Vec2d  u(std::cos(th), std::sin(th));
                    const Line   ln(Point((ref.cast<double>() - u * diag).cast<coord_t>()),
                                    Point((ref.cast<double>() + u * diag).cast<coord_t>()));
                    for (const Line &piece : intersection_ln(ln, bpolys)) {
                        // solo il pezzo vicino alla bocca, e corto (il collo): un chord lungo
                        // dimezzerebbe visibilmente il passo del reticolo dove non serve
                        const double l = piece.length();
                        if (l < 3. * line_w_arg || l > 30. * line_w_arg)
                            continue;
                        const Vec2d  mid = (piece.a.cast<double>() + piece.b.cast<double>()) / 2.;
                        const double d   = (mid - ref.cast<double>()).norm();
                        if (d > 40. * line_w_arg)
                            continue;
                        if (l < inj_len) {
                            inj_len = l;
                            inj.points = { piece.a, piece.b };
                        }
                    }
                }
                // Iniezione sperimentale (accorcia la bocca ma non fonde le componenti, e i
                // chord fuori reticolo nel collo sono contestati): solo con GINGER_SP_INJECT=1.
                // Le componenti separate senza incroci sono il caso normale del weld gorge.
                if (::getenv("GINGER_SP_INJECT") == nullptr) {
                    append(polylines_out, std::move(out_tmp));
                    return;
                }
                if (inj.size() == 2 && weave_round < 4) {
                    if (sp_debug)
                        std::fprintf(stderr, "[SPWEAVE] round=%d inject chord (%.1f,%.1f)-(%.1f,%.1f) len=%.1fmm fam=%.0f/%.0f\n",
                                     weave_round, inj.points.front().x() * SCALING_FACTOR, inj.points.front().y() * SCALING_FACTOR,
                                     inj.points.back().x() * SCALING_FACTOR, inj.points.back().y() * SCALING_FACTOR,
                                     inj_len * SCALING_FACTOR, fam[0], fam[1]);
                    infill_ordered.emplace_back(std::move(inj));
                    continue;
                }
                if (sp_debug)
                    std::fprintf(stderr, "[SPWEAVE] comps>1, nessun incrocio e nessun chord iniettabile\n");
                append(polylines_out, std::move(out_tmp));
                return;
            }
            // Intreccio: A' = testa di A + coda di B, B' = testa di B + coda di A. La X in bp
            // diventa due gomiti; il materiale stampato e' identico, cambia solo l'ordine.
            Polyline &A = infill_ordered[bi];
            Polyline &B = infill_ordered[bj];
            Points na(A.points.begin(), A.points.begin() + bsi + 1);
            na.emplace_back(bp);
            na.insert(na.end(), B.points.begin() + bsj + 1, B.points.end());
            Points nb(B.points.begin(), B.points.begin() + bsj + 1);
            nb.emplace_back(bp);
            nb.insert(nb.end(), A.points.begin() + bsi + 1, A.points.end());
            if (sp_debug)
                std::fprintf(stderr, "[SPWEAVE] round=%d incrocio=(%.1f,%.1f) frag %zu x %zu\n",
                             weave_round, bp.x() * SCALING_FACTOR, bp.y() * SCALING_FACTOR, bi, bj);
            A.points = std::move(na);
            B.points = std::move(nb);
        }
    }

    // Greedy anchor-based machinery below: the boundary graph is built here (the single-path
    // branch above builds its own per weave attempt).
    BoundaryInfillGraph graph = create_boundary_infill_graph(infill_ordered, boundary_src, bbox, spacing, params.connect_polygons);

    std::vector<size_t> merged_with(infill_ordered.size());
    std::iota(merged_with.begin(), merged_with.end(), 0);

    auto get_and_update_merged_with = [&merged_with](size_t polyline_idx) -> size_t {
        for (size_t last = polyline_idx;;) {
            size_t lower = merged_with[last];
            assert(lower <= last);
            if (lower == last) {
                merged_with[polyline_idx] = last;
                return last;
            }
            last = lower;
        }
        assert(false);
        return std::numeric_limits<size_t>::max();
    };

    const double line_half_width = 0.5 * scale_(spacing);

#if 0
    // Connection from end of one infill line to the start of another infill line.
    //const double length_max = scale_(spacing);
//  const auto length_max = double(scale_((2. / params.density) * spacing));
    const auto length_max = double(scale_((1000. / params.density) * spacing));
    struct ConnectionCost {
        ConnectionCost(size_t idx_first, double cost, bool reversed) : idx_first(idx_first), cost(cost), reversed(reversed) {}
        size_t  idx_first;
        double  cost;
        bool    reversed;
    };
    std::vector<ConnectionCost> connections_sorted;
    connections_sorted.reserve(infill_ordered.size() * 2 - 2);
    for (size_t idx_chain = 1; idx_chain < infill_ordered.size(); ++ idx_chain) {
        const ContourIntersectionPoint      *cp1            = &graph.map_infill_end_point_to_boundary[(idx_chain - 1) * 2 + 1];
        const ContourIntersectionPoint      *cp2            = &graph.map_infill_end_point_to_boundary[idx_chain * 2];
        if (cp1->contour_idx != boundary_idx_unconnected && cp1->contour_idx == cp2->contour_idx) {
            // End points on the same contour. Try to connect them.
            std::pair<double, double> len = path_lengths_along_contour(cp1, cp2, graph.boundary_params[cp1->contour_idx].back());
            if (len.first < length_max)
                connections_sorted.emplace_back(idx_chain - 1, len.first, false);
            if (len.second < length_max)
                connections_sorted.emplace_back(idx_chain - 1, len.second, true);
        }
    }
    std::sort(connections_sorted.begin(), connections_sorted.end(), [](const ConnectionCost& l, const ConnectionCost& r) { return l.cost < r.cost; });

    for (ConnectionCost &connection_cost : connections_sorted) {
		ContourIntersectionPoint *cp1    = &graph.map_infill_end_point_to_boundary[connection_cost.idx_first * 2 + 1];
		ContourIntersectionPoint *cp2    = &graph.map_infill_end_point_to_boundary[(connection_cost.idx_first + 1) * 2];
        assert(cp1 != cp2);
        assert(cp1->contour_idx == cp2->contour_idx && cp1->contour_idx != boundary_idx_unconnected);
        if (cp1->consumed || cp2->consumed)
            continue;
        const double              length = connection_cost.cost;
        bool                      could_connect;
        {
            // cp1, cp2 sorted CCW.
            ContourIntersectionPoint *cp_low  = connection_cost.reversed ? cp2 : cp1;
            ContourIntersectionPoint *cp_high = connection_cost.reversed ? cp1 : cp2;
            assert(std::abs(length - closed_contour_distance_ccw(cp_low->param, cp_high->param, graph.boundary_params[cp1->contour_idx].back())) < SCALED_EPSILON);
            could_connect = ! cp_low->next_trimmed && ! cp_high->prev_trimmed;
            if (could_connect && cp_low->next_on_contour != cp_high) {
                // Other end of cp1, may or may not be on the same contour as cp1.
                const ContourIntersectionPoint *cp1prev = cp1 - 1;
                // Other end of cp2, may or may not be on the same contour as cp2.
                const ContourIntersectionPoint *cp2next = cp2 + 1;
                for (auto *cp = cp_low->next_on_contour; cp != cp_high; cp = cp->next_on_contour)
                    if (cp->consumed || cp == cp1prev || cp == cp2next || cp->prev_trimmed || cp->next_trimmed) {
                        could_connect = false;
                        break;
                    }
            }
        }
        // Indices of the polylines to be connected by a perimeter segment.
        size_t idx_first  = connection_cost.idx_first;
        size_t idx_second = idx_first + 1;
        idx_first = get_and_update_merged_with(idx_first);
        assert(idx_first < idx_second);
        assert(idx_second == merged_with[idx_second]);
        if (could_connect && length < anchor_length_max) {
            // Take the complete contour.
            // Connect the two polygons using the boundary contour.
            take(infill_ordered[idx_first], infill_ordered[idx_second], graph.boundary[cp1->contour_idx], cp1, cp2, connection_cost.reversed);
            // Mark the second polygon as merged with the first one.
            merged_with[idx_second] = merged_with[idx_first];
            infill_ordered[idx_second].points.clear();
        } else {
            // Try to connect cp1 resp. cp2 with a piece of perimeter line.
            take_limited(infill_ordered[idx_first],  graph.boundary[cp1->contour_idx], graph.boundary_params[cp1->contour_idx], cp1, cp2, connection_cost.reversed, anchor_length, line_half_width);
            take_limited(infill_ordered[idx_second], graph.boundary[cp1->contour_idx], graph.boundary_params[cp1->contour_idx], cp2, cp1, ! connection_cost.reversed, anchor_length, line_half_width);
        }
	}
#endif

    struct Arc {
        ContourIntersectionPoint    *intersection;
        double                       arc_length;
    };
    std::vector<Arc> arches;
    if (!params.dont_sort) {
        arches.reserve(graph.map_infill_end_point_to_boundary.size());
        for (ContourIntersectionPoint& cp : graph.map_infill_end_point_to_boundary)
            if (cp.contour_idx != boundary_idx_unconnected && cp.next_on_contour != &cp && cp.could_connect_next())
                arches.push_back({ &cp, path_length_along_contour_ccw(&cp, cp.next_on_contour, graph.boundary_params[cp.contour_idx].back()) });
        std::sort(arches.begin(), arches.end(), [](const auto& l, const auto& r) { return l.arc_length < r.arc_length; });
    }

    //FIXME improve the Traveling Salesman problem with 2-opt and 3-opt local optimization.
    for (Arc &arc : arches)
        if (! arc.intersection->consumed && ! arc.intersection->next_on_contour->consumed) {
            // Indices of the polylines to be connected by a perimeter segment.
            ContourIntersectionPoint *cp1            = arc.intersection;
            ContourIntersectionPoint *cp2            = arc.intersection->next_on_contour;
            size_t                    polyline_idx1  = get_and_update_merged_with(((cp1 - graph.map_infill_end_point_to_boundary.data()) / 2));
            size_t                    polyline_idx2  = get_and_update_merged_with(((cp2 - graph.map_infill_end_point_to_boundary.data()) / 2));
            const Points             &contour        = graph.boundary[cp1->contour_idx];

            // Orca: If multiline infill is requested, skip connections that are too short.
            if (params.multiline > 1 && arc.arc_length < scale_(spacing) * params.multiline) {
                continue;
            }

            const std::vector<double> &contour_params = graph.boundary_params[cp1->contour_idx];
            if (polyline_idx1 != polyline_idx2) {
                Polyline &polyline1 = infill_ordered[polyline_idx1];
                Polyline &polyline2 = infill_ordered[polyline_idx2];
                if (arc.arc_length < anchor_length_max) {
                    // Not closing a loop, connecting the lines.
                    assert(contour[cp1->point_idx] == polyline1.points.front() || contour[cp1->point_idx] == polyline1.points.back());
                    if (contour[cp1->point_idx] == polyline1.points.front())
                        polyline1.reverse();
                    assert(contour[cp2->point_idx] == polyline2.points.front() || contour[cp2->point_idx] == polyline2.points.back());
                    if (contour[cp2->point_idx] == polyline2.points.back())
                        polyline2.reverse();
                    take(polyline1, polyline2, contour, cp1, cp2, false);
                    // Mark the second polygon as merged with the first one.
                    if (polyline_idx2 < polyline_idx1) {
                        polyline2 = std::move(polyline1);
                        polyline1.points.clear();
                        merged_with[polyline_idx1] = merged_with[polyline_idx2];
                    } else {
                        polyline2.points.clear();
                        merged_with[polyline_idx2] = merged_with[polyline_idx1];
                    }
                } else if (anchor_length > SCALED_EPSILON) {
                    // Move along the perimeter, but don't take the whole arc.
                    take_limited(polyline1, contour, contour_params, cp1, cp2, false, anchor_length, line_half_width);
                    take_limited(polyline2, contour, contour_params, cp2, cp1, true,  anchor_length, line_half_width);
                }
            }
        }

    // Connect the remaining open infill lines to the perimeter lines if possible.
    for (ContourIntersectionPoint &contour_point : graph.map_infill_end_point_to_boundary)
        if (! contour_point.consumed && contour_point.contour_idx != boundary_idx_unconnected) {
            const Points              &contour        = graph.boundary[contour_point.contour_idx];
            const std::vector<double> &contour_params = graph.boundary_params[contour_point.contour_idx];

            double    lprev         = contour_point.could_connect_prev() ?
                path_length_along_contour_ccw(contour_point.prev_on_contour, &contour_point, contour_params.back()) :
                std::numeric_limits<double>::max();
            double    lnext         = contour_point.could_connect_next() ?
                path_length_along_contour_ccw(&contour_point, contour_point.next_on_contour, contour_params.back()) :
                std::numeric_limits<double>::max();
            size_t    polyline_idx  = get_and_update_merged_with(((&contour_point - graph.map_infill_end_point_to_boundary.data()) / 2));
            Polyline &polyline      = infill_ordered[polyline_idx];
            assert(! polyline.empty());
            assert(contour[contour_point.point_idx] == polyline.points.front() || contour[contour_point.point_idx] == polyline.points.back());
            bool connected = false;
            for (double l : { std::min(lprev, lnext), std::max(lprev, lnext) }) {
                if (l == std::numeric_limits<double>::max() || l > anchor_length_max)
                    break;
                // Take the complete contour.
                bool      reversed      = l == lprev;
                ContourIntersectionPoint *cp2 = reversed ? contour_point.prev_on_contour : contour_point.next_on_contour;
                // Identify which end of the polyline touches the boundary.
                size_t    polyline_idx2 = get_and_update_merged_with(((cp2 - graph.map_infill_end_point_to_boundary.data()) / 2));
                if (polyline_idx == polyline_idx2)
                    // Try the other side.
                    continue;
                // Not closing a loop.
                if (contour[contour_point.point_idx] == polyline.points.front())
                    polyline.reverse();
                Polyline &polyline2 = infill_ordered[polyline_idx2];
                assert(! polyline.empty());
                assert(contour[cp2->point_idx] == polyline2.points.front() || contour[cp2->point_idx] == polyline2.points.back());
                if (contour[cp2->point_idx] == polyline2.points.back())
                    polyline2.reverse();
                take(polyline, polyline2, contour, &contour_point, cp2, reversed);
                if (polyline_idx < polyline_idx2) {
                    // Mark the second polyline as merged with the first one.
                    merged_with[polyline_idx2] = polyline_idx;
                    polyline2.points.clear();
                } else {
                    // Mark the first polyline as merged with the second one.
                    merged_with[polyline_idx] = polyline_idx2;
                    polyline2 = std::move(polyline);
                    polyline.points.clear();
                }
                connected = true;
                break;
            }
            if (! connected && anchor_length > SCALED_EPSILON) {
                // Which to take? One could optimize for:
                // 1) Shortest path
                // 2) Hook length
                // ...
                // Let's take the longer now, as this improves the chance of another hook to be placed on the other side of this contour point.
                double l = std::max(contour_point.contour_not_taken_length_prev, contour_point.contour_not_taken_length_next);
                if (l > SCALED_EPSILON) {
                    if (contour_point.contour_not_taken_length_prev > contour_point.contour_not_taken_length_next)
                        take_limited(polyline, contour, contour_params, &contour_point, contour_point.prev_on_contour, true, anchor_length, line_half_width);
                    else
                        take_limited(polyline, contour, contour_params, &contour_point, contour_point.next_on_contour, false, anchor_length, line_half_width);
                }
            }
        }

    polylines_out.reserve(polylines_out.size() + std::count_if(infill_ordered.begin(), infill_ordered.end(), [](const Polyline &pl) { return ! pl.empty(); }));
	for (Polyline &pl : infill_ordered)
		if (! pl.empty())
			polylines_out.emplace_back(std::move(pl));
}

void Fill::chain_or_connect_infill(Polylines &&infill_ordered, const ExPolygon &boundary, Polylines &polylines_out, const double spacing, const FillParams &params)
{
    s_sp_debug_z = this->z;
    if (!infill_ordered.empty()) {
        if (params.dont_connect()) {
            if (infill_ordered.size() > 1)
                infill_ordered = chain_polylines(std::move(infill_ordered));
            append(polylines_out, std::move(infill_ordered));
        } else {
            // Ginger single-path infill cleanup around connect_infill. line_w = the CONSTANT extrusion
            // width (params.flow); lightning's `spacing` is not a reliable scale here (and at low layers
            // a multiline stub can come out OPEN, not a closed racetrack).
            const double line_w = (params.connect_polygons && params.flow.scaled_width() > 0)
                                  ? double(params.flow.scaled_width()) : scale_(spacing);

            // (2, BEFORE connect) OPEN closed loops that run along the inner wall, so connect_infill can
            // stitch them into the single path via boundary arcs. multiline>=2 turns a real lightning
            // sub-tree that REACHES the wall into a closed racetrack; connect_infill drops closed loops as
            // standalone, leaving the sub-tree as a separate fragment reached by a travel even though it
            // grazes the wall (the natural connection path). Cutting the loop open at its wall-nearest
            // vertex gives two adjacent endpoints on the wall, which the boundary graph then connects.
            // This applies to a LONE racetrack too: its cut ends project onto the boundary and the Euler
            // connector re-closes the trail through the wall arc, so the loop comes back closed WITH a
            // wall anchor (two approach beads + the arc). A lone tree in the band between two walls used
            // to float unanchored, reached by a ~100-150mm travel on 55 consecutive layers of the real
            // part. (An old guard skipped lone loops because the pre-closure connector could not re-close
            // a self-loop; the closure passes made that obsolete.)
            if (params.connect_polygons && ! infill_ordered.empty()) {
                Lines bnd = boundary.contour.lines();
                for (const Polygon &h : boundary.holes)
                    append(bnd, h.lines());
                if (! bnd.empty()) {
                    AABBTreeLines::LinesDistancer<Line> wall(bnd);
                    // Cut radius: racetracks within the user's infill-anchor reach of the wall are
                    // opened so the connector can weld them into the walk via boundary arcs - the
                    // approach from the cut vertex to the wall is EXTRUDED (an anchor bead), which
                    // on pellet printers beats the travel it replaces (a lone tree pocket 20-30mm
                    // off the wall used to stay a separate island reached by a 160mm travel).
                    // The radius honours the user's anchor setting AS IS - Davide sets it unlimited
                    // and explicitly does not care about material use ("preferiamo estrudere"); an
                    // earlier 12-line-width sanity cap silently overrode it and made identical
                    // islands weld on some layers and travel on others.
                    const double near_wall = std::max(1.5 * line_w, double(scale_(params.anchor_length_max)));
                    const bool sp_cut_debug = ::getenv("GINGER_SINGLE_PATH_DEBUG") != nullptr;
                    // An endpoint shared by two or more open fragments is an interior JUNCTION of one
                    // tree (lightning fragments split at branch points): the fragments already chain
                    // there, so the junction needs no anchor. Extending it gave every sharing fragment
                    // its own bead to the SAME nearest wall point - coincident mandatory edges the
                    // Euler trail was then FORCED to extrude twice (out-and-back full-flow spikes,
                    // ~200 on the real part). Only a UNIQUE floating end is a true dead end that
                    // needs the approach bead to enter the boundary graph.
                    std::map<Point, int> open_end_count;
                    for (const Polyline &pl : infill_ordered)
                        if (pl.points.size() >= 2 && pl.points.front() != pl.points.back()) {
                            ++ open_end_count[pl.points.front()];
                            ++ open_end_count[pl.points.back()];
                        }
                    if (sp_cut_debug) {
                        BoundingBox bb = get_extents(boundary.contour);
                        std::fprintf(stderr, "[SPCUT] z=%.2f call frags=%zu contour_pts=%zu holes=%zu bbox=(%.1f,%.1f)-(%.1f,%.1f)\n",
                                     this->z, infill_ordered.size(), boundary.contour.points.size(), boundary.holes.size(),
                                     bb.min.x() * SCALING_FACTOR, bb.min.y() * SCALING_FACTOR,
                                     bb.max.x() * SCALING_FACTOR, bb.max.y() * SCALING_FACTOR);
                        if (const char *zenv = ::getenv("GINGER_SPCUT_Z"); zenv != nullptr && std::abs(this->z - atof(zenv)) < 0.7)
                            for (const Polygon &h : boundary.holes) {
                                BoundingBox hb = get_extents(h);
                                std::fprintf(stderr, "[SPCUT] z=%.2f   hole n=%zu bbox=(%.1f,%.1f)-(%.1f,%.1f)\n",
                                             this->z, h.points.size(),
                                             hb.min.x() * SCALING_FACTOR, hb.min.y() * SCALING_FACTOR,
                                             hb.max.x() * SCALING_FACTOR, hb.max.y() * SCALING_FACTOR);
                            }
                    }
                    for (Polyline &pl : infill_ordered) {
                        if (pl.points.size() < 4 || pl.points.front() != pl.points.back()) {
                            // OPEN fragment (multiline stub, tree arm): the boundary-graph projection
                            // radius is EPSILON, so an end that does not lie exactly ON the wall makes
                            // the whole fragment unconnectable (standalone -> its own travel). Extend
                            // each floating end with a straight anchor bead to its nearest wall point,
                            // within the user's anchor reach: the end then projects and the connector
                            // welds the fragment into the walk.
                            if (pl.points.size() >= 2 && pl.points.front() != pl.points.back()) {
                                const Point orig_front = pl.points.front();
                                const Point orig_back  = pl.points.back();
                                int    extended  = 0;
                                double dbg_d[2]  = { -1., -1. };
                                for (int side = 0; side < 2; ++ side) {
                                    const Point &end = side ? pl.points.back() : pl.points.front();
                                    if (auto it = open_end_count.find(end); it != open_end_count.end() && it->second > 1)
                                        continue; // interior junction: fragments chain here, a bead would print twice
                                    auto [d, li, np] = wall.distance_from_lines_extra<false>(end);
                                    dbg_d[side] = std::abs(d);
                                    if (std::abs(d) <= double(SCALED_EPSILON) || std::abs(d) >= near_wall)
                                        continue;
                                    const Point anchor(coord_t(std::round(np.x())), coord_t(std::round(np.y())));
                                    if (anchor == (side ? pl.points.front() : pl.points.back()))
                                        continue; // degenerate: both ends onto the same wall point
                                    if (side)
                                        pl.points.emplace_back(anchor);
                                    else
                                        pl.points.insert(pl.points.begin(), anchor);
                                    ++ extended;
                                }
                                if (sp_cut_debug)
                                    std::fprintf(stderr, "[SPCUT] z=%.2f open n=%zu ends (%.1f,%.1f)d=%.1f (%.1f,%.1f)d=%.1f len=%.1f extended=%d\n",
                                                 this->z, pl.points.size(),
                                                 orig_front.x() * SCALING_FACTOR, orig_front.y() * SCALING_FACTOR, dbg_d[0] * SCALING_FACTOR,
                                                 orig_back.x() * SCALING_FACTOR, orig_back.y() * SCALING_FACTOR, dbg_d[1] * SCALING_FACTOR,
                                                 pl.length() * SCALING_FACTOR, extended);
                            }
                            continue;
                        }
                        size_t best_i = 0;
                        double best_d = std::numeric_limits<double>::max();
                        for (size_t k = 0; k + 1 < pl.points.size(); ++ k) {
                            auto [d, line_idx, np] = wall.distance_from_lines_extra<false>(pl.points[k]);
                            if (std::abs(d) < best_d) { best_d = std::abs(d); best_i = k; }
                        }
                        // A LONE loop that already hugs the wall (the single spliced loop of the
                        // trapezoidal pipeline) is a perfect closed path with a free seam: leave it.
                        // Cut a lone loop only when it floats AWAY from the wall and needs the
                        // anchor; with company, cut whenever within reach so the weld can happen.
                        const bool lone = infill_ordered.size() == 1;
                        if (sp_cut_debug) {
                            const char *verdict = (best_d < near_wall && (! lone || best_d > 1.5 * line_w)) ? "CUT" : "keep";
                            std::fprintf(stderr, "[SPCUT] z=%.2f loop n=%zu at (%.1f,%.1f) len=%.1f best_d=%.1f near_wall=%.1f lone=%d -> %s\n",
                                         this->z, pl.points.size(), pl.points.front().x() * SCALING_FACTOR, pl.points.front().y() * SCALING_FACTOR,
                                         pl.length() * SCALING_FACTOR, best_d * SCALING_FACTOR, near_wall * SCALING_FACTOR, lone ? 1 : 0, verdict);
                        }
                        if (best_d < near_wall && (! lone || best_d > 1.5 * line_w)) {
                            const size_t n   = pl.points.size() - 1; // closed: last == first
                            const Point  p_a = pl.points[best_i];
                            const Point  p_b = pl.points[(best_i + n - 1) % n];
                            // The graph projection radius is EPSILON: an end that merely comes NEAR
                            // the wall never enters the boundary graph. EXTEND both cut ends with a
                            // straight approach bead to their nearest wall points, so they lie ON
                            // the contour and the connector can weld the tree into the walk - this
                            // is the anchor Davide asks for ("lo sparse si ancora al wall"); a tree
                            // floating mid-band used to stay a separate island reached by a travel.
                            auto [da, ia, npa] = wall.distance_from_lines_extra<false>(p_a);
                            auto [db, ib, npb] = wall.distance_from_lines_extra<false>(p_b);
                            const Point a_a(coord_t(std::round(npa.x())), coord_t(std::round(npa.y())));
                            const Point a_b(coord_t(std::round(npb.x())), coord_t(std::round(npb.y())));
                            if (a_a != a_b) {
                                pl.points.pop_back();                                            // drop duplicated closing vertex
                                std::rotate(pl.points.begin(), pl.points.begin() + best_i, pl.points.end()); // open at the wall-nearest vertex
                                if ((p_a - a_a).cast<double>().squaredNorm() > double(SCALED_EPSILON) * double(SCALED_EPSILON))
                                    pl.points.insert(pl.points.begin(), a_a);
                                if ((p_b - a_b).cast<double>().squaredNorm() > double(SCALED_EPSILON) * double(SCALED_EPSILON))
                                    pl.points.emplace_back(a_b);
                            }
                        }
                    }
                }
            }

            const size_t out_start = polylines_out.size();
            connect_infill(std::move(infill_ordered), boundary, polylines_out, spacing, params);

            // (1, AFTER connect) Remove tiny isolated STRAY fragments from the connector OUTPUT (open OR
            // closed). Post-connection these are the final isolated pieces: connect_infill has already
            // stitched everything it could, so a leftover whose whole extent is < 1.5 line widths in BOTH
            // axes is a negligible lightning stub that would otherwise print as a separate fragment reached
            // by a long travel (the "micro loops" on the real part - some come out OPEN, so closure can't
            // be required). Filtering the OUTPUT (not the input) is what makes it robust: it never touches
            // the short scanlines of line patterns that connect_infill joins into the path. Real small
            // islands ("feet", ~8 mm) and the big interior trees (tens of mm) are kept.
            drop_stray_fragments(polylines_out, out_start, params, spacing);
        }
    }
}

void Fill::drop_stray_fragments(Polylines &polylines_out, size_t from, const FillParams &params, double spacing)
{
    if (! params.connect_polygons || from >= polylines_out.size())
        return;
    const double line_w = params.flow.scaled_width() > 0 ? double(params.flow.scaled_width()) : scale_(spacing);
    if (line_w <= 0.)
        return;
    const double max_stray = 1.5 * line_w;
    polylines_out.erase(std::remove_if(polylines_out.begin() + from, polylines_out.end(),
        [max_stray](const Polyline &pl) {
            if (pl.size() < 2)
                return true;
            const BoundingBox bb = pl.bounding_box();
            return double(std::max(bb.size().x(), bb.size().y())) < max_stray;
        }), polylines_out.end());
}

// Extend the infill lines along the perimeters, this is mainly useful for grid aligned support, where a perimeter line may be nearly
// aligned with the infill lines.
static inline void base_support_extend_infill_lines(Polylines &infill, BoundaryInfillGraph &graph, const double spacing, const FillParams &params)
{
/*
    // Backup the source lines.
    Lines lines;
    lines.reserve(linfill.size());
    std::transform(infill.begin(), infill.end(), std::back_inserter(lines), [](const Polyline &pl) { assert(pl.size() == 2); return Line(pl.points.begin(), pl.points.end()); });
*/

    const double    line_spacing    = scale_(spacing) / params.density;
    // Maximum deviation perpendicular to the infill line to allow merging as a continuation of the same infill line.
    const auto      dist_max_x      = coord_t(line_spacing * 0.33);
    // Minimum length of the arc away from the infill end point to allow merging as a continuation of the same infill line.
    const auto      dist_min_y      = coord_t(line_spacing * 0.5);

    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        const Points                &contour         = graph.boundary[cp.contour_idx];
        const std::vector<double>   &contour_param   = graph.boundary_params[cp.contour_idx];
        const Point                 &pt              = contour[cp.point_idx];
        const bool                   first           = graph.first(cp);
        int                          extend_next_idx = -1;
        int                          extend_prev_idx = -1;
        coord_t                      dist_y_prev;
        coord_t                      dist_y_next;
        double                       arc_len_prev;
        double                       arc_len_next;

        if (! graph.next_vertical(cp)){
            size_t i = cp.point_idx;
            size_t j = next_idx_modulo(i, contour);
            while (j != cp.next_on_contour->point_idx) {
                //const Point &p1 = contour[i];
                const Point &p2 = contour[j];
                if (std::abs(p2.x() - pt.x()) > dist_max_x)
                    break;
                i = j;
                j = next_idx_modulo(j, contour);
            }
            if (i != cp.point_idx) {
                const Point &p2 = contour[i];
                coord_t      dist_y = p2.y() - pt.y();
                if (first)
                    dist_y = - dist_y;
                if (dist_y > dist_min_y) {
                    arc_len_next    = closed_contour_distance_ccw(contour_param[cp.point_idx], contour_param[i], contour_param.back());
                    if (arc_len_next < cp.contour_not_taken_length_next) {
                        extend_next_idx = i;
                        dist_y_next     = dist_y;
                    }
                }
            }
        }

        if (! graph.prev_vertical(cp)) {
            size_t i = cp.point_idx;
            size_t j = prev_idx_modulo(i, contour);
            while (j != cp.prev_on_contour->point_idx) {
                //const Point &p1 = contour[i];
                const Point &p2 = contour[j];
                if (std::abs(p2.x() - pt.x()) > dist_max_x)
                    break;
                i = j;
                j = prev_idx_modulo(j, contour);
            }
            if (i != cp.point_idx) {
                const Point &p2 = contour[i];
                coord_t      dist_y = p2.y() - pt.y();
                if (first)
                    dist_y = - dist_y;
                if (dist_y > dist_min_y) {
                    arc_len_prev = closed_contour_distance_ccw(contour_param[i], contour_param[cp.point_idx], contour_param.back());
                    if (arc_len_prev < cp.contour_not_taken_length_prev) {
                        extend_prev_idx = i;
                        dist_y_prev     = dist_y;
                    }
                }
            }
        }

        if (extend_prev_idx >= 0 && extend_next_idx >= 0)
            // Which side to move the point?
            dist_y_prev < dist_y_next ? extend_prev_idx : extend_next_idx = -1;

        assert(cp.prev_trimmed == cp.prev_on_contour->next_trimmed);
        assert(cp.next_trimmed == cp.next_on_contour->prev_trimmed);
        Polyline &infill_line = infill[(&cp - graph.map_infill_end_point_to_boundary.data()) / 2];
        if (extend_prev_idx >= 0) {
            if (first)
                infill_line.reverse();
            take_cw_full(infill_line, contour, cp.point_idx, extend_prev_idx);
            if (first)
                infill_line.reverse();
            cp.point_idx = extend_prev_idx;
            if (cp.prev_trimmed)
                cp.contour_not_taken_length_prev -= arc_len_prev;
            else
                cp.contour_not_taken_length_prev = cp.prev_on_contour->contour_not_taken_length_next =
                    closed_contour_distance_ccw(contour_param[cp.prev_on_contour->point_idx], contour_param[cp.point_idx], contour_param.back());
            cp.trim_next(0);
            cp.next_on_contour->prev_trimmed = true;
        } else if (extend_next_idx >= 0) {
            if (first)
                infill_line.reverse();
            take_ccw_full(infill_line, contour, cp.point_idx, extend_next_idx);
            if (first)
                infill_line.reverse();
            cp.point_idx = extend_next_idx;
            cp.trim_prev(0);
            cp.prev_on_contour->next_trimmed = true;
            if (cp.next_trimmed)
                cp.contour_not_taken_length_next -= arc_len_next;
            else
                cp.contour_not_taken_length_next = cp.next_on_contour->contour_not_taken_length_prev =
                    closed_contour_distance_ccw(contour_param[cp.point_idx], contour_param[cp.next_on_contour->point_idx], contour_param.back());
        }
    }
}

// Called by Fill::connect_base_support() as part of the sparse support infill generator.
// Emit contour loops tracing the contour from tbegin to tend inside a band of (left, right).
// The contour is supposed to enter the "forbidden" zone outside of the (left, right) band at tbegin and also at tend.
static inline void emit_loops_in_band(
    // Vertical band, which will trim the contour between tbegin and tend.
    coord_t                      left,
    coord_t                      right,
    // Contour and its parametrization.
    const Points                &contour,
    const std::vector<double>   &contour_params,
    // Span of the parameters of an arch to trim with the vertical band.
    double                       tbegin,
    double                       tend,
    // Minimum arch length to put into polylines_out. Shorter arches are not necessary to support a dense support infill.
    double                       min_length,
    Polylines                   &polylines_out)
{
    assert(left < right);
    assert(contour.size() + 1 == contour_params.size());
    assert(contour.size() >= 3);
#ifndef NDEBUG
    double contour_length = contour_params.back();
    assert(tbegin >= 0 && tbegin < contour_length);
    assert(tend   >= 0 && tend   < contour_length);
    assert(min_length > 0);
#endif // NDEBUG

    // Find iterators of the range of segments, where the first and last segment contains tbegin and tend.
    size_t ibegin, iend;
    {
        auto it_begin = std::lower_bound(contour_params.begin(), contour_params.end(), tbegin);
        auto it_end   = std::lower_bound(contour_params.begin(), contour_params.end(), tend);
        assert(it_begin != contour_params.end());
        assert(it_end   != contour_params.end());
        if (*it_begin != tbegin) {
            assert(it_begin != contour_params.begin());
            -- it_begin;
        }
        ibegin = it_begin - contour_params.begin();
        iend   = it_end   - contour_params.begin();
    }

    if (ibegin == contour.size())
        ibegin = 0;
    if (iend == contour.size())
        iend = 0;
    assert(ibegin != iend);

    // Trim the start and end segment to calculate start and end points.
    Point pbegin, pend;
    {
        double t1 = contour_params[ibegin];
        double t2 = next_value_modulo(ibegin, contour_params);
        pbegin = lerp(contour[ibegin], next_value_modulo(ibegin, contour), (tbegin - t1) / (t2 - t1));
        t1 = contour_params[iend];
        t2 = prev_value_modulo(iend, contour_params);
        pend = lerp(contour[iend], prev_value_modulo(iend, contour), (tend - t1) / (t2 - t1));
    }

    // Trace the contour from ibegin to iend.
    enum Side {
        Left,
        Right,
        Mid,
        Unknown
    };

    enum InOutBand {
        Entering,
        Leaving,
    };

    class State {
    public:
        State(coord_t left, coord_t right, double min_length, Polylines &polylines_out) :
            m_left(left), m_right(right), m_min_length(min_length), m_polylines_out(polylines_out) {}

        void add_inner_point(const Point* p)
        {
            m_polyline.points.emplace_back(*p);
        }

        void add_outer_point(const Point* p)
        {
            if (m_polyline_end > 0)
                m_polyline.points.emplace_back(*p);
        }

        void add_interpolated_point(const Point* p1, const Point* p2, Side side, InOutBand inout)
        {
            assert(side == Left || side == Right);

            coord_t x = side == Left ? m_left : m_right;
            coord_t y = p1->y() + coord_t(double(x - p1->x()) * double(p2->y() - p1->y()) / double(p2->x() - p1->x()));

            if (inout == Leaving) {
                assert(m_polyline_end == 0);
                m_polyline_end = m_polyline.size();
                m_polyline.points.emplace_back(x, y);
            } else {
                assert(inout == Entering);
                if (m_polyline_end > 0) {
                    if ((this->side1 == Left) == (y - m_polyline.points[m_polyline_end].y() < 0)) {
                        // Emit the vertical segment. Remove the point, where the source contour was split the last time at m_left / m_right.
                        m_polyline.points.erase(m_polyline.points.begin() + m_polyline_end);
                    } else {
                        // Don't emit the vertical segment, split the contour.
                        this->finalize();
                        m_polyline.points.emplace_back(x, y);
                    }
                    m_polyline_end = 0;
                } else
                    m_polyline.points.emplace_back(x, y);
            }
        };

        void finalize()
        {
            m_polyline.points.erase(m_polyline.points.begin() + m_polyline_end, m_polyline.points.end());
            if (! m_polyline.empty()) {
                if (! m_polylines_out.empty() && (m_polylines_out.back().points.back() - m_polyline.points.front()).cast<int64_t>().squaredNorm() < SCALED_EPSILON)
                    m_polylines_out.back().points.insert(m_polylines_out.back().points.end(), m_polyline.points.begin() + 1, m_polyline.points.end());
                else if (m_polyline.length() > m_min_length)
                    m_polylines_out.emplace_back(std::move(m_polyline));
                m_polyline.clear();
            }
        };

    private:
        coord_t      m_left;
        coord_t      m_right;
        double       m_min_length;
        Polylines   &m_polylines_out;

        Polyline     m_polyline;
        size_t       m_polyline_end { 0 };
        Polyline     m_overlapping;

    public:
        Side         side1 { Unknown };
        Side         side2 { Unknown };
    };

    State state { left, right, min_length, polylines_out };

    const Point *p1 = &pbegin;
    auto side = [left, right](const Point* p) {
        coord_t x = p->x();
        return x < left ? Left : x > right ? Right : Mid;
    };
    state.side1 = side(p1);
    if (state.side1 == Mid)
        state.add_inner_point(p1);

    for (size_t i = ibegin; i != iend; ) {
        size_t inext = i + 1;
        if (inext == contour.size())
            inext = 0;
        const Point *p2 = inext == iend ? &pend : &contour[inext];
        state.side2 = side(p2);
        if (state.side1 == Mid) {
            if (state.side2 == Mid) {
                // Inside the band.
                state.add_inner_point(p2);
            } else {
                // From intisde the band to the outside of the band.
                state.add_interpolated_point(p1, p2, state.side2, Leaving);
                state.add_outer_point(p2);
            }
        } else if (state.side2 == Mid) {
            // From outside the band into the band.
            state.add_interpolated_point(p1, p2, state.side1, Entering);
            state.add_inner_point(p2);
        } else if (state.side1 != state.side2) {
            // Both points outside the band.
            state.add_interpolated_point(p1, p2, state.side1, Entering);
            state.add_interpolated_point(p1, p2, state.side2, Leaving);
        } else {
            // Complete segment is outside.
            assert((state.side1 == Left && state.side2 == Left) || (state.side1 == Right && state.side2 == Right));
            state.add_outer_point(p2);
        }
        state.side1 = state.side2;
        p1 = p2;
        i  = inext;
    }
    state.finalize();
}

#ifdef INFILL_DEBUG_OUTPUT
static void export_partial_infill_to_svg(const std::string &path, const BoundaryInfillGraph &graph, const Polylines &infill, const Polylines &emitted)
{
    Polygons polygons;
    for (const Points &pts : graph.boundary)
        polygons.emplace_back(pts);
    BoundingBox bbox = get_extents(polygons);
    bbox.merge(get_extents(infill));
    ::Slic3r::SVG svg(path, bbox);
    svg.draw(union_ex(polygons));
    svg.draw(infill, "blue");
    svg.draw(emitted, "darkblue");
    for (const ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary)
        svg.draw(graph.point(cp), cp.consumed ? "red" : "green", scaled(0.2));
    for (const ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        assert(cp.next_trimmed == cp.next_on_contour->prev_trimmed);
        assert(cp.prev_trimmed == cp.prev_on_contour->next_trimmed);
        if (cp.contour_not_taken_length_next > SCALED_EPSILON) {
            Polyline pl { graph.point(cp) };
            take_ccw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.next_on_contour->point_idx, cp.contour_not_taken_length_next);
            svg.draw(pl, cp.could_take_next() ? "lime" : "magenta", scaled(0.1));
        }
        if (cp.contour_not_taken_length_prev > SCALED_EPSILON) {
            Polyline pl { graph.point(cp) };
            take_cw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.prev_on_contour->point_idx, cp.contour_not_taken_length_prev);
            svg.draw(pl, cp.could_take_prev() ? "lime" : "magenta", scaled(0.1));
        }
    }
}
#endif // INFILL_DEBUG_OUTPUT

// To classify perimeter segments connecting infill lines, whether they are required for structural stability of the supports.
struct SupportArcCost
{
    // Connecting one end of an infill line to the other end of the same infill line.
    bool    self_loop { false };
    // Some of the arc touches some infill line.
    bool    open { false };
    // How needed is this arch for support structural stability.
    // Zero means don't take. The higher number, the more likely it is to take the arc.
    double  cost { 0 };
};

static double evaluate_support_arch_cost(const Polyline &pl)
{
    Point front = pl.points.front();
    Point back  = pl.points.back();

    coord_t ymin = front.y();
    coord_t ymax = back.y();
    if (ymin > ymax)
        std::swap(ymin, ymax);

    double dmax = 0;
    // Maximum distance in Y axis out of the (ymin, ymax) band and from the (front, back) line.
    Linef line { front.cast<double>(), back.cast<double>() };
    for (const Point &pt : pl.points)
        dmax = std::max<double>(std::max(dmax, line_alg::distance_to(line, Vec2d(pt.cast<double>()))), std::max(pt.y() - ymax, ymin - pt.y()));
    return dmax;
}

// Costs for prev / next arch of each infill line end point.
static inline std::vector<SupportArcCost> evaluate_support_arches(Polylines &infill, BoundaryInfillGraph &graph, const double spacing, const FillParams &params)
{
    std::vector<SupportArcCost> arches(graph.map_infill_end_point_to_boundary.size() * 2);

    Polyline pl;
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        // Not a losed loop, such loops should already be consumed.
        assert(cp.next_on_contour != &cp);
        const size_t                    infill_line_idx = &cp - graph.map_infill_end_point_to_boundary.data();
        const bool                      first           = (infill_line_idx & 1) == 0;
        const ContourIntersectionPoint *other_end       = first ? &cp + 1 : &cp - 1;

        SupportArcCost &out_prev = arches[infill_line_idx * 2];
        SupportArcCost &out_next = *(&out_prev + 1);
        out_prev.self_loop = cp.prev_on_contour == other_end;
        out_prev.open      = cp.prev_trimmed;
        out_next.self_loop = cp.next_on_contour == other_end;
        out_next.open      = cp.next_trimmed;

        if (cp.contour_not_taken_length_next > SCALED_EPSILON) {
            pl.clear();
            pl.points.emplace_back(graph.point(cp));
            if (cp.next_trimmed)
                take_ccw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.next_on_contour->point_idx, cp.contour_not_taken_length_next);
            else
                take_ccw_full(pl, graph.boundary[cp.contour_idx], cp.point_idx, cp.next_on_contour->point_idx);
            out_next.cost = evaluate_support_arch_cost(pl);
        }

        if (cp.contour_not_taken_length_prev > SCALED_EPSILON) {
            pl.clear();
            pl.points.emplace_back(graph.point(cp));
            if (cp.prev_trimmed)
                take_cw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.prev_on_contour->point_idx, cp.contour_not_taken_length_prev);
            else
                take_cw_full(pl, graph.boundary[cp.contour_idx], cp.point_idx, cp.prev_on_contour->point_idx);
            out_prev.cost = evaluate_support_arch_cost(pl);
        }
    }

    return arches;
}

// Both the poly_with_offset and polylines_out are rotated, so the infill lines are strictly vertical.
void Fill::connect_base_support(Polylines &&infill_ordered, const std::vector<const Polygon*> &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params)
{
//    assert(! infill_ordered.empty());
    assert(params.anchor_length     >= 0.);
    assert(params.anchor_length_max >= 0.01f);
    assert(params.anchor_length_max >= params.anchor_length);

    BoundaryInfillGraph graph = create_boundary_infill_graph(infill_ordered, boundary_src, bbox, spacing);

#ifdef INFILL_DEBUG_OUTPUT
    static int iRun = 0;
    ++ iRun;
    export_partial_infill_to_svg(debug_out_path("connect_base_support-initial-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    const double        line_half_width = 0.5 * scale_(spacing);
    const double        line_spacing    = scale_(spacing) / params.density;
    const double        min_arch_length = 1.3 * line_spacing;
    const double        trim_length     = line_half_width * 0.3;

// After mark_boundary_segments_touching_infill() marks boundary segments overlapping trimmed infill lines,
// there are possibly some very short boundary segments unmarked, but overlapping the untrimmed infill lines fully.
// Mark those short boundary segments.
    mark_boundary_segments_overlapping_infill(graph, infill_ordered, scale_(spacing));

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-marked-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    // Detect loops with zero infill end points connected.
    // Extrude these loops as perimeters.
    {
        std::vector<size_t> num_boundary_contour_infill_points(graph.boundary.size(), 0);
        for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary)
            ++ num_boundary_contour_infill_points[cp.contour_idx];
        for (size_t i = 0; i < num_boundary_contour_infill_points.size(); ++ i)
            if (num_boundary_contour_infill_points[i] == 0 && graph.boundary_params[i].back() > trim_length + 0.5 * line_spacing) {
                // Emit a perimeter.
                Polyline pl(graph.boundary[i]);
                pl.points.emplace_back(pl.points.front());
                pl.clip_end(trim_length);
                if (pl.size() > 1)
                    polylines_out.emplace_back(std::move(pl));
            }
    }

    // Before processing the boundary arches, emit those arches, which were trimmed by the infill lines at both sides, but which
    // depart from the infill line at least once after touching the infill line.
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        if (cp.next_on_contour && cp.next_trimmed && cp.next_on_contour->prev_trimmed) {
            // The arch is leaving one infill line to end up at the same infill line or at the neighbouring one.
            // The arch is touching one of those infill lines at least once.
            // Trace those arches and emit their parts, which are not attached to the end points and they are not overlapping with the two infill lines mentioned.
            bool    first    = graph.first(cp);
            coord_t left     = graph.point(cp).x();
            coord_t right    = left;
            if (first) {
                left  += line_half_width;
                right += line_spacing - line_half_width;
            } else {
                left  -= line_spacing - line_half_width;
                right -= line_half_width;
            }
            double param_start    = cp.param + cp.contour_not_taken_length_next;
            double param_end      = cp.next_on_contour->param - cp.next_on_contour->contour_not_taken_length_prev;
            double contour_length = graph.boundary_params[cp.contour_idx].back();
            if (param_start >= contour_length)
                param_start -= contour_length;
            if (param_end < 0)
                param_end += contour_length;
            // Verify that the interval (param_overlap1, param_overlap2) is inside the interval (ip_low->param, ip_high->param).
            assert(cyclic_interval_inside_interval(cp.param, cp.next_on_contour->param, param_start, param_end, contour_length));
            emit_loops_in_band(left, right, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], param_start, param_end, 0.5 * line_spacing, polylines_out);
        }
    }
#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-excess-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    base_support_extend_infill_lines(infill_ordered, graph, spacing, params);

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-extended-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    std::vector<size_t> merged_with(infill_ordered.size());
    std::iota(merged_with.begin(), merged_with.end(), 0);
    auto get_and_update_merged_with = [&graph, &merged_with](const ContourIntersectionPoint *cp) -> size_t {
        size_t polyline_idx = (cp - graph.map_infill_end_point_to_boundary.data()) / 2;
        for (size_t last = polyline_idx;;) {
            size_t lower = merged_with[last];
            assert(lower <= last);
            if (lower == last) {
                merged_with[polyline_idx] = last;
                return last;
            }
            last = lower;
        }
        assert(false);
        return std::numeric_limits<size_t>::max();
    };

    auto vertical = [](BoundaryInfillGraph::Direction dir) {
        return dir == BoundaryInfillGraph::Up || dir == BoundaryInfillGraph::Down;
    };
    // When both left / right arch connected to cp is vertical (ends up at the same vertical infill line), which one to take?
    auto take_vertical_prev = [](const ContourIntersectionPoint &cp) {
        return cp.prev_trimmed == cp.next_trimmed ?
            // Both are either trimmed or not trimmed. Take the longer contour.
            cp.contour_not_taken_length_prev > cp.contour_not_taken_length_next :
            // One is trimmed, the other is not trimmed. Take the not trimmed.
            ! cp.prev_trimmed && cp.next_trimmed;
    };

    // Connect infill lines at cp and cpo_next_on_contour.
    // If the complete arch cannot be taken, then
    // if (take_first)
    //    take the infill line at cp and an arc from cp towards cp.next_on_contour.
    // else
    //    take the infill line at cp_next_on_contour and an arc from cp.next_on_contour towards cp.
    // If cp1 == next_on_contour (a single infill line is connected to a contour, this is a valid case for contours with holes),
    // then extrude the full circle.
    // Nothing is done if the arch could no more be taken (one of it end points were consumed already).
    auto take_next = [&graph, &infill_ordered, &merged_with, get_and_update_merged_with, line_half_width, trim_length](ContourIntersectionPoint &cp, bool take_first) {
        // Indices of the polylines to be connected by a perimeter segment.
        ContourIntersectionPoint  *cp1            = &cp;
        ContourIntersectionPoint  *cp2            = cp.next_on_contour;
        assert(cp1->next_trimmed == cp2->prev_trimmed);
        //assert(cp1->next_trimmed || cp1->consumed == cp2->consumed);
        if (take_first ? cp1->consumed : cp2->consumed)
            return;
        size_t                     polyline_idx1  = get_and_update_merged_with(cp1);
        size_t                     polyline_idx2  = get_and_update_merged_with(cp2);
        Polyline                  &polyline1      = infill_ordered[polyline_idx1];
        Polyline                  &polyline2      = infill_ordered[polyline_idx2];
        const Points              &contour        = graph.boundary[cp1->contour_idx];
        const std::vector<double> &contour_params = graph.boundary_params[cp1->contour_idx];
        assert(cp1->consumed || contour[cp1->point_idx] == polyline1.points.front() || contour[cp1->point_idx] == polyline1.points.back());
        assert(cp2->consumed || contour[cp2->point_idx] == polyline2.points.front() || contour[cp2->point_idx] == polyline2.points.back());
        bool trimmed = take_first ? cp1->next_trimmed : cp2->prev_trimmed;
        if (! trimmed) {
            // Trim the end if closing a loop or making a T-joint.
            trimmed = cp1 == cp2 || polyline_idx1 == polyline_idx2 || (take_first ? cp2->consumed : cp1->consumed);
            if (! trimmed) {
                const bool                      cp1_first = ((cp1 - graph.map_infill_end_point_to_boundary.data()) & 1) == 0;
                const ContourIntersectionPoint* cp1_other = cp1_first ? cp1 + 1 : cp1 - 1;
                // Self loop, connecting the end points of the same infill line.
                trimmed = cp2 == cp1_other;
            }
            if (trimmed) /* [[unlikely]] */ {
                // Single end point on a contour. This may happen on contours with holes. Extrude a loop.
                // Or a self loop, connecting the end points of the same infill line.
                // Or closing a chain of infill lines. This may happen if infilling a contour with a hole.
                double len = cp1 == cp2 ? contour_params.back() : path_length_along_contour_ccw(cp1, cp2, contour_params.back());
                if (take_first) {
                    cp1->trim_next(std::max(0., len - trim_length - SCALED_EPSILON));
                    cp2->trim_prev(0);
                } else {
                    cp1->trim_next(0);
                    cp2->trim_prev(std::max(0., len - trim_length - SCALED_EPSILON));
                }
            }
        }
        if (trimmed) {
            if (take_first)
                take_limited(polyline1, contour, contour_params, cp1, cp2, false, 1e10, line_half_width);
            else
                take_limited(polyline2, contour, contour_params, cp2, cp1, true, 1e10, line_half_width);
        } else if (! cp1->consumed && ! cp2->consumed) {
            if (contour[cp1->point_idx] == polyline1.points.front())
                polyline1.reverse();
            if (contour[cp2->point_idx] == polyline2.points.back())
                polyline2.reverse();
            take(polyline1, polyline2, contour, cp1, cp2, false);
            // Mark the second polygon as merged with the first one.
            if (polyline_idx2 < polyline_idx1) {
                polyline2 = std::move(polyline1);
                polyline1.points.clear();
                merged_with[polyline_idx1] = merged_with[polyline_idx2];
            } else {
                polyline2.points.clear();
                merged_with[polyline_idx2] = merged_with[polyline_idx1];
            }
        }
    };

    // Consume all vertical arches. If a vertical arch is touching a neighboring vertical infill line, thus the vertical arch is trimmed,
    // only consume the trimmed part if it is longer than min_arch_length.
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        assert(cp.contour_idx != boundary_idx_unconnected);
        if (cp.consumed)
            continue;
        const ContourIntersectionPoint &cp_other = graph.other(cp);
        assert((cp.next_on_contour == &cp_other) == (cp_other.prev_on_contour == &cp));
        assert((cp.prev_on_contour == &cp_other) == (cp_other.next_on_contour == &cp));
        BoundaryInfillGraph::Direction dir_prev = graph.dir_prev(cp);
        BoundaryInfillGraph::Direction dir_next = graph.dir_next(cp);
        // Following code will also consume contours with just a single infill line attached. (cp1->next_on_contour == cp1).
        assert((cp.next_on_contour == &cp) == (cp.prev_on_contour == &cp));
        bool can_take_prev = vertical(dir_prev) && ! cp.prev_on_contour->consumed && cp.prev_on_contour != &cp_other;
        bool can_take_next = vertical(dir_next) && ! cp.next_on_contour->consumed && cp.next_on_contour != &cp_other;
        if (can_take_prev && (! can_take_next || take_vertical_prev(cp))) {
            if (! cp.prev_trimmed || cp.contour_not_taken_length_prev > min_arch_length)
                // take previous
                take_next(*cp.prev_on_contour, false);
        } else if (can_take_next) {
            if (! cp.next_trimmed || cp.contour_not_taken_length_next > min_arch_length)
                // take next
                take_next(cp, true);
        }
    }

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-vertical-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    const std::vector<SupportArcCost> arches = evaluate_support_arches(infill_ordered, graph, spacing, params);
    static const double cost_low      = line_spacing * 1.3;
    static const double cost_high     = line_spacing * 2.;
    static const double cost_veryhigh = line_spacing * 3.;

    {
        std::vector<const SupportArcCost*> selected;
        selected.reserve(graph.map_infill_end_point_to_boundary.size());
        for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
            if (cp.consumed)
                continue;
            const SupportArcCost &cost_prev = arches[(&cp - graph.map_infill_end_point_to_boundary.data()) * 2];
            const SupportArcCost &cost_next = *(&cost_prev + 1);
            double                cost_min = cost_prev.cost;
            double                cost_max = cost_next.cost;
            if (cost_min > cost_max)
                std::swap(cost_min, cost_max);
            if (cost_max < cost_low || cost_min > cost_high)
                // Don't take any of the prev / next arches now, take zig-zag instead. It does not matter which one will be taken.
                continue;
            const double           cost_diff_relative = (cost_max - cost_min) / cost_max;
            if (cost_diff_relative < 0.25)
                // Don't take any of the prev / next arches now, take zig-zag instead. It does not matter which one will be taken.
                continue;
            if (cost_prev.cost > cost_low)
                selected.emplace_back(&cost_prev);
            if (cost_next.cost > cost_low)
                selected.emplace_back(&cost_next);
        }
        // Take the longest arch first.
        std::sort(selected.begin(), selected.end(), [](const auto *l, const auto *r) { return l->cost > r->cost; });
        // And connect along the arches.
        for (const SupportArcCost *arc : selected) {
            ContourIntersectionPoint &cp = graph.map_infill_end_point_to_boundary[(arc - arches.data()) / 2];
            if (! cp.consumed) {
                bool prev = ((arc - arches.data()) & 1) == 0;
                if (prev)
                    take_next(*cp.prev_on_contour, false);
                else
                    take_next(cp, true);
            }
        }
    }

#if 0
    {
        // Connect infill lines with long horizontal arches. Only take a horizontal arch, if it will not block
        // the end caps (vertical arches) at the other side of the infill line.
        struct Arc {
            ContourIntersectionPoint    *intersection;
            double                       arc_length;
            bool                         take_next;
        };
        std::vector<Arc> arches;
        arches.reserve(graph.map_infill_end_point_to_boundary.size());
        for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
            if (cp.consumed)
                continue;
            // Not a losed loop, such loops should already be consumed.
            assert(cp.next_on_contour != &cp);
            const bool                      first     = ((&cp - graph.map_infill_end_point_to_boundary.data()) & 1) == 0;
            const ContourIntersectionPoint *other_end = first ? &cp + 1 : &cp - 1;
            const bool                      loop_next = cp.next_on_contour == other_end;
            if (! loop_next && cp.could_connect_next()) {
                if (cp.contour_not_taken_length_next > min_arch_length) {
                    // Try both directions. This is useful to be able to close a loop back to the same line to take a long arch.
                    arches.push_back({ &cp, cp.contour_not_taken_length_next, true });
                    arches.push_back({ cp.next_on_contour, cp.contour_not_taken_length_next, false });
                }
            } else {
                //bool    first     = ((&cp - graph.map_infill_end_point_to_boundary) & 1) == 0;
                if (cp.prev_trimmed && cp.could_take_prev()) {
                    //FIXME trace the trimmed line to decide what priority to assign to it.
                    // Is the end point close to the current vertical line or to the other vertical line?
                    const Point &pt   = graph.point(cp);
                    const Point &prev = graph.point(*cp.prev_on_contour);
                    if (std::abs(pt.x() - prev.x()) < coord_t(0.5 * line_spacing)) {
                        // End point on the same line.
                        // Measure maximum distance from the current vertical line.
                        if (cp.contour_not_taken_length_prev > 0.5 * line_spacing)
                            arches.push_back({ &cp, cp.contour_not_taken_length_prev, false });
                    } else {
                        // End point on the other line.
                        if (cp.contour_not_taken_length_prev > min_arch_length)
                            arches.push_back({ &cp, cp.contour_not_taken_length_prev, false });
                    }
                }
                if (cp.next_trimmed && cp.could_take_next()) {
                    //FIXME trace the trimmed line to decide what priority to assign to it.
                    const Point &pt   = graph.point(cp);
                    const Point &next = graph.point(*cp.next_on_contour);
                    if (std::abs(pt.x() - next.x()) < coord_t(0.5 * line_spacing)) {
                        // End point on the same line.
                        // Measure maximum distance from the current vertical line.
                        if (cp.contour_not_taken_length_next > 0.5 * line_spacing)
                            arches.push_back({ &cp, cp.contour_not_taken_length_next, true });
                    } else {
                        // End point on the other line.
                        if (cp.contour_not_taken_length_next > min_arch_length)
                            arches.push_back({ &cp, cp.contour_not_taken_length_next, true });
                    }
                }
            }
        }
        // Take the longest arch first.
        std::sort(arches.begin(), arches.end(), [](const auto &l, const auto &r) { return l.arc_length > r.arc_length; });
        // And connect along the arches.
        for (Arc &arc : arches)
            if (arc.take_next)
                take_next(*arc.intersection, true);
            else
                take_next(*arc.intersection->prev_on_contour, false);
    }
#endif

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-arches-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    // Traverse the unconnected lines in a zig-zag fashion, left to right only.
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        assert(cp.contour_idx != boundary_idx_unconnected);
        if (cp.consumed)
            continue;
        bool first = ((&cp - graph.map_infill_end_point_to_boundary.data()) & 1) == 0;
        if (first) {
            // Only connect if the two lines are not connected by the same line already.
            if (get_and_update_merged_with(&cp) != get_and_update_merged_with(cp.next_on_contour))
                take_next(cp, true);
        } else {
            if (get_and_update_merged_with(&cp) != get_and_update_merged_with(cp.prev_on_contour))
                take_next(*cp.prev_on_contour, false);
        }
    }

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-zigzag-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    // Add the left caps.
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        const bool                      first = ((&cp - graph.map_infill_end_point_to_boundary.data()) & 1) == 0;
        const ContourIntersectionPoint *other_end = first ? &cp + 1 : &cp - 1;
        const bool                      loop_next = cp.next_on_contour == other_end;
        const bool                      loop_prev = other_end->next_on_contour == &cp;
#ifndef NDEBUG
        const SupportArcCost           &cost_prev = arches[(&cp - graph.map_infill_end_point_to_boundary.data()) * 2];
        const SupportArcCost           &cost_next = *(&cost_prev + 1);
        assert(cost_prev.self_loop == loop_prev);
        assert(cost_next.self_loop == loop_next);
#endif // NDEBUG
        if (loop_prev && cp.could_take_prev())
            take_next(*cp.prev_on_contour, false);
        if (loop_next && cp.could_take_next())
            take_next(cp, true);
    }

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-caps-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    // Connect with T joints using long arches. Loops could be created only if a very long arc has to be added.
    {
        std::vector<const SupportArcCost*> candidates;
        for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
            if (cp.could_take_prev())
                candidates.emplace_back(&arches[(&cp - graph.map_infill_end_point_to_boundary.data()) * 2]);
            if (cp.could_take_next())
                candidates.emplace_back(&arches[(&cp - graph.map_infill_end_point_to_boundary.data()) * 2 + 1]);
        }
        std::sort(candidates.begin(), candidates.end(), [](auto *c1, auto *c2) { return c1->cost > c2->cost; });
        for (const SupportArcCost *candidate : candidates) {
            ContourIntersectionPoint &cp   = graph.map_infill_end_point_to_boundary[(candidate - arches.data()) / 2];
            bool                      prev = ((candidate - arches.data()) & 1) == 0;
            if (prev) {
                if (cp.could_take_prev() && (get_and_update_merged_with(&cp) != get_and_update_merged_with(cp.prev_on_contour) || candidate->cost > cost_high))
                    take_next(*cp.prev_on_contour, false);
            } else {
                if (cp.could_take_next() && (get_and_update_merged_with(&cp) != get_and_update_merged_with(cp.next_on_contour) || candidate->cost > cost_high))
                    take_next(cp, true);
            }
        }
    }

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-Tjoints-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    // Add very long arches and reasonably long caps even if both of its end points were already consumed.
    const double cap_cost = 0.5 * line_spacing;
    for (ContourIntersectionPoint &cp : graph.map_infill_end_point_to_boundary) {
        const SupportArcCost &cost_prev = arches[(&cp - graph.map_infill_end_point_to_boundary.data()) * 2];
        const SupportArcCost &cost_next = *(&cost_prev + 1);
        if (cp.contour_not_taken_length_prev > SCALED_EPSILON &&
            (cost_prev.self_loop ?
                cost_prev.cost > cap_cost :
                cost_prev.cost > cost_veryhigh)) {
            assert(cp.consumed && (cp.prev_on_contour->consumed || cp.prev_trimmed));
            Polyline pl { graph.point(cp) };
            if (! cp.prev_trimmed) {
                cp.trim_prev(cp.contour_not_taken_length_prev - line_half_width);
                cp.prev_on_contour->trim_next(0);
            }
            if (cp.contour_not_taken_length_prev > SCALED_EPSILON) {
                take_cw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.prev_on_contour->point_idx, cp.contour_not_taken_length_prev);
                cp.trim_prev(0);
                pl.clip_start(line_half_width);
                polylines_out.emplace_back(std::move(pl));
            }
        }
        if (cp.contour_not_taken_length_next > SCALED_EPSILON &&
            (cost_next.self_loop ?
                cost_next.cost > cap_cost :
                cost_next.cost > cost_veryhigh)) {
            assert(cp.consumed && (cp.next_on_contour->consumed || cp.next_trimmed));
            Polyline pl { graph.point(cp) };
            if (! cp.next_trimmed) {
                cp.trim_next(cp.contour_not_taken_length_next - line_half_width);
                cp.next_on_contour->trim_prev(0);
            }
            if (cp.contour_not_taken_length_next > SCALED_EPSILON) {
                take_ccw_limited(pl, graph.boundary[cp.contour_idx], graph.boundary_params[cp.contour_idx], cp.point_idx, cp.next_on_contour->point_idx, cp.contour_not_taken_length_next); // line_half_width);
                cp.trim_next(0);
                pl.clip_start(line_half_width);
                polylines_out.emplace_back(std::move(pl));
            }
        }
    }

#ifdef INFILL_DEBUG_OUTPUT
    export_partial_infill_to_svg(debug_out_path("connect_base_support-final-%03d.svg", iRun), graph, infill_ordered, polylines_out);
#endif // INFILL_DEBUG_OUTPUT

    polylines_out.reserve(polylines_out.size() + std::count_if(infill_ordered.begin(), infill_ordered.end(), [](const Polyline &pl) { return ! pl.empty(); }));
    for (Polyline &pl : infill_ordered)
        if (! pl.empty())
            polylines_out.emplace_back(std::move(pl));
}

void Fill::connect_base_support(Polylines &&infill_ordered, const Polygons &boundary_src, const BoundingBox &bbox, Polylines &polylines_out, const double spacing, const FillParams &params)
{
    auto polygons_src = reserve_vector<const Polygon*>(boundary_src.size());
    for (const Polygon &polygon : boundary_src)
        polygons_src.emplace_back(&polygon);

    connect_base_support(std::move(infill_ordered), polygons_src, bbox, polylines_out, spacing, params);
}

// Fill Multiline -Clipper2 version
void multiline_fill(Polylines& polylines, const FillParams& params, float spacing)
{
    if (params.multiline <= 1)
        return;

    const int n_lines     = params.multiline;
    const int n_polylines = static_cast<int>(polylines.size());
    Polylines all_polylines;
    all_polylines.reserve(n_lines * n_polylines);

    BOOST_LOG_TRIVIAL(debug) << "[multiline_fill] pattern=" << int(params.pattern)
                             << " multiline=" << n_lines
                             << " spacing=" << spacing
                             << " density=" << params.density
                             << " input_polylines=" << n_polylines;

    // Remove invalid polylines
    polylines.erase(std::remove_if(polylines.begin(), polylines.end(),
                              [](const Polyline& p) { return p.size() < 2; }),
               polylines.end());

    if (polylines.empty()) {
        BOOST_LOG_TRIVIAL(debug) << "[multiline_fill] no valid input polylines, skipping";
        return;
    }
    // Convert source polylines to Clipper2 paths
    Clipper2Lib::Paths64 subject_paths = Slic3rPolylines_to_Paths64(polylines);

    const double miter_limit = 2.0;
    const int    rings       = n_lines / 2;

    // Compute offsets (in units of spacing)
    std::vector<double> offsets;
    offsets.reserve(n_lines);

    if (n_lines % 2 != 0) {
        // Odd: center line at offset = 0
        offsets.push_back(0.0);

        for (int i = 1; i <= rings; ++i)
            offsets.push_back(i * spacing);
    } else {
        // Even: no center, start at 0.5 * spacing
        double start = 0.5 * spacing;
        for (int i = 0; i < rings; ++i)
            offsets.push_back(start + i * spacing);
    }

    // Process each offset
    Clipper2Lib::ClipperOffset offsetter(miter_limit);
    offsetter.AddPaths(subject_paths, Clipper2Lib::JoinType::Round, Clipper2Lib::EndType::Round);

    for (double t : offsets) {
        if (t == 0.0) {
            // Center line (only applies when n_lines is odd)
            all_polylines.insert(all_polylines.end(), polylines.begin(), polylines.end());
            continue;
        }

        // ClipperOffset with current offset distance (union is not needed here)
        Clipper2Lib::Paths64 offset_paths;
        offsetter.Execute(scale_(t), offset_paths);
        BOOST_LOG_TRIVIAL(trace) << "[multiline_fill]   offset=" << t
                                 << " -> offset_paths=" << offset_paths.size();
        if (offset_paths.empty())
            continue;

        // Convert back to polylines
        Polylines new_polylines = Paths64_to_polylines(offset_paths);

        for (Polyline& pl : new_polylines) {
            if (pl.points.size() < 3)
                continue;
            if (pl.points.front() != pl.points.back())
                pl.points.push_back(pl.points.front());
            all_polylines.emplace_back(std::move(pl));
        }
    }

    BOOST_LOG_TRIVIAL(debug) << "[multiline_fill] output_polylines=" << all_polylines.size();

    polylines = std::move(all_polylines);
}

} // namespace Slic3r
